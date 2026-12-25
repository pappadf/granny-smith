// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// lisa_profile.c
// Apple ProFile parallel hard disk.  See lisa_profile.h and docs/reference/machines/lisa/lisa.md §14.
//
// Behavioural model of the ProFile controller's byte-at-a-time handshake,
// reverse-engineered from Apple's own drivers (boot ROM RM248.B and OS
// SOURCE-PROFILEASM).  The host and controller exchange a state byte over the
// no-handshake port-A register and clock each data byte over the handshaked
// register; the BSY line (PB1/CA1) and CMD/ line (PB4) sequence the phases:
//
//   IDLE --CMD/ asserted-->  handshake(state $01) --reply $55-->  receive 6
//   command bytes --CMD/ asserted--> handshake(state $02 read / $03 write)
//   --reply $55-->  READ: stream 4 status + 532 block bytes
//                   WRITE: receive 532 block bytes, handshake(state $06),
//                          then stream 4 status bytes
//
// The controller drives BSY low when it sees CMD/ asserted and raises it once
// the host has read the state byte, sent its reply, and deasserted CMD/.  We do
// this synchronously: the boot ROM polls the BSY level, the OS the CA1 edge.

#include "lisa_profile.h"

#include "checkpoint.h"
#include "image.h"
#include "log.h"
#include "scheduler.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_CLASS(lisa_profile, .role = "disk");

// On-the-wire block geometry (docs/reference/machines/lisa/lisa.md §14): 20-byte tag/header + 512 data.
#define PRO_TAG    20
#define PRO_DATA   512
#define PRO_BLOCK  (PRO_TAG + PRO_DATA) // 532
#define PRO_STATUS 4 // status bytes preceding a read block
#define PRO_RDLEN  (PRO_STATUS + PRO_BLOCK)

// Modeled controller latency for reading a block off the disk.  After a read
// command is accepted the controller holds BSY low while it fetches the block,
// then raises BSY — a low→high transition the host's CA1 edge sees as
// "data ready".  Deferring this (rather than raising BSY synchronously at the
// command handshake) is what lets an edge-waiting driver — the SCO Xenix
// on-disk loader, which clears CA1 right after the handshake and then polls for
// a fresh edge — actually complete; see lisa_profile_portb and
// docs/internals/machines/lisa/profile.md.  A few ms, in the FDC's ballpark.
#define PRO_READ_CYCLES 24000u

// The controller's reserved device-info / spare-table block.
#define PRO_INFO_BLOCK 0xFFFFFFu

// Port-B control lines (docs/reference/machines/lisa/lisa.md §14): CMD/ = PB4 (0 = asserted), DRW = PB3.
#define PB_CMD 0x10
#define PB_DRW 0x08

// Command opcodes (command-frame byte 0).
#define PRO_OP_READ         0x00
#define PRO_OP_WRITE        0x01
#define PRO_OP_WRITE_VERIFY 0x02

// State bytes the controller presents during each handshake.
#define ST_READY  0x01 // ready to accept a command
#define ST_READ   0x02 // command accepted, ready to send data
#define ST_WRITE  0x03 // command accepted, ready to receive data
#define ST_WRDONE 0x06 // data received, write complete

typedef enum {
    PH_IDLE, // ready; next CMD/ assert → present $01
    PH_HS, // CMD/ asserted; presenting state byte, awaiting reply+deassert
    PH_RECV_CMD, // collecting the 6-byte command frame (strobed writes)
    PH_CMD_DONE, // command parsed; awaiting the 2nd handshake
    PH_READ, // streaming status + block bytes (strobed reads)
    PH_WRITE, // receiving block bytes (strobed writes)
    PH_WRITE_DONE, // block received; awaiting the completion handshake
    PH_RD_STATUS, // streaming the 4 post-write status bytes (strobed reads)
} pro_phase_t;

struct lisa_profile {
    // BSY out (lisa_profile_bsy): a computed line, `busy`, its receiver told
    // on every set
    line_t bsy;

