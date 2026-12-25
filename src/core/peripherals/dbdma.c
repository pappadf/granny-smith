// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// dbdma.c
// The DBDMA engine (see dbdma.h for the source-of-truth discussion).
//
// Programming model implemented here, in one paragraph: a channel is
// started by writing the physical address of a 16-byte-aligned command
// list to commandPtrLo and setting RUN through the control register's
// mask/value convention; the engine then fetches 16-byte little-endian
// descriptors from guest memory and executes them — data moves between
// descriptor-addressed memory and the attached device port, quad
// stores/loads touch memory directly, NOP carries the branch/interrupt
// modifiers, STOP parks the channel on the STOP descriptor itself (so a
// driver can overwrite it and WAKE the channel — the audio-ring idiom).
// Status changes are synchronous with the control write: the canonical
// stop (`clear RUN|FLUSH, poll ACTIVE|FLUSH`) and reset (`clear
// everything, poll RUN`) loops terminate on the guest's next read.
//
// Descriptor field layout (little-endian; Linux `struct dbdma_cmd`):
//   +$0  reqCount (15:0), w (17:16), b (19:18), i (21:20), key (26:24),
//        cmd (31:28)
//   +$4  physical data address
//   +$8  cmdDep — branch target (data commands, NOP) or quad data
//   +$C  resCount (15:0), xferStatus (31:16)
// Commands: 0/1 OUTPUT_MORE/LAST, 2/3 INPUT_MORE/LAST, 4 STORE_QUAD,
// 5 LOAD_QUAD, 6 NOP, 7 STOP.  The i/b/w two-bit modifiers are
// NEVER/IFSET/IFCLR/ALWAYS (0/1/2/3) against the channel's condition-
// select registers: cond = ((devstat & sel.mask) == (sel.value &
// sel.mask)) with sel.mask in bits 23:16 and sel.value in bits 7:0.
// Whether shipping Grand Central implements the three select registers
// is unattested (no driver in the corpus programs them); this model
// keeps them live — power-on zero makes every condition read true, which
// is what INTR_ALWAYS/BR_ALWAYS-only drivers observe either way.
//
// Drivers commit a descriptor by writing its operation word LAST
// (Apple's MakeCCDescriptor rule); the engine honors that by never
// caching descriptors — every (re)activation refetches from cmdptr, and
// only the in-flight byte cursor survives a stall.

#include "dbdma.h"
#include "checkpoint.h"
#include "common.h"

#include "log.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

LOG_CLASS(dbdma);

// Command nibble values (descriptor word 0, bits 31:28).
#define CMD_OUTPUT_MORE 0
#define CMD_OUTPUT_LAST 1
#define CMD_INPUT_MORE  2
#define CMD_INPUT_LAST  3
#define CMD_STORE_QUAD  4
#define CMD_LOAD_QUAD   5
#define CMD_NOP         6
#define CMD_STOP        7

// i/b/w modifier values (NEVER/IFSET/IFCLR/ALWAYS).
#define COND_NEVER  0
#define COND_IFSET  1
#define COND_IFCLR  2
#define COND_ALWAYS 3

// Host-settable status bits (mask writes may CLEAR any bit, but can only
// SET these — ACTIVE/DEAD/BT are engine-owned outputs).
#define HOST_SET_BITS (DBDMA_RUN | DBDMA_PAUSE | DBDMA_FLUSH | DBDMA_WAKE | DBDMA_DEVSTAT)

// Commands executed per activation before the runaway guard trips (a
// descriptor ring with no data command and no WAIT would otherwise spin
// the host forever; no sane driver builds one).
#define RUN_BUDGET 4096

// Bytes moved per device-port call (bounds stack use; a data command
// loops until done or the port stalls).
#define PORT_CHUNK 512

