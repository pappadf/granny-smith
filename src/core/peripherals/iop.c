// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// iop.c
// Macintosh IIfx I/O Processor (Apple 343S1021 PIC) — host-visible
// register and mailbox model.  This file is the GENERIC ASIC behaviour:
// host register decode, iopStatCtl semantics, iopRamAddr/iopRamData
// access, the IRQ wiring out to OSS.
//
// The 65C02 firmware that would normally run inside the PIC is replaced
// by per-kind behavioural models — iop_scc.c for the SCC IOP, iop_swim.c
// for the SWIM IOP.  This file selects the appropriate model and invokes
// its callbacks at the right moments (RUN-bit 0→1, host-kick, etc.).
//
// Register and command-byte names are exposed via iop_regs.h, mailbox
// geometry via iop.h; both match the System ROM's IOP Manager
// conventions.

#include "iop_internal.h"

#include "adb.h"
#include "checkpoint.h"
#include "log.h"
#include "object.h"
#include "system.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

LOG_SHARED(iop, .classes = {"iop_scc", "iop_swim"});

// ============================================================================
//  IRQ plumbing
// ============================================================================

// Drives the IOP `hint` line based on whether any host-visible interrupt
// bits are asserted in iopStatCtl.  PINT (D6) is recomputed first: it is the
// front-side chip's interrupt while the PIC is in bypass, a live input rather
// than a latch (in non-bypass mode the interrupt goes to the 65C02 and host
// PINT is inactive).
static void iop_update_host_irq(iop_t *iop) {
    if (iop->pic_bypass && iop->periph_int)
        iop->stat_ctl |= iopBypassIntReqBit;
    else
        iop->stat_ctl &= (uint8_t)~iopBypassIntReqBit;
    bool active = (iop->stat_ctl & (iopInt0ActiveBit | iopInt1ActiveBit | iopBypassIntReqBit)) != 0;
    if (active == iop->host_irq)
        return;
    iop->host_irq = active;
    line_notify(&iop->irq);
}

static bool irq_level(void *drv) {
    return ((iop_t *)drv)->host_irq;
}

void iop_set_peripheral_irq(iop_t *iop, bool active) {
    if (!iop)
        return;
    iop->periph_int = active;
    iop_update_host_irq(iop);
}

void iop_set_bypass(iop_t *iop, bool on) {
    iop->pic_bypass = on;
    iop_update_host_irq(iop); // PINT follows the mode
}

void iop_raise_int0(iop_t *iop) {
    iop->stat_ctl |= iopInt0ActiveBit;
    iop_update_host_irq(iop);
}

void iop_raise_int1(iop_t *iop) {
    iop->stat_ctl |= iopInt1ActiveBit;
    iop_update_host_irq(iop);
}

// ============================================================================
//  Mailbox helpers
// ============================================================================

// The IOP Manager seeds each mailbox bank's [0].state byte to MaxIopMsgNum
// (= $07) at install time; the firmware uses that value as the loop bound
// when scanning slots in its host-kick handler (see SWIM $5070, SCC $0521).
static void iop_init_mailbox(iop_t *iop) {
    iop->ram[IOPXmtMsgBase] = MaxIopMsgNum;
    iop->ram[IOPRcvMsgBase] = MaxIopMsgNum;
    for (int i = 1; i <= MaxIopMsgNum; i++) {
        iop->ram[IOPXmtMsgBase + i] = MsgIdle;
        iop->ram[IOPRcvMsgBase + i] = MsgIdle;
    }
    // The IOP Manager polls $031F for $FF after writing setIopRun.  The
    // firmware later writes 'X' ($58) here on every main-loop iteration,
    // but $FF on entry is enough to release the IOP Manager's alive-wait
    // loop.
    iop->ram[IOPAliveAddr] = 0xff;
}

bool iop_post_reply(iop_t *iop, int slot, const uint8_t *payload, unsigned len, bool use_int1) {
    if (slot < 1 || slot > MaxIopMsgNum)
        return false;
    if (len > MaxIopMsgLen)
        len = MaxIopMsgLen;
    uint32_t base = IOPMsgPayload(IOPRcvMsgBase, slot);
    if (payload && len)
        memcpy(&iop->ram[base], payload, len);
    iop->ram[IOPRcvMsgBase + IOPMsgState(slot)] = NewMsgSent;
    if (use_int1)
        iop_raise_int1(iop);
    else
        iop_raise_int0(iop);
    return true;
}