    // Scheduler for the deferred read-completion event (NULL in the unit tests,
    // which drive the device API directly and want synchronous completion).
    struct scheduler *sched;
    sched_event_t ev_complete; // its event types (scheduler handles)

    // Backing store: the shared base+delta image subsystem, opened with a
    // 532-byte block so each on-disk ProFile block (512 data + 20 inline tag)
    // is one storage block.  The base file is never mutated; writes land in a
    // per-instance delta.  NULL when no disk is attached.  Owned by the bay,
    // like every drive's image: detach hands it back.
    image_t *image;
    uint32_t nblocks; // disk_size(image) / PRO_DATA: its sectors (each a 532-byte block)

    // Handshake / transfer state.
    pro_phase_t phase;
    bool cmd_asserted; // last CMD/ level (true = asserted/low)
    uint8_t state_byte; // value presented on the no-handshake port during PH_HS
    uint8_t after_hs; // pro_phase_t to enter once the handshake completes OK
    uint8_t reply; // last reply byte the host wrote (no-handshake register)

    uint8_t cmd[6]; // command frame being collected
    int cmd_idx;

    uint8_t buf[PRO_RDLEN]; // current transfer buffer (status+block / block / status)
    int buf_len;
    int buf_idx;

    // The BSY line's level, the controller's own (true = busy): saved, and
    // restored without calling the board
    bool busy;
};

// === BSY line ===============================================================

static void pro_set_busy(lisa_profile_t *pf, bool busy) {
    pf->busy = busy;
    line_notify(&pf->bsy);
}

static bool bsy_level(void *drv) {
    return ((lisa_profile_t *)drv)->busy;
}

// Deferred read-completion event: the controller has finished fetching the
// block off the disk.  Raise BSY (low→high = a CA1 edge), which is the
// "data ready" signal the host's read poll waits for.  Scheduled by
// lisa_profile_portb when a read command is accepted.
static void pro_complete(void *source, uint64_t data) {
    (void)data;
    lisa_profile_t *pf = (lisa_profile_t *)source;
    if (pf)
        pro_set_busy(pf, false);
}

// === Block I/O against the base+delta image =================================

// Fill `pf->buf` with [4 status][532 block] for a read of `block`.  Block
// $FFFFFF returns the synthesized device-info block (capacity + drive type),
// exactly the way the real controller firmware does (it is not platter data).
static void pro_fill_read(lisa_profile_t *pf, uint32_t block) {
    memset(pf->buf, 0, PRO_RDLEN); // status bytes 0 = OK; block zeroed by default

    if (block == PRO_INFO_BLOCK) {
        // The controller synthesizes this block.  The OS PROF_INIT reads it as a
        // byte stream right after the 4 status bytes (it does not split off a
        // 20-byte header), taking the drive type at offset 14 and the block
        // count (24-bit BE) at offsets 18..20.  Conventional layout: 13-byte
        // device name, 3-byte device number (0 → drive type 0 = ProFile), 2-byte
        // firmware rev, 3-byte block count, 2-byte bytes/block, spare count.
        uint8_t *info = &pf->buf[PRO_STATUS];
        memcpy(info, "PROFILE      ", 13); // 0..12: device name
        // 13..15: device number = 0 → byte 14 (drive type) = 0 = ProFile
        info[16] = 0x03; // 16..17: firmware revision (cosmetic)
        info[17] = 0x98;
        info[18] = (uint8_t)(pf->nblocks >> 16); // 18..20: block count (BE)
        info[19] = (uint8_t)(pf->nblocks >> 8);
        info[20] = (uint8_t)(pf->nblocks);
        info[21] = (uint8_t)(PRO_BLOCK >> 8); // 21..22: bytes per block
        info[22] = (uint8_t)(PRO_BLOCK);
        info[23] = 32; // 23: spare-block count (cosmetic)
        LOG(3, "device-info: %u blocks", pf->nblocks);
    } else if (pf->image && block < pf->nblocks) {
        // The whole 532-byte block is opaque (data + inline tag): one aligned
        // storage read, base or delta, no de-interleave.  A block the image
        // cannot give back reports what a ProFile reports for a sector it
        // cannot read: status byte 0 $09, the CRC error on read that the OS
        // driver retries and then fails through its checksum-error path
        // (docs/reference/machines/lisa/profile.md, "Status bytes").
        if (disk_read_units(pf->image, block, &pf->buf[PRO_STATUS], 1) != PRO_BLOCK) {
            memset(&pf->buf[PRO_STATUS], 0, PRO_BLOCK);
            pf->buf[0] = 0x09;
            LOG(0, "read block %u: unreadable in the image; CRC error status", block);
        }
    } else {
        pf->buf[1] = 0x02; // out-of-range → flag in status (non-fatal here)
        LOG(1, "read block %u out of range (%u blocks)", block, pf->nblocks);
    }
    pf->buf_len = PRO_RDLEN;
    pf->buf_idx = 0;
}

