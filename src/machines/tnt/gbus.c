// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// gbus.c
// The GBUS island: Board Register 1's ANS top byte (keyswitch, hardwired
// box identifier, TwoSuppliesH), Board Register 2 (the "Safe Server"
// environmental halfword), the Ethernet address PROM and the MP doorbell
// that shares its chip select, and the timebase-enable register that shares
// the LCD's.  See gbus.h for the address map and the bit tables.
//
// Register truth: Apple, "Network Server Hardware Developer Notes", 1996,
// §4.2.1 and §4.2.2 (Apple's own bit tables, reproduced in the comments
// below), plus the production ROM's own behaviour observed at ladder rungs
// S2-S4.
//
// Three properties of this island are worth stating once, because getting
// any of them wrong is silent rather than loud:
//
//   * Every bit is ACTIVE LOW unless its name ends in `H`.  A healthy
//     machine reads all-ones, not zero.
//   * Board Register 2 is POLLED and NEVER interrupts — Apple is explicit
//     that "Network Server does not implement an interrupt for these
//     functions."  So a static healthy value satisfies both the ROM and
//     AIX with no event plumbing whatsoever.
//   * Board Register 1 is the same register the Macintosh boards call
//     BoxID, at the same address, and the guest reads it BYTE-WISE with
//     little-endian bit numbering.  The production ROM reads bytes +0 and
//     +1 only; byte +1 is the ANS top byte this file supplies.

#include "tnt.h"

#include "log.h"
#include "object.h"
#include "object_order.h"
#include "ppc.h"
#include "rtc.h"
#include "system.h"
#include "value.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_CLASS(ans_gbus);

// ============================================================
// Board Register 1 — the ANS top byte
// ============================================================
// Apple's table (§4.2.1), all active low unless noted:
//   b10 not connected      b13 Keyswitch ServiceL
//   b11 BoxId0 = 1         b14 Keyswitch LockedL
//   b12 BoxId1 = 0         b15 TwoSuppliesH
//
// BoxId0/BoxId1 are hardwired and live in the board descriptor's `boxid`
// (ans500.c), because they are a strap.  What this function adds is the
// LIVE half: the two keyswitch lines and the redundant-supply report.
//
// The keyswitch encoding follows straight from the active-low pair, and
// matches the firmware values the ROM's own `(key=service?` / `(key=locked?`
// words test — Locked = 1, Service = 2 — when read as ((reg >> 13) & 3):
//   Locked   ServiceL=1 LockedL=0  ->  0b01 = 1
//   Service  ServiceL=0 LockedL=1  ->  0b10 = 2
//   Normal   both high             ->  0b11 = 3
uint32_t tnt_gbus_boxid_bits(const tnt_gbus_t *g) {
    uint32_t bits = 0;
    switch (g->keyswitch) {
    case ANS_KEY_LOCKED:
        bits |= ANS_BREG1_SERVICE_L; // ServiceL idles high; LockedL pulled low
        break;
    case ANS_KEY_SERVICE:
        bits |= ANS_BREG1_LOCKED_L; // LockedL idles high; ServiceL pulled low
        break;
    default: // ANS_KEY_NORMAL: neither position asserted
        bits |= ANS_BREG1_SERVICE_L | ANS_BREG1_LOCKED_L;
        break;
    }
    if (g->two_supplies)
        bits |= ANS_BREG1_TWO_PSU_H; // active HIGH — the one exception
    return bits;
}

// ============================================================
// Board Register 2 — the environmental halfword
// ============================================================
// The eight fault bits are active low, so the register value is the
// complement of the INJECTED fault set.  The low byte is the Macintosh
// boards' and nothing on this machine is documented to drive it, so it
// idles high like every other undriven line on the register.
static uint16_t breg2_value(const tnt_gbus_t *g) {
    return (uint16_t)(0xFFFFu & ~g->env_faults);
}