// Per-channel software-visible state (plain data; checkpointed whole).
typedef struct dbdma_chan {
    uint32_t status; // RUN..BT + host-latched s-bits (live device s-bits OR in on read)
    uint32_t cmdptr; // physical address of the next (or in-flight) descriptor
    uint32_t intr_sel; // interrupt condition select (mask 23:16, value 7:0)
    uint32_t br_sel; // branch condition select
    uint32_t wait_sel; // wait condition select
    uint32_t cursor; // bytes already moved by the in-flight data command
    // The in-flight command has done its work and is held by its WAIT
    // modifier; completion processing (branch, write-back, interrupt)
    // runs once the wait condition clears.  A resumed channel must not
    // repeat the command -- a quad store to a sequence register would
    // re-issue the sequence.
    uint32_t waiting;
    // PAUSE cleared ACTIVE on a channel that was running its program:
    // clearing PAUSE (with RUN set) restores it and the program resumes
    uint32_t paused_active;
} dbdma_chan_t;

struct dbdma {
    int nchan; // live channel count (dbdma_init)
    dbdma_chan_t chan[DBDMA_MAX_CHANNELS];
    dbdma_port_t port[DBDMA_MAX_CHANNELS]; // device ports (out==in==NULL when absent)
    dma_mem_port_t mem; // guest-physical port (dma_mem.h)
    pulse_t irq; // channel completion interrupts (dbdma_irq); the word is the channel
    // run_channel is executing channel n.  A device kick raised from inside
    // the channel's own command -- a quad store to a MESH register that
    // changes its interrupt status -- must not re-enter and re-run the
    // in-flight descriptor; the running loop re-reads the device status
    // itself.  Transient, never set across a checkpoint.
    bool running[DBDMA_MAX_CHANNELS];
};

// ============================================================
// Lifecycle
// ============================================================

dbdma_t *dbdma_init(int nchan) {
    assert(nchan >= 1 && nchan <= DBDMA_MAX_CHANNELS);
    dbdma_t *d = calloc(1, sizeof(*d));
    if (!d) {
        LOG(0, "Error: out of memory allocating the DBDMA engine");
        return NULL;
    }
    d->nchan = nchan;
    return d;
}

// Load a saved engine over one as built: each channel's block.
void dbdma_load(dbdma_t *d, checkpoint_t *cp) {
    for (int n = 0; n < d->nchan; n++)
        system_read_checkpoint_data(cp, &d->chan[n], sizeof(d->chan[n]));
}

void dbdma_delete(dbdma_t *d) {
    free(d);
}

void dbdma_checkpoint(dbdma_t *d, checkpoint_t *cp) {
    for (int n = 0; n < d->nchan; n++)
        system_write_checkpoint_data(cp, &d->chan[n], sizeof(d->chan[n]));
}

void dbdma_reset(dbdma_t *d) {
    // Power-on: every channel idle, all registers zero (ports and hooks
    // are wiring, not state — they survive).
    memset(d->chan, 0, sizeof(d->chan));
}

dma_mem_port_t *dbdma_mem(dbdma_t *d) {
    return &d->mem;
}

pulse_t *dbdma_irq(dbdma_t *d) {
    return &d->irq;
}

dbdma_port_t *dbdma_chan_port(dbdma_t *d, int chan) {
    assert(chan >= 0 && chan < d->nchan);
    return &d->port[chan];
}

// ============================================================
// Descriptor + status helpers
// ============================================================

// Compose a little-endian 32-bit field from raw guest bytes.
// Read the descriptor at `addr` into its four little-endian words.
static void desc_fetch(dbdma_t *d, uint32_t addr, uint32_t w[4]) {
    uint8_t raw[16];
    dma_mem_read_block(&d->mem, addr, raw, 16);
    for (int i = 0; i < 4; i++)
        w[i] = RD_LE32(raw + 4 * i);
}

// Write one little-endian 32-bit descriptor field back to guest memory.
static void desc_store32(dbdma_t *d, uint32_t addr, uint32_t value) {
    uint8_t raw[4] = {(uint8_t)value, (uint8_t)(value >> 8), (uint8_t)(value >> 16), (uint8_t)(value >> 24)};
    dma_mem_write_block(&d->mem, addr, raw, 4);
}

