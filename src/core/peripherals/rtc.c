// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// rtc.c
// Real-Time Clock (RTC) and Parameter RAM emulation (the 68k Macs' serial clock chip).

#include "rtc.h"
#include "description.h"

#include "byte_store.h"
#include "checkpoint.h"
#include "gs_assert.h"
#include "log.h"
#include "object.h"
#include "object_order.h"
#include "system.h"
#include "system_internal.h"
#include "value.h"
#include "via.h"

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

LOG_CLASS(rtc, .role = "rtc");

// Forward declaration — class descriptor is defined at the bottom of the
// file but rtc_init / rtc_delete reference it.
extern const class_desc_t rtc_class;

// === Private Types ===
// RTC state structure (opaque to callers)
struct rtc {
    /* Plain data fields first so we can read/write a single contiguous block
       for checkpointing using offsetof to stop before pointer fields. */
    uint32_t seconds;
    int tx_bits;
    int rx_bits;
    bool clock;
    bool disable; // the /CE (rTCEnb) level last seen: high = deselected
    uint8_t command;
    uint16_t shift;
    unsigned char read_only;
    unsigned char pram[256];

    /* Pointers and non-POD members last */
    // The serial data pin as the RTC drives it (rtc_data: VIA1 PB0 on the
    // transceiver-RTC machines), and its 1 Hz output (rtc_one_hz: VIA1 CA2
    // there; unconnected on the Egret/Cuda machines, which tick themselves).
    line_t data;
    pulse_t one_hz;
    struct scheduler *scheduler;
    sched_event_t ev_one_second; // its event types (scheduler handles)
    struct object *object; // object-tree node; lifetime tied to this rtc
    struct object *pram_object; // rtc.pram child node (peek/poke/dump/...)

    // Chip variant — set at construction, NOT checkpointed (it is a fixed
    // machine property, restored from the constructor arg).  true = the
    // 256-byte RTC of the 512K enhanced and every later 68k Macintosh;
    // false = the 20-byte RTC of the 128K and 512K (rtc.h).  Selects how the
    // legacy one-byte PRAM commands map onto physical PRAM bytes
    // (legacy_pram_addr) and whether the extended commands exist at all
    // (is_extended_cmd).
    bool extended;
    // The machine's power-up PRAM (rtc.h), for rtc.pram.validate's token.
    const pram_defaults_t *defaults;
};

static const class_desc_t rtc_pram_class;

#define RTC_IS_READ(cmd)     ((cmd) & 0x80)
#define RTC_IS_EXTENDED(cmd) (((cmd) >> 3 & 0x0F) == 7)

#define CMD_SECONDS_REG_0 0x01
#define CMD_SECONDS_REG_1 0x05
#define CMD_SECONDS_REG_2 0x09
#define CMD_SECONDS_REG_3 0x0D
#define CMD_TEST          0x31
#define CMD_WRITE_PROTECT 0x35

// Validity token -- see docs/reference/formats/mac-pram.md §2..§3.
// `_InitUtil` checks two independent tokens at cold boot and re-initialises
// the region whose token is missing.  `rtc.pram.validate()` stamps the XPRAM
// one ($0C..$0F) so seeded XPRAM survives.  It does NOT stamp the low-PRAM
// one: that is the SysParam validity byte, which on the extended RTC lives at
// physical $10 (legacy_pram_addr), not $00 -- where validate used to write it,
// into a reserved XPRAM byte.  SysParam is left for each ROM to
// initialise with its own defaults.
#define RTC_PRAM_VALIDITY_XPRAM_OFFSET 0x0C // 4 bytes BE
#define RTC_PRAM_TOKEN_NUMC            0x4E754D63u // 'NuMc'

// The one raw store into the PRAM array; see the definition below for why it
// is unconditional and where the write-protect check lives instead.
static void pram_store(rtc_t *rtc, uint8_t addr, uint8_t value);

// Map a legacy one-byte PRAM command to its physical PRAM byte index, or a negative errno
// if `cmd` is not a PRAM register command.  The classic 20-byte SysParam
// block is addressed as two register groups whose physical base differs by
// chip variant (Inside Macintosh Vol. III, "The Real-Time Clock"):
//   group "A" (z010aa01, 4 bytes)  -> $08..$0B (256-byte) / $10..$13 (20-byte)
//   group "B" (z1aaaa01, 16 bytes) -> $10..$1F (256-byte) / $00..$0F (20-byte)
// On the extended chip this leaves physical $0C..$0F free for the XPRAM
// 'NuMc' validity signature (reached only by the two-byte extended command),
// so stamping 'NuMc' no longer collides with SysParam bytes such as SPKbd
// (auto-key, physical $1E) or SPClikCaret (caret/double-click, physical $08).
static int legacy_pram_addr(const rtc_t *rtc, uint8_t cmd) {
    if ((cmd & 0x70) == 0x20) // group "A": z010aa01 (4 bytes)
        return (rtc->extended ? 0x08 : 0x10) + ((cmd >> 2) & 0x03);
    if ((cmd & 0x40) == 0x40) // group "B": z1aaaa01 (16 bytes)
        return (rtc->extended ? 0x10 : 0x00) + ((cmd >> 2) & 0x0F);
    return -EINVAL;
}

// True if `cmd` opens a two-byte extended (XPRAM) transfer on this chip.
// The 20-byte RTC has no extended mode: z0111aaa matches none of its
// register groups, so to it the byte is an unknown one-byte command -- a
// read answers 0, a write takes one data byte and stores nothing.
static bool is_extended_cmd(const rtc_t *rtc, uint8_t cmd) {
    return rtc->extended && RTC_IS_EXTENDED(cmd);
}