// ============================================================
// Ethernet address PROM (+ the MP doorbell)
// ============================================================
// Sixteen cells on a $10 stride (gbus.h).  Apple's layout is reproduced
// here in the fill; the MAC below is a fixed emulator constant, chosen from
// Apple's own 08:00:07 OUI so a guest that prints it prints something
// plausible.  Determinism matters more than the exact value: it must not
// vary run to run, or every AIX ODM record keyed on it would too.
#define ANS_MAC0 0x08u
#define ANS_MAC1 0x00u
#define ANS_MAC2 0x07u
#define ANS_MAC3 0x11u
#define ANS_MAC4 0x22u
#define ANS_MAC5 0x33u

static void eprom_fill(tnt_gbus_t *g) {
    const uint8_t mac[6] = {ANS_MAC0, ANS_MAC1, ANS_MAC2, ANS_MAC3, ANS_MAC4, ANS_MAC5};
    uint8_t xsum = 0;
    for (int i = 0; i < 6; i++) {
        g->eprom[i] = mac[i]; // group ID high/mid/low, then sequencing address
        g->eprom[8 + i] = (uint8_t)~mac[i]; // the same six bytes inverted
        xsum ^= mac[i];
    }
    g->eprom[6] = 0xAAu; // $60: normal bit ordering
    g->eprom[14] = 0x55u; // $E0: reverse bit ordering
    // Each checksum covers the seven bytes above it: $70 is the XOR of the
    // address and $AA, inverted; $F0 is the XOR of the inverted address and
    // $55, not inverted.  Six inversions cancel, so both are xsum ^ $55.
    g->eprom[7] = (uint8_t) ~(xsum ^ 0xAAu);
    g->eprom[15] = (uint8_t)(xsum ^ 0x55u);
}

// Any access to the PROM's GBUS space is ALSO the interprocessor doorbell:
// Apple ties SecToPri_Int (EXT10) to the Ethernet ROM chip select, which is
// "a programmatic way for a second processor to interrupt the first".
//
// On a single-processor machine — which is the DOCUMENTED normal path, not
// a simplification ("the first code executed will determine whether the
// processor is the primary … or if the processor is the secondary it will
// enter a spin-wait for an interprocessor interrupt") — raising it would
// interrupt the only CPU with a message from nobody.  So it is counted and
// left unraised.  Building MP turns this into
// one tnt_gc_pulse_event(g->gc, ANS_INT_SECTOPRI) call.
static void eprom_doorbell(tnt_gbus_t *g) {
    g->doorbell++;
    LOG(4, "Ethernet-PROM access #%u (the SecToPri doorbell; single-CPU: not raised)", g->doorbell);
}

// ============================================================
// Island dispatch
// ============================================================

// The Ethernet PROM cell an access reaches, for every access width: cells
// on $10 centres, so anything off-centre (or past the sixteenth cell) lands
// on no cell and reads $FF.  Any access rings the MP doorbell except an
// inspection's (`peek`).
static uint8_t eprom_cell(tnt_gbus_t *g, uint32_t offset, bool peek) {
    if (!peek)
        eprom_doorbell(g);
    uint32_t cell = (offset & 0xFFFu) >> 4;
    if ((offset & 0xFu) != 0 || cell >= ANS_EPROM_CELLS) {
        if (!peek)
            LOG(1, "Ethernet PROM read off-centre +$%05X", offset);
        return 0xFF;
    }
    LOG(4, "Ethernet PROM cell %u -> $%02X", cell, g->eprom[cell]);
    return g->eprom[cell];
}

// A byte read.
static uint8_t gbus_read8(tnt_gbus_t *g, uint32_t offset, bool peek) {
    switch (offset & 0x1F000u) {
    case ANS_OFF_EPROM:
        return eprom_cell(g, offset, peek);
    case ANS_OFF_BREG2: {
        // Byte j of the little-endian register (the ROM reads +0 and +1;
        // +2/+3 read 0, as the longword's upper lanes do).
        uint8_t b = (uint8_t)((uint32_t)breg2_value(g) >> (8 * (offset & 3u)));
        LOG(4, "Board Register 2 byte read +%u -> $%02X", offset & 3u, b);
        return b;
    }
    default:
        LOG(1, "byte read of unwired GBUS offset +$%05X", offset);
        return 0;
    }
}

uint8_t tnt_gbus_read8(tnt_gbus_t *g, uint32_t offset) {
    return gbus_read8(g, offset, false);
}