// The channel's live device-status byte: host-latched s-bits OR the
// device's live view.
static uint8_t devstat(dbdma_t *d, int n) {
    uint8_t s = (uint8_t)(d->chan[n].status & DBDMA_DEVSTAT);
    if (d->port[n].s_bits)
        s |= d->port[n].s_bits(d->port[n].ctx);
    return s;
}

// Evaluate one i/b/w two-bit modifier against a condition-select
// register (see the header comment for the mask/value convention).
static bool cond_eval(uint32_t modifier, uint32_t sel, uint8_t stat) {
    uint8_t mask = (uint8_t)(sel >> 16);
    uint8_t value = (uint8_t)sel;
    bool cond = (stat & mask) == (value & mask);
    switch (modifier) {
    case COND_IFSET:
        return cond;
    case COND_IFCLR:
        return !cond;
    case COND_ALWAYS:
        return true;
    default:
        return false; // COND_NEVER
    }
}

// The 16-bit status image written into xferStatus: hardware bits plus
// the live device byte (drivers test ACTIVE and BT here).
static uint16_t status16(dbdma_t *d, int n) {
    return (uint16_t)((d->chan[n].status & ~(uint32_t)DBDMA_DEVSTAT) | devstat(d, n));
}

// Write the in-flight descriptor's result field (xferStatus + resCount).
// ALWAYS called before any interrupt for the same command — drivers read
// residuals from here (the resCount-before-interrupt gotcha).
static void result_writeback(dbdma_t *d, int n, uint32_t desc_addr, uint32_t req) {
    uint32_t res = req - d->chan[n].cursor;
    desc_store32(d, desc_addr + 12, ((uint32_t)status16(d, n) << 16) | (res & 0xFFFFu));
}

// A channel executes commands only in this state.
static bool runnable(const dbdma_chan_t *c) {
    uint32_t need = DBDMA_RUN | DBDMA_ACTIVE;
    uint32_t veto = DBDMA_PAUSE | DBDMA_DEAD;
    return (c->status & (need | veto)) == need;
}

// ============================================================
// Program execution
// ============================================================

// Run channel n until it stops, stalls on the device or a WAIT, pauses,
// or exhausts the runaway budget.  Synchronous by design: control-write
// status transitions and completion interrupts all happen before the
// guest's next instruction.
static void run_channel_loop(dbdma_t *d, int n);

static void run_channel(dbdma_t *d, int n) {
    if (d->running[n])
        return;
    d->running[n] = true;
    run_channel_loop(d, n);
    d->running[n] = false;
}