void iop_complete_xmt(iop_t *iop, int slot) {
    if (slot < 1 || slot > MaxIopMsgNum)
        return;
    iop->ram[IOPXmtMsgBase + IOPMsgState(slot)] = MsgCompleted;
    iop_raise_int0(iop);
}

// ============================================================================
//  Firmware-image checksum (verification only — never blocks the boot)
//
// FNV-1a 32-bit hash of the 64 KB image after RUN-bit 0→1.  Compared
// against the behaviour table's expected_fnv1a; mismatches are logged.
// Used to detect "wrong ROM" or "we accidentally model an image that
// doesn't match what the host is loading" situations early.
// ============================================================================

static uint32_t iop_fnv1a32(const uint8_t *data, size_t n) {
    return fnv1a32(FNV1A32_INIT, data, n);
}

// Verify IOP RAM contents after a RUN-bit 0→1 transition matches the
// behavioural model's expected firmware image hash.
//
// IOP firmware loading is multi-stage on real hardware:
//   1. Host writes a small bypass-mode bootstrap into the IOP's vector
//      area (~18 bytes at $7FEE-$7FFF: enable bypass via $F030, halt).
//      All three 65C02 vectors point at the bootstrap.  Host sets RUN.
//   2. Host enters bypass mode, drives the front-side device directly.
//      May re-flip bypass settings (a single byte at $7FF4 changes
//      between successive runs).
//   3. Eventually the host loads the FULL firmware image ($0400-$1020+
//      for SCC, $5000-$7506 for SWIM) and sets RUN again.  This is the
//      hash we capture in the behaviour table.
//
// So mismatches on the early stages are EXPECTED — they reflect the
// intermediate bypass-bootstrap images, not the full firmware.  Only
// the FINAL stage should match.  We log mismatches at level 2 (off by
// default) and the success at level 2; if the boot lands somewhere
// broken the user can enable iop logging to inspect the stage trail.
static void iop_verify_firmware(iop_t *iop) {
    uint32_t got = iop_fnv1a32(iop->ram, IOP_RAM_SIZE);
    if (iop->behavior->expected_fnv1a == 0) {
        LOG_OBJ(iop->object, 1, "%s firmware loaded (fnv1a=$%08x — no expected hash configured)", iop->behavior->name,
                got);
        return;
    }
    if (got == iop->behavior->expected_fnv1a) {
        LOG_OBJ(iop->object, 2, "%s firmware verified ($%08x)", iop->behavior->name, got);
        return;
    }
    LOG_OBJ(iop->object, 2, "%s firmware stage hash $%08x (expected final $%08x) — intermediate load stage",
            iop->behavior->name, got, iop->behavior->expected_fnv1a);
}

// ============================================================================
//  Bypass-mode passthrough
//
// While the PIC's BYPASS signal is set (at reset, and whenever the IOP's
// firmware sets it) the +$20..+$3F window reaches the front-side device, and
// we forward reads and writes to its register port.  Otherwise only the IOP
// may drive the device: the host reads open bus and its writes go nowhere.
// ============================================================================

// The front-side chip's register in bypass mode, from the PIC's register
// select (its device map, $10-$1F): the SWIM takes all sixteen, the SCC
// only the first four -- A/B and D/C -- and reads $FF on the rest.  -1 when
// the select reaches nothing.
static int bypass_reg(const iop_t *iop, unsigned reg) {
    unsigned dev = reg & 0x0Fu;
    if (iop->behavior->kind == SccIopNum)
        return dev < 4 ? (int)dev : -1;
    return (int)dev;
}

static uint8_t iop_bypass_read(iop_t *iop, unsigned sel, bool peek) {
    int reg = bypass_reg(iop, sel);
    if (reg < 0 || !iop->pic_bypass || !iop->bypass_port || !iop->bypass_device)
        return 0xff;
    return iop->bypass_port->read(iop->bypass_device, (unsigned)reg, peek);
}

static void iop_bypass_write(iop_t *iop, unsigned sel, uint8_t value) {
    int reg = bypass_reg(iop, sel);
    if (reg >= 0 && iop->pic_bypass && iop->bypass_port && iop->bypass_device)
        iop->bypass_port->write(iop->bypass_device, (unsigned)reg, value);
}

// ============================================================================
//  Host-side register select
//
// The PIC's five register-select pins: $00 iopRamAddrH, bit 0 iopRamAddrL,
// bit 1 iopStatCtl, bit 2 iopRamData (auto-incrementing if iopIncEnable is
// set), bit 4 the front-side device map ($10-$1F, the bypass).  The IIfx and
// the Quadra 900 wire them to A1-A5, the PIC on every other byte (their
// islands' rows).
// ============================================================================