// Status byte 0 bit 0, "operation unsuccessful": one of the bits in the
// fatal-error mask ($C140C000) both the boot ROM and the OS driver test.
#define PRO_STAT0_FAILED 0x01

// Commit the 532-byte write buffer to `block` (lands in the delta, not the
// base).  False when nothing was written: a block out of range, or an image
// that refuses the write (read-only, a storage error) -- which the status
// bytes then report, rather than telling the host a lost write succeeded.
static bool pro_commit_write(lisa_profile_t *pf, uint32_t block) {
    if (block == PRO_INFO_BLOCK) {
        LOG(1, "ignoring write to device-info block");
        return true;
    }
    if (!pf->image || block >= pf->nblocks) {
        LOG(1, "write block %u out of range (%u blocks)", block, pf->nblocks);
        return false;
    }
    if (disk_write_units(pf->image, block, pf->buf, 1) != PRO_BLOCK) {
        LOG(0, "write block %u: the image refused it (read-only or storage error)", block);
        return false;
    }
    LOG(3, "wrote block %u", block);
    return true;
}

// === Command frame ==========================================================

static uint32_t pro_cmd_block(const lisa_profile_t *pf) {
    return RD_BE24(pf->cmd + 1);
}

// All 6 command bytes are in; decide the next handshake's state byte + phase.
static void pro_parse_command(lisa_profile_t *pf) {
    uint8_t op = pf->cmd[0];
    uint32_t block = pro_cmd_block(pf);
    if (op == PRO_OP_READ) {
        pro_fill_read(pf, block);
        pf->state_byte = ST_READ;
        pf->after_hs = PH_READ;
        LOG(3, "cmd READ block %u", block);
    } else if (op == PRO_OP_WRITE || op == PRO_OP_WRITE_VERIFY) {
        pf->buf_len = PRO_BLOCK;
        pf->buf_idx = 0;
        pf->state_byte = ST_WRITE;
        pf->after_hs = PH_WRITE;
        LOG(3, "cmd WRITE block %u", block);
    } else {
        // Any other opcode moves no data: the handshake ends the transaction
        // (the OS sends an illegal $FF on purpose after a spared block, and
        // accepts any state in reply).
        pf->state_byte = ST_READY;
        pf->after_hs = PH_IDLE;
        LOG(3, "cmd $%02x: no data", op);
    }
    pf->phase = PH_CMD_DONE;
}

// === Control-line edges =====================================================

// Enter the phase that follows a successful ($55) handshake.
static void pro_enter(lisa_profile_t *pf, pro_phase_t phase) {
    pf->phase = phase;
    switch (phase) {
    case PH_RECV_CMD:
        pf->cmd_idx = 0;
        break;
    case PH_READ:
        pf->buf_idx = 0; // buffer already filled by pro_parse_command
        break;
    case PH_WRITE:
        pf->buf_idx = 0;
        pf->buf_len = PRO_BLOCK;
        break;
    case PH_RD_STATUS:
        memset(pf->buf, 0, PRO_STATUS); // 4 status bytes, all OK
        pf->buf_idx = 0;
        pf->buf_len = PRO_STATUS;
        break;
    default:
        break;
    }
}