static void run_channel_loop(dbdma_t *d, int n) {
    dbdma_chan_t *c = &d->chan[n];
    if (!dma_mem_port_bound(&d->mem)) {
        LOG(1, "ch%d activated with no memory hooks", n);
        return;
    }
    int budget = RUN_BUDGET;
    while (runnable(c)) {
        if (budget-- == 0) {
            LOG(1, "ch%d runaway program (no data command or WAIT in %d commands) — parking until next kick", n,
                RUN_BUDGET);
            return;
        }
        uint32_t w[4];
        desc_fetch(d, c->cmdptr, w);
        uint32_t cmd = (w[0] >> 28) & 0xFu;
        uint32_t i_mod = (w[0] >> 20) & 3u;
        uint32_t b_mod = (w[0] >> 18) & 3u;
        uint32_t w_mod = (w[0] >> 16) & 3u;
        uint32_t req = w[0] & 0xFFFFu;

        bool advance = true; // STOP parks on its own descriptor
        bool taken = false; // branch outcome -> BT + next cmdptr
        bool wrote_result = false; // data commands write result before any irq

        // A command held by its WAIT has already run: only the wait is
        // re-evaluated (below), on the device's kick or a control write.
        if (c->waiting)
            goto completion;

        switch (cmd) {
        case CMD_OUTPUT_MORE:
        case CMD_OUTPUT_LAST:
        case CMD_INPUT_MORE:
        case CMD_INPUT_LAST: {
            bool out = cmd <= CMD_OUTPUT_LAST;
            const dbdma_port_t *p = &d->port[n];
            if (!(out ? p->out != NULL : p->in != NULL)) {
                // No device behind this channel yet: stall honestly (the
                // program resumes once a device attaches the port).
                LOG(1, "ch%d %s $%04X bytes with no device port — stalling", n, out ? "OUTPUT" : "INPUT", req);
                return;
            }
            uint32_t burst_left = p->burst > 0 ? (uint32_t)p->burst : 0;
            while (c->cursor < req) {
                uint8_t buf[PORT_CHUNK];
                int want = (int)(req - c->cursor);
                if (want > PORT_CHUNK)
                    want = PORT_CHUNK;
                if (p->burst > 0 && (uint32_t)want > burst_left)
                    want = (int)burst_left; // the yield lands ON the budget
                int moved;
                if (out) {
                    dma_mem_read_block(&d->mem, w[1] + c->cursor, buf, (uint32_t)want);
                    moved = p->out(p->ctx, buf, want);
                } else {
                    moved = p->in(p->ctx, buf, want);
                    if (moved > 0)
                        dma_mem_write_block(&d->mem, w[1] + c->cursor, buf, (uint32_t)moved);
                }
                if (moved < 0)
                    moved = 0;
                c->cursor += (uint32_t)moved;
                if (moved < want) {
                    // A frame device that ended its input here completes
                    // the command short (the residual says how short).
                    if (!out && p->in_end && p->in_end(p->ctx)) {
                        LOG(3, "ch%d input ended by the device at %u/%u bytes", n, c->cursor, req);
                        break;
                    }
                    // Device stalled mid-command: cursor survives, the
                    // descriptor is refetched on the device's kick.
                    LOG(3, "ch%d stalled at %u/%u bytes", n, c->cursor, req);
                    return;
                }
                if (p->burst > 0) {
                    // Rate-limited port: yield after its burst, the same way
                    // a short return yields, so the transfer costs emulated
                    // time instead of completing inside one register store.
                    // The device's pump kicks us back.
                    burst_left -= (uint32_t)moved;
                    if (burst_left == 0 && c->cursor < req) {
                        LOG(3, "ch%d yielding at %u/%u bytes (burst %d)", n, c->cursor, req, p->burst);
                        return;
                    }
                }
            }
            if (req > 0 && c->cursor >= req) {
                // Filled exactly: a frame boundary that landed on the last
                // byte belongs to this command, not the next.
                if (!out && p->in_end)
                    (void)p->in_end(p->ctx);
            }
            if (cmd == CMD_OUTPUT_LAST && p->out_last)
                p->out_last(p->ctx);
            // The transfer is done; branch, write-back and interrupt are
            // completion processing (below, after any WAIT).
            break;
        }
        case CMD_STORE_QUAD:
        case CMD_LOAD_QUAD: {
            // Quadlet access to guest space; reqCount selects 1/2/4 bytes
            // (low bytes of cmdDep), per the published architecture.
            uint32_t len = (req == 1 || req == 2) ? req : 4;
            if (req != len)
                LOG(1, "ch%d quad with reqCount $%04X treated as 4 bytes", n, req);
            // One bus transaction of `len` bytes, not a byte stream: the
            // target is typically a device register that acts on the
            // whole quadlet (a codec command through the AWACS codec
            // control register).  cmdDep's low byte is the lowest address.
            if (cmd == CMD_STORE_QUAD) {
                uint32_t v = 0;
                for (uint32_t i = 0; i < len; i++)
                    v = (v << 8) | ((w[2] >> (8 * i)) & 0xFFu);
                dma_mem_write(&d->mem, w[1], v, len);
            } else {
                uint32_t v = dma_mem_read(&d->mem, w[1], len), q = 0;
                for (uint32_t i = 0; i < len; i++)
                    q |= ((v >> (8 * (len - 1 - i))) & 0xFFu) << (8 * i);
                desc_store32(d, c->cmdptr + 8, q); // into cmdDep
            }
            // cmdDep carries the quad, so these commands have no branch
            // target; a set b-modifier is a driver bug — log, don't jump.
            if (cond_eval(b_mod, c->br_sel, devstat(d, n)))
                LOG(1, "ch%d branch modifier on a quad command ignored", n);
            break;
        }
        case CMD_NOP:
            // NOP carries the modifiers: branch (target in cmdDep) and
            // interrupt.  BR_ALWAYS+NOP is the ring-buffer jump idiom.
            // Its branch is decided at completion (below).
            break;
        case CMD_STOP:
            // Park ON the STOP descriptor (cmdptr does not advance): the
            // driver overwrites it with a live command and sets WAKE to
            // continue — the audio-ring idiom the commit rule exists for.
            c->status &= ~(uint32_t)DBDMA_ACTIVE;
            c->cursor = 0;
            advance = false;
            LOG(3, "ch%d STOP at $%08X", n, c->cmdptr);
            break;
        default:
            // Reserved encodings 8-15: no attested semantics; a real
            // program never contains them, so treat as a dead program.
            LOG(1, "ch%d reserved command %u at $%08X — channel dead", n, cmd, c->cmdptr);
            c->status |= DBDMA_DEAD;
            c->status &= ~(uint32_t)DBDMA_ACTIVE;
            advance = false;
            break;
        }

    completion:
        // WAIT is evaluated at command completion, after the command has
        // done its work and before completion processing (CHRP I/O Device
        // Reference §15.4.5-§15.4.7): Rhapsody's MESH driver stores a
        // sequence command with w=IFSET on "sequence not done" and relies
        // on the store landing before the channel holds.  A waiting
        // channel stays ACTIVE and re-evaluates on the device's next kick
        // or a control write.  STOP and a dead channel have no completion.
        if (cmd != CMD_STOP && runnable(c)) {
            uint8_t stat = devstat(d, n);
            if (cond_eval(w_mod, c->wait_sel, stat)) {
                if (!c->waiting)
                    LOG(3, "ch%d waiting at $%08X (w=%u devstat=$%02X)", n, c->cmdptr, w_mod, stat);
                c->waiting = 1;
                return;
            }
            c->waiting = 0;
            if (cmd <= CMD_INPUT_LAST || cmd == CMD_NOP) {
                // Branch decision, then result write-back, then (below)
                // the interrupt.
                taken = cond_eval(b_mod, c->br_sel, stat);
                if (taken)
                    c->status |= DBDMA_BT;
                else
                    c->status &= ~(uint32_t)DBDMA_BT;
            }
            if (cmd <= CMD_INPUT_LAST) {
                result_writeback(d, n, c->cmdptr, req);
                wrote_result = true;
            }
        }

        uint32_t desc_addr = c->cmdptr;
        // Every completed command but STOP writes its result word, the
        // active bit set in xferStatus: the done flag drivers poll
        // (docs/reference/machines/tnt/dbdma.md §3.5).  NOP and the quad
        // commands move no data, so resCount is 0 (cursor is 0 here).
        // MacTest Pro's codec control test runs a STORE_QUAD with no
        // interrupt and polls for exactly this.
        if (!wrote_result && cmd != CMD_STOP)
            result_writeback(d, n, desc_addr, 0);
        if (advance) {
            c->cmdptr = taken ? w[2] : c->cmdptr + 16;
            c->cursor = 0;
        }
        // Interrupt AFTER write-back (and after cmdptr advance, so a
        // handler reading commandPtrLo sees the post-command position).
        if (cond_eval(i_mod, c->intr_sel, devstat(d, n))) {
            LOG(3, "ch%d interrupt at $%08X", n, desc_addr);
            pulse_fire(&d->irq, (uint32_t)n);
        }
    }
}