typedef enum iop_reg_class {
    IOP_REG_ADDR_HI,
    IOP_REG_ADDR_LO,
    IOP_REG_STATUS,
    IOP_REG_RAM_DATA,
    IOP_REG_BYPASS,
} iop_reg_class_t;

static iop_reg_class_t iop_select(unsigned r) {
    if (r & 0x10u)
        return IOP_REG_BYPASS;
    if (r & 0x04u)
        return IOP_REG_RAM_DATA;
    if (r & 0x02u)
        return IOP_REG_STATUS;
    if (r & 0x01u)
        return IOP_REG_ADDR_LO;
    return IOP_REG_ADDR_HI;
}

// ============================================================================
//  Host-side reads
// ============================================================================

// A host-side register read; an inspection (`peek`) leaves the RAM address
// where it is and inspects the bypassed chip rather than reading it.
static uint8_t iop_reg_read(iop_t *iop, unsigned reg, bool peek) {
    reg &= 0x1Fu;
    switch (iop_select(reg)) {
    case IOP_REG_ADDR_HI:
        return (uint8_t)(iop->ram_addr >> 8);
    case IOP_REG_ADDR_LO:
        return (uint8_t)iop->ram_addr;
    case IOP_REG_STATUS:
        // D0 is the PIC's BYPASS signal, read-only.  D7, /REQ, is the
        // front-side device's DMA request in bypass mode: SCC W/REQ is not
        // modelled, so the PIC reports /REQ inactive (1).
        return (uint8_t)((iop->stat_ctl & ~iopInBypassModeBit) | (iop->pic_bypass ? iopInBypassModeBit : 0) |
                         iopSCCWrReqBit);
    case IOP_REG_RAM_DATA: {
        uint8_t value = iop->ram[iop->ram_addr];
        if ((iop->stat_ctl & iopIncEnableBit) && !peek)
            iop->ram_addr++;
        return value;
    }
    case IOP_REG_BYPASS:
    default:
        return iop_bypass_read(iop, reg, peek);
    }
}

// ============================================================================
//  Host writes to iopStatCtl
//
// The write semantics are layered:
//   1. iopRun edge-detected — only re-drives reset line on transition.
//   2. iopGenInterrupt — write-1 kicks the 65C02 (firmware host-kick IRQ).
//   3. iopInt0Active / iopInt1Active — write-1-to-clear.
//   4. Composed: iopIncEnable + iopRun stored; bits 4-7 preserved unless
//      explicitly cleared above.
// ============================================================================

static void iop_write_stat_ctl(iop_t *iop, uint8_t value) {
    uint8_t old = iop->stat_ctl;

    // 1. Layer the write through the W1C semantics for INT0/INT1 first:
    //    preserve pending bits but clear any that were set in `value`.
    uint8_t pending = iop->stat_ctl & (iopInt0ActiveBit | iopInt1ActiveBit);
    pending &= (uint8_t) ~(value & (iopInt0ActiveBit | iopInt1ActiveBit));

    // 2. Compose: store iopIncEnable/iopRun + carry pending.  D0 (BYPASS)
    //    is the PIC's and D6 (PINT) a live input: a host write sets neither.
    iop->stat_ctl = (uint8_t)((value & (iopIncEnableBit | iopRunBit)) | pending);

    // 3. RUN-bit 0→1 transition: the host has just released the 65C02
    //    from reset.  Seed the canonical mailbox state, verify firmware
    //    image, then hand off to the per-IOP behavioural model.
    if ((old & iopRunBit) == 0 && (iop->stat_ctl & iopRunBit)) {
        iop_verify_firmware(iop);
        iop_init_mailbox(iop);
        if (iop->behavior && iop->behavior->on_run_start)
            iop->behavior->on_run_start(iop);
    }

    // 4. RUN cleared: the 65C02's interrupt bits go away (PINT is
    //    recomputed from its input by iop_update_host_irq).
    if ((iop->stat_ctl & iopRunBit) == 0)
        iop->stat_ctl &= (uint8_t) ~(iopInt0ActiveBit | iopInt1ActiveBit);

    // The host acknowledged an interrupt the IOP raised.
    uint8_t acked = (uint8_t)(old & value & (iopInt0ActiveBit | iopInt1ActiveBit));
    if (acked && (iop->stat_ctl & iopRunBit) && iop->behavior && iop->behavior->on_host_int_ack)
        iop->behavior->on_host_int_ack(iop, acked);

    // 5. iopGenInterrupt is edge-only: every write of `1` kicks the
    //    firmware.  Hand off to the behavioural model.  (Bit not stored.)
    if (value & iopGenInterruptBit) {
        if (iop->behavior && iop->behavior->on_host_kick)
            iop->behavior->on_host_kick(iop);
    }

    iop_update_host_irq(iop);
}