uint8_t tnt_gbus_peek8(tnt_gbus_t *g, uint32_t offset) {
    return gbus_read8(g, offset, true);
}

void tnt_gbus_write8(tnt_gbus_t *g, uint32_t offset, uint8_t value) {
    switch (offset & 0x1F000u) {
    case ANS_OFF_EPROM:
        // The PROM is read-only silicon; the write still rings the doorbell.
        eprom_doorbell(g);
        LOG(1, "write to the read-only Ethernet PROM +$%05X = $%02X ignored", offset, value);
        return;
    case ANS_OFF_BREG2:
        // Every documented bit is an input pin.  A guest write drives
        // nothing; recording it keeps a surprise visible.
        LOG(1, "write to read-only Board Register 2 +$%05X = $%02X ignored", offset, value);
        return;
    default:
        LOG(1, "byte write of unwired GBUS offset +$%05X = $%02X", offset, value);
        return;
    }
}

// 32-bit access.  `value` at this boundary is the big-endian bus view, so
// the little-endian register value is recovered with TNT_LE32 exactly as
// grand_central.c does for BoxID and the interrupt block.
static uint32_t gbus_read32(tnt_gbus_t *g, uint32_t offset, bool peek) {
    switch (offset & 0x1F000u) {
    case ANS_OFF_BREG2:
        LOG(4, "Board Register 2 read -> $%04X", breg2_value(g));
        return TNT_LE32(breg2_value(g));
    case ANS_OFF_EPROM:
        // A byte-wide cell answering a longword cycle drives lane 0 only,
        // which on this big-endian bus is the MOST significant byte.
        return (uint32_t)eprom_cell(g, offset, peek) << 24;
    default:
        LOG(1, "long read of unwired GBUS offset +$%05X", offset);
        return 0;
    }
}

uint32_t tnt_gbus_read32(tnt_gbus_t *g, uint32_t offset) {
    return gbus_read32(g, offset, false);
}

uint32_t tnt_gbus_peek32(tnt_gbus_t *g, uint32_t offset) {
    return gbus_read32(g, offset, true);
}

void tnt_gbus_write32(tnt_gbus_t *g, uint32_t offset, uint32_t value) {
    (void)g; // every GBUS register this file owns is an input pin
    LOG(1, "long write of unwired GBUS offset +$%05X = $%08X", offset, TNT_LE32(value));
}

// ============================================================
// GBUS device 3's non-LCD registers ($1C020 / $1C030)
// ============================================================
// lcd.c owns the two LCD ports and routes these two here, because they are
// board facts rather than display ones.

// $1C020 bit 15 — the timebase enable.  Apple gives the MP sequence:
// "write a 0 to this register … This disables the 604 timebase.  It would
// then write a '0' value to each processor's timebase.  It would then write
// a 1 to bit 15 … re-enabling the timebases", and hedges that it "may or
// may not be useful in two processor configurations".
//
// On a single-processor machine the gate has NO observable effect: there is
// no second timebase to align to, and the documented sequence writes the
// timebase explicitly afterwards anyway, so a model that freezes the
// counter and one that does not are indistinguishable to the guest.  This
// is therefore store-and-readback, with the disable logged so that a guest
// which really does drive the sequence shows up in the ladder rather than
// silently diverging.  Freezing for real is part of the MP follow-up.
// GBUS device 3: the LCD's command and data registers (lcd.c) at $00/$10,
// and the board's own two halfwords at $20 (timebase enable) and $30.  A
// halfword the guest reaches a byte at a time merges into its shadow.
uint8_t tnt_gbus_dev3_read8(tnt_gbus_t *g, uint32_t offset) {
    switch (offset & 0x30u) {
    case ANS_LCD_TBEN:
        return (uint8_t)(tnt_gbus_tben_read(g) >> (offset & 1u ? 0 : 8));
    case ANS_LCD_MISC:
        return (uint8_t)(tnt_gbus_misc_read(g) >> (offset & 1u ? 0 : 8));
    default:
        return tnt_lcd_read8(g->lcd, offset);
    }
}

