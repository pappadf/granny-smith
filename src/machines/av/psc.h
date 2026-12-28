// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// psc.h
// The PSC (Peripheral Subsystem Controller, 343S1100) — the heart of the AV
// platform: system interrupt controller (the pseudo-VIA2 window + the level
// 3-6 interrupt register pairs), the 7-channel DMA engine, the Singer sound
// engine's register block (modelled as the mandatory free-running `sndPhase`
// counter plus latches), the UTSC time-stamp counter, and the DSP reset
// latch.  Contract: docs/internals/machines/av/psc.md (and docs/internals/machines/av/singer.md
// for the sound engine).
//
// The VIA1 function the PSC also implements is NOT here — it is the generic
// 6522 model (src/core/peripherals/via.c) mapped at island offset 0.

#ifndef GS_MACHINES_AV_PSC_H
#define GS_MACHINES_AV_PSC_H

#include "checkpoint.h"
#include "dma_mem.h"
#include "line.h"
#include "reg_port.h"
#include "system_internal.h"

#include <stdbool.h>
#include <stdint.h>

struct av_psc;
typedef struct av_psc av_psc_t;

// PSC-VIA2 window IFR bit assignments (VIA-style layout).
#define AV_PSC_VIA2_SCSI_CA2 0 // SCSI IRQ mirror (level)
#define AV_PSC_VIA2_SLOT_CA1 1 // any slot/VBL source in SInt (level)
#define AV_PSC_VIA2_MUNI_SR  2 // MUNI (never asserted here)
#define AV_PSC_VIA2_SCSI_CB2 3 // SCSI IRQ (level)
#define AV_PSC_VIA2_FDC      5 // New Age INT (level: the chip drops it, never the IFR)
#define AV_PSC_VIA2_SNDFRM   6 // sound frame (latched)

// SInt slot-interrupt sources (active level tracked internally; the register
// reads active-LOW).  Slots C/D/E on bits 3-5, on-board VBL on bit 6.
#define AV_PSC_SINT_VBL 6

// Level-register indices for av_psc_level_* (0 → IPL 3 … 3 → IPL 6).
#define AV_PSC_L3 0
#define AV_PSC_L4 1
#define AV_PSC_L5 2
#define AV_PSC_L6 3

// The PSC's interrupt outputs (av_psc_ipl): its VIA2 window, then the four
// level registers.  Each is driven on every re-derivation (line_drive), and
// the board routes it to its CPU level (av.c).
#define AV_PSC_IPL_VIA2  0
#define AV_PSC_IPL_LEVEL 1 // + AV_PSC_L3..L6
#define AV_PSC_IPL_LINES 5

// === Lifecycle ==============================================================

struct object; // `node`: the one the build engine made, or NULL (object_claim)
av_psc_t *av_psc_init(struct object *node, config_t *cfg);

// The PSC as the build engine makes it (machine_build.h), with the Singer
// sound engine as its child `sound`; the board places it at machine.board.psc.
struct class_desc;
extern const struct class_desc av_psc_class;
// Load a saved PSC over one as built (av_psc_checkpoint's block).
void av_psc_load(av_psc_t *psc, checkpoint_t *cp);
void av_psc_delete(av_psc_t *psc);
void av_psc_checkpoint(av_psc_t *psc, checkpoint_t *cp);

// === Register ports (the board's island rows, board_io.h) ======================

// The 3-register VIA2 window at island $02000 ($1A00 IFR / $1C00 IER /
// $1E00 SInt), `off` its window offset.
uint8_t av_psc_via2_read(av_psc_t *psc, uint32_t off);
void av_psc_via2_write(av_psc_t *psc, uint32_t off, uint8_t value);

// The PSC register block at island $31000-$32FFF (level regs, UTSC, ISR,
// sound block, DMA control + register sets), `off` its window offset.
uint8_t av_psc_reg_read(av_psc_t *psc, uint32_t off, bool peek); // peek: an inspection, no side effect
void av_psc_reg_write(av_psc_t *psc, uint32_t off, uint8_t value);