// ============================================================================
//  Host-side writes
// ============================================================================

static void iop_reg_write(iop_t *iop, unsigned reg, uint8_t value) {
    reg &= 0x1Fu;
    switch (iop_select(reg)) {
    case IOP_REG_ADDR_HI:
        iop->ram_addr = (uint16_t)((iop->ram_addr & 0x00ffu) | ((uint16_t)value << 8));
        return;
    case IOP_REG_ADDR_LO:
        iop->ram_addr = (uint16_t)((iop->ram_addr & 0xff00u) | value);
        return;
    case IOP_REG_STATUS:
        iop_write_stat_ctl(iop, value);
        return;
    case IOP_REG_RAM_DATA:
        // Trace writes to the mailbox state bytes (host-side _IOPMsgRequest
        // and IOPInterrupt manipulate these via the iopRamAddr/Data window).
        // Useful for protocol-level debugging when wiring up new behaviour.
        if ((iop->ram_addr >= IOPXmtMsgBase && iop->ram_addr <= IOPXmtMsgBase + MaxIopMsgNum) ||
            (iop->ram_addr >= IOPRcvMsgBase && iop->ram_addr <= IOPRcvMsgBase + MaxIopMsgNum)) {
            LOG_OBJ(iop->object, 4, "%s ram[$%04x] := $%02x (mailbox state)", iop->behavior->name, iop->ram_addr,
                    value);
        }
        iop->ram[iop->ram_addr] = value;
        if (iop->ram_addr >= 0x0400 && iop->ram_addr <= MaxIOPRamAddr) {
            if (iop->ram_addr < iop->dl_lo)
                iop->dl_lo = iop->ram_addr;
            if (iop->ram_addr > iop->dl_hi)
                iop->dl_hi = iop->ram_addr;
        }
        if (iop->stat_ctl & iopIncEnableBit)
            iop->ram_addr++;
        return;
    case IOP_REG_BYPASS:
    default:
        iop_bypass_write(iop, reg, value);
        return;
    }
}

// The host port's entries (reg_port.h): `reg` is the PIC's register select.
static uint8_t iop_port_read(void *chip, unsigned reg, bool peek) {
    return iop_reg_read((iop_t *)chip, reg, peek);
}
static void iop_port_write(void *chip, unsigned reg, uint8_t value) {
    iop_reg_write((iop_t *)chip, reg, value);
}
const reg_port8_t iop_host_port = {.read = iop_port_read, .write = iop_port_write};

// ============================================================================
//  Lifecycle
// ============================================================================

void iop_set_bypass_port(iop_t *iop, const reg_port8_t *port, void *chip) {
    if (!iop)
        return;
    iop->bypass_port = port;
    iop->bypass_device = chip;
    if (chip && iop->behavior->on_bind)
        iop->behavior->on_bind(iop);
}

// The checkpointed plain-data prefix, up to the first host pointer
CHECKPOINT_PREFIX(iop_t, behavior);

iop_t *iop_init(iop_kind_t kind, struct scheduler *scheduler) {
    iop_t *iop = calloc(1, sizeof(*iop));
    if (!iop)
        return NULL;

    iop->irq = (line_t){.compute = irq_level, .drv = iop}; // unconnected until the board connects it
    iop->scheduler = scheduler;
    iop->behavior = (kind == SccIopNum) ? &iop_scc_behavior : &iop_swim_behavior;
    iop->stat_ctl = 0; // 65C02 held in reset (iopRun = 0)
    iop->pic_bypass = true; // after reset the host owns the front-side chip
    iop_init_mailbox(iop);

    // Register periodic-event types with the scheduler so checkpoint
    // save / restore can name and resolve them. Done unconditionally, at
    // construction: the saved queue is resolved once the machine is built.
    if (iop->behavior->register_events)
        iop->behavior->register_events(iop);

    return iop;
}

// Load a saved IOP over one as built (and bound to its front-side chip):
// one blob mirroring iop_checkpoint, host_irq included.  What the behaviour
// hangs off the chip is static wiring (on_bind), whose state is the blob's.
void iop_load(iop_t *iop, checkpoint_t *checkpoint) {
    checkpoint_load_prefix(checkpoint, iop, iop_t);
}

