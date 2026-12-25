// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// psc.c
// PSC interrupt controller, sound/DSP latches and the DMA engine.  See psc.h
// for the contract references.
//
// Modelling rules that are load-bearing:
//   * every interrupt register read is repeat-stable (values change only on
//     CPU-synchronous events — the ROM's double-read loops terminate)
//   * IER writes are VIA-style sense-bit ($80|bits sets, bits clears)
//   * IR / IFR writes are write-1-to-clear for latched bits; level sources
//     re-assert on the next derivation
//   * `sndPhase` ($20C) is a free-running frame counter derived from
//     emulated time — CycloneBeep spin-waits on it at IPL 7 with a constant
//     value hanging the ROM forever
//   * `dspOverRun` ($21C) is a sense-bit latch whose bit 0 holds the DSP in
//     reset (the DSP glue in dsp.c observes it)
//   * the UTSC ($300/$304) is a monotonic 48-bit counter (~1 MHz here; the
//     real tick source is undocumented)

#include "psc.h"
#include "regfile.h"

#include "av.h"
#include "singer.h" // AV_SINGER_STAT presentation

#include "checkpoint.h"
#include "cpu.h"
#include "dma_mem.h" // dma_mem_port_physical
#include "irq_controller.h"
#include "log.h"
#include "machine.h"
#include "machine_build.h"
#include "object.h"
#include "object_order.h"
#include "scheduler.h"
#include "sound_surface.h"
#include "system.h"
#include "via.h" // via_setclr

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

LOG_CLASS(psc);

// VIA2-window latched bits (write-1-to-clear); the rest are level-derived.
// The FDC bit is a LEVEL: the New Age deasserts its INT when the host reads
// the interrupt status, which is what clears the IFR bit —
// the driver's Handler never writes the IFR.
#define AV_PSC_VIA2_LATCH_MASK (1u << AV_PSC_VIA2_SNDFRM)

// CmdStat action bits, stored as (hardware word >> 8) — every architected
// bit of the register lives in the high byte.
#define PSC_CS_IF      0x01 // bit 8: interrupt flag (set at completion)
#define PSC_CS_DIR     0x02 // bit 9: 1 = device→memory
#define PSC_CS_TERMCNT 0x04 // bit 10: terminal count reached
#define PSC_CS_ENABLED 0x08 // bit 11: set armed (hardware clears at completion)
#define PSC_CS_IE      0x10 // bit 12: interrupt enable for this set

// One DMA channel: two {Addr, Cnt, CmdStat} register sets + the control
// word's stateful bits.
typedef struct av_psc_chan {
    uint32_t addr[2]; // 32-bit physical buffer address per set
    uint32_t cnt[2]; // byte count / residual per set
    uint8_t cs[2]; // CmdStat action bits (PSC_CS_*) per set
    uint8_t active_set; // control bit 0: which set the engine runs
    bool pause; // PAUSE latched (FROZEN reads 1 while paused)
    bool cie; // channel interrupt enable
    bool berr; // bus error latched
    bool sense_last; // last-written SENSE bit, reflected in reads (the
                     // ROM's SerialHAL compares the whole word against
                     // $C400 after a $8800 SWRESET write)
} av_psc_chan_t;

struct av_psc {
    // --- plain data (checkpointed: AV_PSC_CP_FIELDS) ---
    uint8_t via2_level; // live VIA2-window source levels
    uint8_t via2_latched; // latched VIA2-window bits (FDC, sound frame)
    uint8_t via2_ier; // VIA2-window interrupt enables
    uint8_t sint_active; // slot-int sources currently asserting (bit set = active)
    uint8_t l_level[4]; // live L3-L6 source levels
    uint8_t l_latched[4]; // latched L3-L6 bits (60 Hz)
    uint8_t l_ier[4]; // L3-L6 enables
    uint8_t berrie; // $800 bus-error interrupt enable (bit 0)
    uint8_t psctest[4]; // $400 test register latch (no known function)
    uint8_t snd[0x1C]; // $200-$21B sound-block latches ($20C reads computed)
    uint32_t phase_snap; // sndPhase as sampled by the access being served
    uint8_t phase_lane; // the lane that access reads next (see the $20C read)
    uint8_t dsp_overrun; // $21C sense-bit latch (pdspReset/pdspResetEn/pdspFrameOvr)
    av_psc_chan_t chan[AV_PSC_DMA_CHANNELS]; // the 7-channel DMA engine

    // --- pointers (not checkpointed) ---
    config_t *cfg;
    // Connections (psc.h): the live SCSI DREQ it publishes in the VIA2 IFR
    // (pulled), the channel touches ("the guest programmed the SCSI / an SCC
    // / an Ethernet channel"), the dspOverRun latch's observer (the DSP glue)
    const line_t *dreq;
    pulse_t scsi_touch;
    pulse_t scc_touch;
    pulse_t enet_touch;
    pulse_t dsp;
    dma_mem_port_t mem; // guest-physical port for DMA (dma_mem.h)
    struct object *object; // machine.psc; after the blob, never saved
    av_singer_t *sound; // its sound engine (the child `sound`), whose frames its power-on starts
};

// ============================================================
// IPL derivation
// ============================================================

static void psc_update_via2_ipl(av_psc_t *psc) {
    uint8_t ifr = (uint8_t)((psc->via2_level | psc->via2_latched) & 0x7F);
    av_update_ipl(psc->cfg, AV_IRQ_VIA2, (ifr & psc->via2_ier & 0x7F) != 0);
}

static void psc_update_level_ipl(av_psc_t *psc, int level) {
    static const int src[4] = {AV_IRQ_L3, AV_IRQ_L4, AV_IRQ_L5, AV_IRQ_L6};
    uint8_t ir = (uint8_t)((psc->l_level[level] | psc->l_latched[level]) & 0x7F);
    av_update_ipl(psc->cfg, src[level], (ir & psc->l_ier[level] & 0x7F) != 0);
}