// Lay a PRAM image into the chip's store.  An image is always in the
// 256-byte chip's layout: it is what the factory defaults
// (pram_defaults_apply) and the configuration's seed are written in.  The
// 20-byte chip keeps only the SysParam block of it, in its own layout
// (legacy_pram_addr): group B ($10..$1F of the image) at $00..$0F, group A
// ($08..$0B) at $10..$13; it has no XPRAM, so the rest is dropped.
static void pram_from_image(rtc_t *rtc, const uint8_t img[256]) {
    if (rtc->extended) {
        memcpy(rtc->pram, img, sizeof rtc->pram);
        return;
    }
    memset(rtc->pram, 0, sizeof rtc->pram);
    memcpy(rtc->pram + 0x00, img + 0x10, 16); // group B
    memcpy(rtc->pram + 0x10, img + 0x08, 4); // group A
}

// The chip's store as a PRAM image (the inverse of pram_from_image).
static void pram_to_image(const rtc_t *rtc, uint8_t img[256]) {
    if (rtc->extended) {
        memcpy(img, rtc->pram, sizeof rtc->pram);
        return;
    }
    memset(img, 0, 256);
    memcpy(img + 0x10, rtc->pram + 0x00, 16); // group B
    memcpy(img + 0x08, rtc->pram + 0x10, 4); // group A
}

static uint8_t read_cmd(rtc_t *rtc, uint8_t cmd) {
    // high bits set equals read operation
    GS_ASSERT(cmd >> 7); // read_cmd is only reached through RTC_IS_READ(shift)

    switch (cmd & 0x7F) {

    case CMD_SECONDS_REG_0:
    case CMD_SECONDS_REG_0 + 16:
        return rtc->seconds & 0xFF;

    case CMD_SECONDS_REG_1:
    case CMD_SECONDS_REG_1 + 16:
        return rtc->seconds >> 8 & 0xFF;

    case CMD_SECONDS_REG_2:
    case CMD_SECONDS_REG_2 + 16:
        return rtc->seconds >> 16 & 0xFF;

    case CMD_SECONDS_REG_3:
    case CMD_SECONDS_REG_3 + 16:
        return rtc->seconds >> 24 & 0xFF;

    case CMD_TEST:
        // Test register is write-only; reading it is unexpected but should return 0
        LOG_OBJ(rtc->object, 1, "Unexpected read from write-only TEST register");
        return 0x00;

    case CMD_WRITE_PROTECT:
        // Write-protect register is write-only
        LOG_OBJ(rtc->object, 1, "Unexpected read from write-only WRITE_PROTECT register");
        return 0x00;

    default: {
        // PRAM register read (group A: z010aa01, group B: z1aaaa01).
        // legacy_pram_addr() resolves the physical byte per chip variant.
        int addr = legacy_pram_addr(rtc, cmd);
        if (addr >= 0)
            return rtc->pram[addr];
    }
    }

    LOG_OBJ(rtc->object, 1, "Unknown read command: 0x%02X", cmd);
    return 0;
}

static void write_cmd(rtc_t *rtc, uint8_t cmd, uint8_t pram) {
    // High bit clear indicates write operation
    GS_ASSERT(cmd >> 7 == 0); // write_cmd is only reached when RTC_IS_READ is false

    // Write-protect command itself is always allowed
    if (cmd != CMD_WRITE_PROTECT) {
        if (rtc->read_only) {
            // Silently ignore write attempts when protected (real hardware behavior)
            LOG_OBJ(rtc->object, 1, "Write attempt while write-protected: cmd=0x%02X data=0x%02X", cmd, pram);
            return;
        }
    }

    switch (cmd) {

    case CMD_SECONDS_REG_0:
    case CMD_SECONDS_REG_0 + 16:
        rtc->seconds = (rtc->seconds & 0xFFFFFF00) | pram;
        return;

    case CMD_SECONDS_REG_1:
    case CMD_SECONDS_REG_1 + 16:
        rtc->seconds = (rtc->seconds & 0xFFFF00FF) | ((uint32_t)pram << 8);
        return;

    case CMD_SECONDS_REG_2:
    case CMD_SECONDS_REG_2 + 16:
        rtc->seconds = (rtc->seconds & 0xFF00FFFF) | ((uint32_t)pram << 16);
        return;

    case CMD_SECONDS_REG_3:
    case CMD_SECONDS_REG_3 + 16:
        rtc->seconds = (rtc->seconds & 0x00FFFFFF) | ((uint32_t)pram << 24);
        return;

    case CMD_TEST:
        // Test register is write-only and used to clear test mode during initialization
        LOG_OBJ(rtc->object, 3, "Write to TEST register: value=0x%02X", pram);
        // In real hardware, this clears test mode. In emulation, no action needed.
        return;

    case CMD_WRITE_PROTECT:
        // The data byte determines protection: bit 7 = 1 means protected
        // 0x35 0x55 disables protection (bit 7 = 0)
        // 0x35 0xD5 enables protection (bit 7 = 1)
        rtc->read_only = (pram >> 7) & 1;
        LOG_OBJ(rtc->object, 3, "Write protection %s", rtc->read_only ? "enabled" : "disabled");
        return;

    default: {
        // PRAM register write (group A: z010aa01, group B: z1aaaa01).
        // legacy_pram_addr() resolves the physical byte per chip variant.
        int wa = legacy_pram_addr(rtc, cmd);
        if (wa >= 0)
            pram_store(rtc, (uint8_t)wa, pram);
        else
            LOG_OBJ(rtc->object, 1, "Unknown write command: 0x%02X data=0x%02X", cmd, pram);
    }
    }

    return;
}