void tnt_gbus_dev3_write8(tnt_gbus_t *g, uint32_t offset, uint8_t value) {
    uint16_t keep = offset & 1u ? 0xFF00u : 0x00FFu, v = (uint16_t)((uint16_t)value << (offset & 1u ? 0 : 8));
    switch (offset & 0x30u) {
    case ANS_LCD_TBEN:
        tnt_gbus_tben_write(g, (uint16_t)((tnt_gbus_tben_read(g) & keep) | v));
        return;
    case ANS_LCD_MISC:
        tnt_gbus_misc_write(g, (uint16_t)((tnt_gbus_misc_read(g) & keep) | v));
        return;
    default:
        tnt_lcd_write8(g->lcd, offset, value);
        return;
    }
}

void tnt_gbus_tben_write(tnt_gbus_t *g, uint16_t value) {
    if ((g->tb_enable & 0x8000u) && !(value & 0x8000u))
        LOG(1, "timebase enable cleared ($1C020 = $%04X); single-CPU: the counter keeps running", value);
    g->tb_enable = value;
}

uint16_t tnt_gbus_tben_read(tnt_gbus_t *g) {
    return g->tb_enable;
}

// $1C030 — undocumented.  The production ROM writes $FFFF here exactly once,
// immediately after its `Testing Parity DIMMs` LCD progress message and
// immediately before it reports the sized memory, which makes a
// parity-error latch the obvious reading; Apple documents neither the
// register nor its bits.  Store-and-readback, logged, and left as an open
// question for a boot test to settle.
void tnt_gbus_misc_write(tnt_gbus_t *g, uint16_t value) {
    LOG(1, "GBUS device 3 +$30 (undocumented) = $%04X", value);
    g->misc = value;
}

uint16_t tnt_gbus_misc_read(tnt_gbus_t *g) {
    return g->misc;
}

// ============================================================
// machine.board.pci_bridge[0].gc.gbus — the object node
// ============================================================
// The environmental bits are deliberately WRITABLE: they are the only way
// to exercise the "Safe Server" path at all, POST prints a published string
// for each of them (`Drive Fan Failed!`, `Temperature Warning!`, `Left Power
// Fail!`, …), and AIX's monitoring daemon is supposed to react.  An
// injected fault therefore has a documented expected output.

// The three positions, in the order the firmware values imply
// ((reg >> 13) & 3): Locked = 1, Service = 2, Unlocked (normal) = 3 -- the
// configuration option's names (gbus.h).
static const char *const keyswitch_names[] = {ANS_KEY_ID_LOCKED, ANS_KEY_ID_SERVICE, ANS_KEY_ID_UNLOCKED, NULL};

static DEF_GETTER(board_attr_keyswitch) {
    tnt_gbus_t *g = ((tnt_gbus_t *)object_data(self));
    int k = g->keyswitch;
    return val_enum(k, keyswitch_names, 3);
}

static value_t board_attr_keyswitch_set(struct object *self, const member_t *m, value_t v) {
    (void)m;
    tnt_gbus_t *g = ((tnt_gbus_t *)object_data(self));
    // The shell resolves a name against the declared table and hands back
    // a VK_ENUM, so the index is the answer; a raw string is accepted too,
    // which is what a caller building the value itself passes.
    if (v.kind == VK_ENUM) {
        bool ok = false;
        int64_t i = val_as_i64(&v, &ok);
        if (ok && i >= 0 && i <= ANS_KEY_NORMAL) {
            g->keyswitch = (uint8_t)i;
            return val_none();
        }
    }
    for (int i = 0; i <= ANS_KEY_NORMAL; i++) {
        if (v.kind == VK_STRING && v.s && strcmp(v.s, keyswitch_names[i]) == 0) {
            g->keyswitch = (uint8_t)i;
            return val_none();
        }
    }
    return val_err("keyswitch: want one of locked, service, unlocked");
}

static DEF_GETTER(board_attr_rear_key) {
    tnt_gbus_t *g = ((tnt_gbus_t *)object_data(self));
    return val_bool(g->rear_locked != 0);
}

