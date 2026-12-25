// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// rbv.c
// RBV ("RAM-Based Video") chip for the Macintosh IIci.  See rbv.h for the
// public contract and HardwarePrivateEqu.a (lines 816-916) for the
// authoritative register/bit layout.
//
// The RBV register file is eight 8-bit registers reachable at small byte
// offsets from the chip base ($50F26000):
//
//   $000 RvDataB   control bits (cache/power/sound/parity)   — VIA2 buf-B equiv
//   $001 RvExp     expansion register                        — accept-and-log
//   $002 RvSInt    slot-interrupt status   (RvIRQ0..6)
//   $003 RvIFR     interrupt flag register (RvSCSIDRQ/AnySlot/SCSIRQ/SndIRQ)
//   $010 RvMonP    monitor parameters (depth + monitor-sense + video on/off)
//   $011 RvChpT    chip-test register                        — accept-and-log
//   $012 RvSEnb    slot-interrupt enable
//   $013 RvIER     interrupt enable register
//
// Apple's shared VIA2/RBV OS code additionally reaches the IFR and IER at
// the VIA-register-spaced aliases Rv2IFR = vIFR+RvIFR = $1A03 and
// Rv2IER = vIER+RvIER = $1C13 (the IER decode requires A4=1 — an RBV ASIC
// quirk documented in the mac68k headers).
// A/UX 3.0.1's level-2 handler reads the slot-interrupt register the same
// way, at vBufA+RvSInt = $1E02 (the 6522 VIA2's port A carried the slot
// lines).  We decode the native small offsets and those three aliases so
// code written either way reaches the same register.
//
// Interrupt model.  RBV's SCSI / slot / sound interrupts are level inputs;
// we recompute the aggregated IFR from the live source state on every
// change rather than latching edges.  The chip asserts a single combined
// interrupt (→ 68030 IPL 2, matching the VIA2 it replaces) whenever
// (IFR & IER & $7F) is non-zero.

#include "rbv.h"
#include "description.h"

#include "checkpoint.h"
#include "irq_controller.h"
#include "log.h"
#include "machine.h"
#include "object.h"
#include "object_order.h"
#include "system.h"
#include "via.h" // via_setclr

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

LOG_CLASS(rbv);

// === Register offsets (native RBV byte offsets) =============================

#define RV_DATAB 0x000 // RvDataB
#define RV_EXP   0x001 // RvExp
#define RV_SINT  0x002 // RvSInt
#define RV_IFR   0x003 // RvIFR
#define RV_MONP  0x010 // RvMonP
#define RV_CHPT  0x011 // RvChpT
#define RV_SENB  0x012 // RvSEnb
#define RV_IER   0x013 // RvIER

// VIA2-spaced aliases the shared OS code uses (see file header).
#define RV_IFR_ALIAS  0x1A03 // Rv2IFR = vIFR($1A00) + RvIFR($003)
#define RV_IER_ALIAS  0x1C13 // Rv2IER = vIER($1C00) + RvIER($013)
#define RV_SINT_ALIAS 0x1E02 // vBufA($1E00) + RvSInt($002): A/UX's slot-interrupt read

// === RvDataB bits ===========================================================

#define RVDATAB_CDIS     (1u << 0) // RvCDis    external cache disable (1 = off)
#define RVDATAB_BUSLK    (1u << 1) // RvBusLk   bus lockout
#define RVDATAB_POWEROFF (1u << 2) // RvPowerOff soft power off (active-low)
#define RVDATAB_CFLUSH   (1u << 3) // RvCFlush  flush external cache (active-low)
#define RVDATAB_SNDEXT   (1u << 6) // RvSndExt  1 = internal speaker

// === RvIFR / RvIER bits =====================================================

#define RVIFR_SCSIDRQ (1u << 0) // RvSCSIDRQ
#define RVIFR_ANYSLOT (1u << 1) // RvAnySlot
#define RVIFR_EXPIRQ  (1u << 2) // RvExpIRQ (reserved)
#define RVIFR_SCSIRQ  (1u << 3) // RvSCSIRQ
#define RVIFR_SNDIRQ  (1u << 4) // RvSndIRQ
#define RVIFR_SETCLR  (1u << 7) // write: the RBV clears the flags written as 1 when this bit is 1

// === RvMonP bits ============================================================