// Recompute the VIA2 slot bit (CA1 aggregate of SInt sources) then the IPL.
static void psc_update_slot_bit(av_psc_t *psc) {
    if (psc->sint_active)
        psc->via2_level |= (1u << AV_PSC_VIA2_SLOT_CA1);
    else
        psc->via2_level &= (uint8_t) ~(1u << AV_PSC_VIA2_SLOT_CA1);
    psc_update_via2_ipl(psc);
}

// ============================================================
// Source inputs
// ============================================================

void av_psc_via2_source(av_psc_t *psc, int bit, bool active) {
    if (active)
        psc->via2_level |= (uint8_t)(1u << bit);
    else
        psc->via2_level &= (uint8_t) ~(1u << bit);
    psc_update_via2_ipl(psc);
}

void av_psc_via2_latch(av_psc_t *psc, int bit) {
    psc->via2_latched |= (uint8_t)(1u << bit);
    psc_update_via2_ipl(psc);
}

void av_psc_slot_source(av_psc_t *psc, int bit, bool active) {
    if (active)
        psc->sint_active |= (uint8_t)(1u << bit);
    else
        psc->sint_active &= (uint8_t) ~(1u << bit);
    psc_update_slot_bit(psc);
}

void av_psc_level_source(av_psc_t *psc, int level, int bit, bool active) {
    if (active)
        psc->l_level[level] |= (uint8_t)(1u << bit);
    else
        psc->l_level[level] &= (uint8_t) ~(1u << bit);
    psc_update_level_ipl(psc, level);
}

void av_psc_level_latch(av_psc_t *psc, int level, int bit) {
    psc->l_latched[level] |= (uint8_t)(1u << bit);
    psc_update_level_ipl(psc, level);
}

void av_psc_tick60(av_psc_t *psc) {
    av_psc_level_latch(psc, AV_PSC_L6, 0); // L660HZ
}

pulse_t *av_psc_dsp(av_psc_t *psc) {
    return &psc->dsp;
}

uint16_t av_psc_snd_read16(av_psc_t *psc, uint32_t off) {
    off &= 0x1F;
    if (off + 1u >= sizeof(psc->snd))
        return 0; // $21C-$21F hold no sound latches (the array is $1C bytes)
    return RD_BE16(&psc->snd[off]);
}

uint32_t av_psc_snd_read32(av_psc_t *psc, uint32_t off) {
    return ((uint32_t)av_psc_snd_read16(psc, off) << 16) | av_psc_snd_read16(psc, off + 2);
}

void av_psc_dsp_frame_overrun(av_psc_t *psc) {
    psc->dsp_overrun |= 0x04; // pdspFrameOvr, sticky until the host clears it
    av_psc_level_source(psc, AV_PSC_L5, 1, true); // FRMOVRN re-latches while set
}

// ============================================================
// VIA2 window ($50F02000: $1A00 IFR / $1C00 IER / $1E00 SInt)
// ============================================================

uint8_t av_psc_via2_read(av_psc_t *psc, uint32_t off) {
    switch (off) {
    case 0x1A00: {
        uint8_t ifr = (uint8_t)((psc->via2_level | psc->via2_latched) & 0x7F);
        if (ifr & psc->via2_ier & 0x7F)
            ifr |= 0x80; // 6522-style: bit 7 = any enabled source pending
        // Bit 0 is NOT an interrupt source on this platform: it publishes the
        // SCSI chip's live DREQ.  The SCSI Manager's HAL polls exactly this
        // address and bit (on this platform the DREQ address is $50F03A00,
        // bit 0; the SCSI *interrupt* is bit 3) and treats DREQ
        // as the success signal for a select — "the target selected OK and
        // went to the expected phase, and the chip is asking for the command
        // byte".  Without it the HAL sees no DREQ, reads the select's
        // interrupt instead, concludes the target went to an unexpected
        // phase, and retries the select forever.  It contributes to neither
        // the pending-summary bit nor the IPL.
        if (line_get(psc->dreq))
            ifr |= 1u;
        return ifr;
    }
    case 0x1C00:
        return (uint8_t)(psc->via2_ier | 0x80); // 6522-style IER readback
    case 0x1E00:
        // Slot-interrupt lines, active LOW (slots C/D/E bits 3-5, VBL bit 6).
        return (uint8_t)~psc->sint_active;
    default:
        return 0;
    }
}

void av_psc_via2_write(av_psc_t *psc, uint32_t off, uint8_t value) {
    switch (off) {
    case 0x1A00:
        // Write-1-to-clear on the latched bits; level bits re-derive.
        psc->via2_latched &= (uint8_t) ~(value & AV_PSC_VIA2_LATCH_MASK);
        psc_update_via2_ipl(psc);
        break;
    case 0x1C00:
        psc->via2_ier = via_setclr(psc->via2_ier, value, 0x7F);
        psc_update_via2_ipl(psc);
        break;
    case 0x1E00:
        // VIA2InitCyclone ORs one byte of zeros in here; no writable state.
        LOG_OBJ(psc->object, 4, "VIA2 SInt write $%02X ignored (pc=%08X)", value, cpu_get_pc(psc->cfg->cpu));
        break;
    default:
        break;
    }
}

// The window's port: reads have no side effects.
static uint8_t psc_via2_port_read(void *chip, unsigned reg, bool peek) {
    (void)peek;
    return av_psc_via2_read(chip, reg);
}
static void psc_via2_port_write(void *chip, unsigned reg, uint8_t value) {
    av_psc_via2_write(chip, reg, value);
}
const reg_port8_t av_psc_via2_port = {.read = psc_via2_port_read, .write = psc_via2_port_write};

// ============================================================
// Sound block ($200-$21F)
// ============================================================

// Free-running sndPhase: offset (frames into the 2*sndSize double buffer)
// in bits 6-21, 1/64-frame fraction in bits 0-5, derived from emulated time
// at the programmed codec rate.
uint32_t av_psc_snd_rate(av_psc_t *psc) {
    static const uint32_t rates[4] = {24000, 32000, 48000, 48000};
    return rates[(RD_BE16(psc->snd) >> 9) & 3]; // sndComCtl
}