static value_t board_attr_rear_key_set(struct object *self, const member_t *m, value_t v) {
    (void)m;
    tnt_gbus_t *g = ((tnt_gbus_t *)object_data(self));
    g->rear_locked = val_as_bool(&v) ? 1u : 0u;
    // The rear key is a POWER-ON PRECONDITION, not something software reads:
    // "the rear keyswitch is in the locked position" is one of the states
    // the Theory of Operations requires before the DC path comes up, and the
    // data sheet states the rear keylock powers the system down when
    // unlocked.  A real machine simply does not run; an emulator that
    // silently ran anyway would hide the fact, so say so loudly.
    if (!g->rear_locked)
        LOG_OBJ(self, 1, "rear keyswitch UNLOCKED — a real Network Server powers down; the model keeps running");
    return val_none();
}

// One accessor pair per environmental bit, generated from the bit mask.
#define BOARD_ENV_ATTR(fn, MASK, NAME)                                                                                 \
    static value_t fn##_get(struct object *self, const member_t *m) {                                                  \
        (void)m;                                                                                                       \
        tnt_gbus_t *g = ((tnt_gbus_t *)object_data(self));                                                             \
        return val_bool((g->env_faults & (MASK)) != 0);                                                                \
    }                                                                                                                  \
    static value_t fn##_set(struct object *self, const member_t *m, value_t v) {                                       \
        (void)m;                                                                                                       \
        tnt_gbus_t *g = ((tnt_gbus_t *)object_data(self));                                                             \
        bool on = val_as_bool(&v);                                                                                     \
        if (on)                                                                                                        \
            g->env_faults |= (MASK);                                                                                   \
        else                                                                                                           \
            g->env_faults &= (uint16_t) ~(MASK);                                                                       \
        LOG_OBJ(self, 2, NAME " = %d (Board Register 2 now $%04X)", on ? 1 : 0,                                        \
                breg2_value((tnt_gbus_t *)object_data(self)));                                                         \
        return val_none();                                                                                             \
    }

BOARD_ENV_ATTR(env_fan_drive, ANS_ENV_FAN_DRIVE, "fan_fail_drive")
BOARD_ENV_ATTR(env_fan_proc, ANS_ENV_FAN_PROC, "fan_fail_processor")
BOARD_ENV_ATTR(env_temp_fail, ANS_ENV_TEMP_FAIL, "temp_fail")
BOARD_ENV_ATTR(env_temp_warn, ANS_ENV_TEMP_WARN, "temp_warn")
BOARD_ENV_ATTR(env_psu_left, ANS_ENV_PSU_LEFT, "psu_left_fail")
BOARD_ENV_ATTR(env_psu_right, ANS_ENV_PSU_RIGHT, "psu_right_fail")
BOARD_ENV_ATTR(env_hot_left, ANS_ENV_HOT_LEFT, "psu_left_hot")
BOARD_ENV_ATTR(env_hot_right, ANS_ENV_HOT_RIGHT, "psu_right_hot")

static DEF_GETTER(board_attr_breg1) {
    return val_uint(4, tnt_gc_boxid(((tnt_gbus_t *)object_data(self))->gc));
}

static DEF_GETTER(board_attr_breg2) {
    return val_uint(2, breg2_value((tnt_gbus_t *)object_data(self)));
}

static DEF_GETTER(board_attr_two_supplies) {
    const tnt_gbus_t *g = object_data(self);
    return val_bool(g->two_supplies);
}

static DEF_GETTER(board_attr_parity) {
    return val_bool(((const tnt_gbus_t *)object_data(self))->desc->has_parity);
}

static DEF_GETTER(board_attr_l2_kb) {
    return val_uint(4, ((const tnt_gbus_t *)object_data(self))->desc->l2_kb);
}

static DEF_GETTER(board_attr_bus_hz) {
    return val_uint(4, ((const tnt_gbus_t *)object_data(self))->desc->bus_hz);
}

static DEF_GETTER(board_attr_doorbell) {
    tnt_gbus_t *g = ((tnt_gbus_t *)object_data(self));
    return val_uint(4, g->doorbell);
}

#define BOARD_ENV_MEMBER(attr_name, fn, attr_doc)                                                                      \
    {                                                                                                                  \
        .kind = MK_ATTR, .name = attr_name, .doc = attr_doc, .attr = {                                                 \
            .type = VK_BOOL,                                                                                           \
            .get = fn##_get,                                                                                           \
            .set = fn##_set                                                                                            \
        }                                                                                                              \
    }