// The two as register ports, the register the window offset (reg_port.h).
extern const reg_port8_t av_psc_via2_port;
extern const reg_port8_t av_psc_reg_port;

// === Interrupt sources ======================================================

// The interrupt output `n` (AV_PSC_IPL_*).
line_t *av_psc_ipl(av_psc_t *psc, int n);

// The SCSI chip's live DREQ, surfaced in PSC-VIA2 IFR bit 0: the slot for
// its line (scsi_53c96_dreq_line); unconnected, it reads low.
const line_t **av_psc_dreq(av_psc_t *psc);

// Fired when the guest touches the SCSI DMA channel's registers, so the
// machine can wake its bus-master pump (av.c); the word is the channel.  A
// pulse rather than a direct call because the dependency only runs one way:
// psc.c is built and unit tested on its own, and knows nothing about what is
// on the other end of a channel.
pulse_t *av_psc_scsi_touch(av_psc_t *psc);
// The same for the three SCC channels (SCC A rx, SCC B, SCC A tx): their
// transmit engine lives with the SCC in av.c.
pulse_t *av_psc_scc_touch(av_psc_t *psc);
// The same for the two Ethernet channels (ENetRd 1, ENetWr 2): their pump
// lives with the MACE in enet.c.
pulse_t *av_psc_enet_touch(av_psc_t *psc);

// Drive a level-sensitive VIA2-window source (SCSI interrupt, bit 3).
void av_psc_via2_source(av_psc_t *psc, int bit, bool active);

// Latch a pulse VIA2-window source (the sound frame, bit 6); cleared
// by the guest's write-1-to-clear on the IFR.
void av_psc_via2_latch(av_psc_t *psc, int bit);

// Drive a slot-interrupt source in SInt (VBL bit 6; active = asserting).
void av_psc_slot_source(av_psc_t *psc, int bit, bool active);

// Drive a level-sensitive source on one of the L3-L6 registers
// (level = AV_PSC_L3.., bit 0-6).  MACE→L3 b0, SCC A/B→L4 b1/b2, …
void av_psc_level_source(av_psc_t *psc, int level, int bit, bool active);

// Latch a pulse source on L3-L6 (60.15 Hz → L6 b0); cleared by IR write.
void av_psc_level_latch(av_psc_t *psc, int level, int bit);

// The 60.15 Hz tick (from the board's frame tick, av_vbl).
void av_psc_tick60(av_psc_t *psc);

// === DSP + Singer wiring ====================================================

// Fired on dspOverRun ($21C) writes (the DSP glue's reset lifecycle: bit 0
// pdspReset, bit 1 pdspResetEn, bit 2 pdspFrameOvr).  The word's low byte
// is the latch after the write, its next the raw sense-byte written — the
// glue needs the written value because the power-on release is a bit-0
// CLEAR write with the latch already reading 0 (hardware reset held the
// chip until then).
pulse_t *av_psc_dsp(av_psc_t *psc);

// Sound-block latch readback for the Singer engine (big-endian lanes of
// the $200-$21B byte latches; `off` is the block offset, e.g. 0x00 for
// sndComCtl, 0x14 for sndOutBase).
uint16_t av_psc_snd_read16(av_psc_t *psc, uint32_t off);
uint32_t av_psc_snd_read32(av_psc_t *psc, uint32_t off);

// The Singer cadence, one accessor for the play position (sndPhase) and the
// frame engine alike: the codec rate from sndComCtl bits 9-10 (24/32/48 kHz;
// 3 reserved reads 48), and the half-buffer size in sample frames from
// sndSize (0 = the 240-frame power-on cadence, clamped at AV_SND_MAX_FRAMES).
#define AV_SND_MAX_FRAMES 0x4000u
uint32_t av_psc_snd_rate(av_psc_t *psc);
uint32_t av_psc_snd_frames(av_psc_t *psc);