// See iop.h.
void iop_reset(iop_t *iop) {
    if (!iop)
        return;
    if (iop->behavior->cancel_events)
        iop->behavior->cancel_events(iop);
    iop->stat_ctl = 0; // 65C02 held in reset (iopRun = 0), as at power-on
    iop->ram_addr = 0;
    iop->pic_bypass = true; // after reset the host owns the front-side chip
    iop_update_host_irq(iop); // the 65C02's interrupts drop; PINT follows its input
}

// See iop.h.  The prefix before `behavior` is the PIC's own state.
void iop_power_on(iop_t *iop) {
    if (!iop)
        return;
    if (iop->behavior->cancel_events)
        iop->behavior->cancel_events(iop);
    bool was_irq = iop->host_irq;
    bool periph_int = iop->periph_int; // the front-side chip's line is its own
    memset(iop, 0, offsetof(iop_t, behavior));
    iop->stat_ctl = 0; // 65C02 held in reset (iopRun = 0), as iop_init
    iop->pic_bypass = true; // after reset the host owns the front-side chip
    iop->periph_int = periph_int;
    iop->host_irq = was_irq; // the line as it stands, so a change is heard
    iop_init_mailbox(iop);
    iop_update_host_irq(iop);
}

void iop_delete(iop_t *iop) {
    if (!iop)
        return;
    if (iop->behavior->on_delete)
        iop->behavior->on_delete(iop);
    // iop_swim.c schedules eight events with `iop` as their source; this
    // destructor was one line and dropped none of them.
    scheduler_forget_source(iop->scheduler, iop);
    adb_detach_bus(iop->adb); // the SWIM IOP's bus node is a child of its own
    object_destroy(&iop->object);
    free(iop);
}

// One blob of everything before the first pointer -- the prefix idiom of
// via.c and friends.
//
// It is also what keeps `host_irq` in the stream.  The three per-field calls
// this replaces saved `ram`, `ram_addr` and `stat_ctl` but NOT `host_irq`,
// which sits between stat_ctl and the first pointer.
// iop_update_host_irq() is edge-suppressed -- `if (active == iop->host_irq)
// return;` -- so a checkpoint taken with iopInt0Active set came back with
// host_irq false while the OSS pending bit was separately restored TRUE.
// When the guest then cleared the IOP's interrupt bits, the computed `active`
// matched the stale false, the callback was skipped, and the OSS source
// stayed latched forever: a restored IIfx took the same autovector on every
// instruction boundary.  A blob of the prefix carries the field by
// construction, which is the argument for the idiom.
void iop_checkpoint(iop_t *iop, checkpoint_t *checkpoint) {
    if (!iop || !checkpoint)
        return;
    checkpoint_save_prefix(checkpoint, iop, iop_t);
}

// === The IOP as an object ======================================================

// The IOP's lifecycle: its block, saved and loaded over it as built.
static void iop_life_save(void *self, checkpoint_t *cp) {
    iop_checkpoint((iop_t *)self, cp);
}
static void iop_life_load(void *self, checkpoint_t *cp) {
    iop_load((iop_t *)self, cp);
}
static const object_life_t iop_life = {.save = iop_life_save, .load = iop_life_load};

const class_desc_t iop_scc_class = {
    .name = "iop_scc",
    .doc = "The SCC IOP: a 6502 with its own RAM in front of the serial controller",
    .life = &iop_life,
};

// The SWIM IOP's firmware timers (each saved)
static const event_decl_t iop_swim_events[] = {
    {"adb_response", true },
    {"adb_talk",     true },
    {"drive_poll",   true },
    {"main_loop",    true },
    {NULL,           false}
};

const class_desc_t iop_swim_class = {
    .events = iop_swim_events,
    .name = "iop_swim",
    .doc = "The SWIM IOP: a 6502 with its own RAM in front of the floppy controller, and the ADB master",
    .life = &iop_life,
};

// Attach the node (see the header).
line_t *iop_irq(iop_t *iop) {
    return &iop->irq;
}

struct adb *iop_adb(iop_t *iop) {
    return iop ? iop->adb : NULL;
}

struct object *iop_attach_object(struct object *node, iop_t *iop, struct object *parent) {
    if (!iop || !parent || iop->object)
        return iop ? iop->object : NULL;
    bool scc = iop->behavior == &iop_scc_behavior;
    iop->object = object_claim(node, scc ? &iop_scc_class : &iop_swim_class, iop, scc ? "scc_iop" : "swim_iop", parent);
    return iop->object;
}