#define RVMONP_DEPTH_MASK  0x07u // RvColor1-3 (bits 0-2): depth code 0..3
#define RVMONP_SENSE_SHIFT 3 // RvMonID1-3 (bits 3-5): monitor sense
#define RVMONP_SENSE_MASK  0x38u
#define RVMONP_VIDOFF      (1u << 6) // RvVIDOff
#define RVMONP_VID3ST      (1u << 7) // RvVID3St (all outputs tri-stated)

// Map a logical slot number (0 = built-in video, 1-6 = NuBus) to its bit in
// RvSInt / RvSEnb.  Per the equates: RvIRQ1..6 = bits 0-5, RvIRQ0 = bit 6.
static inline uint8_t slot_bit(int slot) {
    if (slot == 0)
        return 1u << 6; // RvIRQ0 — built-in video
    if (slot >= 1 && slot <= 6)
        return (uint8_t)(1u << (slot - 1)); // RvIRQ1..6
    return 0;
}

// === State ==================================================================

struct rbv {
    // --- plain data (checkpointed up to the first pointer field) ---
    uint8_t reg_datab; // RvDataB latched control bits
    uint8_t reg_exp; // RvExp
    uint8_t reg_monp; // RvMonP (depth + sense + video bits)
    uint8_t reg_chpt; // RvChpT
    uint8_t reg_ier; // RvIER (bits 0-6 enable; bit 7 is set/clr on write only)
    uint8_t reg_senb; // RvSEnb slot-interrupt enable (bits 0-6)

    uint8_t slot_pending; // active-high: bit = slot IRQ requested (slot_bit layout)
    bool scsi_irq; // live RvSCSIRQ source
    bool scsi_drq; // live RvSCSIDRQ source
    bool snd_irq; // live RvSndIRQ source

    bool irq_active; // last reported combined-interrupt state
    bool power_armed; // soft-power debounce (see RvDataB write handler)

    // --- connections (rbv.h; not checkpointed) ---
    line_t irq; // the combined interrupt (computed: irq_active)
    pulse_t power_off; // RvPowerOff's 1 -> 0 edge
    pulse_t mode; // RvMonP's depth field, on a change (word: the depth code)
    // RvVIDOff (RvMonP bit 6; computed).  Apart from the depth because
    // blanking and depth are separate bits the driver sets independently --
    // it blanks, reprograms, then unblanks.
    line_t blank;
    pulse_t exp; // RvExp writes (the V8's RAM decode; word: the value)
    pulse_t datab; // RvDataB writes (the LC's map select; word: the value)
    struct object *object; // machine.rbv; after the blob, never saved
    rbv_variant_t variant; // a construction parameter, not in the block
};

// === Interrupt aggregation ==================================================

// Compose the current RvIFR value (bits 0-6) from the live source state.
// RvAnySlot reflects only slots enabled in RvSEnb, matching the hardware.
static uint8_t rbv_compose_ifr(const rbv_t *rbv) {
    uint8_t ifr = 0;
    if (rbv->scsi_drq)
        ifr |= RVIFR_SCSIDRQ;
    if ((rbv->slot_pending & rbv->reg_senb & 0x7Fu) != 0)
        ifr |= RVIFR_ANYSLOT;
    if (rbv->scsi_irq)
        ifr |= RVIFR_SCSIRQ;
    if (rbv->snd_irq)
        ifr |= RVIFR_SNDIRQ;
    return ifr;
}

// Recompute the combined interrupt and notify the machine when it changes.
static void rbv_update_irq(rbv_t *rbv) {
    bool active = (rbv_compose_ifr(rbv) & rbv->reg_ier & 0x7Fu) != 0;
    if (active == rbv->irq_active)
        return;
    rbv->irq_active = active;
    line_notify(&rbv->irq);
}

static bool irq_level(void *drv) {
    return ((rbv_t *)drv)->irq_active;
}

static bool blank_level(void *drv) {
    return (((rbv_t *)drv)->reg_monp & RVMONP_VIDOFF) != 0;
}

// === Register read ==========================================================