// ============================================================
// Register file
// ============================================================

// Flush/stop rundown: a partial data command's residual becomes guest-
// visible (MESH/53C94 short transfers read resCount after stopping the
// channel).  Needs a refetch for reqCount — descriptors are never cached.
static void partial_writeback(dbdma_t *d, int n) {
    dbdma_chan_t *c = &d->chan[n];
    if (c->cursor == 0 || !dma_mem_port_bound(&d->mem))
        return;
    uint32_t w[4];
    desc_fetch(d, c->cmdptr, w);
    result_writeback(d, n, c->cmdptr, w[0] & 0xFFFFu);
}

// Flush status update: an executing INPUT command reports its progress
// even with no bytes received yet (xferStatus carries ACTIVE|FLUSH, the
// partial-status mark) — serial receive drivers flush and poll the
// descriptor's result word for it (CHRP I/O Device Reference §15.4.3).
static void flush_writeback(dbdma_t *d, int n) {
    dbdma_chan_t *c = &d->chan[n];
    if (c->cursor != 0 || !(c->status & DBDMA_ACTIVE) || !dma_mem_port_bound(&d->mem)) {
        partial_writeback(d, n);
        return;
    }
    uint32_t w[4];
    desc_fetch(d, c->cmdptr, w);
    uint32_t cmd = (w[0] >> 28) & 0xFu;
    if (cmd == CMD_INPUT_MORE || cmd == CMD_INPUT_LAST)
        result_writeback(d, n, c->cmdptr, w[0] & 0xFFFFu);
}