// `machine.board.pci_bridge[0].gc.gbus.reset_button()` — the fail-safe red button on the logic
// board.  Apple, Network Server Hardware Developer Notes, §2.7: "Parameter
// RAM is a separate part of a Power Monitor IC, and this is where date, time,
// and boot beep volume are stored.  The fail-safe red button on the logic
// board resets parameter RAM but not NVRAM".  So: the Power Monitor's
// parameter RAM back to its defaults, then a machine reset (level 2), with
// the 8 KB NVRAM -- and everything else machine.reset keeps -- untouched.
static DEF_METHOD(board_method_reset_button) {
    rtc_pram_reset(((tnt_gbus_t *)object_data(self))->gc->mio.core.rtc);
    system_machine_reset();
    return val_bool(true);
}

// `machine.board.pci_bridge[0].gc.gbus.clear_nvram()` — pull the battery.  Deprecated: the same
// call as `machine.nvram.clear()`, which every TNT board has.
static DEF_METHOD(board_method_clear_nvram) {
    tnt_nvram_clear(((tnt_gbus_t *)object_data(self))->gc);
    return val_bool(true);
}

static const member_t tnt_gbus_members[] = {
    {.kind = MK_ATTR,
     .name = "keyswitch",
     .doc = "Front three-position keyswitch: locked | service | unlocked",
     .attr = {.type = VK_ENUM,
              .enum_values = keyswitch_names,
              .get = board_attr_keyswitch,
              .set = board_attr_keyswitch_set}                                               },
    {.kind = MK_ATTR,
     .name = "rear_key_locked",
     .doc = "Rear keyswitch locked — a power-on precondition, not software-visible",
     .attr = {.type = VK_BOOL, .get = board_attr_rear_key, .set = board_attr_rear_key_set}   },
    {.kind = MK_ATTR,
     .name = "register1",
     .doc = "Board Register 1 ($F301A000) as software reads it",
     .attr = {.type = VK_UINT, .get = board_attr_breg1, .set = NULL}                         },
    {.kind = MK_ATTR,
     .name = "register2",
     .doc = "Board Register 2 ($F301E000) — the environmental halfword, active low",
     .attr = {.type = VK_UINT, .get = board_attr_breg2, .set = NULL}                         },
    BOARD_ENV_MEMBER("fan_fail_drive", env_fan_drive, "Inject FanFailDrive (POST: 'Drive Fan Failed!')"),
    BOARD_ENV_MEMBER("fan_fail_processor", env_fan_proc, "Inject FanFailProcessor (POST: 'Processor Fan Failed')"),
    BOARD_ENV_MEMBER("temp_fail", env_temp_fail, "Inject TempFailProcessor (POST: 'Temperature Too Hot!')"),
    BOARD_ENV_MEMBER("temp_warn", env_temp_warn, "Inject TempWarnProcessor (POST: 'Temperature Warning!')"),
    BOARD_ENV_MEMBER("psu_left_fail", env_psu_left, "Inject FailPowSupplyLeft (POST: 'Left Power Fail!')"),
    BOARD_ENV_MEMBER("psu_right_fail", env_psu_right, "Inject FailPowSupplyRight (POST: 'Right Power Fail!')"),
    BOARD_ENV_MEMBER("psu_left_hot", env_hot_left, "Inject powSupplyHotLeft (POST: 'Left Power Hot!')"),
    BOARD_ENV_MEMBER("psu_right_hot", env_hot_right, "Inject powSupplyHotRight (POST: 'Right Power Hot!')"),
    {.kind = MK_ATTR,
     .name = "two_supplies",
     .doc = "TwoSuppliesH — redundant power supplies fitted (the 700)",
     .attr = {.type = VK_BOOL, .get = board_attr_two_supplies, .set = NULL}                  },
    {.kind = MK_ATTR,
     .name = "parity",
     .doc = "Parity DRAM fitted (selects 60 ns rather than 70 ns timing)",
     .attr = {.type = VK_BOOL, .get = board_attr_parity, .set = NULL}                        },
    {.kind = MK_ATTR,
     .name = "l2_kb",
     .doc = "L2 cache DIMM size in KB (0 = no cache DIMM)",
     .attr = {.type = VK_UINT, .get = board_attr_l2_kb, .set = NULL}                         },
    {.kind = MK_ATTR,
     .name = "bus_hz",
     .doc = "Processor bus clock, sourced from the CPU card",
     .attr = {.type = VK_UINT, .get = board_attr_bus_hz, .set = NULL}                        },
    {.kind = MK_METHOD,
     .name = "clear_nvram",
     .doc = "Deprecated alias of machine.nvram.clear(): blank the store — what removing the board battery does",
     .method = {.args = NULL, .nargs = 0, .result = VK_BOOL, .fn = board_method_clear_nvram} },
    {.kind = MK_METHOD,
     .name = "reset_button",
     .doc = "Press the fail-safe red button: parameter RAM back to its defaults, then a machine reset; NVRAM is kept",
     .method = {.args = NULL, .nargs = 0, .result = VK_BOOL, .fn = board_method_reset_button}},
    {.kind = MK_ATTR,
     .name = "doorbell",
     .doc = "Accesses to the Ethernet PROM space — the SecToPri_Int doorbell",
     .attr = {.type = VK_UINT, .get = board_attr_doorbell, .set = NULL}                      },
};