uint32_t av_psc_snd_frames(av_psc_t *psc) {
    uint32_t n = RD_BE16(psc->snd + 0x18); // sndSize
    if (n == 0)
        n = 240;
    if (n > AV_SND_MAX_FRAMES)
        n = AV_SND_MAX_FRAMES;
    return n;
}

static uint32_t psc_snd_phase(av_psc_t *psc) {
    uint32_t rate = av_psc_snd_rate(psc);
    uint32_t wrap = 2 * av_psc_snd_frames(psc); // frames per pass: the engine's grid
    double ns = scheduler_time_ns(psc->cfg->scheduler);
    uint64_t total_64ths = (uint64_t)(ns * (double)rate * 64.0 / 1e9);
    uint32_t offset = (uint32_t)((total_64ths >> 6) % wrap);
    return ((offset & 0xFFFFu) << 6) | (uint32_t)(total_64ths & 63u);
}

// ============================================================
// DMA engine
// ============================================================

// PSC_ISR: bit (31−n) = channel n interrupting — a set's IF && IE, gated
// by the channel's CIE (BFFFO-compatible bit order).
static uint32_t psc_isr_value(av_psc_t *psc) {
    uint32_t isr = 0;
    for (int n = 0; n < AV_PSC_DMA_CHANNELS; n++) {
        av_psc_chan_t *ch = &psc->chan[n];
        // A latched bus error interrupts too, while PSC_BERRIE enables it.
        bool pending = ((ch->cs[0] & PSC_CS_IF) && (ch->cs[0] & PSC_CS_IE)) ||
                       ((ch->cs[1] & PSC_CS_IF) && (ch->cs[1] & PSC_CS_IE)) || (ch->berr && (psc->berrie & 1));
        if (pending && ch->cie)
            isr |= 1u << (31 - n);
    }
    return isr;
}

// Re-derive the L4 DMA source (bit 3) from PSC_ISR.
static void psc_update_dma_ipl(av_psc_t *psc) {
    av_psc_level_source(psc, AV_PSC_L4, 3, psc_isr_value(psc) != 0);
}

// A transfer the PSC cannot make (an address in ROM/NuBus space): latch
// the channel's bus error, stop the active set (so no pump keeps asking)
// and raise it as an interrupt condition when PSC_BERRIE allows.
static void psc_dma_bus_error(av_psc_t *psc, int n, uint32_t addr) {
    av_psc_chan_t *ch = &psc->chan[n];
    ch->berr = true;
    ch->cs[ch->active_set] &= (uint8_t)~PSC_CS_ENABLED;
    LOG_OBJ(psc->object, 1, "DMA ch%d bus error: addr $%08X >= $40000000; channel stopped", n, addr);
    psc_update_dma_ipl(psc);
}

// Terminal count on the active set: hardware clears ENABLED, sets TERMCNT
// and IF, and switches the active set to the other one.
static void psc_dma_complete(av_psc_t *psc, int n) {
    av_psc_chan_t *ch = &psc->chan[n];
    int s = ch->active_set;
    ch->cs[s] = (uint8_t)((ch->cs[s] & ~PSC_CS_ENABLED) | PSC_CS_TERMCNT | PSC_CS_IF);
    ch->active_set ^= 1;
    LOG_OBJ(psc->object, 3, "DMA ch%d set %d complete; active set -> %d", n, s, ch->active_set);
    psc_update_dma_ipl(psc);
}

pulse_t *av_psc_scsi_touch(av_psc_t *psc) {
    return &psc->scsi_touch;
}
pulse_t *av_psc_scc_touch(av_psc_t *psc) {
    return &psc->scc_touch;
}
pulse_t *av_psc_enet_touch(av_psc_t *psc) {
    return &psc->enet_touch;
}

// True for the Ethernet channels (1 ENetRd, 2 ENetWr).
static bool psc_is_enet_chan(int n) {
    return n == AV_PSC_DMA_MACE_RX || n == AV_PSC_DMA_MACE_TX;
}

// True for the SCC's channels (4 SCC A rx, 5 SCC B, 6 SCC A tx).
static bool psc_is_scc_chan(int n) {
    return n == AV_PSC_DMA_SCCA_RX || n == AV_PSC_DMA_SCCB || n == AV_PSC_DMA_SCCA_TX;
}

const line_t **av_psc_dreq(av_psc_t *psc) {
    return &psc->dreq;
}

dma_mem_port_t *av_psc_mem(av_psc_t *psc) {
    return &psc->mem;
}

bool av_psc_dma_ready(av_psc_t *psc, int chan) {
    av_psc_chan_t *ch = &psc->chan[chan];
    return !ch->pause && (ch->cs[ch->active_set] & PSC_CS_ENABLED) && ch->cnt[ch->active_set] != 0;
}

uint32_t av_psc_dma_remaining(av_psc_t *psc, int chan) {
    if (!av_psc_dma_ready(psc, chan))
        return 0;
    return psc->chan[chan].cnt[psc->chan[chan].active_set];
}

bool av_psc_dma_addr_ok(av_psc_t *psc, int chan) {
    av_psc_chan_t *ch = &psc->chan[chan];
    uint32_t addr = ch->addr[ch->active_set];
    if (!av_psc_dma_ready(psc, chan) || addr < 0x40000000u)
        return true;
    psc_dma_bus_error(psc, chan, addr);
    return false;
}

int av_psc_dma_dir(av_psc_t *psc, int chan) {
    av_psc_chan_t *ch = &psc->chan[chan];
    if (!av_psc_dma_ready(psc, chan))
        return -1;
    return (ch->cs[ch->active_set] & PSC_CS_DIR) ? 1 : 0;
}