// Translate a window offset (native or VIA-spaced alias) to a register id,
// or 0xFFFF if unmapped.
//
// The decode is deliberately NARROW -- eight exact offsets plus two named
// aliases -- where the AMIC's equivalent pseudo-VIA2 bank partial-decodes on
// the low five address bits (amic.c) and mirrors its 32-byte file across the
// whole window.  That difference looks like a gap that `off & 0x1F` here
// would close.  It must not be applied:
//
//   - The accesses we have evidence of -- the compact offsets, the
//     classic-VIA stride ($1A03 for the IFR, $1C13 for the IER), and A/UX's
//     $1E02 slot-interrupt read -- are covered by RV_IFR_ALIAS, RV_IER_ALIAS
//     and RV_SINT_ALIAS.  ($1E02 was the one that bit: undecoded, it read
//     $FF = "no slot pending", so the IIci kernel's level-2 handler could
//     never see or clear the built-in video VBL (RvIRQ0) and spun in
//     via2intr for the rest of the boot.)  Widening buys no access we have
//     evidence anyone makes.
//   - It would alias offsets we have no evidence about onto registers with
//     side effects.  $1A00 -- vBufB, the VIA2 base the same shared OS code
//     touches -- masks to $00, which is RvDataB, whose write path runs the
//     soft power-off sequence (see RV_DATAB below).  Aliasing an unknown
//     access onto "turn the machine off" is a worse failure than the missing
//     mirror it would fix.
//
// Neither the IIci nor the IIsi developer note gives the real decode width,
// so this stays narrow and says why.
static uint16_t rbv_decode(uint32_t off) {
    switch (off) {
    case RV_DATAB:
    case RV_EXP:
    case RV_SINT:
    case RV_IFR:
    case RV_MONP:
    case RV_CHPT:
    case RV_SENB:
    case RV_IER:
        return (uint16_t)off;
    case RV_IFR_ALIAS:
        return RV_IFR;
    case RV_IER_ALIAS:
        return RV_IER;
    case RV_SINT_ALIAS:
        return RV_SINT;
    default:
        return 0xFFFF;
    }
}

// A register read; an inspection (`peek`) leaves the clear-on-read VBL flag.
static uint8_t rbv_reg_read(rbv_t *rbv, uint32_t addr, bool peek) {
    uint16_t reg = rbv_decode(addr);
    switch (reg) {
    case RV_DATAB:
        return rbv->reg_datab;
    case RV_EXP:
        return rbv->reg_exp;
    case RV_SINT: {
        // RvSInt is active-low: a set bit means "no interrupt on that slot".
        uint8_t v = (uint8_t)(~rbv->slot_pending & 0x7Fu);
        if (peek)
            return v;
        LOG_OBJ(rbv->object, 5, "read RvSInt = $%02X", v);
        // The built-in-video VBL flag (RvIRQ0 = bit 6) is clear-on-read: a
        // vblank pulse is observed once per frame then deasserts.  NuBus slot
        // bits (0-5) are level and not cleared here.
        if (rbv->slot_pending & (1u << 6)) {
            rbv->slot_pending &= (uint8_t) ~(1u << 6);
            rbv_update_irq(rbv);
        }
        return v;
    }
    case RV_IFR: {
        uint8_t ifr = rbv_compose_ifr(rbv);
        // Bit 7 on read = "any enabled interrupt is pending".
        if ((ifr & rbv->reg_ier & 0x7Fu) != 0)
            ifr |= RVIFR_SETCLR;
        LOG_OBJ(rbv->object, 5, "read RvIFR = $%02X", ifr);
        return ifr;
    }
    case RV_MONP:
        LOG_OBJ(rbv->object, 5, "read RvMonP = $%02X", rbv->reg_monp);
        return rbv->reg_monp;
    case RV_CHPT:
        return rbv->reg_chpt;
    case RV_SENB:
        return rbv->reg_senb;
    case RV_IER:
        // Bit 7 reads 1, as a 6522's IER does.  No document gives the RBV's
        // read value of bit 7; 1 is chosen for compatibility with code that
        // saves the VIA2 IER and writes it back, and the known readers (the
        // IIci ROM's level-2 dispatcher, A/UX) mask it off.
        return (uint8_t)((rbv->reg_ier & 0x7Fu) | 0x80u);
    default:
        LOG_OBJ(rbv->object, 1, "read unmapped RBV offset $%04X", addr);
        return 0xFF;
    }
}

// === Register write =========================================================