uint32_t dbdma_reg_read(dbdma_t *d, int chan, uint32_t offset) {
    assert(chan >= 0 && chan < d->nchan);
    dbdma_chan_t *c = &d->chan[chan];
    // The register-level trace (level 4): every read, with the status it
    // answers from — the instrument for a driver that polls something the
    // model never changes.
    LOG(4, "ch%d rd +$%02X (status $%04X cmdptr $%08X)", chan, offset & 0xFCu, status16(d, chan), c->cmdptr);
    switch (offset & 0xFCu) {
    case DBDMA_REG_CONTROL:
        // Apple's DBDMA architecture defines ChannelControl and ChannelStatus
        // as the same 16-bit field; ChannelControl merely adds the mask/value
        // write semantics on top.  It used to return 0 with a comment calling
        // it "write-only in effect" and no source, which would make a driver
        // that does read-modify-write on ChannelControl (rather than using the
        // mask/value idiom) compute from zero.  No corpus driver does, which
        // is why this was Low.
        return (uint32_t)status16(d, chan);
    case DBDMA_REG_STATUS:
        return (uint32_t)status16(d, chan);
    case DBDMA_REG_CMDPTRLO:
        return c->cmdptr; // advances as the program runs
    case DBDMA_REG_INTRSEL:
        return c->intr_sel;
    case DBDMA_REG_BRSEL:
        return c->br_sel;
    case DBDMA_REG_WAITSEL:
        return c->wait_sel;
    default:
        // commandPtrHi and the rest of the optional set: implemented as
        // read-zero on Grand Central.
        LOG(1, "ch%d read of unimplemented reg +$%02X", chan, offset);
        return 0;
    }
}