// Common transfer core.  `to_memory` mirrors DIR (1 = device→memory).
static int psc_dma_transfer(av_psc_t *psc, int n, const uint8_t *in, uint8_t *out, int len, bool to_memory) {
    av_psc_chan_t *ch = &psc->chan[n];
    int s = ch->active_set;
    if (ch->pause || !(ch->cs[s] & PSC_CS_ENABLED))
        return 0;
    if (((ch->cs[s] & PSC_CS_DIR) != 0) != to_memory)
        return 0; // direction mismatch — the set is armed the other way
    uint32_t remain = ch->cnt[s]; // bytes (the ENetRd chain mode is av_psc_dma_chain_in)
    if (remain == 0)
        return 0;
    if (ch->addr[s] >= 0x40000000u) {
        // The PSC cannot DMA into ROM/NuBus space: a bus error instead of
        // a transfer.
        psc_dma_bus_error(psc, n, ch->addr[s]);
        return 0;
    }
    uint32_t count = (uint32_t)len < remain ? (uint32_t)len : remain;
    // One block call, not a byte loop: the port decides whether that is a
    // memcpy or the same byte loop.
    if (to_memory)
        dma_mem_write_block(&psc->mem, ch->addr[s], in, count);
    else
        dma_mem_read_block(&psc->mem, ch->addr[s], out, count);
    ch->addr[s] += count;
    ch->cnt[s] -= count;
    if (ch->cnt[s] == 0)
        psc_dma_complete(psc, n);
    return (int)count;
}

bool av_psc_dma_chain_in(av_psc_t *psc, int chan, const uint8_t *head, int head_len, const uint8_t *data, int len,
                         uint32_t stride, uint32_t data_off) {
    av_psc_chan_t *ch = &psc->chan[chan];
    int s = ch->active_set;
    if (ch->pause || !(ch->cs[s] & PSC_CS_ENABLED) || ch->cnt[s] == 0)
        return false;
    uint32_t base = ch->addr[s];
    if (base >= 0x40000000u) {
        psc_dma_bus_error(psc, chan, base); // no DMA into ROM/NuBus space, as for the byte channels
        return false;
    }
    // A frame longer than the buffer's data area is cut at its end.
    uint32_t room = stride > data_off ? stride - data_off : 0;
    uint32_t n = (uint32_t)len < room ? (uint32_t)len : room;
    dma_mem_write_block(&psc->mem, base + data_off, data, n);
    dma_mem_write_block(&psc->mem, base, head, (uint32_t)head_len);
    ch->addr[s] = base + stride;
    ch->cnt[s]--;
    ch->cs[s] |= PSC_CS_IF; // every buffer interrupts (the MACE driver's PSC interrupt handler expects it)
    LOG_OBJ(psc->object, 3, "DMA ch%d set %d: %d-byte frame into $%08X, %u buffers left", chan, s, len, base,
            ch->cnt[s]);
    if (ch->cnt[s] == 0)
        psc_dma_complete(psc, chan);
    else
        psc_update_dma_ipl(psc);
    return true;
}

int av_psc_dma_device_in(av_psc_t *psc, int chan, const uint8_t *buf, int len) {
    return psc_dma_transfer(psc, chan, buf, NULL, len, true);
}

int av_psc_dma_device_out(av_psc_t *psc, int chan, uint8_t *buf, int len) {
    return psc_dma_transfer(psc, chan, NULL, buf, len, false);
}

// --- Channel control word ($C00 + chan*$10, word; action bits in the high
// byte, kmSET in the low byte) ---

static uint8_t psc_ctrl_read(av_psc_t *psc, int n, uint32_t lane) {
    av_psc_chan_t *ch = &psc->chan[n];
    if (lane == 0) {
        // CIRQ (bit 8) = OR of both sets' IF, independent of enables.
        uint8_t hi = 0;
        if ((ch->cs[0] | ch->cs[1]) & PSC_CS_IF)
            hi |= 0x01; // CIRQ
        if (ch->pause)
            hi |= 0x04 | 0x40; // PAUSE latched + FROZEN (stops immediately)
        if (ch->cie)
            hi |= 0x10;
        if (ch->berr)
            hi |= 0x20;
        if (ch->sense_last)
            hi |= 0x80; // SENSE reads back latched
        return hi;
    }
    if (lane == 1)
        return ch->active_set; // kmSET
    return 0;
}

static void psc_ctrl_write(av_psc_t *psc, int n, uint32_t lane, uint8_t value) {
    av_psc_chan_t *ch = &psc->chan[n];
    if (lane != 0)
        return; // every writable bit lives in the high byte
    bool sense = (value & 0x80) != 0;
    uint8_t bits = (uint8_t)(value & 0x7F);
    ch->sense_last = sense;
    if (bits & 0x04) { // PAUSE
        ch->pause = sense;
        LOG_OBJ(psc->object, 3, "DMA ch%d %s", n, sense ? "pause" : "run");
    }
    if ((bits & 0x08) && sense) { // SWRESET: paused, both sets disarmed
        // The channel also starts over at set 0 with no completion pending:
        // the ROM's LocalTalk transmit (.MPP, $409850F6) writes $8800 after
        // a frame's terminal count -- which flipped the active set and set
        // IF -- and spins until the word reads exactly $C400 (SENSE, FROZEN,
        // PAUSE; no CIRQ, kmSET 0).
        const uint8_t done = PSC_CS_ENABLED | PSC_CS_IF | PSC_CS_TERMCNT;
        ch->pause = true;
        ch->cs[0] &= (uint8_t)~done;
        ch->cs[1] &= (uint8_t)~done;
        ch->active_set = 0;
        LOG_OBJ(psc->object, 2, "DMA ch%d swreset", n);
    }
    if (bits & 0x10) // CIE
        ch->cie = sense;
    if ((bits & 0x20) && !sense) // BERR: writable-to-clear
        ch->berr = false;
    // DMAFLUSH (0x02) self-clears instantly — nothing is buffered here.
    psc_update_dma_ipl(psc);
}