static void rbv_reg_write(rbv_t *rbv, uint32_t addr, uint8_t value) {
    uint16_t reg = rbv_decode(addr);
    switch (reg) {
    case RV_DATAB: {
        // Soft power-off: RvPowerOff (bit 2) is active-low.  The boot ROM
        // touches RvDataB with the bit low during early init before the OS
        // has driven it, so (like the IIcx VIA2 PB2 detector) we arm on the
        // first observed bit-high and only then fire on the falling edge.
        bool new_pwr_high = (value & RVDATAB_POWEROFF) != 0;
        if (rbv->variant == RBV_VARIANT_V8) {
            // The V8 lineage has no soft power-off bit here (Egret owns power).
        } else if (!rbv->power_armed && new_pwr_high) {
            rbv->power_armed = true;
        } else if (rbv->power_armed && !new_pwr_high) {
            LOG_OBJ(rbv->object, 2, "RBV soft power-off (RvPowerOff = 0)");
            pulse_fire(&rbv->power_off, 0);
        }
        rbv->reg_datab = value;
        pulse_fire(&rbv->datab, value);
        return;
    }
    case RV_EXP:
        rbv->reg_exp = value;
        pulse_fire(&rbv->exp, value);
        return;
    case RV_SINT:
        // The V8 lineage clears its frame-interrupt latch (bit 6) on a write
        // with bit 7 clear: its video drivers acknowledge the VBL that way.
        if (rbv->variant == RBV_VARIANT_V8 && !(value & RVIFR_SETCLR) && (value & (1u << 6))) {
            rbv->slot_pending &= (uint8_t) ~(1u << 6);
            rbv_update_irq(rbv);
            return;
        }
        // Slot-interrupt status is driven by the cards, not the CPU; writes
        // are accepted (the OS pokes it during self-test) but do not latch.
        LOG_OBJ(rbv->object, 4, "write RvSInt = $%02X (accept-and-log)", value);
        return;
    case RV_IFR: {
        // Most of RvIFR is composed live from source state (rbv_compose_ifr),
        // and for those bits the write needs no effect: the underlying source
        // deasserts on service and the recompute below reflects it.
        //
        // RvIRQ0 -- the built-in video's frame interrupt, slot_pending bit 6 --
        // is the exception.  It is a LATCH, set by the vblank and otherwise
        // cleared only by reading RvSInt, and it feeds RvAnySlot.  Discarding
        // the written value meant a driver that acknowledges the VBL through
        // RvIFR (or through the Rv2IFR alias, which is the path the shared
        // VIA2/RBV OS code takes) never cleared it, and the machine took a
        // level-2 interrupt continuously.
        //
        // On the V8 lineage a write with bit 7 = 0 and a 1 in RvAnySlot
        // clears it, the only latched contributor there is.  The IIci/IIsi
        // RBV acknowledges flags with bit 7 = 1 instead ($82 for RvAnySlot,
        // $88/$81 for SCSI), and its ROM acks RvAnySlot BEFORE it reads
        // RvSInt: an ack that cleared RvIRQ0 would lose the built-in
        // video's VBL.  There the latch is a slot-register source, cleared
        // by its own service path (the RvSInt read).
        LOG_OBJ(rbv->object, 4, "write RvIFR = $%02X (bit 7=%d)", value, (value & RVIFR_SETCLR) ? 1 : 0);
        if (rbv->variant == RBV_VARIANT_V8 && !(value & RVIFR_SETCLR) && (value & RVIFR_ANYSLOT) &&
            (rbv->slot_pending & (1u << 6))) {
            rbv->slot_pending &= (uint8_t) ~(1u << 6);
            LOG_OBJ(rbv->object, 5, "  RvIRQ0 latch cleared by RvIFR write");
        }
        rbv_update_irq(rbv);
        return;
    }
    case RV_MONP: {
        uint8_t old_depth = rbv->reg_monp & RVMONP_DEPTH_MASK;
        bool old_vidoff = (rbv->reg_monp & RVMONP_VIDOFF) != 0;
        // Depth (bits 0-2) and video on/off (bits 6-7) are writable; the
        // monitor-sense field (bits 3-5) is read-only and preserved.
        rbv->reg_monp = (uint8_t)((value & ~RVMONP_SENSE_MASK) | (rbv->reg_monp & RVMONP_SENSE_MASK));
        uint8_t new_depth = rbv->reg_monp & RVMONP_DEPTH_MASK;
        LOG_OBJ(rbv->object, 4, "write RvMonP = $%02X (depth=%d vidoff=%d)", rbv->reg_monp, new_depth,
                (rbv->reg_monp & RVMONP_VIDOFF) ? 1 : 0);
        if (new_depth != old_depth)
            pulse_fire(&rbv->mode, new_depth);
        bool new_vidoff = (rbv->reg_monp & RVMONP_VIDOFF) != 0;
        if (new_vidoff != old_vidoff)
            line_notify(&rbv->blank);
        return;
    }
    case RV_CHPT:
        rbv->reg_chpt = value;
        return;
    case RV_SENB: {
        // RvSEnb uses the same set/clr-via-bit-7 convention as RvIER.
        rbv->reg_senb = via_setclr(rbv->reg_senb, value, 0x7Fu);
        LOG_OBJ(rbv->object, 4, "write RvSEnb = $%02X -> $%02X", value, rbv->reg_senb);
        rbv_update_irq(rbv);
        return;
    }
    case RV_IER: {
        // Bit 7 selects set (1) vs clear (0) of the named enable bits.
        rbv->reg_ier = via_setclr(rbv->reg_ier, value, 0x7Fu);
        LOG_OBJ(rbv->object, 4, "write RvIER = $%02X -> $%02X", value, rbv->reg_ier);
        rbv_update_irq(rbv);
        return;
    }
    default:
        LOG_OBJ(rbv->object, 1, "write unmapped RBV offset $%04X = $%02X", addr, value);
        return;
    }
}