// The extended-command address decode, used by both the read and the write
// side.  3 high bits from cmd1 + 5 low bits from cmd2 = the 8 sectors of 32
// bytes the Hardware Overview describes (rev.2 p.1759).  The decode itself is
// CORRECT — it lived in two identical copies, which is the kind of duplication
// that invites someone to "fix" one of them.
static uint8_t ext_addr(uint8_t cmd1, uint8_t cmd2) {
    uint8_t addr_high = (cmd1 & 0x07) << 5; // bits 7:5 from cmd1
    uint8_t addr_low = (cmd2 >> 2) & 0x1F; // bits 4:0 from cmd2
    return (uint8_t)(addr_high | addr_low);
}

// The one raw store into the PRAM array.  UNCONDITIONAL by design: the
// write-protect latch is a property of the RTC's command decoder, so the check
// belongs at each chip-path caller, not in here.  That matters because the
// Egret and Cuda machines reach PRAM through a completely different chip — a
// 68HC05 with a packet protocol and no $35 register anywhere on the wire
// (Hardware Overview rev.2 p.1767) — and must not inherit a law their silicon
// does not have.
static void pram_store(rtc_t *rtc, uint8_t addr, uint8_t value) {
    rtc->pram[addr] = value;
}

static uint8_t read_ext(rtc_t *rtc, uint8_t cmd1, uint8_t cmd2) {
    uint8_t address = ext_addr(cmd1, cmd2);

    LOG_OBJ(rtc->object, 3, "Extended read: cmd1=0x%02X cmd2=0x%02X addr=0x%02X", cmd1, cmd2, address);
    LOG_OBJ(rtc->object, 3, "Extended PRAM read: addr=0x%02X value=0x%02X", address, rtc->pram[address]);
    return rtc->pram[address];
}

static void write_ext(rtc_t *rtc, uint8_t cmd1, uint8_t cmd2, uint8_t value) {
    uint8_t address = ext_addr(cmd1, cmd2);

    // The write-protect latch gates BOTH windows.  It is one chip, one 256-byte
    // array and one latch in the command decoder; the legacy and extended forms
    // are two addressing modes over the same storage (Macintosh Hardware
    // Overview rev.2 p.1759: "A 256-byte battery-backed-up RAM on the RTC ...
    // organized as 8 sectors of 32 bytes each, accessed by the 'extended
    // address' mode.  Twenty bytes of RAM can also be directly accessed in
    // order to provide compatibility with an older version of the RTC").
    //
    // Before this check the model enforced protection on $08..$1F and ignored
    // it on all 256 bytes of the same array — self-inconsistent regardless of
    // what the real 343-0042 does, which no document we hold states.  The Mac
    // ROM's _WriteXPRam disables protection first, so no corpus guest reaches
    // this path; the fix is right by inspection, not by a failing test.
    if (rtc->read_only) {
        LOG_OBJ(rtc->object, 1, "Extended write refused while write-protected: addr=0x%02X value=0x%02X", address,
                value);
        return;
    }

    LOG_OBJ(rtc->object, 3, "Extended write: cmd1=0x%02X cmd2=0x%02X addr=0x%02X value=0x%02X", cmd1, cmd2, address,
            value);
    pram_store(rtc, address, value);
}

// The chip abandons any transfer when it is deselected (/CE high): back to
// waiting for a command byte, the data line released
static void serial_reset(rtc_t *restrict rtc) {
    rtc->command = 0;
    rtc->tx_bits = 0;
    rtc->rx_bits = 8; // waiting for a command byte, as rtc_init leaves it
    rtc->shift = 0;
    line_drive(&rtc->data, true); // the data line released: PB0 reads its pull-up
}

void rtc_input(rtc_t *restrict rtc, bool disable, bool clock, bool data) {
    // Raising /CE abandons a half-clocked byte at once, whether or not a
    // clock edge follows while it is high
    bool deselected = disable && !rtc->disable;
    rtc->disable = disable;
    if (deselected)
        serial_reset(rtc);

    // Only process clock signal changes
    if (clock == rtc->clock)
        return;

    rtc->clock = clock;

    // Only act on rising (positive) edges of the clock
    // Data is latched on the rising edge per [1]: set data, raise clock, lower clock
    if (!clock)
        return;

    if (disable) {
        serial_reset(rtc);
        return;
    }

    // Allow valid state transitions where both may be 0 momentarily, or at least one is active
    // A true invariant now that rtc_init seeds rx_bits: the chip is always
    // either receiving or transmitting, never neither.
    GS_ASSERT((rtc->rx_bits >= 0 && rtc->tx_bits >= 0) && (rtc->rx_bits > 0 || rtc->tx_bits > 0));

    if (rtc->rx_bits) {

        rtc->shift = rtc->shift << 1 | data;

        if (!--rtc->rx_bits) {

            if (!rtc->command) {

                // Non-extended read command: return data immediately
                if (RTC_IS_READ(rtc->shift) && !is_extended_cmd(rtc, (uint8_t)rtc->shift)) {
                    rtc->shift = read_cmd(rtc, (uint8_t)rtc->shift);
                    rtc->tx_bits = 8;
                } else { // In all other cases, we need to wait for more input
                    rtc->command = (uint8_t)rtc->shift;
                    if (is_extended_cmd(rtc, rtc->command) && !RTC_IS_READ(rtc->command))
                        // Extended write: need cmd2 (8 bits) + data (8 bits) = 16 bits total
                        rtc->rx_bits = 16;
                    else
                        // Extended read or normal write: need one more byte (8 bits)
                        rtc->rx_bits = 8;
                }
            } else if (is_extended_cmd(rtc, rtc->command)) {

                if (RTC_IS_READ(rtc->command)) {
                    // Extended read: look up PRAM value and switch to transmit mode
                    rtc->shift = read_ext(rtc, rtc->command, (uint8_t)rtc->shift);
                    rtc->tx_bits = 8;
                } else {
                    // Extended write: we have cmd2 in lower 8 bits, data in upper 8 bits
                    write_ext(rtc, rtc->command, rtc->shift >> 8, rtc->shift & 0xFF);
                    rtc->rx_bits = 8;
                }

                rtc->command = 0;
            } else { // normal (non extended) write command

                GS_ASSERT(!RTC_IS_READ(rtc->command)); // the read forms are handled above
                write_cmd(rtc, rtc->command, (uint8_t)rtc->shift);
                rtc->command = 0;
                rtc->rx_bits = 8;
            }
        }
    } else {

        line_drive(&rtc->data, rtc->shift >> 7 & 1);

        if (!--rtc->tx_bits) {
            rtc->command = 0;
            rtc->rx_bits = 8;
        } else
            rtc->shift <<= 1;
    }

    GS_ASSERT((rtc->rx_bits && !rtc->tx_bits) || (!rtc->rx_bits && rtc->tx_bits));
}