// --- Channel register sets ($1000 + chan*$20, set 1 at +$10) ---

static uint8_t psc_set_read(av_psc_t *psc, int n, int s, uint32_t reg_off) {
    av_psc_chan_t *ch = &psc->chan[n];
    if (reg_off < 4)
        return be_lane8(ch->addr[s], reg_off);
    if (reg_off < 8)
        return be_lane8(ch->cnt[s], reg_off);
    if (reg_off == 8)
        return ch->cs[s]; // CmdStat high byte
    return 0; // CmdStat low byte (SETMASK — unused) + reserved
}

static void psc_set_write(av_psc_t *psc, int n, int s, uint32_t reg_off, uint8_t value) {
    av_psc_chan_t *ch = &psc->chan[n];
    if (reg_off < 4) {
        be_lane8_set(&ch->addr[s], reg_off, value);
        return;
    }
    if (reg_off < 8) {
        be_lane8_set(&ch->cnt[s], reg_off & 3, value);
        return;
    }
    if (reg_off == 8) {
        // Sense-bit write on the CmdStat action bits.
        bool sense = (value & 0x80) != 0;
        uint8_t bits = (uint8_t)(value & (PSC_CS_IF | PSC_CS_DIR | PSC_CS_TERMCNT | PSC_CS_ENABLED | PSC_CS_IE));
        if (sense)
            ch->cs[s] |= bits;
        else
            ch->cs[s] &= (uint8_t)~bits;
        psc_update_dma_ipl(psc);
        return;
    }
}

// ============================================================
// UTSC ($300 lo / $304 hi; ~1 MHz monotonic)
// ============================================================

static uint64_t psc_utsc(config_t *cfg) {
    return (uint64_t)(scheduler_time_ns(cfg->scheduler) / 1000.0) & 0xFFFFFFFFFFFFull;
}

// ============================================================
// PSC register block ($50F31000-$50F32FFF)
// ============================================================

uint8_t av_psc_reg_read(av_psc_t *psc, uint32_t off, bool peek) {
    config_t *cfg = psc->cfg;

    // Level 3-6 interrupt register pairs ($130..$164, byte-wide).
    if (off >= 0x130 && off <= 0x167) {
        int level = (int)((off - 0x130) >> 4); // $130 L3, $140 L4, ...
        uint32_t reg = off & 0xF;
        if (level > 3)
            return 0;
        if (reg == 0) { // IR
            uint8_t ir = (uint8_t)((psc->l_level[level] | psc->l_latched[level]) & 0x7F);
            // Bit 7 here is the OR of all pending on this level, UNGATED by
            // the IER -- unlike the chip's own VIA2 window above ($1A00),
            // which gates it 6522-style.  The asymmetry may well be right for
            // the level banks, but nothing cites a source for it and no
            // developer note we hold describes the L3-L6 register semantics,
            // so it is left as found rather than made to match on a guess.
            // The 840AV/660AV developer note's PSC section would settle it.
            if (ir)
                ir |= 0x80;
            return ir;
        }
        if (reg == 4) // IER
            // Bit 7 reads back as 1, matching the VIA2 window's IER above and
            // the 6522 convention the same file adopts two hundred lines
            // earlier.  This returned the raw l_ier with no justification, so
            // a guest reading back a level IER to preserve bits saw a
            // different shape from the VIA2 IER on the same chip.
            return (uint8_t)(psc->l_ier[level] | 0x80);
        return 0;
    }

    // Channel control words ($C00 + chan*$10, word).
    if (off >= 0xC00 && off < 0xC00 + 0x10 * AV_PSC_DMA_CHANNELS) {
        int n = (int)((off - 0xC00) >> 4);
        uint32_t sub = off & 0xF;
        return sub < 2 ? psc_ctrl_read(psc, n, sub) : 0;
    }

    // Channel register sets ($1000 + chan*$20; set 1 at +$10).
    if (off >= 0x1000 && off < 0x1000 + 0x20 * AV_PSC_DMA_CHANNELS) {
        int n = (int)((off - 0x1000) >> 5);
        int s = (int)((off >> 4) & 1);
        return psc_set_read(psc, n, s, off & 0xF);
    }

    switch (off & ~3u) {
    case 0x208: // singerStat — board straps + valid-data presentation
        return be_lane8(AV_SINGER_STAT, off);
    case 0x200: // sndComCtl (word) + neighbours — latches
    case 0x204:
    case 0x210:
    case 0x214:
    case 0x218:
        return psc->snd[off & 0x1F];
    case 0x20C: { // sndPhase — computed free-runner
        // A word or long read reaches us as byte reads with bus time passing
        // between them, where the real bus moves the register in one cycle.
        // The lanes of one access are served from one sample: sampling each
        // lane afresh tore the value whenever the offset carried between
        // lanes -- at 1023 -> 1024 the long read returned $00000000 -- and
        // the boot chime, which spins until the offset reads 0 and then
        // chains the next double buffer, chained twice in that pass and
        // skipped a buffer of the chime.
        uint32_t lane = off & 3;
        if (peek) // an inspection samples afresh and leaves the guest's latch alone
            return be_lane8(psc_snd_phase(psc), off);
        if (lane == 0 || psc->phase_lane != lane)
            psc->phase_snap = psc_snd_phase(psc);
        psc->phase_lane = (uint8_t)(lane + 1);
        return be_lane8(psc->phase_snap, off);
    }
    case 0x21C: // dspOverRun on lane 0; lanes 1-3 latch nothing (writes drop)
        return (off & 3) == 0 ? psc->dsp_overrun : 0;
    case 0x300: // UTSC least-significant longword
        return be_lane8((uint32_t)psc_utsc(cfg), off);
    case 0x304: // UTSC most-significant (16 valid bits)
        return be_lane8((uint32_t)(psc_utsc(cfg) >> 32), off);
    case 0x400:
        return psc->psctest[off & 3];
    case 0x800:
        return (off & 3) == 0 ? psc->berrie : 0;
    case 0x804:
        return be_lane8(psc_isr_value(psc), off); // PSC_ISR
    default:
        return 0;
    }
}