// RBV is an 8-bit peripheral; compose wider accesses from byte ops so an
// occasional word/long touch from the OS doesn't fault.
// The register port's entries (reg_port.h): `reg` is the offset in the
// chip's own space (its VIA-compatible registers and their aliases).
static uint8_t rbv_port_read(void *chip, unsigned reg, bool peek) {
    return rbv_reg_read((rbv_t *)chip, reg, peek);
}
static void rbv_port_write(void *chip, unsigned reg, uint8_t value) {
    rbv_reg_write((rbv_t *)chip, reg, value);
}
const reg_port8_t rbv_reg_port = {.read = rbv_port_read, .write = rbv_port_write};

// === Object node: machine.rbv ===============================================
//
// The IIci and IIsi have no VIA2 -- the RBV replaces it -- so `machine.via2`
// does not exist on them and there was nothing else to look at.  RvIFR is
// composed on demand from live source state rather than stored, which is
// exactly why it needs a node: there is no register to peek.

static uint32_t rbv_obj_pending(void *ctx) {
    return rbv_compose_ifr((const rbv_t *)ctx);
}
static uint32_t rbv_obj_enabled(void *ctx) {
    return ((const rbv_t *)ctx)->reg_ier & 0x7Fu;
}
// One line to the CPU: the combined interrupt the IIci and IIsi route to
// IPL 2, where the VIA2 it replaces sat (mdu_rbv_irq).
static int rbv_obj_ipl(void *ctx) {
    const rbv_t *rbv = (const rbv_t *)ctx;
    return (rbv_compose_ifr(rbv) & rbv->reg_ier & 0x7Fu) ? 2 : 0;
}

static const irq_controller_ops_t rbv_irq_ops = {
    .chip = "RBV",
    .pending = rbv_obj_pending,
    .enabled = rbv_obj_enabled,
    .ipl = rbv_obj_ipl,
};

#define RBV_BYTE_ATTR(FIELD)                                                                                           \
    static value_t rbv_attr_##FIELD(struct object *self, const member_t *m) {                                          \
        (void)m;                                                                                                       \
        value_t v = val_uint(1, ((const rbv_t *)object_data(self))->FIELD);                                            \
        v.flags |= VFLAG_HEX;                                                                                          \
        return v;                                                                                                      \
    }

RBV_BYTE_ATTR(slot_pending)
RBV_BYTE_ATTR(reg_senb)
RBV_BYTE_ATTR(reg_monp)
RBV_BYTE_ATTR(reg_datab)

// The variant's display name.
static const char *rbv_variant_name(rbv_variant_t v) {
    return v == RBV_VARIANT_V8 ? "V8" : v == RBV_VARIANT_V8_IISI ? "V8/IIsi" : "RBV/IIci";
}

static DEF_GETTER(rbv_attr_variant) {
    return val_str(rbv_variant_name(((const rbv_t *)object_data(self))->variant));
}