void lisa_profile_portb(lisa_profile_t *pf, uint8_t portb) {
    if (!pf || !pf->image)
        return;
    bool asserted = (portb & PB_CMD) == 0; // CMD/ active low

    if (asserted == pf->cmd_asserted)
        return; // no edge
    pf->cmd_asserted = asserted;

    if (asserted) {
        // CMD/ falling edge: controller goes busy and presents its state byte.
        if (pf->phase != PH_CMD_DONE && pf->phase != PH_WRITE_DONE) {
            // Start of a fresh transaction (from IDLE or after a finished one).
            pf->state_byte = ST_READY;
            pf->after_hs = PH_RECV_CMD;
        }
        pf->phase = PH_HS;
        pro_set_busy(pf, true);
        LOG(4, "CMD/ asserted, present state $%02x", pf->state_byte);
    } else {
        // CMD/ rising edge: the host has read the state byte and sent its reply.
        LOG(4, "CMD/ deasserted, reply $%02x", pf->reply);
        if (pf->phase == PH_HS && pf->reply == 0x55 && pf->after_hs == PH_READ && pf->sched) {
            // A read command was accepted.  Model the disk-read latency: keep
            // BSY LOW (still busy) and raise it on a deferred event instead of
            // here.  A host that polls the BSY *level* (the boot ROM) just waits
            // a little longer; a host that waits on the CA1 *edge* and clears
            // CA1 right after this handshake (the SCO Xenix on-disk loader) then
            // sees a fresh data-ready transition rather than an edge that
            // already fired during the handshake — without which it spins
            // forever (docs/internals/machines/lisa/profile.md).
            pro_enter(pf, PH_READ); // buffer already filled by pro_parse_command
            remove_event(pf->sched, pf->ev_complete); // coalesce any prior pending
            scheduler_new_cpu_event(pf->sched, pf->ev_complete, 0, PRO_READ_CYCLES, 0);
        } else {
            // Every other handshake (state-$01 ready, write command/done): the
            // controller is ready immediately, so raise BSY synchronously.  The
            // unit suite drives the API with no scheduler and relies on this.
            pro_set_busy(pf, false);
            if (pf->phase == PH_HS) {
                if (pf->reply == 0x55) {
                    // The completion handshake of a write ($06 answered $55)
                    // is the host's go-ahead: only now is the block written.
                    bool wrote = true;
                    if (pf->state_byte == ST_WRDONE && pf->after_hs == PH_RD_STATUS)
                        wrote = pro_commit_write(pf, pro_cmd_block(pf));
                    pro_enter(pf, (pro_phase_t)pf->after_hs); // proceed
                    if (!wrote)
                        pf->buf[0] |= PRO_STAT0_FAILED;
                } else {
                    pf->phase = PH_IDLE; // host declined (a write aborts) / probe handshake
                }
            }
        }
    }
}

// === Port-A data ============================================================

uint8_t lisa_profile_porta_read(lisa_profile_t *pf, bool handshake) {
    if (!pf || !pf->image)
        return 0xFF;

    // During a handshake the controller drives the state byte onto the port-A
    // pins, and both VIA registers read those pins.  The boot ROM and the OS
    // sample it through the no-handshake register; MacWorks XL's boot block
    // reads it through the handshaked one (issue #210).
    if (pf->phase == PH_HS)
        return pf->state_byte;
    if (!handshake)
        return 0xFF; // no-handshake register outside a handshake: bus idle

    // Handshaked register: clock out the next data byte.
    if ((pf->phase == PH_READ || pf->phase == PH_RD_STATUS) && pf->buf_idx < pf->buf_len) {
        uint8_t b = pf->buf[pf->buf_idx++];
        if (pf->phase == PH_RD_STATUS && pf->buf_idx >= pf->buf_len)
            pf->phase = PH_IDLE; // status drained → transaction done
        return b;
    }
    return 0xFF;
}