// The GBUS island's block.
static void gbus_life_save(void *obj, checkpoint_t *cp) {
    system_write_checkpoint_data(cp, obj, TNT_GBUS_SAVED);
}
static void gbus_life_load(void *obj, checkpoint_t *cp) {
    system_read_checkpoint_data(cp, obj, TNT_GBUS_SAVED);
}
static const object_life_t gbus_life = {.save = gbus_life_save, .load = gbus_life_load};

// Built by the engine (machine_build.h): the island's registers at power-on,
// the switches from the configuration.  The rear key is locked: a power-on
// precondition (Theory of Operations).  The front keyswitch and the supply
// count are the configuration's (machine_config.h): the "keyswitch" and
// "power_supplies" options, the switch Unlocked unless the document turns it.
static void *gbus_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    tnt_gbus_t *g = calloc(1, sizeof *g);
    if (!g)
        return NULL;
    g->desc = tnt_board(cfg);
    const char *key = machine_desc_option(cfg->desc, "keyswitch");
    g->keyswitch = (key && strcmp(key, ANS_KEY_ID_LOCKED) == 0)    ? ANS_KEY_LOCKED
                   : (key && strcmp(key, ANS_KEY_ID_SERVICE) == 0) ? ANS_KEY_SERVICE
                                                                   : ANS_KEY_NORMAL; // unlocked (or "normal")
    const char *psu = machine_desc_option(cfg->desc, "power_supplies");
    g->two_supplies = psu && strcmp(psu, "two") == 0;
    g->rear_locked = 1;
    tnt_gbus_reset(g);
    object_set_label(self, "GBUS");
    object_set_order(self, OBJ_ORDER_BOARD);
    return g;
}
static void gbus_build_destroy(void *state, config_t *cfg) {
    (void)cfg;
    free(state);
}
static const object_build_ops_t gbus_build = {.construct = gbus_build_construct, .destroy = gbus_build_destroy};

const class_desc_t tnt_gbus_class = {
    .build = &gbus_build,
    .life = &gbus_life,
    .name = "ans_gbus",
    .doc = "The Network Server GBUS board registers: keyswitches, timebase enable, environmental faults",
    .members = tnt_gbus_members,
    .n_members = sizeof(tnt_gbus_members) / sizeof(tnt_gbus_members[0]),
};

// ============================================================
// Lifecycle
// ============================================================

void tnt_gbus_reset(tnt_gbus_t *g) {
    // Power-on: timebases running, PROM re-derived.  The KEYSWITCHES and
    // the injected environmental faults survive -- they are physical
    // switch positions and input pins (a failed fan stays failed), not
    // register state, and POST after the reset is what reports a fault.
    g->tb_enable = 0x8000u;
    g->misc = 0;
    g->doorbell = 0;
    eprom_fill(g);
}