static const member_t rbv_members[] = {
    IRQ_CONTROLLER_MEMBERS(&rbv_irq_ops){.kind = MK_ATTR,
                                         .name = "variant",
                                         .doc = "RBV silicon variant",
                                         .attr = {.type = VK_STRING, .get = rbv_attr_variant, .set = NULL}                                 },
    {.kind = MK_ATTR,
                                         .name = "slot_pending",
                                         .doc = "Raw slot IRQ requests, active-high (before RvSEnb)",
                                         .attr = {.type = VK_UINT,
              .presentation_flags = VFLAG_HEX | VFLAG_VOLATILE,
              .get = rbv_attr_slot_pending,
              .set = NULL}                                                                                                                 },
    {.kind = MK_ATTR,
                                         .name = "slot_enable",
                                         .doc = "RvSEnb: which slots may raise RvAnySlot",
                                         .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = rbv_attr_reg_senb, .set = NULL} },
    {.kind = MK_ATTR,
                                         .name = "monp",
                                         .doc = "RvMonP: depth, monitor sense and video bits",
                                         .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = rbv_attr_reg_monp, .set = NULL} },
    {.kind = MK_ATTR,
                                         .name = "datab",
                                         .doc = "RvDataB: latched control bits (cache, soft power, sound path)",
                                         .attr = {.type = VK_UINT, .presentation_flags = VFLAG_HEX, .get = rbv_attr_reg_datab, .set = NULL}},
};

// The RBV's lifecycle: its register prefix, saved and loaded over it as built.
static void rbv_life_save(void *self, checkpoint_t *cp) {
    rbv_checkpoint((rbv_t *)self, cp);
}
static void rbv_life_load(void *self, checkpoint_t *cp) {
    rbv_load((rbv_t *)self, cp);
}
static const object_life_t rbv_life = {.save = rbv_life_save, .load = rbv_life_load};

// Built by the engine (machine_build.h): the chip with its variant and the
// monitor strapped on its sense lines; its board wires its interrupts.
static void *rbv_build_construct(struct object *self, const void *params, struct config *cfg) {
    (void)self;
    (void)cfg;
    const rbv_params_t *p = params;
    return rbv_init(p->variant, p->sense);
}
static void rbv_build_destroy(void *state, struct config *cfg) {
    (void)cfg;
    rbv_delete(state);
}
// The RBV's entry
static const param_field_t rbv_fields[] = {
    PARAM_FIELD(rbv_params_t, variant, PARAM_INT, "variant"),
    PARAM_FIELD(rbv_params_t, sense, PARAM_UINT, "sense"),
};
static const object_build_ops_t rbv_build = {.fields = rbv_fields,
                                             .n_fields = sizeof rbv_fields / sizeof rbv_fields[0],
                                             .construct = rbv_build_construct,
                                             .destroy = rbv_build_destroy};

const class_desc_t rbv_class = {
    .build = &rbv_build,
    .params_size = sizeof(rbv_params_t),
    .life = &rbv_life,
    .name = "rbv",
    .doc = "RBV, the IIci/IIsi RAM-based video and interrupt chip",
    .members = rbv_members,
    .n_members = sizeof(rbv_members) / sizeof(rbv_members[0]),
};

// The checkpointed plain-data prefix, up to the first host pointer
CHECKPOINT_PREFIX(rbv_t, irq);

rbv_t *rbv_init(rbv_variant_t variant, uint8_t sense3) {
    rbv_t *rbv = (rbv_t *)calloc(1, sizeof(*rbv));
    if (!rbv)
        return NULL;
    rbv->variant = variant;
    // Unconnected until the board connects them (rbv.h)
    rbv->irq = (line_t){.compute = irq_level, .drv = rbv};
    rbv->blank = (line_t){.compute = blank_level, .drv = rbv};
    LOG(2, "RBV init (variant=%s)", rbv_variant_name(variant));

    // Reset defaults: cache enabled, power on, sound to internal speaker.
    // RvPowerOff (bit 2) idles high (= powered on); the detector arms on it.
    rbv->reg_datab = RVDATAB_POWEROFF | RVDATAB_CFLUSH | RVDATAB_SNDEXT;
    // The monitor strap on the sense lines, depth 0.
    rbv->reg_monp = (uint8_t)(((uint32_t)sense3 << RVMONP_SENSE_SHIFT) & RVMONP_SENSE_MASK);

    rbv->object = object_attach_new(machine_object(), &rbv_class, rbv, "rbv", NULL,
                                    OBJ_ORDER_IO_CONTROLLER); // beside the other controllers
    return rbv;
}

// Load a saved RBV over one as built: its register prefix.
void rbv_load(rbv_t *rbv, checkpoint_t *cp) {
    checkpoint_load_prefix(cp, rbv, rbv_t);
}