void lisa_profile_porta_write(lisa_profile_t *pf, uint8_t value, bool handshake) {
    if (!pf || !pf->image)
        return;

    if (!handshake || pf->phase == PH_HS) {
        // The host's handshake reply ($55 = proceed).  The boot ROM and the OS
        // write it through the no-handshake register; MacWorks XL's boot block
        // writes it through the handshaked one, which drives the same pins.
        pf->reply = value;
        return;
    }

    // Handshaked register: a command byte or a write-data byte.
    if (pf->phase == PH_RECV_CMD) {
        if (pf->cmd_idx < (int)sizeof(pf->cmd)) {
            pf->cmd[pf->cmd_idx++] = value;
            if (pf->cmd_idx == (int)sizeof(pf->cmd))
                pro_parse_command(pf);
        }
    } else if (pf->phase == PH_WRITE) {
        if (pf->buf_idx < pf->buf_len) {
            pf->buf[pf->buf_idx++] = value;
            if (pf->buf_idx >= pf->buf_len) {
                // Received; written once the host confirms (lisa_profile_portb)
                pf->state_byte = ST_WRDONE;
                pf->after_hs = PH_RD_STATUS;
                pf->phase = PH_WRITE_DONE;
            }
        }
    }
}

// The handshake back to idle and ready: the controller's own state only.
static void pro_reset_state(lisa_profile_t *pf) {
    pf->phase = PH_IDLE;
    pf->cmd_asserted = false;
    pf->cmd_idx = 0;
    pf->buf_idx = 0;
    pro_set_busy(pf, false); // ready after reset
}

void lisa_profile_reset(lisa_profile_t *pf) {
    if (!pf)
        return;
    if (pf->sched)
        remove_event(pf->sched, pf->ev_complete); // drop any in-flight read completion
    pro_reset_state(pf);
    LOG(2, "controller reset");
}

// === Media ==================================================================

bool lisa_profile_attached(const lisa_profile_t *pf) {
    return pf && pf->image != NULL;
}

image_t *lisa_profile_image(const lisa_profile_t *pf) {
    return pf ? pf->image : NULL;
}

image_t *lisa_profile_detach(lisa_profile_t *pf) {
    if (!pf || !pf->image)
        return NULL;
    if (pf->sched)
        remove_event(pf->sched, pf->ev_complete); // drop any in-flight read completion
    image_t *img = pf->image;
    pf->image = NULL;
    pf->nblocks = 0;
    pf->phase = PH_IDLE;
    return img;
}

// Attach an already-open 532-bytes/block handle (machine.disk.insert).  No open-by-path step — geometry is re-derived
// from the handle, so nothing is re-probed (the checkpoint-restore caveat
// about the ProFile's block size does not apply here).
bool lisa_profile_attach_image(lisa_profile_t *pf, image_t *img) {
    if (!pf || !img || pf->image)
        return false; // one disk at a time: detach the one there first
    pf->image = img;
    pf->nblocks = (uint32_t)(disk_size(img) / PRO_DATA);
    lisa_profile_reset(pf);
    LOG(2, "attach (transferred handle, %u blocks)", pf->nblocks);
    return true;
}

// === Lifecycle =============================================================

lisa_profile_t *lisa_profile_init(struct scheduler *scheduler) {
    lisa_profile_t *pf = (lisa_profile_t *)calloc(1, sizeof(*pf));
    if (!pf)
        return NULL;
    pf->bsy = (line_t){.compute = bsy_level, .drv = pf}; // unconnected until the board connects it
    pf->sched = scheduler;
    pf->phase = PH_IDLE;
    // Register the deferred read-completion event so the scheduler saves/restores
    // a pending completion across checkpoints (mirrors lisa_fdc's "complete").
    if (scheduler)
        pf->ev_complete = scheduler_new_event_type(scheduler, pf, "complete", &pro_complete);
    return pf;
}