static void one_second_interrupt(void *source, uint64_t data) {
    (void)data;
    rtc_t *rtc = (rtc_t *)source;

    rtc->seconds++;

    LOG_OBJ(rtc->object, 3, "one_second_interrupt: seconds=%u", rtc->seconds);

    // The RTC crystal increments `seconds` independently every second.  Its
    // 1 Hz output pin drives VIA1 CA2 only on the classic transceiver-RTC
    // machines; Egret-class machines (IIsi) leave it unconnected and source
    // their 1-second tick from Egret instead.
    pulse_fire(&rtc->one_hz, 0);

    // No self re-arm: the event is periodic, so the scheduler re-arms it at
    // the SCHEDULED deadline rather than at this handler's dispatch time.
    // That is drift-free -- re-arming from "now" accumulated every sprint's
    // dispatch lateness into the guest's second.
}

// A property of the toolchain, not of any run: it belongs at compile time,
// where it cannot be compiled out by the release profile the way the
// runtime assert it replaces was.
static_assert(sizeof(time_t) >= 4, "time_t must hold at least 32 bits for the Mac epoch conversion");

// The host's current local time as Mac seconds (rtc.h): a counter seeded
// from UTC shows a clock hours off everywhere but Greenwich (#351).
uint32_t rtc_host_local_seconds(void) {
    time_t now = time(NULL);
    // The host's offset from UTC right now, DST included.  Under Emscripten
    // localtime_r runs JS Date in the calling thread, so this is the
    // browser's time zone in the worker too; natively it honours TZ.
    struct tm local;
    int64_t offset = localtime_r(&now, &local) ? (int64_t)local.tm_gmtoff : 0;
    // Promote to 64 bits before the cast so the wrap point is visible (Mac
    // epoch in 1904 + Unix epoch overflowing uint32_t in 2040): the explicit
    // 64-bit add documents the assumption, the (uint32_t) cast is the wrap.
    return (uint32_t)unix_to_mac64((int64_t)now + offset);
}

// The store as a companion keeps it (rtc.h): the RTC's own
static uint32_t store_get_seconds(void *peer) {
    return rtc_get_seconds(peer);
}
static void store_set_seconds(void *peer, uint32_t s) {
    rtc_set_seconds(peer, s);
}
static uint8_t store_pram_read(void *peer, uint8_t addr) {
    return rtc_pram_read(peer, addr);
}
static void store_pram_write(void *peer, uint8_t addr, uint8_t value) {
    rtc_pram_write(peer, addr, value);
}
const rtc_store_ops_t rtc_store_ops = {.get_seconds = store_get_seconds,
                                       .set_seconds = store_set_seconds,
                                       .pram_read = store_pram_read,
                                       .pram_write = store_pram_write};

// The unconnected store (rtc.h): zero, writes dropped
static uint32_t none_get_seconds(void *peer) {
    (void)peer;
    return 0;
}
static void none_set_seconds(void *peer, uint32_t s) {
    (void)peer;
    (void)s;
}
static uint8_t none_pram_read(void *peer, uint8_t addr) {
    (void)peer;
    (void)addr;
    return 0;
}
static void none_pram_write(void *peer, uint8_t addr, uint8_t value) {
    (void)peer;
    (void)addr;
    (void)value;
}
const rtc_store_ops_t rtc_store_none = {.get_seconds = none_get_seconds,
                                        .set_seconds = none_set_seconds,
                                        .pram_read = none_pram_read,
                                        .pram_write = none_pram_write};

line_t *rtc_data(rtc_t *rtc) {
    return &rtc->data;
}

pulse_t *rtc_one_hz(rtc_t *rtc) {
    return &rtc->one_hz;
}

// See rtc.h.  The same serial-state reset rtc_input performs on a clocked
// edge while disabled, without needing the edge: a reset VIA drives no clock.
void rtc_deselect(rtc_t *rtc) {
    if (!rtc)
        return;
    serial_reset(rtc);
    // The clock level the chip sees: with VIA1's port B in the input state
    // the clock line floats to its pull-up, as /CE and the data line do, and
    // the board's port publishes it so (m68k_board.c connect_via, the
    // compacts' connect: pull 0xFF).  rtc_input acts only on a rising edge,
    // so the chip must hold the level the pin really shows.  Holding LOW
    // while the pin floats HIGH turns the first port-B write after the reset
    // into a phantom rising edge: the ROM drives /CE low with the clock still
    // undriven, the chip clocks in a bit nobody sent, and every later bit of
    // the ROM's first transaction is framed one place off (a Quadra 610 read
    // command $DF instead of the ROM's own after each warm restart).
    rtc->clock = true;
}