// Frame overrun from the Singer engine: sets the sticky pdspFrameOvr bit
// and asserts L5 bit 1 as a level (it re-latches until the host clears
// the $21C bit).
void av_psc_dsp_frame_overrun(av_psc_t *psc);

// === DMA engine =============================================================

// Channel assignments.
#define AV_PSC_DMA_SCSI     0
#define AV_PSC_DMA_MACE_RX  1
#define AV_PSC_DMA_MACE_TX  2
#define AV_PSC_DMA_FDC      3
#define AV_PSC_DMA_SCCA_RX  4
#define AV_PSC_DMA_SCCB     5
#define AV_PSC_DMA_SCCA_TX  6
#define AV_PSC_DMA_CHANNELS 7

// The guest-physical port the engine transfers through -- the shared
// dma_mem_port_t (the CPU MMU is deliberately not in the path; unit tests
// install an array-backed port instead): the slot, assigned whole.
dma_mem_port_t *av_psc_mem(av_psc_t *psc);

// Device-side DMA ports: move up to `len` bytes between the channel's
// ACTIVE register set and the device.  `device_in` is device→memory (needs
// DIR = 1), `device_out` is memory→device (DIR = 0).  Honors ENABLED /
// PAUSE / the ≥$40000000 restriction; decrements Cnt; on terminal count
// performs the completion dance (ENABLED clears, TERMCNT + IF set, active
// set flips, PSC_ISR/L4 update).  Returns the byte count actually moved.
int av_psc_dma_device_in(av_psc_t *psc, int chan, const uint8_t *buf, int len);
int av_psc_dma_device_out(av_psc_t *psc, int chan, uint8_t *buf, int len);

// True when the channel's active set is armed and running (a device pump
// uses this to know whether to bother polling its DREQ).
bool av_psc_dma_ready(av_psc_t *psc, int chan);

// Bytes left on the channel's active set, or 0 when it is not armed and
// running.  A device that must see terminal count (the New Age FDC's TC
// pin) reads this before moving a byte: a transfer of the set's last byte
// is the one the PSC terminates the count on.
uint32_t av_psc_dma_remaining(av_psc_t *psc, int chan);

// Whether the channel's active set may be transferred to/from: false (and
// the channel's bus error raised, the channel stopped) when its address is
// in ROM/NuBus space.  A device asks before it takes a byte or a frame out
// of its own FIFO, so a refused transfer loses nothing.
bool av_psc_dma_addr_ok(av_psc_t *psc, int chan);

// Chain mode, the receive model of the Ethernet read channel (ENetRd, 1):
// the active set's Addr is the physical base of a chain of `stride`-byte
// buffers and its Cnt the number of buffers left, not bytes.  One received
// frame fills one buffer: `head` (the status block) at the buffer's start,
// the frame's `len` bytes from `data_off`; then Addr steps to the next
// buffer, Cnt drops by one and IF is set -- per frame, not only at terminal
// count.  The buffer that takes Cnt to 0 is the set's terminal count (the
// usual completion dance: ENABLED clears, TERMCNT, the active set flips).
// The channel's direction is fixed: the driver never sets DIR on it.  True
// when the frame was deposited; false (nothing changed) when the active set
// is not armed and running.
bool av_psc_dma_chain_in(av_psc_t *psc, int chan, const uint8_t *head, int head_len, const uint8_t *data, int len,
                         uint32_t stride, uint32_t data_off);

// Armed direction of the channel's active set: 1 = device→memory (DIR
// set), 0 = memory→device, a negative errno = not armed/paused.  A device pump reads
// this before touching its FIFO so probing has no side effects.
int av_psc_dma_dir(av_psc_t *psc, int chan);

#endif // GS_MACHINES_AV_PSC_H