line_t *lisa_profile_bsy(lisa_profile_t *pf) {
    return &pf->bsy;
}

// The handshake as saved: fixed-width fields, in this order
// (lisa_profile_checkpoint).
typedef struct {
    uint8_t phase, cmd_asserted, state_byte, after_hs, reply, busy;
    uint8_t cmd[6];
    int32_t cmd_idx, buf_len, buf_idx;
} pro_saved_t;

// A restore, before the blocks load: the disk the bay held (its image node's,
// image_node_ops_t.hold; its content is that node's block, at its 532-byte
// block: the kind it was saved as).
void lisa_profile_hold(lisa_profile_t *pf, image_t *img) {
    if (pf)
        pf->image = img;
}

// Load a saved ProFile over one as built: the disk is the one the restore
// handed it (lisa_profile_hold), then the whole handshake as it was -- a
// strobed read or write resumes at buf_idx, and a pending completion is the
// scheduler's block's.  Nothing is reset and the board is not called.
void lisa_profile_load(lisa_profile_t *pf, checkpoint_t *cp) {
    image_t *img = pf->image;
    pf->nblocks = img ? (uint32_t)(disk_size(img) / PRO_DATA) : 0;
    pro_saved_t sv;
    memset(&sv, 0, sizeof sv);
    system_read_checkpoint_data(cp, &sv, sizeof sv);
    system_read_checkpoint_data(cp, pf->buf, sizeof pf->buf);
    if (sv.phase > PH_RD_STATUS || sv.after_hs > PH_RD_STATUS || sv.cmd_idx < 0 || sv.cmd_idx > (int)sizeof pf->cmd ||
        sv.buf_len < 0 || sv.buf_len > PRO_RDLEN || sv.buf_idx < 0 || sv.buf_idx > sv.buf_len) {
        LOG(0, "ProFile restore: the saved handshake is not valid");
        checkpoint_set_error(cp);
        return;
    }
    pf->phase = (pro_phase_t)sv.phase;
    pf->cmd_asserted = sv.cmd_asserted != 0;
    pf->state_byte = sv.state_byte;
    pf->after_hs = sv.after_hs;
    pf->reply = sv.reply;
    pf->busy = sv.busy != 0;
    memcpy(pf->cmd, sv.cmd, sizeof pf->cmd);
    pf->cmd_idx = sv.cmd_idx;
    pf->buf_len = sv.buf_len;
    pf->buf_idx = sv.buf_idx;
}

void lisa_profile_delete(lisa_profile_t *pf) {
    if (!pf)
        return;
    scheduler_forget_source(pf->sched, pf);
    // The image is the bay's: the machine closes what its bays hold.
    (void)lisa_profile_detach(pf);
    free(pf);
}

void lisa_profile_checkpoint(lisa_profile_t *pf, checkpoint_t *cp) {
    // The whole handshake (lisa_profile_load); the disk is its image node's
    // block.
    pro_saved_t sv;
    memset(&sv, 0, sizeof sv);
    if (pf) {
        sv.phase = (uint8_t)pf->phase;
        sv.cmd_asserted = pf->cmd_asserted;
        sv.state_byte = pf->state_byte;
        sv.after_hs = pf->after_hs;
        sv.reply = pf->reply;
        sv.busy = pf->busy;
        memcpy(sv.cmd, pf->cmd, sizeof sv.cmd);
        sv.cmd_idx = pf->cmd_idx;
        sv.buf_len = pf->buf_len;
        sv.buf_idx = pf->buf_idx;
    }
    system_write_checkpoint_data(cp, &sv, sizeof sv);
    static const uint8_t none[PRO_RDLEN];
    system_write_checkpoint_data(cp, pf ? pf->buf : none, PRO_RDLEN);
}