void rtc_via1_pb_output(rtc_t *restrict rtc, uint8_t port_b) {
    if (!rtc)
        return;
    rtc_input(rtc, (port_b >> 2) & 1, (port_b >> 1) & 1, port_b & 1);
}

void rtc_set_seconds(rtc_t *restrict rtc, uint32_t mac_seconds) {
    if (!rtc)
        return;
    rtc->seconds = mac_seconds;
    LOG_OBJ(rtc->object, 2, "rtc_set_seconds: seconds=%u", rtc->seconds);
}

// === Object-model views =====================================================

uint32_t rtc_get_seconds(const rtc_t *rtc) {
    return rtc ? rtc->seconds : 0;
}
bool rtc_get_read_only(const rtc_t *rtc) {
    return rtc ? (rtc->read_only != 0) : false;
}
uint8_t rtc_pram_read(const rtc_t *rtc, uint8_t addr) {
    return rtc ? rtc->pram[addr] : 0;
}
bool rtc_pram_write(rtc_t *rtc, uint8_t addr, uint8_t value) {
    if (!rtc)
        return false;
    // Shell/host policy, not chip law: the scripting surface honours the
    // protect bit so a test that sets it sees writes refused the way a guest
    // would.  Egret/Cuda PRAM traffic also lands here today, which means those
    // machines inherit a law their chip does not have -- unreachable, because
    // read_only is only ever set by the RTC's own $35 command and rtc_input is
    // never driven on those families, but it is the reason pram_store() exists
    // separately.  Anything that must not be gated calls pram_store() instead.
    if (rtc->read_only) {
        LOG_OBJ(rtc->object, 1, "PRAM write refused while write-protected: addr=0x%02X value=0x%02X", addr, value);
        return false;
    }
    pram_store(rtc, addr, value);
    return true;
}

// The parameter RAM as rtc_init left it -- see rtc.h.
void rtc_pram_reset(rtc_t *rtc) {
    if (!rtc)
        return;
    uint8_t img[256] = {0}; // the store's construction state...
    pram_defaults_apply(img, rtc->defaults); // ...plus the family's valid defaults
    pram_from_image(rtc, img);
    LOG_OBJ(rtc->object, 2, "PRAM reset to its defaults");
}

// The checkpointed plain-data prefix, up to the first host pointer
CHECKPOINT_PREFIX(rtc_t, data);

rtc_t *rtc_init(struct object *node, struct scheduler *restrict scheduler, bool extended,
                const pram_defaults_t *defaults, uint32_t seconds) {
    rtc_t *rtc = (rtc_t *)malloc(sizeof(rtc_t));
    if (rtc == NULL)
        return NULL;

    memset(rtc, 0, sizeof(rtc_t));

    rtc->scheduler = scheduler;
    rtc->extended = extended; // fixed machine property (the saved block does not carry it)
    rtc->defaults = defaults;
    uint8_t img[256] = {0};
    pram_defaults_apply(img, defaults); // a load restores over it
    pram_from_image(rtc, img);

    rtc->seconds = seconds; // a parameter: the host clock is the resolver's

    // The serial state machine starts waiting for a command byte.  Without
    // this, rx_bits and tx_bits are both zero after the memset and the only
    // path that sets rx_bits = 8 from idle is rtc_input's `if (disable)`
    // branch -- a rising clock edge observed while CE is DEasserted.  A guest
    // that lowers CE and starts clocking without that prelude trips the
    // bit-count invariant on its very first edge.  Shipped ROMs happen to
    // clock while disabled first, which is the only reason this has never
    // fired.  A load overwrites it with the saved mid-transaction state.
    rtc->rx_bits = 8;

    LOG(2, "rtc_init: seconds=%u", rtc->seconds);

    // Register event type for checkpointing; power_on arms it
    rtc->ev_one_second = scheduler_new_event_type(scheduler, rtc, "one_second", &one_second_interrupt);

    // Object-tree binding — instance_data is the rtc itself, so getters
    // can recover it without consulting cfg.  rtc.pram is its own child
    // node so per-byte / range / whole-buffer access lives at one
    // dotted prefix instead of being smeared across `pram`/`pram_read`/
    // `pram_write` on the rtc root.
    rtc->object = object_claim(node, &rtc_class, rtc, "rtc", machine_object());
    if (rtc->object) {
        object_set_label(rtc->object, "RTC");
        object_set_order(rtc->object, OBJ_ORDER_RTC);
        rtc->pram_object = object_new(&rtc_pram_class, rtc, "pram");
        if (rtc->pram_object) {
            object_set_category(rtc->pram_object, M_CAT_ADVANCED);
            object_attach(rtc->object, rtc->pram_object);
        }
    }

    return rtc;
}

// Load a saved RTC over one as built: a single contiguous block, the
// plain-data members of rtc_t (everything before the first pointer).
void rtc_load(rtc_t *rtc, checkpoint_t *checkpoint) {
    checkpoint_load_prefix(checkpoint, rtc, rtc_t);
    LOG_OBJ(rtc->object, 2, "rtc_load: restored from checkpoint");
}

void rtc_delete(rtc_t *rtc) {
    if (!rtc)
        return;
    // Drop everything the scheduler still holds for this object before any
    // of it is torn down.
    scheduler_forget_source(rtc->scheduler, rtc);
    LOG_OBJ(rtc->object, 2, "rtc_delete: freeing rtc seconds=%u", rtc->seconds);
    object_destroy(&rtc->pram_object);
    object_destroy(&rtc->object);
    free(rtc);
}