// The guest touched channel `n`'s registers: wake whatever sits on it.
static void psc_chan_touched(av_psc_t *psc, int n) {
    if (n == AV_PSC_DMA_SCSI)
        pulse_fire(&psc->scsi_touch, (uint32_t)n);
    if (psc_is_scc_chan(n))
        pulse_fire(&psc->scc_touch, (uint32_t)n);
    if (psc_is_enet_chan(n))
        pulse_fire(&psc->enet_touch, (uint32_t)n);
}

void av_psc_reg_write(av_psc_t *psc, uint32_t off, uint8_t value) {
    config_t *cfg = psc->cfg;

    if (off >= 0x130 && off <= 0x167) {
        int level = (int)((off - 0x130) >> 4);
        uint32_t reg = off & 0xF;
        if (level > 3)
            return;
        if (reg == 0) {
            // IR write-back-to-clear (latched bits only).
            psc->l_latched[level] &= (uint8_t) ~(value & 0x7F);
            psc_update_level_ipl(psc, level);
        } else if (reg == 4) {
            // Sense-bit enable write.
            psc->l_ier[level] = via_setclr(psc->l_ier[level], value, 0x7F);
            psc_update_level_ipl(psc, level);
        }
        return;
    }

    // Channel control words + register sets.
    //
    // A write to the SCSI channel's own registers wakes its pump: the pump stops
    // re-arming when the channel goes idle, so something has to start it again,
    // and the guest programming the channel is that something.  Both blocks
    // below are hooked rather than just the enable bit -- see the arm function
    // in av.c for why the last write is the wrong one to wait for.
    //
    // Through a hook, not a call: this file is built and unit tested on its own
    // (tests/unit/suites/psc), and knows nothing about what sits on the far end
    // of a DMA channel.
    if (off >= 0xC00 && off < 0xC00 + 0x10 * AV_PSC_DMA_CHANNELS) {
        int n = (int)((off - 0xC00) >> 4);
        uint32_t sub = off & 0xF;
        if (sub < 2)
            psc_ctrl_write(psc, n, sub, value);
        psc_chan_touched(psc, n);
        return;
    }
    if (off >= 0x1000 && off < 0x1000 + 0x20 * AV_PSC_DMA_CHANNELS) {
        int n = (int)((off - 0x1000) >> 5);
        int s = (int)((off >> 4) & 1);
        psc_set_write(psc, n, s, off & 0xF, value);
        psc_chan_touched(psc, n);
        return;
    }

    switch (off & ~3u) {
    case 0x200: {
        uint32_t rate = av_psc_snd_rate(psc);
        psc->snd[off & 0x1F] = value;
        if ((off & 3) == 1) // second lane of the sndComCtl word landed
            LOG_OBJ(psc->object, 2, "sndComCtl = $%04X (pc=%08X)", av_psc_snd_read16(psc, 0), cpu_get_pc(cfg->cpu));
        if (rate != av_psc_snd_rate(psc) && psc->sound)
            av_singer_cadence_changed(psc->sound); // the frame grid moved
        return;
    }
    case 0x218: {
        uint32_t frames = av_psc_snd_frames(psc);
        psc->snd[off & 0x1F] = value;
        if (frames != av_psc_snd_frames(psc) && psc->sound)
            av_singer_cadence_changed(psc->sound); // the frame grid moved
        return;
    }
    case 0x204:
    case 0x208:
    case 0x20C: // sndPhase is read-only; latch the bytes anyway (harmless)
    case 0x210:
    case 0x214:
        psc->snd[off & 0x1F] = value;
        return;
    case 0x21C:
        if ((off & 3) == 0) {
            // dspOverRun: sense-bit convention on bits 0-2.
            psc->dsp_overrun = via_setclr(psc->dsp_overrun, value, 0x07);
            LOG_OBJ(psc->object, 4, "dspOverRun write $%02X -> $%02X (pc=%08X)", value, psc->dsp_overrun,
                    cpu_get_pc(cfg->cpu));
            // FRMOVRN (L5 bit 1) is a level view of the sticky bit: it
            // re-latches until the host clears pdspFrameOvr itself.
            av_psc_level_source(psc, AV_PSC_L5, 1, (psc->dsp_overrun & 0x04) != 0);
            pulse_fire(&psc->dsp, (uint32_t)psc->dsp_overrun | ((uint32_t)value << 8));
        }
        return;
    case 0x400:
        psc->psctest[off & 3] = value;
        return;
    case 0x800:
        if ((off & 3) == 0) {
            psc->berrie = (uint8_t)(value & 1);
            psc_update_dma_ipl(psc); // a latched bus error interrupts once enabled
        }
        return;
    default:
        LOG_OBJ(psc->object, 1, "PSC write $%04X = $%02X ignored (pc=%08X)", off, value, cpu_get_pc(cfg->cpu));
        return;
    }
}

// The block's port.  A read of sndPhase samples the phase for the lanes of
// its access; an inspection reads the phase without touching that sample.
static uint8_t psc_reg_port_read(void *chip, unsigned reg, bool peek) {
    return av_psc_reg_read(chip, reg, peek);
}
static void psc_reg_port_write(void *chip, unsigned reg, uint8_t value) {
    av_psc_reg_write(chip, reg, value);
}
const reg_port8_t av_psc_reg_port = {.read = psc_reg_port_read, .write = psc_reg_port_write};

// === Object node: machine.psc ===============================================
//
// On the AV machines the PSC is both the VIA2 replacement and the level
// controller for IPL 3-6, so one node has to show two register families.
// The generic four describe the VIA2 window (the thing that behaves like
// every other controller's IFR/IER pair); `levels` carries the L3-L6 file,
// which is where an AV interrupt storm is actually diagnosed.