void dbdma_reg_write(dbdma_t *d, int chan, uint32_t offset, uint32_t value) {
    assert(chan >= 0 && chan < d->nchan);
    dbdma_chan_t *c = &d->chan[chan];
    LOG(4, "ch%d wr +$%02X = $%08X (status $%04X)", chan, offset & 0xFCu, value, status16(d, chan));
    switch (offset & 0xFCu) {
    case DBDMA_REG_CONTROL: {
        // Mask/value convention: only bits set in the upper half change,
        // taking the value of the corresponding lower-half bit.  Any bit
        // may be CLEARED this way (the canonical reset clears ACTIVE and
        // DEAD too); only host-owned bits may be SET.
        uint32_t mask = value >> 16;
        uint32_t set = mask & value & HOST_SET_BITS;
        uint32_t clr = mask & ~value;
        uint32_t was = c->status;
        c->status = (c->status & ~clr) | set;
        LOG(3, "ch%d control $%08X: status $%04X -> $%04X", chan, value, was, c->status);

        // RUN transitions own ACTIVE: setting RUN arms the program at
        // cmdptr; clearing RUN halts it (residual made visible first) —
        // both synchronously, so the canonical poll loops terminate.
        if ((c->status & DBDMA_RUN) && !(was & DBDMA_RUN)) {
            c->status &= ~(uint32_t)DBDMA_DEAD;
            c->status |= DBDMA_ACTIVE;
            c->cursor = 0;
            c->waiting = 0;
        } else if (!(c->status & DBDMA_RUN) && (was & DBDMA_RUN)) {
            partial_writeback(d, chan);
            c->status &= ~(DBDMA_ACTIVE | DBDMA_DEAD);
            c->cursor = 0;
            c->waiting = 0;
            if (d->port[chan].stop)
                d->port[chan].stop(d->port[chan].ctx);
        }
        // PAUSE suspends command processing at a boundary and clears ACTIVE;
        // clearing it resumes a channel PAUSE stopped (CHRP I/O Device
        // Reference 15.4.3), not one parked on a STOP.  Synchronous like the
        // RUN transitions, so the set-PAUSE-then-poll-ACTIVE loop terminates.
        if ((c->status & DBDMA_PAUSE) && !(was & DBDMA_PAUSE)) {
            c->paused_active = (c->status & DBDMA_ACTIVE) != 0;
            c->status &= ~(uint32_t)DBDMA_ACTIVE;
        } else if (!(c->status & DBDMA_PAUSE) && (was & DBDMA_PAUSE)) {
            if (c->paused_active && (c->status & DBDMA_RUN))
                c->status |= DBDMA_ACTIVE;
            c->paused_active = 0;
        }
        // WAKE restarts a channel parked by STOP (self-clearing): the
        // overwritten STOP descriptor is refetched from cmdptr.
        if (c->status & DBDMA_WAKE) {
            c->status &= ~(uint32_t)DBDMA_WAKE;
            if (c->status & DBDMA_RUN)
                c->status |= DBDMA_ACTIVE;
        }
        // FLUSH publishes an in-flight command's residual and self-clears
        // — there is no buffered data in this model, so it is complete
        // synchronously.
        if (c->status & DBDMA_FLUSH) {
            flush_writeback(d, chan);
            c->status &= ~(uint32_t)DBDMA_FLUSH;
        }
        run_channel(d, chan);
        break;
    }
    case DBDMA_REG_CMDPTRLO:
        // Loadable whenever the channel is not executing a program: before
        // RUN, or with RUN set and the channel parked on a STOP (ACTIVE
        // clear) — only a write mid-program is refused.  The architecture
        // asks for RUN clear too (CHRP I/O Device Reference §15.4.4), but
        // shipping software depends on the parked case: Mac OS 9.2.1's ATA
        // driver on Heathrow streams a long ATAPI read through a short
        // program, and to continue it — mid-transfer, so it cannot clear
        // RUN without aborting — rewrites CommandPtr on the parked channel
        // and sets RUN|WAKE, the old STOP still in place.  Refusing the
        // write woke the channel back onto that STOP and the CD boot hung
        // in the Finder's first long read.
        if (c->status & DBDMA_ACTIVE) {
            LOG(1, "ch%d cmdptr write $%08X ignored while running", chan, value);
            break;
        }
        c->cmdptr = value;
        c->cursor = 0;
        c->waiting = 0;
        break;
    case DBDMA_REG_INTRSEL:
        c->intr_sel = value & 0x00FF00FFu;
        break;
    case DBDMA_REG_BRSEL:
        c->br_sel = value & 0x00FF00FFu;
        break;
    case DBDMA_REG_WAITSEL:
        c->wait_sel = value & 0x00FF00FFu;
        break;
    default:
        LOG(1, "ch%d write of unimplemented reg +$%02X = $%08X", chan, offset, value);
        break;
    }
}

// ============================================================
// Device-side pacing
// ============================================================

void dbdma_kick(dbdma_t *d, int chan) {
    assert(chan >= 0 && chan < d->nchan);
    run_channel(d, chan);
}

bool dbdma_active(dbdma_t *d, int chan) {
    assert(chan >= 0 && chan < d->nchan);
    return runnable(&d->chan[chan]);
}

bool dbdma_waiting(dbdma_t *d, int chan) {
    assert(chan >= 0 && chan < d->nchan);
    return runnable(&d->chan[chan]) && d->chan[chan].waiting;
}