void rtc_checkpoint(rtc_t *restrict rtc, checkpoint_t *checkpoint) {
    if (!rtc || !checkpoint)
        return;
    // Write the contiguous plain-data portion of rtc_t in a single operation.
    checkpoint_save_prefix(checkpoint, rtc, rtc_t);
}

// === Object-model class descriptor =========================================
//
// `rtc.time` is the writable head (Mac-epoch seconds, 1904); it
// replaces `set-time` as the canonical entry point — the legacy
// command remains and `rtc.time = N` is the new equivalent.  PRAM is
// exposed under `rtc.pram` as a child object with peek / poke / dump
// / snapshot / restore / validate methods, mirroring the
// memory.peek / memory.poke shape so anyone who knows that interface
// knows this one.  `poke` takes a VK_BYTES second argument (any width):
// per-byte writes use the integer-with-width literal (`0xa8:1`),
// 4-byte tokens like 'NuMc' use `0x4e754d63:4`, and the whole 8-byte
// slot-9 sPRAMRec fits in `0x002780b6b6000000:8`.  All writes honour
// the write-protect bit; bypassing it from the shell would let test
// scripts mask kernel bugs.
//
// instance_data is the rtc_t* itself — the object's lifetime is tied
// to rtc_init / rtc_delete so it is never NULL while the object exists.

static rtc_t *rtc_from(struct object *self) {
    return (rtc_t *)object_data(self);
}

static DEF_GETTER(rtc_attr_time_get) {
    rtc_t *rtc = rtc_from(self);
    return val_uint(4, rtc ? rtc_get_seconds(rtc) : 0);
}

static DEF_SETTER(rtc_attr_time_set) {
    rtc_t *rtc = rtc_from(self);
    if (!rtc) {
        value_free(&in);
        return val_err("rtc not available");
    }
    uint32_t mac_seconds = 0;
    bool resolved = false;
    if (in.kind == VK_STRING && in.s) {
        // Accept either a decimal unix-epoch string or an ISO-8601
        // "YYYY-MM-DDTHH:MM:SS" timestamp. Either way, the result is
        // unix seconds, then we shift to the Mac 1904 epoch.
        char *endp = NULL;
        long long parsed = strtoll(in.s, &endp, 10);
        if (endp && endp != in.s && *endp == '\0') {
            // Reject negatives and values that would overflow the 32-bit Mac
            // seconds counter after the epoch shift. UINT32_MAX - MAC_EPOCH_UNIX_OFFSET
            // corresponds to early 2040, the Mac-counter wraparound point.
            if (parsed < 0 || (uint64_t)parsed > (UINT32_MAX - (uint64_t)MAC_EPOCH_UNIX_OFFSET)) {
                value_free(&in);
                return val_err("rtc.time: epoch out of range (0 ≤ unix < 2040)");
            }
            mac_seconds = (uint32_t)((uint64_t)parsed + MAC_EPOCH_UNIX_OFFSET);
            resolved = true;
        } else {
            struct tm tm = {0};
            if (strptime(in.s, "%Y-%m-%dT%H:%M:%S", &tm)) {
                time_t t = timegm(&tm);
                if (t != (time_t)-1 && t >= 0 && (uint64_t)t <= (UINT32_MAX - (uint64_t)MAC_EPOCH_UNIX_OFFSET)) {
                    mac_seconds = (uint32_t)((uint64_t)t + MAC_EPOCH_UNIX_OFFSET);
                    resolved = true;
                }
            }
        }
        if (!resolved) {
            value_free(&in);
            return val_err("rtc.time: expected unix-epoch integer or YYYY-MM-DDTHH:MM:SS");
        }
    } else {
        bool ok = true;
        uint64_t s = val_as_u64(&in, &ok);
        if (!ok) {
            value_free(&in);
            return val_err("rtc.time: value is not numeric");
        }
        // Numeric input is treated as Mac-epoch seconds (matches the
        // getter's VK_UINT result). Use the string form for unix epochs
        // or ISO timestamps.
        mac_seconds = (uint32_t)s;
    }
    value_free(&in);
    rtc_set_seconds(rtc, mac_seconds);
    return val_none();
}

static DEF_GETTER(rtc_attr_read_only) {
    rtc_t *rtc = rtc_from(self);
    return val_bool(rtc ? rtc_get_read_only(rtc) : false);
}

static const member_t rtc_members[] = {
    {.kind = MK_ATTR,
     .name = "time",
     .doc = "Mac-epoch seconds (1904-based); writable",
     .flags = 0,
     // .type = VK_NONE: setter intentionally accepts either VK_UINT (Mac
     // seconds) or VK_STRING (unix epoch / ISO-8601). Skip framework
     // kind validation; the body discriminates.
     .attr = {.type = VK_NONE, .get = rtc_attr_time_get, .set = rtc_attr_time_set}},
    {.kind = MK_ATTR,
     .name = "read_only",
     .doc = "Write-protect bit",
     .attr = {.type = VK_BOOL, .get = rtc_attr_read_only, .set = NULL}},
};

// The RTC's lifecycle: its block, saved and loaded over it as built.
static void rtc_class_life_save(void *self, checkpoint_t *cp) {
    rtc_checkpoint((rtc_t *)self, cp);
}
static void rtc_class_life_load(void *self, checkpoint_t *cp) {
    rtc_load((rtc_t *)self, cp);
}
// The clock chip is battery-backed and not on /RESET itself, but the reset
// takes VIA1 off PB2, and with /CE floating high the chip abandons any
// transfer the guest left half-done and lets go of its data line.
static void rtc_class_life_reset(void *self) {
    rtc_deselect((rtc_t *)self);
}
// The one-second interrupt runs from power-on, ONCE, periodically: a power
// cycle leaves the running one alone (a restored machine's is the
// checkpoint's).
static void rtc_class_life_power_on(void *self) {
    rtc_t *rtc = self;
    if (!has_event(rtc->scheduler, rtc->ev_one_second))
        scheduler_new_cpu_event(rtc->scheduler, rtc->ev_one_second, 0, 0, 1000000000ULL, true);
}
static const object_life_t rtc_class_life = {.save = rtc_class_life_save,
                                             .load = rtc_class_life_load,
                                             .power_on = rtc_class_life_power_on,
                                             .reset = rtc_class_life_reset};