static uint32_t psc_obj_pending(void *ctx) {
    const av_psc_t *psc = (const av_psc_t *)ctx;
    return (uint32_t)((psc->via2_level | psc->via2_latched) & 0x7Fu);
}
static uint32_t psc_obj_enabled(void *ctx) {
    return ((const av_psc_t *)ctx)->via2_ier & 0x7Fu;
}

// The highest CPU level the PSC is asserting across all of its files:
// VIA2 is IPL 2, and the four level registers are IPL 3-6.
static int psc_obj_ipl(void *ctx) {
    const av_psc_t *psc = (const av_psc_t *)ctx;
    for (int i = 3; i >= 0; i--) {
        uint8_t ir = (uint8_t)((psc->l_level[i] | psc->l_latched[i]) & 0x7Fu);
        if (ir & psc->l_ier[i] & 0x7Fu)
            return AV_PSC_L3 + i + 3;
    }
    return (psc_obj_pending(ctx) & psc_obj_enabled(ctx)) ? 2 : 0;
}

static int psc_obj_level_count(void *ctx) {
    (void)ctx;
    return 4; // L3..L6
}
// Sources that survive masking on that level register, not merely pending:
// the L-file IERs are the half of the AV picture that VIA2's IER does not
// cover.
static uint32_t psc_obj_level(void *ctx, int index) {
    const av_psc_t *psc = (const av_psc_t *)ctx;
    uint8_t ir = (uint8_t)((psc->l_level[index] | psc->l_latched[index]) & 0x7Fu);
    return (uint32_t)(ir & psc->l_ier[index] & 0x7Fu);
}

static const irq_controller_ops_t psc_irq_ops = {
    .chip = "PSC",
    .pending = psc_obj_pending,
    .enabled = psc_obj_enabled,
    .ipl = psc_obj_ipl,
    .level_count = psc_obj_level_count,
    .level = psc_obj_level,
    .level_base = 3,
};

// The raw L3-L6 file, unmasked, so `level_ier` and `levels` together say
// whether a source is quiet or merely masked.
static DEF_GETTER(psc_attr_level_pending) {
    const av_psc_t *psc = (const av_psc_t *)object_data(self);
    value_t *items = (value_t *)calloc(4, sizeof(value_t));
    if (!items)
        return val_err("psc.level_pending: out of memory");
    for (int i = 0; i < 4; i++) {
        value_t v = val_uint(1, (uint8_t)((psc->l_level[i] | psc->l_latched[i]) & 0x7Fu));
        v.flags |= VFLAG_HEX;
        items[i] = v;
    }
    return val_list(items, 4);
}

static DEF_GETTER(psc_attr_level_ier) {
    const av_psc_t *psc = (const av_psc_t *)object_data(self);
    value_t *items = (value_t *)calloc(4, sizeof(value_t));
    if (!items)
        return val_err("psc.level_ier: out of memory");
    for (int i = 0; i < 4; i++) {
        value_t v = val_uint(1, psc->l_ier[i] & 0x7Fu);
        v.flags |= VFLAG_HEX;
        items[i] = v;
    }
    return val_list(items, 4);
}

static DEF_GETTER(psc_attr_sint_active) {
    value_t v = val_uint(1, ((const av_psc_t *)object_data(self))->sint_active);
    v.flags |= VFLAG_HEX;
    return v;
}

static const member_t psc_members[] = {
    IRQ_CONTROLLER_MEMBERS(&psc_irq_ops){
                                         .kind = MK_ATTR,
                                         .name = "level_pending",
                                         .doc = "L3-L6 source registers, unmasked, index 0 = L3",
                                         .attr = {.type = VK_LIST, .presentation_flags = VFLAG_VOLATILE, .get = psc_attr_level_pending, .set = NULL}},
    {.kind = MK_ATTR,
                                         .name = "level_ier",
                                         .doc = "L3-L6 enable registers, index 0 = L3",
                                         .attr = {.type = VK_LIST, .get = psc_attr_level_ier, .set = NULL}                                          },
    {.kind = MK_ATTR,
                                         .name = "sint_active",
                                         .doc = "SInt slot sources currently asserting (aggregated onto VIA2 CA1)",
                                         .attr =
         {.type = VK_UINT, .presentation_flags = VFLAG_HEX | VFLAG_VOLATILE, .get = psc_attr_sint_active, .set = NULL}                              },
};

// The PSC's block: interrupt state and the seven DMA channels.
static void psc_life_save(void *self, checkpoint_t *cp) {
    av_psc_checkpoint(self, cp);
}
static void psc_life_load(void *self, checkpoint_t *cp) {
    av_psc_load(self, cp);
}
// Power-on: its sound engine's frame clock runs (a power cycle leaves it
// where it is).
static void psc_life_power_on(void *self) {
    av_singer_start_frames(((av_psc_t *)self)->sound);
}
// /RESET (and a power cycle, which runs the reset net after power-on): the
// interrupt enable and latch files, the seven DMA channels, the $200 sound
// block (sndComCtl's output/input/frame-interrupt enables with it), the
// bus-error enable and the dspOverRun latch go back to zero.  The live
// source levels belong to the devices that drive them and stay as they are.
static void psc_life_reset(void *self) {
    av_psc_t *psc = self;
    psc->via2_latched = 0;
    psc->via2_ier = 0;
    memset(psc->l_latched, 0, sizeof(psc->l_latched));
    memset(psc->l_ier, 0, sizeof(psc->l_ier));
    psc->berrie = 0;
    memset(psc->psctest, 0, sizeof(psc->psctest));
    memset(psc->snd, 0, sizeof(psc->snd));
    psc->phase_snap = 0;
    psc->phase_lane = 0;
    psc->dsp_overrun = 0;
    memset(psc->chan, 0, sizeof(psc->chan));
    psc_update_via2_ipl(psc);
    for (int level = 0; level < 4; level++)
        psc_update_level_ipl(psc, level);
}
static bool psc_life_check(const void *params, checkpoint_t *cp, const char *path, check_facts_t *facts);
static const object_life_t psc_life = {.save = psc_life_save,
                                       .load = psc_life_load,
                                       .check = psc_life_check,
                                       .power_on = psc_life_power_on,
                                       .reset = psc_life_reset};