// The RBV stands where VIA2 stands, and VIA2 is on the board's /RESET net
// (Guide to the Macintosh Family Hardware 2e, Table 14-2).  Designing Cards
// and Drivers 3e p. 403 also has a cache card follow RBV register 0 "or
// when the RESET signal is asserted".  So: the registers rbv_init sets, the
// soft-power detector disarmed again (the ROM's early RvDataB write has the
// power bit low, and an armed detector would take it for a power-off), and
// the RvIRQ0 frame latch dropped.  The sense bits are an input strap and the
// SCSI / sound / slot request lines belong to the chips driving them.
void rbv_reset(rbv_t *rbv) {
    if (!rbv)
        return;
    uint8_t old_depth = rbv->reg_monp & RVMONP_DEPTH_MASK;
    bool old_vidoff = (rbv->reg_monp & RVMONP_VIDOFF) != 0;
    rbv->reg_datab = RVDATAB_POWEROFF | RVDATAB_CFLUSH | RVDATAB_SNDEXT; // as rbv_init
    rbv->reg_exp = 0;
    rbv->reg_monp &= RVMONP_SENSE_MASK; // depth 0, video on, the strap kept
    rbv->reg_chpt = 0;
    rbv->reg_ier = 0;
    rbv->reg_senb = 0;
    rbv->power_armed = false; // re-arms on the first bit-high, as at power-on
    rbv->slot_pending &= (uint8_t) ~(1u << 6); // RvIRQ0 is a latch inside the RBV
    // The video follows the registers back, the same seams a write drives.
    if (old_depth != 0)
        pulse_fire(&rbv->mode, 0);
    if (old_vidoff)
        line_notify(&rbv->blank);
    rbv_update_irq(rbv);
    LOG_OBJ(rbv->object, 2, "RBV reset");
}

void rbv_delete(rbv_t *rbv) {
    if (rbv)
        object_destroy(&rbv->object);
    free(rbv);
}

void rbv_checkpoint(rbv_t *rbv, checkpoint_t *cp) {
    if (!rbv || !cp)
        return;
    checkpoint_save_prefix(cp, rbv, rbv_t);
}

// === Wiring =================================================================

line_t *rbv_irq(rbv_t *rbv) {
    return &rbv->irq;
}
pulse_t *rbv_power_off(rbv_t *rbv) {
    return &rbv->power_off;
}
pulse_t *rbv_mode(rbv_t *rbv) {
    return &rbv->mode;
}
line_t *rbv_blank(rbv_t *rbv) {
    return &rbv->blank;
}
pulse_t *rbv_exp_written(rbv_t *rbv) {
    return &rbv->exp;
}
pulse_t *rbv_datab_written(rbv_t *rbv) {
    return &rbv->datab;
}

uint8_t rbv_exp(rbv_t *rbv) {
    return rbv->reg_exp;
}

uint8_t rbv_datab(rbv_t *rbv) {
    return rbv->reg_datab;
}

// === Interrupt sources ======================================================

void rbv_assert_slot_irq(rbv_t *rbv, int slot) {
    uint8_t bit = slot_bit(slot);
    if (!bit)
        return;
    if (rbv->slot_pending & bit)
        return;
    rbv->slot_pending |= bit;
    rbv_update_irq(rbv);
}

void rbv_clear_slot_irq(rbv_t *rbv, int slot) {
    uint8_t bit = slot_bit(slot);
    if (!bit)
        return;
    if (!(rbv->slot_pending & bit))
        return;
    rbv->slot_pending &= (uint8_t)~bit;
    rbv_update_irq(rbv);
}

void rbv_set_scsi_irq(rbv_t *rbv, bool active) {
    if (rbv->scsi_irq == active)
        return;
    rbv->scsi_irq = active;
    rbv_update_irq(rbv);
}

void rbv_set_scsi_drq(rbv_t *rbv, bool active) {
    if (rbv->scsi_drq == active)
        return;
    rbv->scsi_drq = active;
    rbv_update_irq(rbv);
}

void rbv_set_snd_irq(rbv_t *rbv, bool active) {
    if (rbv->snd_irq == active)
        return;
    rbv->snd_irq = active;
    rbv_update_irq(rbv);
}

// === Configuration ==========================================================

// The RBV's node (see the header).
struct object *rbv_object(rbv_t *rbv) {
    return rbv ? rbv->object : NULL;
}