// Built by the engine (machine_build.h)
static void *rtc_build_construct(struct object *self, const void *params, struct config *cfg) {
    const rtc_params_t *p = params;
    rtc_t *rtc = rtc_init(self, cfg->scheduler, p->extended, p->defaults, p->seconds);
    // The configuration's records over the factory content (rtc_pram_seed_t),
    // both in the image layout (pram_from_image)
    if (rtc && p->seeded) {
        uint8_t img[256];
        pram_to_image(rtc, img);
        for (int i = 0; i < 256; i++)
            img[i] = (uint8_t)((img[i] & p->seed.keep[i]) | p->seed.set[i]);
        pram_from_image(rtc, img);
    }
    return rtc;
}
static void rtc_build_destroy(void *state, struct config *cfg) {
    (void)cfg;
    rtc_delete(state);
}
// The clock's entry: its parameter-memory seed and its power-on time (the PRAM defaults table is the model's)
static const param_field_t rtc_fields[] = {
    PARAM_FIELD(rtc_params_t, extended, PARAM_BOOL, "extended"),
    PARAM_FIELD(rtc_params_t, seeded, PARAM_BOOL, "seeded"),
    PARAM_FIELD(rtc_params_t, seed.keep, PARAM_BYTES, "seed_keep"),
    PARAM_FIELD(rtc_params_t, seed.set, PARAM_BYTES, "seed_set"),
    PARAM_FIELD(rtc_params_t, seconds, PARAM_UINT, "seconds"),
};
static const object_build_ops_t rtc_build = {.fields = rtc_fields,
                                             .n_fields = sizeof rtc_fields / sizeof rtc_fields[0],
                                             .construct = rtc_build_construct,
                                             .destroy = rtc_build_destroy};

// The one-second tick (saved)
static const event_decl_t rtc_events[] = {
    {"one_second", true },
    {NULL,         false}
};

const class_desc_t rtc_class = {
    .events = rtc_events,
    .build = &rtc_build,
    .params_size = sizeof(rtc_params_t),
    .life = &rtc_class_life,
    .name = "rtc",
    .role = "rtc",
    .doc = "The real-time clock: its time and write-protect bit",
    .members = rtc_members,
    .n_members = sizeof(rtc_members) / sizeof(rtc_members[0]),
};

// === rtc.pram child class ====================================================
//
// Modelled on memory.peek / memory.poke: per-cell read/write through
// `peek`/`poke`, range read through `dump`, whole-buffer transfers
// through `snapshot`/`restore`, and a domain-specific `validate` for
// the boot-ROM cold-init tokens.  `poke` takes a VK_BYTES second arg
// (any length, big-endian) so the integer-literal width suffix from
// parse.c (`0xa8:1`, `0x4e754d63:4`, `0x002780b6b6000000:8`) can stand
// in for both per-byte writes and bulk seeds without polymorphism on
// the value's kind.
//
// instance_data is the same rtc_t* the parent uses, set in rtc_init
// when the child is attached.

// The PRAM bytes, for the shared byte-store methods.
static uint8_t *rtc_pram_store(struct object *self) {
    rtc_t *rtc = rtc_from(self);
    return rtc ? rtc->pram : NULL;
}

// poke and restore honour the write-protect bit, the way a guest's write does.
static bool rtc_pram_store_write(struct object *self, size_t off, uint8_t v) {
    return rtc_pram_write(rtc_from(self), (uint8_t)off, v);
}

// peek/poke/dump/snapshot/restore: the shared byte-store methods (byte_store.h).
// The whole-PRAM restore is used by integration tests that want to seed PRAM
// with a previously-snapshotted state (typically dumped via `snapshot`
// after a cold boot, then replayed across `machine.boot` cycles to
// preserve the boot ROM's validity tokens and slot-PRAM init data —
// individually replaying 256 `poke` calls is slow).  Honours the
// write-protect bit the same way per-byte writes do.
static const byte_store_ops_t rtc_pram_ops = {
    .store = rtc_pram_store,
    .write = rtc_pram_store_write,
    .size = 256,
    .what = "rtc.pram",
    .missing = "rtc not available",
};
BYTE_STORE_METHODS(rtc_pram_method, rtc_pram_ops)

// Stamp both validity tokens that the boot ROM's `_InitUtil` checks
// at cold-boot (see docs/reference/formats/mac-pram.md §3).  Without these, `_InitUtil` will
// rewrite low-PRAM and/or zero out the XPRAM region — destroying any
// seeded slot-PRAM bytes the test wanted to preserve.
static DEF_METHOD(rtc_pram_method_validate) {
    rtc_t *rtc = rtc_from(self);
    if (!rtc)
        return val_err("rtc not available");
    // The 20-byte RTC has no XPRAM, so no token to stamp
    if (!rtc->extended)
        return val_err("rtc.pram.validate: the 20-byte RTC has no extended PRAM");
    // The machine's own token: the Plus ROM checks 'Bugs', not 'NuMc'.
    uint32_t token = rtc->defaults ? rtc->defaults->xpram_token : RTC_PRAM_TOKEN_NUMC;
    for (int i = 0; i < 4; i++)
        if (!rtc_pram_write(rtc, (uint8_t)(RTC_PRAM_VALIDITY_XPRAM_OFFSET + i), (uint8_t)(token >> (24 - 8 * i))))
            return val_err("rtc.pram.validate: PRAM is write-protected");
    return val_none();
}