// Built by the engine (machine_build.h): the PSC with its sound engine, the
// Singer codec's frame engine, as its child `sound`.  Its DMA reaches guest
// memory through the shared physical-memory pair.
static void psc_build_children(const void *params, struct object_emit *e) {
    (void)params;
    object_emit_with(e, "sound", sound_class_named("psc_sound"), &av_singer_build_ops, 0, NULL);
}
static void *psc_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    av_psc_t *psc = av_psc_init(cfg);
    if (psc)
        *av_psc_mem(psc) = dma_mem_port_physical;
    return psc;
}
// The sound engine plays the PSC's sound registers.
static void psc_build_connect(struct object *self, config_t *cfg) {
    av_psc_t *psc = machine_built_state(cfg, self);
    psc->sound = machine_built_child(cfg, self, "sound");
    av_singer_set_psc(psc->sound, psc);
}
static void psc_build_destroy(void *state, config_t *cfg) {
    (void)cfg;
    av_psc_delete(state);
}
static const object_build_ops_t psc_build = {.children = psc_build_children,
                                             .construct = psc_build_construct,
                                             .connect = psc_build_connect,
                                             .destroy = psc_build_destroy};

const class_desc_t av_psc_class = {
    .build = &psc_build,
    .life = &psc_life,
    .name = "psc",
    .doc = "PSC, the Quadra AV DMA and interrupt controller: interrupt state",
    .members = psc_members,
    .n_members = sizeof(psc_members) / sizeof(psc_members[0]),
};

// One DMA channel's registers and control state, for both directions.
#define AV_PSC_CHAN_CP_FIELDS(OP, cp, ch)                                                                              \
    CP_ARRAY(OP, cp, (ch)->addr);                                                                                      \
    CP_ARRAY(OP, cp, (ch)->cnt);                                                                                       \
    CP_ARRAY(OP, cp, (ch)->cs);                                                                                        \
    CP_FIELD(OP, cp, (ch)->active_set);                                                                                \
    CP_FIELD(OP, cp, (ch)->pause);                                                                                     \
    CP_FIELD(OP, cp, (ch)->cie);                                                                                       \
    CP_FIELD(OP, cp, (ch)->berr);                                                                                      \
    CP_FIELD(OP, cp, (ch)->sense_last)

// The PSC's checkpointed state (checkpoint.h, "Field lists"): the interrupt
// files, the sound/DSP latches and the seven DMA channels.
#define AV_PSC_CP_FIELDS(OP, cp, psc)                                                                                  \
    CP_FIELD(OP, cp, (psc)->via2_level);                                                                               \
    CP_FIELD(OP, cp, (psc)->via2_latched);                                                                             \
    CP_FIELD(OP, cp, (psc)->via2_ier);                                                                                 \
    CP_FIELD(OP, cp, (psc)->sint_active);                                                                              \
    CP_ARRAY(OP, cp, (psc)->l_level);                                                                                  \
    CP_ARRAY(OP, cp, (psc)->l_latched);                                                                                \
    CP_ARRAY(OP, cp, (psc)->l_ier);                                                                                    \
    CP_FIELD(OP, cp, (psc)->berrie);                                                                                   \
    CP_ARRAY(OP, cp, (psc)->psctest);                                                                                  \
    CP_ARRAY(OP, cp, (psc)->snd);                                                                                      \
    CP_FIELD(OP, cp, (psc)->phase_snap);                                                                               \
    CP_FIELD(OP, cp, (psc)->phase_lane);                                                                               \
    CP_FIELD(OP, cp, (psc)->dsp_overrun);                                                                              \
    for (int n_ = 0; n_ < AV_PSC_DMA_CHANNELS; n_++) {                                                                 \
        AV_PSC_CHAN_CP_FIELDS(OP, cp, &(psc)->chan[n_]);                                                               \
    }

av_psc_t *av_psc_init(config_t *cfg) {
    av_psc_t *psc = calloc(1, sizeof(*psc));
    if (!psc)
        return NULL;
    psc->cfg = cfg;
    psc->dreq = line_input_none(); // unconnected until the board connects it
    psc->object = object_attach_new(machine_object(), &av_psc_class, psc, "psc", NULL, OBJ_ORDER_IO_CONTROLLER);
    return psc;
}

// Load a saved PSC over one as built.
void av_psc_load(av_psc_t *psc, checkpoint_t *cp) {
    AV_PSC_CP_FIELDS(system_read_checkpoint_data, cp, psc);
    // A checkpoint is user input: a channel's active register set indexes
    // two-element arrays, so keep it in range whatever the file said.
    for (int n = 0; n < AV_PSC_DMA_CHANNELS; n++)
        psc->chan[n].active_set &= 1u;
}

// The block's record sizes, in the order AV_PSC_CP_FIELDS writes them.
#define PSC_CP_SIZE_OP(cp, p, n) (sizes[k++] = (uint64_t)(n), (void)(cp), (void)(p))
static bool psc_life_check(const void *params, checkpoint_t *cp, const char *path, check_facts_t *facts) {
    (void)params, (void)facts;
    static av_psc_t shape; // only for sizeof through the field list
    uint64_t sizes[128];
    int k = 0;
    AV_PSC_CP_FIELDS(PSC_CP_SIZE_OP, cp, &shape);
    return checkpoint_check_record_sizes(cp, path, sizes, k);
}

void av_psc_delete(av_psc_t *psc) {
    if (psc)
        object_destroy(&psc->object);
    free(psc);
}

void av_psc_checkpoint(av_psc_t *psc, checkpoint_t *cp) {
    if (!psc || !cp)
        return;
    AV_PSC_CP_FIELDS(system_write_checkpoint_data, cp, psc);
}