// `rtc.pram.boot_device` — the Start Manager's default startup device
// (PRAMInitTbl $77..$7B, pram.md §4.2) as the SCSI id it names: $77 = the
// default OS (Macintosh), $78..$7B = the SCSI driver refnum -(33 + id).  The
// formula lives here so no caller spells PRAM bytes (the web front end used
// to write them itself, always for id 0).  Reads back -1 when the bytes name
// no SCSI driver.
#define PRAM_DEFAULT_OS   0x77
#define PRAM_BOOT_REFNUM  0x78
#define PRAM_OS_MACINTOSH 0x01

static DEF_GETTER(rtc_pram_attr_boot_device_get) {
    rtc_t *rtc = rtc_from(self);
    if (!rtc)
        return val_err("rtc not available");
    uint32_t refnum = 0;
    for (int i = 0; i < 4; i++)
        refnum = (refnum << 8) | rtc_pram_read(rtc, (uint8_t)(PRAM_BOOT_REFNUM + i));
    int32_t id = -33 - (int32_t)refnum;
    return val_int(id >= 0 && id <= 7 ? id : -1);
}

static DEF_SETTER(rtc_pram_attr_boot_device_set) {
    rtc_t *rtc = rtc_from(self);
    int64_t id = in.kind == VK_INT ? in.i : (int64_t)in.u;
    value_free(&in);
    if (!rtc)
        return val_err("rtc not available");
    if (id < 0 || id > 7)
        return val_err("rtc.pram.boot_device: SCSI id %lld is not 0..7", (long long)id);
    uint32_t refnum = (uint32_t)(-33 - (int32_t)id);
    bool ok = rtc_pram_write(rtc, PRAM_DEFAULT_OS, PRAM_OS_MACINTOSH);
    for (int i = 0; ok && i < 4; i++)
        ok = rtc_pram_write(rtc, (uint8_t)(PRAM_BOOT_REFNUM + i), (uint8_t)(refnum >> (24 - 8 * i)));
    if (!ok)
        return val_err("rtc.pram.boot_device: PRAM is write-protected");
    return val_none();
}

static const arg_decl_t rtc_pram_peek_args[] = {
    {.name = "addr", .kind = VK_UINT, .presentation_flags = VFLAG_HEX, .doc = "PRAM offset (0..255)"},
};
static const arg_decl_t rtc_pram_poke_args[] = {
    {.name = "addr", .kind = VK_UINT, .presentation_flags = VFLAG_HEX, .doc = "PRAM offset (0..255)"},
    {.name = "bytes", .kind = VK_BYTES, .doc = "1..N bytes to write (use the :N integer-width suffix)"},
};
static const arg_decl_t rtc_pram_dump_args[] = {
    {.name = "addr", .kind = VK_UINT, .presentation_flags = VFLAG_HEX, .doc = "PRAM offset (0..255)"},
    {.name = "n", .kind = VK_UINT, .doc = "byte count"},
};
static const arg_decl_t rtc_pram_restore_args[] = {
    {.name = "bytes", .kind = VK_BYTES, .doc = "256-byte buffer (typically from rtc.pram.snapshot)"},
};

static const member_t rtc_pram_members[] = {
    {.kind = MK_METHOD,
     .name = "peek",
     .doc = "Read one PRAM byte",
     .method = {.args = rtc_pram_peek_args, .nargs = 1, .result = VK_UINT, .fn = rtc_pram_method_peek}      },
    {.kind = MK_METHOD,
     .name = "poke",
     .doc = "Write 1..N PRAM bytes (honours write-protect)",
     .method = {.args = rtc_pram_poke_args, .nargs = 2, .result = VK_NONE, .fn = rtc_pram_method_poke}      },
    {.kind = MK_METHOD,
     .name = "dump",
     .doc = "Read N PRAM bytes starting at addr",
     .method = {.args = rtc_pram_dump_args, .nargs = 2, .result = VK_BYTES, .fn = rtc_pram_method_dump}     },
    {.kind = MK_METHOD,
     .name = "snapshot",
     .doc = "Read all 256 PRAM bytes",
     .method = {.args = NULL, .nargs = 0, .result = VK_BYTES, .fn = rtc_pram_method_snapshot}               },
    {.kind = MK_METHOD,
     .name = "restore",
     .doc = "Write all 256 PRAM bytes from a snapshot",
     .method = {.args = rtc_pram_restore_args, .nargs = 1, .result = VK_NONE, .fn = rtc_pram_method_restore}},
    {.kind = MK_METHOD,
     .name = "validate",
     .doc = "Stamp the XPRAM validity token ($0C-$0F: 'NuMc', or the Plus's 'Bugs')",
     .method = {.args = NULL, .nargs = 0, .result = VK_NONE, .fn = rtc_pram_method_validate}                },
    {.kind = MK_ATTR,
     .name = "boot_device",
     .doc = "Start Manager default startup device, as a SCSI id (writes $77..$7B; -1 = none)",
     .attr = {.type = VK_INT, .get = rtc_pram_attr_boot_device_get, .set = rtc_pram_attr_boot_device_set}   },
};

static const class_desc_t rtc_pram_class = {
    .name = "pram",
    .members = rtc_pram_members,
    .n_members = sizeof(rtc_pram_members) / sizeof(rtc_pram_members[0]),
};

// The node in the machine's tree (see the header).
struct object *rtc_object(rtc_t *self) {
    return self ? self->object : NULL;
}
