// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// scsi_bus.c
// The SCSI bus itself: the phase machine, the eight target slots and the
// device models that answer on them, the staging buffer, the command layer,
// and the initiator-facing API every controller drives it through.
//
// This is deliberately NOT a chip.  Four controllers reach this one bus -- the
// NCR 5380 (scsi.c), the NCR 53C96 (scsi_53c96.c), the Symbios 53C825 SCRIPTS
// engine (pci/cards/) and Apple's MESH (machines/tnt/) -- and none of them
// carries a copy of any of it.  Before this file existed the bus lived inside
// the 5380's translation unit, which had two consequences worth recording so
// they are not reintroduced:
//
//   - The 5380 was not a client of the bus, it WAS the bus, reaching into
//     bus.phase and buf directly ~90 times while the other three could only go
//     through the initiator API.  A chip that owns the wire everyone shares is
//     a chip whose quirks become everyone's.
//
//   - "Reset the bus" had no home, so it grew four different bodies.  The only
//     entry point the bus exposed was scsi_reset_pin(), which resets a 5380
//     register file, so a Power Macintosh with no 5380 anywhere still called
//     it, and the two front-ends that declined hand-rolled partial resets
//     instead.  scsi_bus_reset() below is the one the wire actually implies.
//
// Anything that is true of the WIRE or of a TARGET belongs here.  Anything
// that is true of one chip's register file belongs with that chip.

#include "scsi.h"

#include "gs_assert.h"
#include "image.h"
#include "log.h"
#include "media.h"
#include "object.h"
#include "platform.h"
#include "scheduler.h"
#include "scsi_internal.h"
#include "shell.h"
#include "system.h"
#include "system_internal.h"
#include "value.h"
#include "event/event.h"

LOG_CLASS(scsi_bus, .role = "scsi_bus");

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// ============================================================================
// Log events
// ============================================================================
//
// Every controller drives this bus, so the command view is the same on every
// model: `log.set role=scsi_bus level=3`.  The source is the target's bay
// (`<controller>.bus.device[n]`), or the bus for events with no target.  The
// bus holds BSY and REQ (REQ steps per byte only in the 5380's programmed
// I/O); SEL, RST, ATN and ACK are the controllers' and are not in `signal`.

// Operation names, by opcode ("op_XX" for the ones without a name)
// Tells the bus's controller about a wire event, if it takes that event
// (scsi_controller_ops_t): the bus knows no chip by name.
#define CONTROLLER_TELL(bus, op, ...)                                                                                  \
    do {                                                                                                               \
        if ((bus)->controller_ops && (bus)->controller_ops->op)                                                        \
            (bus)->controller_ops->op((bus)->controller, ##__VA_ARGS__);                                               \
    } while (0)

static const char *s_op_names[257];
static char s_op_hex[256][6];

// Fills the operation names once at start-up
__attribute__((constructor)) static void scsi_op_names_init(void) {
    static const struct {
        uint8_t op;
        const char *name;
    } named[] = {
        {CMD_TEST_UNIT_READY,  "TEST_UNIT_READY" },
        {CMD_REZERO_UNIT,      "REZERO_UNIT"     },
        {CMD_REQUEST_SENSE,    "REQUEST_SENSE"   },
        {CMD_FORMAT_UNIT,      "FORMAT_UNIT"     },
        {CMD_READ,             "READ(6)"         },
        {CMD_WRITE,            "WRITE(6)"        },
        {CMD_SEEK_6,           "SEEK(6)"         },
        {CMD_INQUIRY,          "INQUIRY"         },
        {CMD_MODE_SELECT,      "MODE_SELECT"     },
        {CMD_RESERVE,          "RESERVE"         },
        {CMD_RELEASE,          "RELEASE"         },
        {CMD_MODE_SENSE,       "MODE_SENSE"      },
        {CMD_START_STOP_UNIT,  "START_STOP_UNIT" },
        {CMD_SEND_DIAGNOSTIC,  "SEND_DIAGNOSTIC" },
        {CMD_PREVENT_ALLOW,    "PREVENT_ALLOW"   },
        {CMD_READ_CAPACITY,    "READ_CAPACITY"   },
        {CMD_READ_10,          "READ(10)"        },
        {CMD_WRITE_10,         "WRITE(10)"       },
        {CMD_SEEK_10,          "SEEK(10)"        },
        {CMD_WRITE_VERIFY,     "WRITE_VERIFY"    },
        {CMD_VERIFY,           "VERIFY"          },
        {CMD_READ_SUB_CHANNEL, "READ_SUB_CHANNEL"},
        {CMD_READ_TOC,         "READ_TOC"        },
        {CMD_READ_HEADER,      "READ_HEADER"     },
        {CMD_PLAY_AUDIO_10,    "PLAY_AUDIO(10)"  },
        {CMD_PLAY_AUDIO_MSF,   "PLAY_AUDIO_MSF"  },
        {CMD_PAUSE_RESUME,     "PAUSE_RESUME"    },
        {CMD_MODE_SENSE_10,    "MODE_SENSE(10)"  },
        {CMD_READ_12,          "READ(12)"        },
    };
    for (int i = 0; i < 256; i++) {
        snprintf(s_op_hex[i], sizeof s_op_hex[i], "op_%02X", i);
        s_op_names[i] = s_op_hex[i];
    }
    for (size_t i = 0; i < sizeof named / sizeof named[0]; i++)
        s_op_names[named[i].op] = named[i].name;
    s_op_names[256] = NULL;
}

static const char *const s_select_results[] = {"ok", "timeout", NULL};
static const char *const s_dirs[] = {"in", "out", NULL};
// Phase names, indexed by scsi_phase_t and NULL-terminated: the log's phase
// enum, scsi_phase_name() and the object model's (scsi.c) all render from it.
const char *const SCSI_PHASE_NAMES[] = {"bus_free", "arbitration", "selection",  "reselection", "command", "data_in",
                                        "data_out", "status",      "message_in", "message_out", NULL};

LOG_EVENT_EX(scsi_ev_select, scsi_bus, 3, "select", LOG_INSTANT,
             (.from = "initiator", .to = "target", .doc = "A selection: answered, or nobody home"),
             "select {initiator} -> {target}: {result}", F_U8(initiator), F_U8(target),
             F_ENUM(result, s_select_results))
LOG_EVENT_EX(scsi_ev_cmd, scsi_bus, 3, "cmd", LOG_BEGIN,
             (.from = "initiator", .to = "target", .doc = "A command block arrived; ends with done"),
             "{op} target={target} lun={lun} lba={lba} blocks={blocks}", F_U8(initiator), F_U8(target), F_U8(lun),
             F_ENUM(op, s_op_names), F_U32(lba), F_U32(blocks), F_BYTES(cdb))
LOG_EVENT_EX(scsi_ev_phase, scsi_bus, 4, "phase", LOG_STATE, (.value = "phase", .doc = "The bus phase changed"),
             "{phase}", F_ENUM(phase, SCSI_PHASE_NAMES))
LOG_EVENT_EX(scsi_ev_data, scsi_bus, 4, "data", LOG_INSTANT,
             (.from = "src", .to = "dst",
              .doc = "A data phase's transfer: direction, bytes, and host_ns, the host time the storage took (host "
                     "time, not the phase's guest time: the phase records time that)"),
             "data {dir} {bytes} bytes", F_ENUM(dir, s_dirs), F_U32(bytes), F_U64(host_ns), F_U8(src), F_U8(dst))
LOG_EVENT_EX(scsi_ev_done, scsi_bus, 3, "done", LOG_END,
             (.from = "target", .to = "initiator", .doc = "The command ended with its status"),
             "status={status} sense={sense_key}/{asc} in={bytes_in} out={bytes_out}", F_U8(target), F_U8(initiator),
             F_X8(status), F_X8(sense_key), F_X8(asc), F_U32(bytes_in), F_U32(bytes_out))
LOG_EVENT_EX(scsi_ev_reset, scsi_bus, 2, "reset", LOG_INSTANT, (.doc = "A bus reset"), "bus reset ({cause})",
             F_STR(cause))
LOG_EVENT_EX(scsi_ev_signal, scsi_bus, 5, "signal", LOG_STATE,
             (.value = "bsy", .doc = "The bus signals the model holds (BSY, REQ) changed"), "bsy={bsy} req={req}",
             F_BOOL(bsy), F_BOOL(req))

// The bay object of `target`, or the bus when it has none
static struct object *bay_object(const scsi_t *scsi, int target) {
    if (target >= 0 && target < 8 && scsi->device_objects[target])
        return scsi->device_objects[target];
    return scsi->bus_object;
}

// Logs the bus phase, and BSY/REQ when they changed
static void log_bus_state(scsi_t *scsi) {
    if (log_event_on(&scsi_ev_phase))
        log_event(&scsi_ev_phase, scsi->bus_object, (unsigned)scsi->bus.phase);
    if (log_event_on(&scsi_ev_signal)) {
        uint8_t sig = (uint8_t)((scsi->bus.bsy ? 1 : 0) | (scsi->bus.req ? 2 : 0));
        if (sig != scsi->log.signals) {
            scsi->log.signals = sig;
            log_event(&scsi_ev_signal, scsi->bus_object, (int)scsi->bus.bsy, (int)scsi->bus.req);
        }
    }
}

// Logs one data phase of the command in flight
static void log_data(scsi_t *scsi, bool out, uint32_t bytes, uint64_t host_ns) {
    if (!log_event_on(&scsi_ev_data))
        return;
    int t = scsi->bus.target & 7, i = scsi->bus.initiator & 7;
    log_event_in(&scsi_ev_data, bay_object(scsi, t), scsi->log.cmd_span, (unsigned)(out ? 1 : 0), (unsigned)bytes,
                 (unsigned long long)host_ns, (unsigned)(out ? i : t), (unsigned)(out ? t : i));
}

struct object *scsi_bus_controller_object(scsi_t *bus) {
    return bus && bus->bus_object ? object_parent(bus->bus_object) : NULL;
}

void scsi_bus_set_op_span(scsi_t *bus, uint32_t span) {
    if (bus)
        bus->log.op_span = span;
}

void scsi_bus_log_select_timeout(scsi_t *bus, int target) {
    if (bus && log_event_on(&scsi_ev_select))
        log_event(&scsi_ev_select, bay_object(bus, target), (unsigned)(bus->bus.initiator & 7), (unsigned)(target & 7),
                  1u);
}

// Determine the length of a SCSI command from its group code -- the top three
// bits of the opcode.
//
// ANSI X3.131-1986 (SCSI-1) section 6.2.1 defines groups 0, 1 and 5 as six-,
// ten- and twelve-byte commands and leaves groups 2, 3 and 4 reserved.  The
// Am53C94 datasheet (STATREG bit 3, "Group Code Valid") documents how a real
// target of this era sizes the groups the standard left open, and that is what
// we follow:
//
//   group 0  $00-$1F   6   SCSI-1.
//   group 1  $20-$3F  10   SCSI-1.
//   group 2  $40-$5F  10   SCSI-2.  The 53C94 does this only with its S2FE bit
//                              set, but the CD-ROM audio commands we implement
//                              ($42 READ SUB-CHANNEL through $4B PAUSE/RESUME)
//                              live here, so for us it is unconditional.
//   group 3  $60-$7F   6   Reserved; the chip treats reserved groups as
//                              six-byte commands.
//   group 4  $80-$9F   6   Reserved, likewise.  Sixteen-byte group 4 commands
//                              are a SCSI-3 invention, later than any machine
//                              or drive we model.
//   group 5  $A0-$BF  12   SCSI-1.
//   group 6  $C0-$DF  10   Vendor unique.  The chip guesses six, but the device
//                              defines the true length and ours is a Sony
//                              CDU-541, whose vendor commands are ten-byte CDBs
//                              (CDU-541 SCSI manual section 5.2.23: READ TOC
//                              $C1 runs byte 0 through byte 9).
//   group 7  $E0-$FF  10   Vendor unique; "always treated as ten byte".
//
// This is not a cosmetic table.  scsi_run_cmd() fires the instant the accumulated
// byte count matches, so an undersized answer dispatches the command early and
// spills the tail of the CDB into whichever phase follows.  An opcode we do not
// implement still has to be *counted* correctly, so that scsi_run_cmd can decline it
// with ILLEGAL REQUEST / INVALID OPCODE instead of corrupting the next phase.
size_t scsi_cmd_size(uint8_t opcode) {
    switch (opcode >> 5) {
    case 0:
        return 6;
    case 1:
        return 10;
    case 2:
        return 10;
    case 3:
        return 6;
    case 4:
        return 6;
    case 5:
        return 12;
    case 6:
        return 10;
    default:
        return 10; // group 7
    }
}

// Ensure the staging buffer can hold at least `bytes`.  The buffer starts at
// BUF_LIMIT and grows (never shrinks) so a single READ/WRITE larger than 256
// blocks — e.g. the Apple SCSI driver's multi-block writes during a System 7.1
// install — is staged whole rather than tripping a fixed-size assert.  The bus
// handshake is still byte-by-byte, so this is invisible to the guest; only the
// host-side staging area changes size.
//
// On allocation failure the old buffer and capacity are kept and false is
// returned: assigning a NULL realloc result lost the buffer and left callers
// writing through NULL.  The guest-sized transfers (READ/WRITE/VERIFY) reserve
// before their phase change and fail the command; scsi_phase_data_in/out clamp.
bool scsi_buf_ensure(scsi_t *scsi, size_t bytes) {
    if (bytes <= scsi->buf.cap)
        return true;
    uint8_t *grown = realloc(scsi->buf.data, bytes);
    if (!grown) {
        LOG_OBJ(scsi->bus_object, 0, "scsi_buf_ensure: failed to grow transfer buffer to %zu bytes", bytes);
        return false;
    }
    scsi->buf.data = grown;
    scsi->buf.cap = bytes;
    return true;
}

// Pop the next byte from the SCSI buffer.  Data-in is drained front-to-back via
// a read cursor (buf.pos) rather than memmove-ing the remainder down on every
// byte — the latter is O(n^2) and stalls multi-hundred-KB transfers.  buf.size
// still tracks remaining bytes so every "drained" (size == 0) check is unchanged.
uint8_t scsi_next_byte(scsi_t *scsi) {
    assert(scsi->buf.size > 0);

    uint8_t byte = scsi->buf.data[scsi->buf.pos++];
    scsi->buf.size--;

    return byte;
}

// Transition SCSI bus to the free/idle state
void scsi_phase_free(scsi_t *scsi) {
    scsi->bus.phase = scsi_bus_free;
    scsi->bus.req = false;
    scsi->bus.bsy = false;
    log_bus_state(scsi);
    CONTROLLER_TELL(scsi, bus_freed);
}

// A guest drives every one of these transitions through the 5380 register
// file, so "the bus is in the phase this transition starts from" is not an
// invariant the model can assume -- it is a request that may be malformed.
// Declining is what the rest of the file already does (see the CHECK CONDITION
// comment on the INQUIRY path: "the guest may legitimately try").
//
// These used to be assert()s.  That was wrong in both directions: the default
// headless build keeps assertions live (Makefile.headless: "No -DNDEBUG"), so
// a guest could abort CI with five byte-writes to one register, while the
// GS_FAST/NDEBUG builds compiled the check out and walked on regardless.  A
// logged early return is the same behaviour in every build mode.
#define PHASE_REQUIRE(scsi, cond)                                                                                      \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            LOG_OBJ(scsi->bus_object, 1, "scsi: %s declined from phase %s (guest drove an out-of-order transition)",   \
                    __func__, scsi_phase_name((scsi)->bus.phase));                                                     \
            return;                                                                                                    \
        }                                                                                                              \
    } while (0)

const char *scsi_phase_name(int p) {
    return (p >= 0 && p < (int)(sizeof(SCSI_PHASE_NAMES) / sizeof(SCSI_PHASE_NAMES[0])) - 1) ? SCSI_PHASE_NAMES[p]
                                                                                             : "?";
}

// Transition SCSI bus to arbitration phase
void scsi_phase_arbitration(scsi_t *scsi) {
    PHASE_REQUIRE(scsi, scsi->bus.phase == scsi_bus_free);

    scsi->bus.phase = scsi_arbitration;
    log_bus_state(scsi);
}

// Transition SCSI bus to selection phase (from arbitration or bus-free for non-arbitrated selection)
void scsi_phase_selection(scsi_t *scsi) {
    PHASE_REQUIRE(scsi, scsi->bus.phase == scsi_arbitration || scsi->bus.phase == scsi_bus_free);

    scsi->bus.phase = scsi_selection;
    log_bus_state(scsi);
}

// Transition SCSI bus to command phase
void scsi_phase_command(scsi_t *scsi) {
    PHASE_REQUIRE(scsi, scsi->bus.phase == scsi_selection);

    // by not asserting MSG, we indicate that we don't support any messages (other than command complete)
    // i.e. go directly to the command phase
    scsi->bus.req = scsi->bus.bsy = true;

    // reset the buffer - will hold the command
    scsi->buf.max = MAX_CMD_SIZE;
    scsi->buf.size = 0;
    scsi->bus.phase = scsi_command;
    // Entering COMMAND is the target answering its selection
    if (log_event_on(&scsi_ev_select))
        log_event(&scsi_ev_select, bay_object(scsi, scsi->bus.target & 7), (unsigned)(scsi->bus.initiator & 7),
                  (unsigned)(scsi->bus.target & 7), 0u);
    scsi->log.bytes_in = scsi->log.bytes_out = 0;
    log_bus_state(scsi);
    CONTROLLER_TELL(scsi, phase_changed);
}

// Transition SCSI bus to data-in phase (target to initiator)
void scsi_phase_data_in(scsi_t *scsi, int bytes) {
    assert(scsi->bus.phase == scsi_command);

    scsi->bus.phase = scsi_data_in;
    scsi->bus.req = scsi->bus.bsy = true;
    // Every transfer that can outgrow BUF_LIMIT reserved its buffer before
    // this phase (and failed the command if it could not): a failure here
    // is a size no caller reserved, so never stage past the allocation.
    bool reserved = scsi_buf_ensure(scsi, (size_t)bytes);
    GS_ASSERTF(reserved, "SCSI: transfer of %d bytes was not reserved", bytes);
    (void)reserved; // GS_ASSERTF compiles out in a release build
    scsi->buf.size = scsi->buf.max = bytes;
    scsi->buf.pos = 0; // fresh fill: deliver from the front
    log_bus_state(scsi);
    if (!scsi->log.in_rw)
        log_data(scsi, false, (uint32_t)bytes, 0);
    CONTROLLER_TELL(scsi, phase_changed);
}

// Arm DATA IN for a response bounded by the CDB's allocation length.  See the
// declaration in scsi_internal.h for why zero means zero.
int scsi_data_in_alloc(scsi_t *scsi, int have, int alloc) {
    if (alloc < 0)
        alloc = 0;
    int len = alloc < have ? alloc : have;
    if (len <= 0) {
        // Nothing to transfer: no DATA IN phase at all, GOOD status.  Matches
        // what MODE SELECT already does for a zero parameter-list length, and
        // avoids parking the bus in DATA IN with bytes the initiator never
        // allocated for -- every exit from DATA IN is guarded by buf.size == 0,
        // so a phase armed with data nobody drains does not leave on its own.
        scsi_phase_status(scsi, STATUS_GOOD);
        return 0;
    }
    scsi_phase_data_in(scsi, len);
    return len;
}

int scsi_data_in_copy(scsi_t *scsi, const void *src, int have, int alloc) {
    int n = scsi_data_in_alloc(scsi, have, alloc);
    if (n > 0)
        memcpy(scsi->buf.data, src, (size_t)n);
    return n;
}

// How long a target takes to turn a completed WRITE command into a DATA OUT
// phase.  Chosen from measurement, the same way SCSI_DRQ_PULSE_CYCLES was:
// A/UX's blind primer lands 112 cycles after the command completes, and the
// earliest byte any polled driver writes is 464.  256 sits between them with
// room on both sides, and the upper bound is soft -- a driver that polls for
// the phase simply waits, which is what the hardware makes it do.
#define SCSI_DATA_OUT_SETTLE_CYCLES 256

// The target is ready once its settle time has elapsed.
//
// Evaluated lazily against the cycle counter rather than from a scheduler
// event.  Not because an event would be imprecise -- it would not:
// docs/internals/core/scheduler/scheduler.md §1.2 lists "events fire with sprint-length
// jitter" as a misconception, and sprints are sized to stop AT the next event,
// so one lands on its cycle give or take the instruction-atomicity overshoot.
//
// The reason is simplicity.  A deadline is plain data: it rides in the saved
// block, and a checkpoint taken mid-settle comes back mid-settle, with no
// event type to register and no queue entry to save.
void scsi_bus_settle_poll(scsi_t *scsi) {
    if (!scsi || !scsi->bus.data_out_pending)
        return;
    scheduler_t *sch = scsi->sched;
    if (sch && scheduler_cpu_cycles(sch) < scsi->bus.data_out_ready_cy)
        return; // still preparing
    // Settled: X3.131 5.1.5 -- "the target shall continuously envelope the
    // REQ/ACK handshake(s) with C/D, I/O and MSG in such a manner that these
    // control signals are valid for a bus settle delay before the assertion of
    // REQ of the first handshake".  The phase lines went valid in
    // scsi_phase_data_out(); REQ goes true here.
    scsi->bus.data_out_pending = false;
    scsi->bus.req = true;
}

// A FIFO initiator offering a DATA OUT byte while the target is still settling.
// Unlike the 5380, whose CPU writes go straight to the wire, the 53C96 holds
// what the CPU writes in its FIFO and paces pseudo-DMA writes with DREQ, so
// nothing is lost to the settle window: the CPU waits instead.  Returns the
// cycles that wait lasts (0 when REQ is already up) and ends the window, so
// the byte that follows is transferred.
uint64_t scsi_bus_await_data_out_req(scsi_t *scsi) {
    if (!scsi || !scsi->bus.data_out_pending)
        return 0;
    uint64_t wait = 0;
    if (scsi->sched) {
        uint64_t now = scheduler_cpu_cycles(scsi->sched);
        if (now < scsi->bus.data_out_ready_cy)
            wait = scsi->bus.data_out_ready_cy - now;
    }
    scsi->bus.data_out_pending = false;
    scsi->bus.req = true;
    return wait;
}

// Transition SCSI bus to data-out phase (initiator to target).
//
// The phase does NOT change here -- see bus.data_out_pending in
// scsi_internal.h.  The command is done, so REQ drops; the target spends
// SCSI_DATA_OUT_SETTLE_CYCLES preparing, and anything the initiator offers in
// that window is offered with no REQ to meet it and is not transferred --
// unless the initiator's chip holds the byte until REQ, as a 5380 does for
// an armed DMA send (ncr5380_dack_write) and the 53C96 and MESH do for any
// transfer: those wait (scsi_bus_await_data_out_req).
void scsi_phase_data_out(scsi_t *scsi, int bytes) {
    assert(scsi->bus.phase == scsi_command);

    // X3.131 5.1.5: the target drives C/D, I/O and MSG and they must be "valid
    // for a bus settle delay before the assertion of REQ of the first
    // handshake".  So the phase goes valid HERE -- an initiator arming a
    // transfer sees DATA OUT, which is what it must see -- and REQ, the signal
    // that actually moves a byte, follows once the bus has settled.
    //
    // 5.1.5.1, DATA OUT: "the target shall request information by asserting
    // REQ.  The initiator shall drive DB(7-0,P) ... and assert ACK."  REQ comes
    // first; an initiator that drives data before it is not handshaking, and
    // nothing is transferred.  That is what happens to A/UX's blind primer.
    scheduler_t *sch = scsi->sched;
    scsi->bus.phase = scsi_data_out;
    scsi->bus.bsy = true;
    scsi->bus.req = false; // ...but not asking for a byte yet
    scsi->bus.data_out_pending = true;
    scsi->bus.data_out_ready_cy = sch ? scheduler_cpu_cycles(sch) + SCSI_DATA_OUT_SETTLE_CYCLES : 0;
    // Every transfer that can outgrow BUF_LIMIT reserved its buffer before
    // this phase (and failed the command if it could not): a failure here
    // is a size no caller reserved, so never stage past the allocation.
    bool reserved = scsi_buf_ensure(scsi, (size_t)bytes);
    GS_ASSERTF(reserved, "SCSI: transfer of %d bytes was not reserved", bytes);
    (void)reserved; // GS_ASSERTF compiles out in a release build
    scsi->buf.max = bytes;
    scsi->buf.size = 0;
    log_bus_state(scsi);
    if (!scsi->log.in_rw)
        log_data(scsi, true, (uint32_t)bytes, 0);
    // Entering DATA OUT (a 5380 re-arms its priming state)
    CONTROLLER_TELL(scsi, entered_data_out);
    if (!sch)
        scsi_bus_settle_poll(scsi); // no scheduler (unit tests): settled at once
}

// Transition SCSI bus to message-out phase (initiator to target).
// SCSI targets enter this phase when the initiator asserts ATN,
// allowing the initiator to send messages such as IDENTIFY or ABORT.
void scsi_phase_message_out(scsi_t *scsi) {
    scsi->bus.saved_phase = scsi->bus.phase;
    scsi->bus.saved_data = scsi->bus.data;
    scsi->bus.phase = scsi_message_out;
    // MSG + C/D + REQ + BSY, no I/O (direction is initiator → target)
    scsi->bus.req = scsi->bus.bsy = true;
    log_bus_state(scsi);
    CONTROLLER_TELL(scsi, phase_changed);
}

// Return from a MESSAGE OUT that needed nothing more to the phase it
// interrupted: a target resumes its information transfer once the message is
// handled.  A data phase whose bytes are all moved goes on to its end (STATUS,
// or the write's completion); STATUS and MESSAGE IN present their byte again.
// MESSAGE OUT from any other phase (the 5380 honours ATN only in these four)
// completes the command.
void scsi_phase_resume(scsi_t *scsi) {
    switch (scsi->bus.saved_phase) {
    case scsi_data_in:
        if (scsi->buf.size == 0) {
            scsi_phase_status(scsi, STATUS_GOOD);
            return;
        }
        break;
    case scsi_data_out:
        if (scsi->buf.size >= scsi->buf.max) {
            scsi_command_complete(scsi);
            return;
        }
        break;
    case scsi_status:
    case scsi_message_in:
        scsi->bus.data = scsi->bus.saved_data; // the byte the message interrupted
        break;
    default:
        scsi_phase_status(scsi, STATUS_GOOD);
        return;
    }
    scsi->bus.phase = scsi->bus.saved_phase;
    scsi->bus.req = scsi->bus.bsy = true;
    log_bus_state(scsi);
    CONTROLLER_TELL(scsi, phase_changed);
}

// Transition SCSI bus to status phase
void scsi_phase_status(scsi_t *scsi, uint8_t status) {
    assert(scsi->bus.phase == scsi_command || scsi->bus.phase == scsi_data_in || scsi->bus.phase == scsi_data_out ||
           scsi->bus.phase == scsi_message_out || scsi->bus.phase == scsi_message_in);

    bool was_data_in = (scsi->bus.phase == scsi_data_in);

    // Count what the data phase actually moved, not what it offered: a
    // READ that fails leaves its bytes undelivered
    if (was_data_in)
        scsi->log.bytes_in += (uint32_t)(scsi->buf.max - scsi->buf.size);
    else if (scsi->bus.phase == scsi_data_out)
        scsi->log.bytes_out += (uint32_t)scsi->buf.size;

    scsi->bus.phase = scsi_status;
    scsi->bus.req = scsi->bus.bsy = true;
    scsi->bus.data = status;
    log_bus_state(scsi);
    // STATUS ends the command: its done record closes the cmd span
    if (log_event_on(&scsi_ev_done)) {
        int t = scsi->bus.target & 7;
        log_event_end(&scsi_ev_done, bay_object(scsi, t), scsi->log.cmd_span, (unsigned)t,
                      (unsigned)(scsi->bus.initiator & 7), (unsigned)status,
                      (unsigned)(status ? scsi->devices[t].sense.key : 0),
                      (unsigned)(status ? scsi->devices[t].sense.asc : 0), (unsigned)scsi->log.bytes_in,
                      (unsigned)scsi->log.bytes_out);
    }
    scsi->log.cmd_span = 0;

    // STATUS is the end of every data phase, so the staging buffer is spent:
    // this function owns resetting it, and no caller should clear it again.
    //
    // It matters because the buffer outlives the phase.  scsi_phase_free() does not
    // touch it and scsi_phase_command() resets `size` but not `pos`, so whatever the
    // last transfer left stands until the next scsi_phase_data_in() -- across BUS
    // FREE and the whole of the next command.  Nothing READS it there (every
    // buf.size test in the tree is gated on the phase being DATA IN first, and
    // scsi_phase_data_in assigns all three rather than reading them), with one
    // exception: the checkpoint, which saves [0 .. pos + size) so an in-flight
    // transfer round-trips.  Parked in STATUS there is no transfer in flight,
    // and that span is dead payload -- measured at 518 bytes on the
    // machine-restart row, and up to 34 KB after a CD-ROM read the initiator
    // abandoned mid-block.
    //
    // Not every data phase is drained by its consumer: the Mac CD driver arms
    // a 2048-byte read, takes 512, and leaves SCSIComplete to bit-bucket the
    // rest by programmed I/O before the target reaches STATUS.
    scsi->buf.size = 0;
    scsi->buf.max = 0;
    scsi->buf.pos = 0;

    // Entering STATUS is a wire event; what a controller makes of it is its
    // own business.  The 5380 latches end-of-DMA here and, coming out of DATA
    // IN under DMA, evaluates its interrupt after the target's turnaround --
    // reasoning that belongs with the chip.
    CONTROLLER_TELL(scsi, entered_status, was_data_in);
}

// Transition SCSI bus to message-in phase: COMMAND COMPLETE after STATUS, or
// a byte of the target's reply to a MESSAGE OUT (the 5380's message session)
void scsi_phase_message_in(scsi_t *scsi, uint8_t message) {
    assert(scsi->bus.phase == scsi_status || scsi->bus.phase == scsi_message_out || scsi->bus.phase == scsi_message_in);

    scsi->bus.phase = scsi_message_in;
    scsi->bus.req = scsi->bus.bsy = true;
    scsi->bus.data = message;
    log_bus_state(scsi);
    CONTROLLER_TELL(scsi, phase_changed);
}

// Set sense data for a device
void scsi_set_sense(scsi_t *scsi, int target, uint8_t key, uint8_t asc, uint8_t ascq) {
    scsi->devices[target & 7].sense.key = key;
    scsi->devices[target & 7].sense.asc = asc;
    scsi->devices[target & 7].sense.ascq = ascq;
}

uint8_t scsi_device_sense_key(const scsi_t *scsi, int target) {
    return scsi ? scsi->devices[target & 7].sense.key : 0;
}

// Does this opcode touch the medium, as opposed to the drive itself?  An
// empty CD bay must answer the drive-level commands normally — that is how a
// guest tells an empty drive from a broken one — and fail only the ones that
// need a disc.  INQUIRY, REQUEST SENSE, MODE SENSE/SELECT, START/STOP,
// PREVENT/ALLOW, RESERVE/RELEASE and the diagnostics are all drive-level.
static bool scsi_cmd_needs_medium(uint8_t opcode) {
    switch (opcode) {
    case CMD_REZERO_UNIT:
    case CMD_FORMAT_UNIT:
    case CMD_READ:
    case CMD_WRITE:
    case CMD_SEEK_6:
    case CMD_READ_CAPACITY:
    case CMD_READ_10:
    case CMD_READ_12:
    case CMD_WRITE_10:
    case CMD_SEEK_10:
    case CMD_WRITE_VERIFY:
    case CMD_VERIFY:
    case CMD_READ_SUB_CHANNEL:
    case CMD_READ_TOC:
    case CMD_READ_HEADER:
    case CMD_PLAY_AUDIO_10:
    case CMD_PLAY_AUDIO_MSF:
    case CMD_PAUSE_RESUME:
    case CMD_SONY_READ_TOC:
    case CMD_SONY_PLAYBACK_STATUS:
    case CMD_SONY_PAUSE:
    case CMD_SONY_PLAY_TRACK:
    case CMD_SONY_PLAY_MSF:
    case CMD_SONY_PLAY_AUDIO:
    case CMD_SONY_PLAYBACK_CTRL:
        return true;
    default:
        return false;
    }
}

// Which "there is no medium" code does THIS device speak?
//
// A CD-ROM drive speaks its firmware family's: a SONY caddy drive's manual has
// no 0x3A in its NOT READY (2h) table at all -- an empty bay is the vendor
// code 0xB0, "Caddy not inserted in drive" (CDU-541 manual, sense code tables),
// which is what Apple's CD-ROM driver was written to expect from those drives
// -- while a SCSI-2 tray drive answers 3Ah (scsi_cdrom.c).  Every other device
// type gets the standard code: X3.131-1994 table 71 lists 3Ah MEDIUM NOT
// PRESENT for device types "DTL WRSOM", direct-access among them.
void scsi_check_no_medium(scsi_t *scsi, int target) {
    if (scsi->devices[target].type == scsi_dev_cdrom) {
        const scsi_cd_family_t *fam = scsi_cd_family_at(scsi, target);
        scsi_check_condition(scsi, SENSE_NOT_READY, fam->no_medium_asc, fam->no_medium_ascq);
    } else {
        scsi_check_condition(scsi, SENSE_NOT_READY, ASC_MEDIUM_NOT_PRESENT, 0x00);
    }
}

// Can every block of [off, off + cnt) be read back from `img`?  Read in
// staging pieces of whole blocks, so a verify of hundreds of blocks holds
// no copy of them all.
static bool scsi_medium_readable(image_t *img, uint64_t off, size_t cnt, uint16_t blk_sz) {
    enum { PIECE_BLOCKS = 64 };
    uint8_t *piece = malloc((size_t)PIECE_BLOCKS * blk_sz);
    GS_ASSERTF(piece != NULL, "VERIFY: failed to allocate a %u-byte staging piece", PIECE_BLOCKS * blk_sz);
    bool ok = true;
    for (size_t done = 0; ok && done < cnt;) {
        size_t n = cnt - done < (size_t)PIECE_BLOCKS * blk_sz ? cnt - done : (size_t)PIECE_BLOCKS * blk_sz;
        ok = disk_read_data(img, off + done, piece, n) == n;
        done += n;
    }
    free(piece);
    return ok;
}

// Return CHECK CONDITION, setting sense data on the current target
void scsi_check_condition(scsi_t *scsi, uint8_t sense_key, uint8_t asc, uint8_t ascq) {
    // A medium error is the guest's "disk error": the backing image failed
    // it (the storage layer's own alert says why), so say it loud too
    if (sense_key == SENSE_MEDIUM_ERROR)
        LOG_ALERT("SCSI ID %d: MEDIUM ERROR returned to the guest (command %02x, ASC %02x/%02x)", scsi->bus.target,
                  scsi->cmd.opcode, asc, ascq);
    scsi_set_sense(scsi, scsi->bus.target, sense_key, asc, ascq);
    scsi_phase_status(scsi, STATUS_CHECK_CONDITION);
}

// Does the block range [lba, lba + blocks) fit inside the medium?
//
// One answer for READ, WRITE and VERIFY on both CDB lengths, and for SEEK
// through scsi_seek_lba_ok below.  WRITE had none at all:
// its only guards were two assert()s in scsi_command_complete, and assert is
// compiled out by -DNDEBUG in the release wasm profile (Makefile:131), so an
// out-of-range WRITE reached disk_write_data, which drops the unbacked tail --
// and the SCSI layer then reported STATUS GOOD.  Silent data loss reported as
// success.
//
// Everything is computed in uint64_t because size_t is 32 bits on wasm32,
// where `(size_t)lba * blk_sz` wraps: a READ(10) at lba 0x00400000 with
// 2048-byte blocks gives 0x800000000, which truncates to 0, so the old check
// passed and the wrong blocks were served as valid data.
static bool scsi_blocks_ok(const scsi_t *scsi, int target, uint32_t lba, uint32_t blocks, uint64_t *off_out,
                           size_t *cnt_out) {
    const image_t *img = scsi->device_images[target];
    if (!img)
        return false;
    // Everything is unsigned all the way in.  cmd.lba and cmd.tl used to be
    // `int`, built by a 10-byte decode that overflowed them for any byte
    // >= 0x80: a CDB of FF FF FF FF landed as -1, and casting that straight to
    // uint64_t sign-extended to 0xFFFF...FFFF, whose product with the block
    // size wrapped and passed any bound.  (Found by the scsi_bounds unit test,
    // against the first version of THIS function; the decode itself is now
    // fixed, so the compensating cast is gone.)
    uint64_t blk = scsi->devices[target].block_size;
    uint64_t off = (uint64_t)lba * blk;
    uint64_t cnt = (uint64_t)blocks * blk;
    if (off + cnt > image_get_raw_size(img) || cnt > SIZE_MAX)
        return false;
    // The count is bounded above, so narrowing it is safe; the offset into
    // a disk past 4 GB stays 64-bit.
    if (off_out)
        *off_out = off;
    if (cnt_out)
        *cnt_out = (size_t)cnt;
    return true;
}

// The same question for the decoded command: does cmd.lba/cmd.tl fit?
static bool scsi_lba_range_ok(const scsi_t *scsi, int target, uint64_t *off_out, size_t *cnt_out) {
    return scsi_blocks_ok(scsi, target, scsi->cmd.lba, scsi->cmd.tl, off_out, cnt_out);
}

// ...and for a command that names an address but moves nothing, which is SEEK.
// It cannot go through the range form: a count of zero makes the test
// `off + 0 > raw_size`, which is false at off == raw_size, so the one address
// that is exactly one block past the end would pass.  A seek addresses the
// block it lands on, so it is asked about as one block.  The CDU-541 manual
// S5.2.30 draws the line in the same place -- "a seek operation may be
// requested to any logical block address that is less than or equal to that
// reported by a READ CAPACITY command", and READ CAPACITY reports the LAST
// block, not the count.
static bool scsi_seek_lba_ok(const scsi_t *scsi, int target, uint32_t lba) {
    return scsi_blocks_ok(scsi, target, lba, 1, NULL, NULL);
}

// Whether the decoded WRITE starts inside the synthesised prefix of a wrapped
// bare volume (its partition map and driver): such a write could not
// persist -- the prefix is rebuilt from the volume on every open -- so it is
// refused as write-protected rather than accepted and silently lost.
static bool write_hits_wrapper(scsi_t *scsi, int target) {
    uint64_t pre = image_wrap_prefix_bytes(scsi->device_images[target]);
    return pre && (uint64_t)scsi->cmd.lba * scsi->devices[target].block_size < pre;
}

// The shared tail of READ/WRITE(6) and READ/WRITE(10)/READ(12), once the
// CDB is decoded into cmd.lba/cmd.tl: range check, staging buffer, the data
// phase and, for a read, the medium copy.  `tag` ("" or "_10") only labels
// the log lines.
//
// A 6-byte CDB's transfer length is 8 bits (0 meaning 256), so the
// product tops out at 256 blocks — 128 KB at 512-byte blocks, but
// 512 KB on a CD-ROM's 2048-byte blocks.  BUF_LIMIT is 256 * 512, so
// this used to reject any CD-ROM READ(6) of more than 64 blocks with
// ILLEGAL REQUEST.  The comment here used to claim "the product stays
// inside BUF_LIMIT in practice", which is only true for 512-byte
// blocks and is why no hard-disk row ever caught it: booting System
// 7.5.3 off a CD dies on `lba=2531 tl=124` (248 KB), and the System
// reports the refused read as "Not enough memory is available".
//
// Grow the staging buffer instead, exactly as the 10-byte path
// already does (see scsi_buf_ensure in scsi_phase_data_in/out).  Promote
// both operands before the multiply so an overflow can't slip past a
// 32-bit-int host.
// Validate the range BEFORE any phase change, for READ and WRITE alike.
// scsi_phase_data_in/out call scsi_buf_ensure, which reallocs the staging
// buffer to the full requested size -- and the buffer never shrinks.
// With the check second, a READ(10) of tl=0xFFFF against a 32 KB
// medium was correctly refused with CHECK CONDITION and STILL left a
// 32 MB staging buffer behind for the life of the machine (134 MB at a
// CD-ROM's 2048-byte blocks), from one CDB the code already knew was
// invalid.  And if that realloc fails, GS_ASSERTF continues (and is
// compiled out under GS_FAST), so buf.data becomes NULL and the copy
// below writes through it.  Nothing may grow the buffer until the
// request is known to be sane.
//
// For WRITE there is a second reason: refusing after the initiator has
// already pushed a whole data-out phase is a late phase change some
// initiators do not recover from (the Network Server's SCRIPTS program
// is one -- see the empty-CD-bay note above).
// The transfer itself, below: READ and WRITE log their own data records
static void scsi_rw_transfer_(scsi_t *scsi, int target, bool write, const char *tag);

static void scsi_rw_transfer(scsi_t *scsi, int target, bool write, const char *tag) {
    scsi->log.in_rw = true;
    scsi_rw_transfer_(scsi, target, write, tag);
    scsi->log.in_rw = false;
}

static void scsi_rw_transfer_(scsi_t *scsi, int target, bool write, const char *tag) {
    const char *dir = write ? "WRITE" : "READ";
    uint16_t blk_sz = scsi->devices[target].block_size;
    uint64_t byte_off = 0;
    size_t byte_cnt = 0;
    if (!scsi_lba_range_ok(scsi, target, &byte_off, &byte_cnt)) {
        LOG_OBJ(scsi->bus_object, 1, "SCSI %s%s out of range: target=%d lba=%u tl=%u blk_sz=%u raw_size=%llu", dir, tag,
                target, scsi->cmd.lba, scsi->cmd.tl, blk_sz,
                (unsigned long long)disk_size(scsi->device_images[target]));
        scsi_check_condition(scsi, SENSE_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE, 0x00);
        return;
    }

    // Past the check, the size is known to fit the medium.  Narrate the
    // legitimately large ones: the Apple SCSI driver does issue these.
    if (byte_cnt > BUF_LIMIT)
        LOG_OBJ(scsi->bus_object, 2, "SCSI %s%s large transfer: tl=%u blk_sz=%u (%zu bytes > BUF_LIMIT)", dir, tag,
                scsi->cmd.tl, blk_sz, byte_cnt);

    if (!scsi_buf_ensure(scsi, byte_cnt)) {
        scsi_check_condition(scsi, SENSE_MEDIUM_ERROR, ASC_NO_ASC, 0x00);
        return;
    }
    if (write) {
        scsi_phase_data_out(scsi, (int)byte_cnt);
        return;
    }
    scsi_phase_data_in(scsi, (int)byte_cnt);
    // The range is already known to fit, so a short read is a backing-store
    // failure: report it as a MEDIUM ERROR, never as GOOD over stale bytes
    // (an assert() here was compiled out by -DNDEBUG in the release build).
    bool timed = log_event_on(&scsi_ev_data);
    uint64_t t0 = timed ? host_time_ns() : 0;
    size_t n = disk_read_data(scsi->device_images[target], byte_off, scsi->buf.data, byte_cnt);
    if (timed)
        log_data(scsi, false, (uint32_t)n, host_time_ns() - t0);
    if (n != byte_cnt) {
        LOG_OBJ(scsi->bus_object, 1, "SCSI READ%s: storage gave %zu of %zu bytes at offset %llu", tag, n, byte_cnt,
                (unsigned long long)byte_off);
        scsi_check_condition(scsi, SENSE_MEDIUM_ERROR, ASC_UNRECOVERED_READ_ERROR, 0x00);
    }
}

// ============================================================================
// MODE SENSE
// ============================================================================

// A CHS geometry for the hard disk's physical-layout pages.  READ CAPACITY
// stays authoritative for the addressable block count -- as on a real drive,
// cylinders*heads*sectors is the platter geometry and lands at or just under
// it -- so 63x16 is divided out and the cylinder count truncates.
static void hd_geometry(scsi_t *scsi, int target, uint32_t *cylinders, uint32_t *heads, uint32_t *secs_per_track) {
    uint32_t blocks = (uint32_t)(disk_size(scsi->device_images[target]) / scsi->devices[target].block_size);
    *secs_per_track = 63;
    *heads = 16;
    *cylinders = blocks / (63u * 16u);
    if (*cylinders == 0) { // a mechanism smaller than one cylinder
        *cylinders = 1;
        *heads = 1;
        *secs_per_track = blocks > 0xFFFFu ? 0xFFFFu : blocks;
    }
}

// Hard disk page 1 (Read-Write Error Recovery), SCSI-2 S8.3.3.6.  Apple's
// drives answer it and HD SC Setup asks for it (MODE SENSE page 1, allocation
// length 20) before it formats.  Without it the answer ended after the block
// descriptor, short of the count the host's pseudo-DMA loop reads -- which only
// completes on hardware whose DRQ outlives the data phase; the 5380's does not.
// No changeable fields; the values are the drive's defaults: no automatic
// reallocation, no early recovery flags, and a retry count for each direction.
static int hd_page_01(scsi_t *scsi, int target, int page_control, uint8_t *buf) {
    (void)scsi, (void)target;
    memset(buf, 0, 12);
    buf[0] = 0x01; // page code
    buf[1] = 0x0A; // page length: 10 bytes follow
    if (page_control != 1) {
        buf[3] = 0x08; // read retry count
        buf[8] = 0x08; // write retry count
    }
    return 12;
}

// Hard disk page 3 (Format Device), SCSI-2 S8.3.3.  Without it and page 4 a
// host that asks for the physical parameters is handed an empty page area and
// reads whatever its own buffer held -- MkLinux DR3's rz driver derived a
// sector size from the leftovers of its previous INQUIRY (measured: 14384
// bytes/sector off "DPES-31080").  A page with no changeable fields is still
// RETURNED, with a zero body (CDU-541 S5.2.3.2: "The page descriptor ... will
// always be returned even if none of parameters are changeable").
static int hd_page_03(scsi_t *scsi, int target, int page_control, uint8_t *buf) {
    memset(buf, 0, 24);
    buf[0] = 0x03; // page code
    buf[1] = 0x16; // page length: 22 bytes follow
    if (page_control != 1) {
        uint32_t cylinders, heads, secs_per_track;
        hd_geometry(scsi, target, &cylinders, &heads, &secs_per_track);
        uint16_t blk_sz = scsi->devices[target].block_size;
        buf[10] = (secs_per_track >> 8) & 0xFF; // sectors per track
        buf[11] = secs_per_track & 0xFF;
        // Bytes per physical sector.  SCSI-2 S8.3.3 makes this the PHYSICAL
        // sector size, which on real hardware need not equal the logical block
        // length; the images behind these devices have no physical geometry
        // distinct from their logical one, so the two are reported the same.
        buf[12] = (blk_sz >> 8) & 0xFF;
        buf[13] = blk_sz & 0xFF;
        buf[15] = 0x01; // interleave 1:1
        buf[20] = 0x40; // HSEC: hard-sectored, the usual for a fixed disk
    }
    return 24;
}

// Hard disk page 4 (Rigid Disk Drive Geometry), SCSI-2 S8.3.4.
static int hd_page_04(scsi_t *scsi, int target, int page_control, uint8_t *buf) {
    memset(buf, 0, 24);
    buf[0] = 0x04; // page code
    buf[1] = 0x16; // page length: 22 bytes follow
    if (page_control != 1) {
        uint32_t cylinders, heads, secs_per_track;
        hd_geometry(scsi, target, &cylinders, &heads, &secs_per_track);
        buf[2] = (cylinders >> 16) & 0xFF; // number of cylinders
        buf[3] = (cylinders >> 8) & 0xFF;
        buf[4] = cylinders & 0xFF;
        buf[5] = (uint8_t)heads; // number of heads
        buf[20] = 0x15; // medium rotation rate: 5400 rpm
        buf[21] = 0x18;
    }
    return 24;
}

// Hard disk page $30: Apple's drive-identification string.  This -- not the
// INQUIRY vendor/product ID -- is what Apple HD SC Setup and Drive Setup gate
// on when deciding whether a mechanism is an Apple-shipped drive they are
// willing to format.
static int hd_page_30(scsi_t *scsi, int target, int page_control, uint8_t *buf) {
    (void)scsi, (void)target;
    static const char apple_id[] = "APPLE COMPUTER, INC.";
    const int apple_id_len = (int)sizeof(apple_id) - 1; // no NUL on the wire
    return scsi_build_apple_page_30(buf, page_control, apple_id, apple_id_len, apple_id_len);
}

// The hard disk's MODE SENSE pages, in the order page 3Fh returns them.
static const scsi_mode_page_t hd_mode_pages[] = {
    {0x01, false, hd_page_01},
    {0x03, false, hd_page_03},
    {0x04, false, hd_page_04},
    {0x30, false, hd_page_30},
    {0,    false, NULL      },
};

// MODE SENSE(6) or (10), for either device type: the mode parameter header,
// the block descriptor, then the requested page from the device's table --
// page 00h for none, 3Fh for all.  A page the device does not have is refused
// with CHECK CONDITION, ILLEGAL REQUEST, INVALID FIELD IN CDB (SCSI-2 S8.2.10;
// CDU-541 S5.2.3), never answered with an empty page area: a host told GOOD
// parses whatever its own buffer held.  The response is bounded by the CDB's
// allocation length (zero means zero).
//
// Page control (CDB byte 2 bits 7:6): 0 current, 1 changeable, 2 default,
// 3 saved.  Each page builder answers PC=1 with its changeable mask; the block
// descriptor's block length is the current one, the default one for PC=2/3,
// and for PC=1 all ones where it can change (the CD-ROM, CDU-541 Table 5-4)
// or zero where it cannot (the hard disk, whose MODE SELECT discards the
// descriptor).
void scsi_mode_sense(scsi_t *scsi, bool ten) {
    int target = scsi->bus.target & 7;
    bool is_cd = scsi->devices[target].type == scsi_dev_cdrom;
    const scsi_mode_page_t *pages = is_cd ? scsi_cdrom_mode_pages : hd_mode_pages;
    uint16_t alloc_len = ten ? RD_BE16(scsi->buf.data + 7) : scsi->buf.data[4];
    uint8_t page_code = scsi->buf.data[2] & 0x3F;
    int page_control = (scsi->buf.data[2] >> 6) & 0x03;
    bool dbd = (scsi->buf.data[1] & 0x08) != 0; // disable block descriptors

    uint8_t resp[SCSI_MODE_SENSE_MAX];
    memset(resp, 0, sizeof(resp));
    int pos = ten ? 8 : 4; // the mode parameter header

    // The block descriptor.  The 10-byte form, which only the CD-ROM answers,
    // carries none (its length field stays 0) and names the medium instead.
    if (ten) {
        resp[2] = 0x01; // medium type: 120 mm CD-ROM data disc
    } else if (!dbd) {
        uint16_t blk_sz = scsi->devices[target].block_size;
        uint64_t blocks = scsi->device_images[target] ? disk_size(scsi->device_images[target]) / blk_sz : 0;
        if (blocks > 0xFFFFFFu)
            blocks = 0xFFFFFFu; // the count is 24 bits: saturate (SCSI-2 S8.2.10)
        uint32_t blk_len = blk_sz;
        if (page_control == 1)
            blk_len = is_cd ? 0xFFFFFFu : 0; // every bit of a changeable field, or none
        else if (page_control >= 2 && scsi->devices[target].default_block_size)
            blk_len = scsi->devices[target].default_block_size;
        resp[3] = 8; // block descriptor length
        resp[pos + 0] = 0; // density code
        resp[pos + 1] = (uint8_t)(blocks >> 16); // number of blocks
        resp[pos + 2] = (uint8_t)(blocks >> 8);
        resp[pos + 3] = (uint8_t)blocks;
        resp[pos + 5] = (uint8_t)(blk_len >> 16); // block length
        resp[pos + 6] = (uint8_t)(blk_len >> 8);
        resp[pos + 7] = (uint8_t)blk_len;
        pos += 8;
    }

    // The pages
    if (page_code != 0x00) {
        bool found = false;
        for (const scsi_mode_page_t *p = pages; p->build; p++) {
            if (p->ten_only && !ten)
                continue;
            if (page_code == 0x3F || page_code == p->code) {
                pos += p->build(scsi, target, page_control, resp + pos);
                found = true;
            }
        }
        if (!found) {
            LOG_OBJ(scsi->bus_object, 2, "MODE SENSE target=%d page $%02X not supported", target, page_code);
            scsi_check_condition(scsi, SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD_IN_CDB, 0x00);
            return;
        }
    }
    GS_ASSERTF(pos <= (int)sizeof(resp), "MODE SENSE built %d bytes into a %zu-byte buffer", pos, sizeof(resp));

    // The mode data length excludes itself
    if (ten) {
        resp[0] = (uint8_t)((pos - 2) >> 8);
        resp[1] = (uint8_t)(pos - 2);
    } else {
        resp[0] = (uint8_t)(pos - 1);
    }
    scsi_data_in_copy(scsi, resp, pos, alloc_len);
}

// The logical block address and transfer length a READ/WRITE-shaped CDB
// carries, by its group's layout: 6-byte (a 21-bit LBA in bytes 1-3, the
// length in byte 4 -- raw, so 0 stays 0 here), 10-byte (LBA bytes 2-5, length
// 7-8), 12-byte (LBA bytes 2-5, length 6-9).  Other sizes decode to 0, 0.
static void cdb_decode(const uint8_t *c, uint32_t *lba, uint32_t *len) {
    switch (scsi_cmd_size(c[0])) {
    case 6:
        *lba = ((uint32_t)(c[1] & 0x1F) << 16) | ((uint32_t)c[2] << 8) | c[3];
        *len = c[4];
        break;
    case 10:
        *lba = RD_BE32(c + 2);
        *len = RD_BE16(c + 7);
        break;
    case 12:
        *lba = RD_BE32(c + 2);
        *len = RD_BE32(c + 6);
        break;
    default:
        *lba = *len = 0;
        break;
    }
}

// TEST UNIT READY: GOOD with a medium, NOT READY without
static void cmd_test_unit_ready(scsi_t *scsi, int target) {
    LOG_OBJ(scsi->bus_object, 4, "command: TEST UNIT READY");
    // The whole point of the command is to report readiness, so it is not
    // in scsi_cmd_needs_medium (a drive with no medium must still ANSWER)
    // and carries its own check.  X3.131-1994 S9.1.3: a direct-access
    // device "is ready when medium access commands can be executed", and
    // one with no volume mounted "normally returns CHECK CONDITION status
    // and sets the sense key to NOT READY".
    if (!scsi_device_medium_present(scsi, (unsigned)target)) {
        scsi_check_no_medium(scsi, target);
    } else {
        scsi_phase_status(scsi, STATUS_GOOD);
    }
}

// REZERO UNIT: there is no head to move
static void cmd_rezero_unit(scsi_t *scsi, int target) {
    (void)target;
    LOG_OBJ(scsi->bus_object, 4, "command: REZERO UNIT");
    // Seek to block 0 — no-op in emulation
    scsi_phase_status(scsi, STATUS_GOOD);
}

// FORMAT UNIT: GOOD, or a DATA OUT for the defect list first
static void cmd_format_unit(scsi_t *scsi, int target) {
    // FORMAT UNIT (X3.131-1986 S8.1.2, X3.131-1994 S9.2.1).  Byte 1 is
    // LUN, then FmtData (bit 4), CmpLst (bit 3) and the defect list format
    // (bits 2-0).
    bool fmtdata = (scsi->buf.data[1] & 0x10) != 0;
    LOG_OBJ(scsi->bus_object, 4, "command: FORMAT UNIT target=%d fmtdata=%d byte1=%02X", target, fmtdata,
            scsi->buf.data[1]);

    // Reject FORMAT on read-only devices, and on a wrapped bare volume
    // (its partition map and driver are synthesised: nothing a format
    // writes there could persist)
    if (scsi->devices[target].read_only || image_wrap_prefix_bytes(scsi->device_images[target]) > 0) {
        scsi_check_condition(scsi, SENSE_DATA_PROTECT, ASC_WRITE_PROTECTED, 0x00);
        return;
    }
    if (!fmtdata) {
        // "A FmtData bit of zero indicates that the DATA OUT phase shall
        // not occur (no defect data shall be supplied by the initiator)."
        // This is the mandatory form, and the only one anything in the
        // corpus sends: both Apple HD SC Setup versions issue exactly one
        // FORMAT UNIT per format, `04 00 00 00 01 00`.
        scsi_phase_status(scsi, STATUS_GOOD);
        return;
    }
    // FmtData set: "format data is supplied during the DATA OUT phase".
    // A real target cannot know how much until it has read the four-byte
    // defect list header, whose last two bytes are the length of the
    // descriptors that follow -- so it asks for the header first and keeps
    // REQ'ing for the rest of the SAME phase afterwards.  That is what
    // scsi_command_complete does below.
    //
    // CmpLst is not consulted, and there is nothing for it to do: it
    // chooses whether the initiator's list replaces the drive's grown
    // defect list or adds to it, and a disk image has neither a Glist nor
    // any defects to put in one.
    scsi_phase_data_out(scsi, SCSI_FORMAT_DEFECT_HEADER);
}

// READ(6) / WRITE(6)
static void cmd_read_write_6(scsi_t *scsi, int target) {

    scsi->cmd.lun = scsi->buf.data[1] >> 5;
    uint32_t len6;
    cdb_decode(scsi->buf.data, &scsi->cmd.lba, &len6);
    // 6-byte CDB tl: 0 means 256 blocks (per SCSI-1)
    scsi->cmd.tl = len6 ? len6 : 256u;

    // FLAG/LINK aren't modeled (a non-zero LUN was refused above).
    // Decline with CHECK CONDITION rather than asserting — the guest may
    // legitimately try.
    if ((scsi->buf.data[5] & 0x3) != 0) {
        LOG_OBJ(scsi->bus_object, 1, "SCSI %s with FLAG/LINK (data[5]=0x%02X) — declining",
                scsi->cmd.opcode == CMD_WRITE ? "WRITE" : "READ", scsi->buf.data[5]);
        scsi_check_condition(scsi, SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD_IN_CDB, 0x00);
        return;
    }

    uint16_t blk_sz = scsi->devices[target].block_size;

    LOG_OBJ(scsi->bus_object, 4, "SCSI %s target=%d lba=%u tl=%u blk_sz=%u raw_size=%llu",
            scsi->cmd.opcode == CMD_WRITE ? "WRITE" : "READ", target, scsi->cmd.lba, scsi->cmd.tl, blk_sz,
            scsi->device_images[target] ? (unsigned long long)image_get_raw_size(scsi->device_images[target]) : 0);

    // Reject writes on read-only devices (CD-ROM, etc.), and into a
    // wrapped bare volume's synthesised prefix
    if (scsi->cmd.opcode == CMD_WRITE && (scsi->devices[target].read_only || write_hits_wrapper(scsi, target))) {
        scsi_check_condition(scsi, SENSE_DATA_PROTECT, ASC_WRITE_PROTECTED, 0x00);
        return;
    }

    scsi_rw_transfer(scsi, target, scsi->cmd.opcode == CMD_WRITE, "");
}

// READ(10) / READ(12) / WRITE(10) (and WRITE AND VERIFY, canonicalised)
static void cmd_read_write_10(scsi_t *scsi, int target) {
    // 10-byte CDB: LBA in bytes 2-5, transfer length in bytes 7-8.
    // Promote each byte to uint32_t before shifting, as the 6-byte decode
    // above already does: data[2] promotes to `int`, and `<< 24` on
    // anything >= 0x80 overflows it, which is undefined.
    cdb_decode(scsi->buf.data, &scsi->cmd.lba, &scsi->cmd.tl);
    // READ(12), the group-5 read (SCSI-2; the read the Mac OS ATAPI
    // CD-ROM driver issues, SFF-8020i), has the same LBA and a 32-bit
    // transfer length in bytes 6-9.  Past 65,535 blocks it is more than
    // one transfer of the staging path can describe.
    if (scsi->cmd.tl > 0xFFFFu) {
        scsi_check_condition(scsi, SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD_IN_CDB, 0x00);
        return;
    }

    uint16_t blk_sz = scsi->devices[target].block_size;

    LOG_OBJ(scsi->bus_object, 4, "SCSI %s(10) target=%d lba=%u tl=%u blk_sz=%u",
            scsi->cmd.opcode == CMD_WRITE_10 ? "WRITE" : "READ", target, scsi->cmd.lba, scsi->cmd.tl, blk_sz);

    // Reject writes on read-only devices, and into a wrapped bare
    // volume's synthesised prefix
    if (scsi->cmd.opcode == CMD_WRITE_10 && (scsi->devices[target].read_only || write_hits_wrapper(scsi, target))) {
        scsi_check_condition(scsi, SENSE_DATA_PROTECT, ASC_WRITE_PROTECTED, 0x00);
        return;
    }

    if (scsi->cmd.tl == 0) {
        // Transfer length 0: no data transfer, just return good status
        scsi_phase_status(scsi, STATUS_GOOD);
        return;
    }

    // A 10-byte CDB carries a 16-bit transfer length, so a single command
    // can move far more than the 256-block (BUF_LIMIT) staging buffer holds
    // — the Apple SCSI driver does exactly this writing the System file
    // during a System 7.1 install.  The staging buffer grows to fit (see
    // scsi_buf_ensure in scsi_phase_data_in/out); no cap, no assert.  The
    // largest product that can reach the transfer is 65535 blocks x 2048
    // bytes = 134,215,680, which fits the int that scsi_phase_data_in/out take;
    // a block size of 32 KB or more would overflow it, so the transfer
    // casts from the checked size_t rather than recomputing the multiply.
    scsi_rw_transfer(scsi, target, scsi->cmd.opcode == CMD_WRITE_10, "_10");
}

// SEEK(6) / SEEK(10): the address must exist
static void cmd_seek(scsi_t *scsi, int target) {
    // SEEK(6)/SEEK(10) (X3.131-1994 S9.2.15, CDU-541 manual S5.2.30-31).
    // There is no head to move, so the seek itself stays a no-op -- but
    // the address still has to exist, and this used to answer GOOD for any
    // address at all.  The CDU-541 is explicit where the ANSI text is only
    // general: "if the logical block address requested exceeds that
    // reported by the READ CAPACITY data a CHECK CONDITION status will be
    // returned.  The sense key is set to ILLEGAL REQUEST and the
    // additional sense code is set to LOGICAL BLOCK ADDRESS NOT VALID."
    //
    // The two CDBs carry the address in different places: SEEK(6) packs it
    // into bytes 1-3 with only the low five bits of byte 1 (the rest is the
    // LUN), SEEK(10) gives it bytes 2-5 outright.
    uint32_t lba, unused;
    cdb_decode(scsi->buf.data, &lba, &unused);
    scsi->cmd.lba = lba;

    LOG_OBJ(scsi->bus_object, 4, "command: SEEK(%d) target=%d lba=%u", scsi->cmd.opcode == CMD_SEEK_6 ? 6 : 10, target,
            lba);

    if (!scsi_seek_lba_ok(scsi, target, lba)) {
        LOG_OBJ(scsi->bus_object, 1, "SCSI SEEK out of range: target=%d lba=%u raw_size=%llu", target, lba,
                (unsigned long long)disk_size(scsi->device_images[target]));
        scsi_check_condition(scsi, SENSE_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE, 0x00);
        return;
    }
    scsi_phase_status(scsi, STATUS_GOOD);
}

// INQUIRY: the standard data, or a vital product data page
static void cmd_inquiry(scsi_t *scsi, int target) {

    assert(scsi->buf.data != NULL);
    // INQUIRY must respond regardless of media presence — per SCSI-2 the
    // response is built from the static vendor/product/revision fields and
    // device type, not from the backing image.  Asserting on image != NULL
    // would crash any future probe of a present-but-empty target.

    // [6]: byte 4 is the "allocation length".  Zero is a legal probe
    // meaning "send nothing" -- ANSI X3.131-1986's INQUIRY section (Table
    // 7-8) is explicit: "An allocation length of zero indicates that no
    // INQUIRY data shall be transferred.  This condition shall not be
    // considered as an error."  This used to substitute 36.
    scsi->cmd.tl = scsi->buf.data[4];
    scsi->cmd.lun = scsi->buf.data[1] >> 5;

    // EVPD: the command is asking for a VITAL PRODUCT DATA page, not
    // the standard inquiry data, and answering with the standard data
    // is not a harmless approximation — the initiator parses the reply
    // as the page it asked for.  SCSI-2 §8.2.5.1: a target that does
    // not support the requested page "shall return CHECK CONDITION
    // status with the sense key set to ILLEGAL REQUEST and an
    // additional sense code of INVALID FIELD IN CDB".
    //
    // Two pages are served: $00, the list of supported pages, and —
    // for hard disks — IBM's vendor page $C7, the "Self-Configuring
    // SCSI Device" contract.  AIX's configuration methods classify an
    // otherwise-unknown drive by asking for page $C7 and checking for
    // the keyword "SCDD" (`sccheck.c`, AIX 4.1.3); a drive that
    // answers is configured entirely from the page — capacity, queue
    // depth, reset delay, command timeouts — where one that does not
    // is an "Other SCSI Disk" whose size the BOS install reads as
    // zero and refuses to install to.
    if (scsi->buf.data[1] & 0x01u) {
        uint8_t page = scsi->buf.data[2];
        bool is_disk = scsi->devices[target].type != scsi_dev_cdrom;
        if (page == 0x00u) {
            // Page $00: the supported-pages list — itself, plus $C7 on disks.
            uint8_t pg0[6] = {0, 0, 0, 2, 0x00u, 0xC7u};
            pg0[0] = (uint8_t)(is_disk ? 0x00u : 0x05u); // device type
            if (!is_disk)
                pg0[3] = 1; // CD-ROMs list only page $00
            int n = scsi_data_in_copy(scsi, pg0, 4 + pg0[3], scsi->cmd.tl);
            LOG_OBJ(scsi->bus_object, 2, "INQUIRY target=%d EVPD page $00 -> %d bytes", target, n);
            return;
        }
        if (page == 0xC7u && is_disk) {
            // The disk SCSD page, byte-for-byte per the chart in IBM's
            // `cfghscsi.h` (struct disk_scsd_inqry_data): 4-byte page
            // header + 113 bytes of self-description.
            image_t *image = scsi->device_images[target];
            uint32_t cap_mb = image ? (uint32_t)(disk_size(image) / (1024u * 1024u)) : 0u;
            uint8_t pg[117];
            memset(pg, 0, sizeof(pg));
            pg[1] = 0xC7u; // page code
            pg[3] = 113u; // page length
            pg[4] = 4u; // SCDD id length
            memcpy(&pg[5], "SCDD", 4); // the keyword the classifier checks
            pg[9] = 1u; // one LUN
            pg[10] = (uint8_t)(cap_mb >> 24); // capacity in MB, big-endian
            pg[11] = (uint8_t)(cap_mb >> 16);
            pg[12] = (uint8_t)(cap_mb >> 8);
            pg[13] = (uint8_t)cap_mb;
            pg[20] = 1u; // queue depth 1: this model queues nothing
            pg[23] = 100u; // ready 100 ms after a bus-device reset
            pg[33] = 0x02u; // technology: supported SCSI disk
            pg[34] = 0x01u; // interface: single-ended
            pg[36] = 30u; // read/write timeout, seconds
            pg[38] = 120u; // write buffer
            pg[40] = 120u; // read buffer
            pg[42] = 120u; // send diagnostics
            pg[43] = (uint8_t)(600u >> 8); // format unit
            pg[44] = (uint8_t)600u;
            pg[46] = 60u; // start unit
            pg[48] = 120u; // reassign block
            pg[59] = 3u; // OS identifier length...
            memcpy(&pg[60], "AIX", 3); // ...and the identifier itself
            pg[72] = 3u; // max retry count
            int n = scsi_data_in_copy(scsi, pg, (int)sizeof(pg), scsi->cmd.tl);
            LOG_OBJ(scsi->bus_object, 2, "INQUIRY target=%d EVPD page $C7 -> %d bytes (%u MB)", target, n, cap_mb);
            return;
        }
        LOG_OBJ(scsi->bus_object, 2, "INQUIRY target=%d EVPD page $%02X unsupported", target, page);
        scsi_check_condition(scsi, SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD_IN_CDB, 0x00);
        return;
    }

    // The allocation length is a CEILING, not a request: "the target
    // shall terminate the DATA IN phase when [it] has transferred all
    // available data" (SCSI-2 §7.5.3).  The standard response this
    // model builds is 36 bytes, so a driver that offers more gets 36
    // and a residual — which is what a real drive gives it, and what
    // the additional-length byte below has to agree with.  (The EVPD
    // pages above have their own lengths; this cap is the standard
    // response's only.)
    scsi->cmd.tl = scsi_data_in_alloc(scsi, 36, scsi->cmd.tl);
    if (scsi->cmd.tl == 0)
        return; // zero allocation: already in STATUS, nothing to fill

    memset(scsi->buf.data, 0, scsi->cmd.tl);

    // A LUN this target does not implement must still ANSWER — SCSI-2
    // §8.2.5: "If the target is not capable of supporting a device on
    // the specified logical unit, the target shall return the INQUIRY
    // data with the peripheral qualifier set to the value required in
    // 7.3.2" — qualifier 011b, device type 1Fh, so byte 0 reads $7F —
    // "with a GOOD status".  Returning the LUN-0 device instead makes
    // every target look like eight identical drives, which is what a
    // prober that walks LUNs sees: the Apple Network Server's Open
    // Firmware `probe-scsi1` listed `Unit 0` through `Unit 7` as the
    // same disk before this was here, and AIX would have configured
    // all eight.  Every device this emulator models is single-LUN.
    if (scsi->cmd.lun != 0) {
        scsi->buf.data[0] = 0x7Fu; // qualifier 011b + device type 1Fh
        if (scsi->cmd.tl >= 5)
            scsi->buf.data[4] = 0x1Fu; // additional length, as for a real one
        LOG_OBJ(scsi->bus_object, 2, "INQUIRY target=%d lun=%u -> not present ($7F)", target, scsi->cmd.lun);
        return;
    }

    // The standard INQUIRY response.  A CD-ROM and a hard disk differ in
    // exactly two bytes -- the peripheral device type, and whether the
    // medium is removable -- and agreed on the other thirty-four, which is
    // why this was two twenty-six-line branches that had to be kept in
    // step by hand.
    {
        bool is_cdrom = scsi->devices[target].type == scsi_dev_cdrom;
        scsi->buf.data[0] = is_cdrom ? 0x05u : 0x00u; // CD-ROM / direct-access
        scsi->buf.data[1] = is_cdrom ? 0x80u : 0x00u; // RMB: removable medium
        scsi->buf.data[2] = 0x01; // SCSI-1 (ANSI version)
        scsi->buf.data[3] = 0x01; // response data format: CCS
        scsi->buf.data[4] = 0x1F; // additional length: 31 -> 36 total
        // Bytes 5-7: zero
        // ...except on a CD-ROM drive, whose firmware family says which
        // SCSI it speaks and what it can do: a SCSI-2 tray drive's ROM
        // reads 02 02 here and sets Sync and Linked in byte 7.
        if (is_cdrom) {
            const scsi_cd_family_t *fam = scsi_cd_family_at(scsi, target);
            scsi->buf.data[2] = fam->inquiry_version; // ANSI version
            scsi->buf.data[3] = fam->inquiry_format; // response data format
            if (scsi->cmd.tl >= 8)
                scsi->buf.data[7] = fam->inquiry_flags; // Sync, Linked, ...
        }
        if (scsi->cmd.tl >= 36) {
            memcpy(scsi->buf.data + 8, scsi->devices[target].vendor_id, 8);
            memcpy(scsi->buf.data + 16, scsi->devices[target].product_id, 16);
            memcpy(scsi->buf.data + 32, scsi->devices[target].revision, 4);
        }
    }
}

// MODE SELECT(6): take the parameter list, if any
static void cmd_mode_select(scsi_t *scsi, int target) {
    (void)target;
    // MODE SELECT(6) byte 4 is the parameter list length.  Zero means
    // no data phase — A/UX's HD driver issues this as a no-op probe.
    int param_len = scsi->buf.data[4];
    if (param_len == 0)
        scsi_phase_status(scsi, STATUS_GOOD);
    else
        scsi_phase_data_out(scsi, param_len);
}

// SEND DIAGNOSTIC: the self-test always passes
static void cmd_send_diagnostic(scsi_t *scsi, int target) {
    (void)target;
    // SEND DIAGNOSTIC (SCSI-2 §8.2.15): the self-test of an emulated
    // drive always passes.  Bytes 3-4 are the parameter list length; a
    // non-zero list is accepted and discarded.  AIX's BOS install runs
    // this against every target disk as its "preliminary diagnostic
    // test" and refuses to install to a drive that fails it.
    int param_len = RD_BE16(scsi->buf.data + 3);
    LOG_OBJ(scsi->bus_object, 4, "command: SEND DIAGNOSTIC (len=%d)", param_len);
    if (param_len == 0)
        scsi_phase_status(scsi, STATUS_GOOD);
    else
        scsi_phase_data_out(scsi, param_len);
}

// READ CAPACITY: the last block and the block length
static void cmd_read_capacity(scsi_t *scsi, int target) {

    // PMI=1 (byte 8 bit 0) asks for the last block before a performance
    // discontinuity; for a flat disk image that's the device's last LBA,
    // identical to PMI=0.  Don't assert on guest-supplied PMI — a
    // well-formed initiator may legitimately set it.
    //
    // X3.131-1994 S9.2.7 also requires a rejection this does NOT do: "if
    // the PMI bit is zero and the logical block address is not zero, the
    // target shall return a CHECK CONDITION status ... ILLEGAL FIELD IN
    // CDB".  That rule is SCSI-2's.  X3.131-1986 S8.2.1 states the same
    // constraint on the initiator -- "the logical block address in the
    // command descriptor block shall be set to zero for this option" --
    // and prescribes no penalty, and these drives report ANSI version 01h
    // in their INQUIRY data.  Enforcing a SCSI-2 rule on a SCSI-1 drive is
    // an anachronism.
    image_t *image = scsi->device_images[target];
    uint16_t blk_sz = scsi->devices[target].block_size;
    uint64_t sz = disk_size(image) / blk_sz;

    scsi_phase_data_in(scsi, 8);
    // The data is the address of the LAST block, so a block count has to
    // lose one -- and an unsigned zero that loses one is 0xFFFFFFFF, four
    // billion blocks of disk that is not there, reported with GOOD.
    //
    // The empty-drive route into this is closed by the medium gate above,
    // but that gate can never close the OTHER one: an image SMALLER than a
    // block divides to zero with the medium genuinely present.  A 1536-byte
    // file attaches as a CD-ROM today -- 1536 / 2048 == 0 -- and asks this
    // question with medium_present true.  There is no honest last-block
    // address for a medium with no blocks, so report block zero: it claims
    // the least that can be claimed, and every read of it is refused by the
    // range check anyway.
    WR_BE32(scsi->buf.data, sz > 0 ? (uint32_t)sz - 1 : 0u);
    WR_BE32(scsi->buf.data + 4, (uint32_t)blk_sz);
}

// VERIFY(10): a medium check, or a DATA OUT to compare against
static void cmd_verify(scsi_t *scsi, int target) {
    // VERIFY(10) (X3.131-1986 S8.2.6, X3.131-1994 S9.2.19, CDU-541 manual
    // S5.2.35).  Its CDB is READ(10)'s: LBA in bytes 2-5, verification
    // length in bytes 7-8.  This used to answer GOOD without reading any
    // of it, so a verify of a range the medium does not have passed.
    //
    // Not a stub nobody reaches: Apple HD SC Setup 7.3.5 sweeps the whole
    // disk with it after a format -- 677 of them in the Mac OS 7.6 install
    // row, 512 blocks at a time -- and the last one ends on the medium's
    // final block, so the bound below has to admit lba + len == capacity
    // exactly.
    cdb_decode(scsi->buf.data, &scsi->cmd.lba, &scsi->cmd.tl);
    bool bytchk = (scsi->buf.data[1] & 0x02) != 0; // byte 1 bit 1, in both ANSI texts
    uint16_t blk_sz = scsi->devices[target].block_size;

    LOG_OBJ(scsi->bus_object, 4, "command: VERIFY target=%d lba=%u len=%u bytchk=%d", target, scsi->cmd.lba,
            scsi->cmd.tl, bytchk);

    if (scsi->cmd.tl == 0) {
        // "A transfer length of zero indicates that no logical blocks
        // shall be verified.  This condition shall not be considered as an
        // error" -- both ANSI texts.  Answered before the bound, which is
        // how READ(10) above treats its own zero length; the CDU-541 says
        // the drive still seeks to the address, so a strict reading would
        // check it, but one command in this file disagreeing with its
        // neighbour about what a zero length means is the worse outcome.
        scsi_phase_status(scsi, STATUS_GOOD);
        return;
    }

    uint64_t byte_off = 0;
    size_t byte_cnt = 0;
    if (!scsi_lba_range_ok(scsi, target, &byte_off, &byte_cnt)) {
        // X3.131-1994 S9.1.2: "If a command is issued that requests access
        // to a logical block not within the capacity of the medium, the
        // command is terminated with CHECK CONDITION."  The CDU-541 manual
        // S5.2.15 names the code -- ILLEGAL REQUEST / "LOGICAL BLOCK
        // ADDRESS NOT VALID", which its table 5-49 numbers 21h, the same
        // value READ and WRITE already report.
        LOG_OBJ(scsi->bus_object, 1, "SCSI VERIFY out of range: target=%d lba=%u len=%u blk_sz=%u raw_size=%llu",
                target, scsi->cmd.lba, scsi->cmd.tl, blk_sz,
                (unsigned long long)disk_size(scsi->device_images[target]));
        scsi_check_condition(scsi, SENSE_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE, 0x00);
        return;
    }

    if (!bytchk) {
        // "A BytChk bit of zero causes the verification to be simply a
        // medium verification (CRC, ECC, etc)" (X3.131-1986 S8.2.6).  The
        // image's medium can be wrong in one way -- a block its backing
        // file cannot give back -- and that is the unrecovered read error
        // a READ of it reports.
        if (!scsi_medium_readable(scsi->device_images[target], byte_off, byte_cnt, blk_sz)) {
            LOG_OBJ(scsi->bus_object, 1, "SCSI VERIFY: medium unreadable: target=%d lba=%u len=%u", target,
                    scsi->cmd.lba, scsi->cmd.tl);
            scsi_check_condition(scsi, SENSE_MEDIUM_ERROR, ASC_UNRECOVERED_READ_ERROR, 0x00);
            return;
        }
        scsi_phase_status(scsi, STATUS_GOOD);
        return;
    }

    // "A BytChk bit of one causes a byte-by-byte compare of data on the
    // medium and the data transferred from the initiator" -- so the
    // initiator is about to send the blocks, and a target that goes
    // straight to STATUS is not the target it was promised.  The compare
    // happens in scsi_command_complete once they have all arrived.
    if (!scsi_buf_ensure(scsi, byte_cnt)) {
        scsi_check_condition(scsi, SENSE_MEDIUM_ERROR, ASC_NO_ASC, 0x00);
        return;
    }
    scsi_phase_data_out(scsi, (int)byte_cnt);
}

// REQUEST SENSE: the staged sense data, for every device type
static void cmd_request_sense(scsi_t *scsi, int target) {
    (void)target;
    scsi_cdrom_request_sense(scsi);
}

// MODE SENSE(6)
static void cmd_mode_sense(scsi_t *scsi, int target) {
    (void)target;
    scsi_mode_sense(scsi, false);
}

// MODE SENSE(10): the form an ATAPI host uses.  Only the CD-ROM model
// answers it; a hard disk here is a SCSI-1-era drive.
static void cd_mode_sense_10(scsi_t *scsi) {
    scsi_mode_sense(scsi, true);
}

// A command a hard disk accepts and has nothing to do for (START STOP
// UNIT, PREVENT ALLOW MEDIUM REMOVAL)
static void cmd_good(scsi_t *scsi, int target) {
    (void)target;
    scsi_phase_status(scsi, STATUS_GOOD);
}

// RESERVE/RELEASE (SCSI-2 §9.2.10-11): with a single initiator the
// reservation can never conflict, so both always succeed.  AIX's
// scdisk reserves the disk in its open path and fails the open —
// errno EINVAL, an unusable hdisk — when the reservation does not
// take.
static void cmd_reserve_release(scsi_t *scsi, int target) {
    (void)target;
    LOG_OBJ(scsi->bus_object, 4, "command: %s", scsi->cmd.opcode == CMD_RESERVE ? "RESERVE" : "RELEASE");
    scsi_phase_status(scsi, STATUS_GOOD);
}

// Audio commands, SCSI-2 and the Sony vendor set: the disc is data-only
static void cmd_audio(scsi_t *scsi, int target) {
    (void)target;
    scsi_check_condition(scsi, SENSE_ILLEGAL_REQUEST, ASC_INCOMPATIBLE_MEDIUM, 0x00);
}

// WRITE(6) / WRITE(10): the data has arrived; store it
static bool done_write(scsi_t *scsi, int target) {
    uint16_t blk_sz = scsi->devices[target].block_size;
    // scsi_run_cmd already refused an out-of-range range at CDB decode; this is
    // the check for a data phase that did not deliver what was asked for.
    // Both used to be assert()s, which -DNDEBUG removes from the release
    // wasm build -- so the failure they were meant to catch became a silent
    // short write reported as STATUS GOOD.
    uint64_t byte_off = 0;
    size_t byte_cnt = 0;
    if (!scsi_lba_range_ok(scsi, target, &byte_off, &byte_cnt) || byte_cnt != scsi->buf.size) {
        LOG_OBJ(scsi->bus_object, 1,
                "SCSI WRITE: refusing tl=%u blk_sz=%u (%zu bytes) against buf.size=%zu raw_size=%llu", scsi->cmd.tl,
                blk_sz, byte_cnt, scsi->buf.size, (unsigned long long)disk_size(scsi->device_images[target]));
        scsi_check_condition(scsi, SENSE_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE, 0x00);
        return false;
    }

    // And report a short write rather than discarding the count: an
    // in-bounds backing-store failure is a MEDIUM ERROR, not success.
    bool timed = log_event_on(&scsi_ev_data);
    uint64_t t0 = timed ? host_time_ns() : 0;
    size_t wrote = disk_write_data(scsi->device_images[target], byte_off, scsi->buf.data, byte_cnt);
    if (timed)
        log_data(scsi, true, (uint32_t)wrote, host_time_ns() - t0);
    if (wrote != byte_cnt) {
        LOG_OBJ(scsi->bus_object, 1, "SCSI WRITE: storage took %zu of %zu bytes at offset %llu", wrote, byte_cnt,
                (unsigned long long)byte_off);
        scsi_check_condition(scsi, SENSE_MEDIUM_ERROR, ASC_WRITE_FAULT, 0x00);
        return false;
    }
    return true;
}

// VERIFY with BytChk: compare what arrived against the medium
static bool done_verify(scsi_t *scsi, int target) {
    uint16_t blk_sz = scsi->devices[target].block_size;
    // A VERIFY with BytChk set: the blocks the initiator sent are here, so
    // compare them against the medium.  "If the compare is unsuccessful,
    // the command shall be terminated with a CHECK CONDITION status and
    // the sense key shall be set to MISCOMPARE" (X3.131-1986 S8.2.6);
    // X3.131-1994 table 71 supplies the additional sense code.
    //
    // This is the one answer a verify can give that a read cannot, and it
    // is a real comparison -- the image is right here -- rather than an
    // agreeable GOOD.
    uint64_t byte_off = 0;
    size_t byte_cnt = 0;
    if (!scsi_lba_range_ok(scsi, target, &byte_off, &byte_cnt) || byte_cnt != scsi->buf.size) {
        scsi_check_condition(scsi, SENSE_ILLEGAL_REQUEST, ASC_LBA_OUT_OF_RANGE, 0x00);
        return false;
    }
    // Read the medium a block at a time rather than staging a second copy
    // of the whole transfer: a verify can be hundreds of blocks, and the
    // answer is known as soon as one byte differs.
    uint8_t *from_medium = malloc(blk_sz);
    GS_ASSERTF(from_medium != NULL, "VERIFY: failed to allocate a %u-byte compare block", blk_sz);
    bool same = true, readable = true;
    for (size_t done = 0; same && readable && done < byte_cnt; done += blk_sz) {
        if (disk_read_data(scsi->device_images[target], byte_off + done, from_medium, blk_sz) != blk_sz)
            readable = false;
        else if (memcmp(from_medium, scsi->buf.data + done, blk_sz) != 0)
            same = false;
    }
    free(from_medium);
    if (!readable) {
        // A block the medium cannot give back is a read error, as it is
        // to READ -- not a miscompare against data never read.
        LOG_OBJ(scsi->bus_object, 1, "SCSI VERIFY: medium unreadable: target=%d lba=%u len=%u", target, scsi->cmd.lba,
                scsi->cmd.tl);
        scsi_check_condition(scsi, SENSE_MEDIUM_ERROR, ASC_UNRECOVERED_READ_ERROR, 0x00);
        return false;
    }
    if (!same) {
        LOG_OBJ(scsi->bus_object, 1, "SCSI VERIFY miscompare: target=%d lba=%u len=%u", target, scsi->cmd.lba,
                scsi->cmd.tl);
        scsi_check_condition(scsi, SENSE_MISCOMPARE, ASC_MISCOMPARE_VERIFY, 0x00);
        return false;
    }
    return true;
}

// FORMAT UNIT: the defect list header, then the list, has arrived
static bool done_format_unit(scsi_t *scsi, int target) {
    (void)target;
    // The FORMAT UNIT parameter list has arrived -- or its header has.
    // "The defect list length in each table specifies the total length in
    // bytes of the defect descriptors that follow" (X3.131-1986 S8.1.2),
    // so once the four header bytes are in we know the rest, and the real
    // target simply keeps REQ'ing inside the same DATA OUT phase for it.
    // Extending buf.max is that: no phase change, REQ stays up, and this
    // function is called again when the descriptors have landed.
    if (scsi->buf.size == SCSI_FORMAT_DEFECT_HEADER) {
        size_t defect_len = RD_BE16(scsi->buf.data + 2);
        if (defect_len > 0) {
            LOG_OBJ(scsi->bus_object, 2, "FORMAT UNIT: taking a %zu-byte defect list", defect_len);
            if (!scsi_buf_ensure(scsi, SCSI_FORMAT_DEFECT_HEADER + defect_len)) {
                scsi_check_condition(scsi, SENSE_MEDIUM_ERROR, ASC_NO_ASC, 0x00);
                return false;
            }
            scsi->buf.max = (int)(SCSI_FORMAT_DEFECT_HEADER + defect_len);
            scsi->bus.req = true; // still asking, same phase
            return false;
        }
    }
    // Everything the initiator had to say has been heard, and the list is
    // discarded: the defects it names are locations on a physical platter,
    // and an image has none to map out.  Accepting it and formatting
    // anyway is what a drive with a clean medium does.  scsi_phase_status()
    // resets the staging buffer on the way out.
    return true;
}

// MODE SELECT: the parameter list has arrived
static bool done_mode_select(scsi_t *scsi, int target) {
    // Process MODE SELECT data for CD-ROM (block size switching, etc.)
    if (scsi->devices[target].type == scsi_dev_cdrom) {
        scsi_cdrom_mode_select(scsi);
        return false; // scsi_cdrom_mode_select calls scsi_phase_status itself
    }
    // A hard disk here.  The parameter list is discarded -- with PF=0 that
    // is what it is, "all parameters after the block descriptors are
    // vendor-specific" (X3.131-1994 S8.2.8) -- but the block descriptor is
    // read, because a block length this drive does not serve must not be
    // accepted silently.
    //
    // Apple's formatters both send one: measured on iici-format-hd and
    // iifx-install-76, a single MODE SELECT each carrying an 8-byte
    // descriptor asking for 512 against a 512-byte disk.  That is the
    // current value and costs nothing.  Anything else is a request this
    // emulator cannot honour -- the medium is a flat image with no
    // geometry, and changing the block length would re-map every LBA on it
    // (which on real hardware is why S9.1.2 makes FORMAT UNIT, not MODE
    // SELECT, the command that activates a new one).  So it is refused the
    // way a drive refuses a parameter it does not support: CHECK
    // CONDITION, ILLEGAL REQUEST, INVALID FIELD IN PARAMETER LIST
    // (X3.131-1994 S8.2.8), and the block length stays.  It used to stop
    // the emulator; the guest decides what a refusal means.
    if (scsi->buf.size >= 12 && scsi->buf.data[3] >= 8) {
        uint32_t block_len = RD_BE24(scsi->buf.data + 9);
        if (block_len != 0 && block_len != scsi->devices[target].block_size) {
            LOG_OBJ(scsi->bus_object, 1, "MODE SELECT: target %d refused a %u-byte block length (it serves %u)", target,
                    block_len, scsi->devices[target].block_size);
            scsi_check_condition(scsi, SENSE_ILLEGAL_REQUEST, ASC_INVALID_FIELD_IN_PARAM_LIST, 0x00);
            return false;
        }
    }
    return true;
}

// One SCSI command: what executes its CDB and what finishes it once its
// DATA OUT has arrived.  An opcode with neither `run` nor (on a CD-ROM)
// `cd_run` is refused as an invalid operation code.
typedef struct {
    void (*run)(scsi_t *scsi, int target); // every device type
    void (*cd_run)(scsi_t *scsi); // a CD-ROM target's own handler, ahead of `run`
    bool (*done)(scsi_t *scsi, int target); // after DATA OUT; true reports GOOD
} scsi_cmd_t;

// The commands the targets implement, by operation code
static const scsi_cmd_t s_cmds[256] = {
    [CMD_TEST_UNIT_READY] = {.run = cmd_test_unit_ready},
    [CMD_REZERO_UNIT] = {.run = cmd_rezero_unit},
    [CMD_REQUEST_SENSE] = {.run = cmd_request_sense},
    [CMD_FORMAT_UNIT] = {.run = cmd_format_unit, .done = done_format_unit},
    [CMD_READ] = {.run = cmd_read_write_6},
    [CMD_WRITE] = {.run = cmd_read_write_6, .done = done_write},
    [CMD_READ_10] = {.run = cmd_read_write_10},
    [CMD_READ_12] = {.run = cmd_read_write_10},
    [CMD_WRITE_10] = {.run = cmd_read_write_10, .done = done_write},
    [CMD_SEEK_6] = {.run = cmd_seek},
    [CMD_SEEK_10] = {.run = cmd_seek},
    [CMD_INQUIRY] = {.run = cmd_inquiry},
    [CMD_MODE_SELECT] = {.run = cmd_mode_select, .done = done_mode_select},
    [CMD_SEND_DIAGNOSTIC] = {.run = cmd_send_diagnostic},
    [CMD_MODE_SENSE] = {.run = cmd_mode_sense},
    [CMD_MODE_SENSE_10] = {.cd_run = cd_mode_sense_10},
    [CMD_START_STOP_UNIT] = {.run = cmd_good, .cd_run = scsi_cdrom_start_stop_unit},
    [CMD_PREVENT_ALLOW] = {.run = cmd_good, .cd_run = scsi_cdrom_prevent_allow},
    [CMD_READ_CAPACITY] = {.run = cmd_read_capacity},
    [CMD_VERIFY] = {.run = cmd_verify, .done = done_verify},
    [CMD_RESERVE] = {.run = cmd_reserve_release},
    [CMD_RELEASE] = {.run = cmd_reserve_release},
    [CMD_READ_TOC] = {.cd_run = scsi_cdrom_read_toc},
    [CMD_READ_SUB_CHANNEL] = {.cd_run = scsi_cdrom_read_sub_channel},
    [CMD_READ_HEADER] = {.cd_run = scsi_cdrom_read_header},
    [CMD_PLAY_AUDIO_10] = {.run = cmd_audio},
    [CMD_PLAY_AUDIO_MSF] = {.run = cmd_audio},
    [CMD_PAUSE_RESUME] = {.run = cmd_audio},
    // Vendor READ TOC (C1h): the AppleCD SC's CDU-8002 vendor command, used
    // by the early Apple CD-ROM driver (System 7.x).  Its answers are 4-byte
    // BCD records chosen by the control byte's bits 7-6, NOT the SCSI-2 (43h)
    // layout (scsi_cdrom_read_toc_sony).
    [CMD_SONY_READ_TOC] = {.cd_run = scsi_cdrom_read_toc_sony},
    [CMD_SONY_PLAYBACK_STATUS] = {.run = cmd_audio},
    [CMD_SONY_PAUSE] = {.run = cmd_audio},
    [CMD_SONY_PLAY_TRACK] = {.run = cmd_audio},
    [CMD_SONY_PLAY_MSF] = {.run = cmd_audio},
    [CMD_SONY_PLAY_AUDIO] = {.run = cmd_audio},
    [CMD_SONY_PLAYBACK_CTRL] = {.run = cmd_audio},
};

// Execute a SCSI command after receiving it from the initiator
void scsi_run_cmd(scsi_t *scsi) {
    scsi->cmd.opcode = scsi->buf.data[0];
    // WRITE AND VERIFY(10) (SCSI-2 §9.2.22) is WRITE(10) plus a medium
    // verification that cannot fail against a disk image, and its CDB has
    // the same layout — canonicalise it so every WRITE_10 path (dispatch,
    // completion, read-only rejection) handles it.  AIX's LVM writes its
    // bad-block directory with it and declares the directory "corrupted"
    // when the command is refused.
    if (scsi->cmd.opcode == CMD_WRITE_VERIFY)
        scsi->cmd.opcode = CMD_WRITE_10;
    int target = scsi->bus.target & 7;
    // The command block as it arrived.  Most opcodes below say nothing at
    // all unless something goes wrong, which is exactly backwards when the
    // question is "what did the guest ask for?" — the answer a guest's
    // driver hung on is usually the command before the one that failed.
    LOG_OBJ(scsi->bus_object, 4, "CDB target=%d: %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X", target,
            scsi->buf.data[0], scsi->buf.data[1], scsi->buf.data[2], scsi->buf.data[3], scsi->buf.data[4],
            scsi->buf.data[5], scsi->buf.data[6], scsi->buf.data[7], scsi->buf.data[8], scsi->buf.data[9]);
    if (log_event_on(&scsi_ev_cmd)) {
        // The address and length every READ/WRITE-shaped CDB has, by group
        const uint8_t *c = scsi->buf.data;
        size_t len = scsi_cmd_size(c[0]);
        uint32_t lba, blocks;
        cdb_decode(c, &lba, &blocks);
        if (len == 6 && !blocks && (c[0] == CMD_READ || c[0] == CMD_WRITE))
            blocks = 256;
        scsi->log.cmd_span = log_event_in(&scsi_ev_cmd, bay_object(scsi, target), scsi->log.op_span,
                                          (unsigned)(scsi->bus.initiator & 7), (unsigned)target, (unsigned)(c[1] >> 5),
                                          (unsigned)c[0], (unsigned)lba, (unsigned)blocks, (const void *)c, len);
    }

    // A logical unit other than 0.  Every device this model has is single-LUN,
    // so a command naming another LUN in its CDB (byte 1 bits 7-5, groups 0-5)
    // is refused with LOGICAL UNIT NOT SUPPORTED (SCSI-2 S7.5.3) before it can
    // reach the LUN-0 device -- a prober walking LUNs with TEST UNIT READY or
    // READ CAPACITY would otherwise see eight copies of each drive.  INQUIRY
    // answers for the absent unit itself (peripheral qualifier 011b, below)
    // and REQUEST SENSE is exempt, as S7.5.3 makes them.  The vendor groups
    // (6 and 7) define byte 1 themselves and are left alone.
    if ((scsi->buf.data[1] >> 5) != 0 && scsi->cmd.opcode < 0xC0 && scsi->cmd.opcode != CMD_INQUIRY &&
        scsi->cmd.opcode != CMD_REQUEST_SENSE) {
        LOG_OBJ(scsi->bus_object, 2, "SCSI op %02X to target=%d lun=%u -- logical unit not supported", scsi->cmd.opcode,
                target, (unsigned)(scsi->buf.data[1] >> 5));
        scsi_check_condition(scsi, SENSE_ILLEGAL_REQUEST, ASC_LUN_NOT_SUPPORTED, 0x00);
        return;
    }

    // Pending UNIT ATTENTION, reported on the first command that is not exempt.
    //
    // Three commands are exempt, per the CDU-541 manual 4.1.3: INQUIRY and
    // REQUEST SENSE (also ANSI X3.131-1986 6.1.3), plus STOP UNIT with LoEj
    // set -- "the controller will perform the command and will not clear the
    // unit attention condition".  That third one is a Sony extension; the ANSI
    // text has no such carve-out.  Without it, ejecting a disc that was only
    // just inserted fails, because the insert's own UNIT ATTENTION is still
    // pending and swallows the eject.
    bool stop_unit_eject = scsi->cmd.opcode == CMD_START_STOP_UNIT && (scsi->buf.data[4] & 0x03) == 0x02;
    if (scsi->devices[target].unit_attention && scsi->cmd.opcode != CMD_INQUIRY &&
        scsi->cmd.opcode != CMD_REQUEST_SENSE && !stop_unit_eject) {
        scsi->devices[target].unit_attention = false;
        // Report the condition that was staged when the attention was raised,
        // rather than inventing one here.  The CDU-541 recognises exactly three
        // UNIT ATTENTION codes -- 0x28 caddy inserted, 0x29 power-on/reset,
        // 0x2A mode parameters changed -- and which one applies is known only
        // at the point the condition arises.  Hardcoding 0x28 told a guest that
        // had just ejected a disc that a disc had arrived.
        uint8_t asc = ASC_NOT_READY_TO_READY, ascq = 0x00;
        if (scsi->devices[target].sense.key == SENSE_UNIT_ATTENTION) {
            asc = scsi->devices[target].sense.asc;
            ascq = scsi->devices[target].sense.ascq;
        }
        scsi_check_condition(scsi, SENSE_UNIT_ATTENTION, asc, ascq);
        return;
    }

    // A device on the bus with no medium in it: fail every command that needs
    // the medium, before any of them reach for the absent image.  A machine
    // with a CD bay carries the drive from power-on (system_create), so for a
    // CD-ROM this is the ordinary state between discs, not an error path.
    //
    // This used to test `type == scsi_dev_cdrom`, and every other device type
    // walked straight past it.  scsi.devices[N].eject() takes any ID, not just
    // a CD-ROM's, so a hard disk could be left with medium_present false and no
    // image -- and then TEST UNIT READY answered GOOD ("are you ready?" "yes")
    // while READ CAPACITY divided a size of zero and reported 0xFFFFFFFF as the
    // last block, four billion of them, also with GOOD.
    //
    // START UNIT joins them, and only in its START form (CDB byte 4 bit 0 —
    // stopping or ejecting an empty drive is fine): a drive with no disc
    // cannot spin one up, so it answers NOT READY.  The Network Server's
    // Open Firmware depends on exactly that.  Its diag-device list is
    // `cd disk6 fd:diags`, so it starts the CD first; told GOOD, it believes
    // the drive came ready and issues READ, and READ's CHECK CONDITION
    // reaches its SCRIPTS program as a DATA IN phase mismatch it never
    // recovers from — the machine stalls at `cd` and never reaches the
    // diagnostic floppy.  Told NOT READY, it reads the sense, gives up on
    // the empty drive and boots the floppy, which is what the hardware does.
    if (!scsi_device_medium_present(scsi, (unsigned)target)) {
        bool start_unit = scsi->cmd.opcode == CMD_START_STOP_UNIT && (scsi->buf.data[4] & 0x01) != 0;
        if (start_unit || scsi_cmd_needs_medium(scsi->cmd.opcode)) {
            scsi_check_no_medium(scsi, target);
            return;
        }
    }

    // Dispatch: a CD-ROM's own handler first, then the common one; an
    // opcode with neither is an unknown command
    const scsi_cmd_t *c = &s_cmds[scsi->cmd.opcode];
    if (c->cd_run && scsi->devices[target].type == scsi_dev_cdrom)
        c->cd_run(scsi);
    else if (c->run)
        c->run(scsi, target);
    else
        scsi_check_condition(scsi, SENSE_ILLEGAL_REQUEST, ASC_INVALID_OPCODE, 0x00);
}

// Finalize a SCSI command after data transfer is complete
void scsi_command_complete(scsi_t *scsi) {
    int target = scsi->bus.target & 7;
    const scsi_cmd_t *c = &s_cmds[scsi->cmd.opcode];
    if (!c->done || c->done(scsi, target))
        scsi_phase_status(scsi, STATUS_GOOD);
}

// Add a SCSI device to the bus at the specified SCSI ID

// ============================================================================
// Selection time-out
// ============================================================================

// The bus's parent is told (its class operation).
static void select_timed_out(scsi_t *bus) {
    if (bus->controller_ops && bus->controller_ops->select_timed_out)
        bus->controller_ops->select_timed_out(bus->controller);
}

static void scsi_bus_seltmo_event(void *source, uint64_t data) {
    (void)data;
    select_timed_out((scsi_t *)source);
}

void scsi_bus_arm_select_timeout(scsi_t *bus, uint64_t ns) {
    if (!bus)
        return;
    scheduler_t *s = bus->sched;
    if (!s) {
        // No scheduler underneath: the unit suites drive the models directly,
        // and there is no time for a wait to pass in.
        select_timed_out(bus);
        return;
    }
    remove_event(s, bus->ev_select_timeout);
    if (ns != 0) {
        scheduler_new_cpu_event(s, bus->ev_select_timeout, 0, 0, ns);
        return;
    }
    // A zero period: the driver selected before programming its time-out
    // register, which MkLinux DR3's 53c94 driver does on every empty ID of its
    // bus scan.  ONE CYCLE, not a substituted default -- a zero-delay insert
    // already landed on the current timestamp and fired at the next queue
    // drain, so one cycle is that same behaviour spelled legally.  Handing it
    // ANSI's 250 ms instead would invent a wait the guest never asked for and
    // stretch every empty ID of that scan.
    //
    // What it must NOT do is call back synchronously: that would complete the
    // select-fail-report-retry cycle inside the driver's own register write,
    // which is the whole thing this helper exists to prevent.
    scheduler_new_cpu_event(s, bus->ev_select_timeout, 0, 1, 0);
}

void scsi_bus_cancel_select_timeout(scsi_t *bus) {
    if (bus && bus->sched)
        remove_event(bus->sched, bus->ev_select_timeout);
}

void scsi_bus_register_events(scsi_t *bus) {
    if (bus->sched)
        bus->ev_select_timeout = scheduler_new_event_type(bus->sched, bus, "select_timeout", &scsi_bus_seltmo_event);
}

// A SCSI bus reset, as every device on the wire sees it.
//
// RST/ is one signal.  Nothing in the NCR 5380 design manual, the NCR
// 53C94/95/96 data manual, the LSI53C825A technical manual or ANSI X3.131-1986
// suggests a target behaves differently according to which initiator asserted
// it, so this is deliberately ONE implementation that all four controllers
// call.  Before it existed there were four partial ones, and the only bus-level
// entry point on offer was scsi_reset_pin(), which resets a 5380 register file
// -- so a Power Macintosh with no 5380 anywhere called it, and the front-ends
// that declined hand-rolled their own.
//
// ANSI X3.131-1986 S5.2.2.1, the "hard" RESET option, says devices shall:
//   (1) Clear all uncompleted commands
//   (2) Release all SCSI device reservations
//   (3) Return any SCSI device operating modes (MODE SELECT, PREVENT/ALLOW
//       MEDIUM REMOVAL commands, etc) to their default conditions.
//
// and S6.1.3 adds the unit attention: one "shall begin for each initiator
// whenever the removable medium may have been changed or the target has been
// reset (by a BUS DEVICE RESET message or a 'hard' RESET condition)".  The
// CDU-541 manual supplies the code its UNIT ATTENTION table uses for that case,
// 0x29 "Power on, reset or BUS DEVICE RESET occurred", and independently
// confirms the prevent bit clears "by the receipt of a BUS DEVICE RESET message
// from any initiator or by a reset condition" (S5.2.14).
//
// Reservations (2) need nothing: RESERVE and RELEASE are modelled as always
// succeeding because a single initiator can never conflict, so there is no
// reservation state to release.  That is an absence, not an omission.
void scsi_bus_device_reset(scsi_t *bus, int target) {
    if (!bus || target < 0 || target > 7 || bus->devices[target].type == scsi_dev_none)
        return;
    // Operating modes back to their defaults.
    bus->devices[target].prevent_removal = false;
    if (bus->devices[target].default_block_size)
        bus->devices[target].block_size = bus->devices[target].default_block_size;
    // S6.1.3: the reset itself raises a unit attention, reported to the first
    // command that is not exempt.
    bus->devices[target].unit_attention = true;
    scsi_set_sense(bus, target, SENSE_UNIT_ATTENTION, ASC_POWER_ON_OR_RESET, 0x00);
}

void scsi_bus_reset(scsi_t *bus, const char *cause) {
    if (!bus)
        return;

    // (1) Whatever was in flight is abandoned, and the wire goes free.
    scsi_bus_cancel_select_timeout(bus);
    scsi_phase_free(bus);
    bus->buf.size = bus->buf.max = 0;
    bus->buf.pos = 0;

    for (int i = 0; i < 8; i++)
        scsi_bus_device_reset(bus, i);
    // A command in flight is abandoned: its span stays open (it never
    // completed), and the next one starts afresh
    bus->log.cmd_span = 0;
    log_event(&scsi_ev_reset, bus->bus_object, cause ? cause : "RST");
}

// Emit Apple's vendor-identification MODE SENSE page $30.
//
// Apple never published this page; what is known of it comes from the drivers
// that read it.  It is the mechanism that is shared here, NOT the content --
// the hard-disk and CD-ROM identification strings differ, and the evidence for
// each is different in kind:
//
//   HD  "APPLE COMPUTER, INC." -- 20 bytes, trailing period.  This one is
//       load-bearing and verified: HD SC Setup requests it four times during
//       se30-format-hd, and it is what the formatter gates on when deciding
//       whether a mechanism is an Apple-shipped drive.
//
//   CD  "APPLE COMPUTER, INC   " -- 22 bytes, no period, three trailing
//       spaces, padded to a 30-byte page.  UNVERIFIED: no test in this tree
//       requests it.  Instrumenting build_page_30 across se30-cdrom and
//       iici-cdrom-boot counted ZERO calls, which matches the CDU-8002 being a
//       1991 SCSI-1 drive while page $30 arrived with System 7.5+ drivers.
//
// So the two are NOT known to be the same string, and are deliberately not
// forced to be.  Making them agree would mean changing the untested side to
// match the tested one on an assumption nothing here can check.  If a later
// image does exercise the CD-ROM gate, that is the moment to find out.
//
// `id_len` is the page length: the payload that follows the two-byte header.
// Bytes beyond the string are left zero, which is the padding both forms use.
int scsi_build_apple_page_30(uint8_t *buf, int page_control, const char *id, int id_len, int page_len) {
    buf[0] = 0x30; // page code
    buf[1] = (uint8_t)page_len;
    memset(buf + 2, 0, (size_t)page_len);
    // Page control 1 is "changeable values", and nothing here is changeable,
    // so the mask stays all-zero.
    if (page_control != 1)
        memcpy(buf + 2, id, (size_t)id_len);
    return 2 + page_len;
}

// A device's medium came or went: the page refreshes the bus's subtree at
// `path` on this, as it does on notify:floppy for the floppy drives.
static void scsi_notify_media(scsi_t *scsi, int id, bool present) {
    char path[OBJ_PATH_MAX];
    object_compute_path(scsi ? scsi->bus_object : NULL, path, sizeof path);
    event_emitf(GS_EVENT_NOTIFY, "{\"event\":\"media\",\"bus\":\"scsi\",\"id\":%d,\"present\":%s,\"path\":\"%s\"}", id,
                present ? "true" : "false", path);
}

void scsi_add_device(scsi_t *restrict scsi, int scsi_id, const char *vendor, const char *product, const char *revision,
                     image_t *image, enum scsi_device_type type, uint16_t block_size, bool read_only) {
    // scsi_id 7 is reserved for the Mac initiator; only targets 0..6 are valid.
    GS_ASSERTF(scsi_id < 7, "scsi_add_device: scsi_id %d is the initiator slot, expected 0..6", scsi_id);

    scsi->device_images[scsi_id] = image;
    // The medium is the device's `image` child, as its description entry
    // says (image_class.h)
    if (image)
        image_mounted(scsi->device_objects[scsi_id], image);
    scsi->devices[scsi_id].type = type;
    scsi->devices[scsi_id].block_size = block_size;
    scsi->devices[scsi_id].default_block_size = block_size;
    scsi->devices[scsi_id].read_only = read_only;
    scsi->devices[scsi_id].prevent_removal = false;
    memset(&scsi->devices[scsi_id].sense, 0, sizeof(scsi->devices[scsi_id].sense));

    // Left-justify and space-pad per SCSI spec (vendor=8, product=16 bytes)
    snprintf((char *)scsi->devices[scsi_id].vendor_id, 9, "%-8s", vendor);
    snprintf((char *)scsi->devices[scsi_id].product_id, 17, "%-16s", product);
    if (revision)
        snprintf((char *)scsi->devices[scsi_id].revision, sizeof(scsi->devices[scsi_id].revision), "%s", revision);
    else
        memset(scsi->devices[scsi_id].revision, ' ', 4);

    // A CD-ROM drive is the drive model its identity names, which is how a
    // disc inserted later keeps the drive's answers.  An identity no model
    // has leaves NULL, and the target answers as the SONY SCSI-1 family.
    scsi->cd_drive[scsi_id] = type == scsi_dev_cdrom ? scsi_cd_drive_by_identity(vendor, product, revision) : NULL;

    // Inserting a caddy and recovering its TOC is the media-change cause the
    // CDU-541 manual 4.1.3 names, and 0x28 "Not ready to ready transition
    // (caddy inserted)" is the code it reports.  SCSI-2 gives a tray drive the
    // same code, 28h/00h NOT READY TO READY TRANSITION (X3.131-1994 table 71),
    // so it is the same for every drive family.  Stage it here, where the cause
    // is known, so the UNIT ATTENTION gate in scsi_run_cmd can simply report what is
    // pending instead of guessing.
    if (type == scsi_dev_cdrom && image != NULL) {
        scsi->devices[scsi_id].unit_attention = true;
        scsi_set_sense(scsi, scsi_id, SENSE_UNIT_ATTENTION, ASC_NOT_READY_TO_READY, 0x00);
    }
    scsi_notify_media(scsi, scsi_id, image != NULL);
}

bool scsi_pop_data_in_byte(scsi_t *scsi, uint8_t *out) {
    // Mirrors the chip's CDR-read code path inside read_uint8() — same
    // sequence of side effects, so an external DMA pump produces the
    // same chip-side state as a CPU-driven byte loop would have.
    if (!scsi || !out)
        return false;
    if (scsi->bus.phase != scsi_data_in)
        return false;
    if (scsi->buf.size == 0)
        return false;
    *out = scsi_next_byte(scsi); // decrements buf.size
    // REQ/ACK handshake (MR_DMA pop path only).  A real SCSI target in
    // DATA IN asserts /REQ whenever it has another byte ready for the
    // initiator: after each byte is ACK'd /REQ drops briefly and then
    // re-asserts for the next byte, and only stays low for good once the
    // target's data is exhausted (it then switches to STATUS).  We move
    // bytes synchronously, so the only externally-visible REQ state is the
    // *settled* one observed between DMA bursts — model that: /REQ stays
    // asserted while data remains (buf.size>0), and clears when the target
    // has nothing left.
    //
    // This is load-bearing for the IIfx bus-master scatter-gather READ:
    // after one SG segment's end-of-DMA, the driver (scsitask, poll at
    // $1004B2F4) waits for the target to still be REQ'ing before it reads
    // the SCSI phase and re-arms the next SG segment.  If /REQ were left
    // deasserted (the old unconditional clear), that poll times out, the
    // driver aborts the transfer with only the first segment delivered,
    // and the rest of a multi-page read is left as stale RAM — the source
    // of the residual "bad block" garbage on large (>1 segment) reads.
    if (scsi->controller_ops && scsi->controller_ops->dma_mode && scsi->controller_ops->dma_mode(scsi->controller)) {
        if (scsi->buf.size > 0)
            scsi->bus.req = true;
        else
            scsi->bus.req = false;
    }
    // Eagerly transition to STATUS when the SCSI command's data has
    // been fully delivered (buf empty).  On real hardware the target
    // releases data-in as soon as it has no more data to hand the
    // initiator.  This matters specifically for A/UX's scsiirq on
    // the IIfx wrapper: it reads BSR at entry and uses BSR_PM to
    // distinguish "the chip just finished a command cleanly"
    // (PM=0 → SI_PHASE → kernel clears MR_DMA, so the next SCSI
    // READ produces a fresh MR_DMA 0→1 edge that reloads the
    // 343S0064-A internal DMA Address Counter from $100) from
    // "this DMA chunk is mid-transfer" (PM=1 → kernel leaves
    // MR_DMA set → next chunk's $100 write does NOT cause a counter
    // reload → chunks naturally concatenate at advancing physical
    // addresses).  Only fires on the bus-master DMA pop path; the
    // CPU's PIO/pseudo-DMA reads of $060 go through read_uint8
    // case ODR (which calls scsi_next_byte directly) and are unaffected.
    if (scsi->buf.size == 0)
        scsi_phase_status(scsi, STATUS_GOOD);
    return true;
}

bool scsi_peek_data_in_byte(const scsi_t *scsi, size_t index, uint8_t *out) {
    if (!scsi || !out || scsi->bus.phase != scsi_data_in || index >= scsi->buf.size)
        return false;
    *out = scsi->buf.data[scsi->buf.pos + index];
    return true;
}

// Take one DATA OUT / COMMAND byte onto the bus.
//
// This is the wire's half: stage the byte, and when the phase's expected count
// is reached, dispatch -- scsi_run_cmd for a complete CDB, scsi_command_complete for a
// complete payload.  No chip is involved.
void scsi_bus_accept_data_out_byte(scsi_t *scsi, uint8_t value) {
    if (!scsi)
        return;
    scsi_bus_settle_poll(scsi);
    // No REQ, no transfer.  An initiator cannot complete a handshake the
    // target is not asking for, so a byte offered here goes nowhere -- which is
    // exactly what happens to A/UX's blind primer on real hardware, and why
    // this model needs no knowledge of who wrote it.
    if (!scsi->bus.req)
        return;
    // Nor does a byte offered outside COMMAND / DATA OUT, or past the count
    // the target asked for: on the wire the target has changed phase and
    // the initiator's handshake goes nowhere.  A front-end that keeps
    // pushing (MESH with a transfer count larger than a MODE SELECT's
    // parameter list) is the initiator's problem, not a reason to abort.
    if ((scsi->bus.phase != scsi_command && scsi->bus.phase != scsi_data_out) || scsi->buf.size >= scsi->buf.max) {
        LOG_OBJ(scsi->bus_object, 2, "data-out byte $%02X dropped (phase %d, %zu/%zu staged)", value,
                (int)scsi->bus.phase, (size_t)scsi->buf.size, (size_t)scsi->buf.max);
        return;
    }
    scsi->buf.data[scsi->buf.size++] = value;

    if (scsi->bus.phase == scsi_command) {
        if (scsi->buf.size == scsi_cmd_size(scsi->buf.data[0]))
            scsi_run_cmd(scsi);
    } else if (scsi->buf.size == scsi->buf.max) {
        scsi_command_complete(scsi);
    }
}

// A bus-master front-end pushing one byte of a DATA OUT transfer.
//
// All four controllers call this.  Until the bus was separated from the 5380 it
// ran unconditionally through that chip's auto-handshake model -- ODR, the
// BLIND priming gate, the "Start DMA Send" arm gate -- which meant a Quadra's
// 53C96, a Power Macintosh's SCRIPTS engine and MESH were all pushing bytes
// through the register semantics of a chip their machines do not contain.  It
// worked only because this function set the arm flag first, so every gate
// happened to pass.
//
// Now the byte takes the controller's own data path only where the controller
// has one (data_out_byte): the 5380's, which the IIfx's SDMA engine genuinely
// needs (ncr5380_data_out_byte).  Everyone else goes straight onto the wire.
void scsi_push_data_out_byte(scsi_t *scsi, uint8_t byte) {
    if (!scsi)
        return;
    if (scsi->controller_ops && scsi->controller_ops->data_out_byte)
        scsi->controller_ops->data_out_byte(scsi->controller, byte);
    else
        scsi_bus_accept_data_out_byte(scsi, byte);
}

bool scsi_external_select(scsi_t *scsi, int target) {
    if (!scsi || target < 0 || target > 7)
        return false;
    if (!scsi_device_present(scsi, (unsigned)target)) {
        // No device: the front-end times out; the bus records the attempt
        // as the 5380 path does (the Macintosh host is ID 7)
        if (log_event_on(&scsi_ev_select))
            log_event(&scsi_ev_select, bay_object(scsi, target), 7u, (unsigned)target, 1u);
        return false;
    }
    if (scsi->bus.phase != scsi_bus_free)
        scsi_phase_free(scsi); // a stuck prior transaction never blocks a select
    scsi->bus.initiator = 7; // Macintosh host ID
    scsi->bus.target = target;
    scsi_phase_arbitration(scsi);
    scsi_phase_selection(scsi);
    scsi_phase_command(scsi);
    return true;
}

void scsi_external_data_in_complete(scsi_t *scsi) {
    if (!scsi || scsi->bus.phase != scsi_data_in || scsi->buf.size != 0)
        return;
    scsi_phase_status(scsi, STATUS_GOOD);
}

int scsi_external_status_byte(scsi_t *scsi) {
    if (!scsi || scsi->bus.phase != scsi_status)
        return -EINVAL;
    int status = scsi->bus.data;
    scsi_phase_message_in(scsi, 0x00); // COMMAND COMPLETE
    return status;
}

int scsi_external_message_byte(scsi_t *scsi) {
    if (!scsi || scsi->bus.phase != scsi_message_in)
        return -EINVAL;
    return scsi->bus.data;
}

void scsi_external_release(scsi_t *scsi) {
    if (!scsi)
        return;
    scsi_phase_free(scsi);
}

void scsi_external_refuse(scsi_t *scsi, int target, uint8_t key, uint8_t asc, uint8_t ascq) {
    if (!scsi)
        return;
    scsi->buf.size = scsi->buf.max = scsi->buf.pos = 0;
    scsi_phase_free(scsi);
    scsi_set_sense(scsi, target, key, asc, ascq);
}

// Eject the medium currently in the SCSI device at `id` (0..6).  Mirrors
// the START/STOP UNIT eject path: clear the medium pointer, set the
// medium-not-present unit attention so the host sees a fresh transition.
// Returns 1 on success, 0 if the slot was already empty, a negative errno on error.
int scsi_eject_device(scsi_t *scsi, int id) {
    if (!scsi || id < 0 || id > 6)
        return -EINVAL;
    if (!scsi->device_images[id])
        return 0;

    // PREVENT MEDIUM REMOVAL inhibits BOTH routes out of the drive, so the
    // check lives here rather than in one caller.  CDU-541 manual S5.2.14: "A
    // prevent bit of one will inhibit the removal of the caddy by use of a
    // command through the interface OR BY USE OF THE EJECT BUTTON.  The
    // emergency release mechanism will not be overridden."
    //
    // The guest's START/STOP UNIT used to consult the flag and the host's
    // device[N].eject() did not, so the same locked drive answered differently
    // depending on which side asked.  One rule, one place; the callers only
    // translate the answer into their own vocabulary.
    //
    // (The emergency release -- the paperclip hole -- is the documented
    // override, and is deliberately not modelled: nothing asks for it, and
    // inventing a force path is how the two answers diverged in the first
    // place.)
    if (scsi->devices[id].prevent_removal)
        return -EBUSY;

    image_t *img = scsi->device_images[id];
    scsi->device_images[id] = NULL;
    // The bay owns the image: closed now, as the floppy's eject does, so the
    // file is free at once; one with writes is listed as ejected
    // (media.h).
    ejected_release(system_running(), img);
    // Deliberately NOT clearing prevent_removal: S5.2.14 terminates the lock on
    // ALLOW, BUS DEVICE RESET or a reset condition, and never on removal.  It
    // cannot be set here anyway -- the check above returned, and a locked-but-
    // empty drive is unreachable now that both routes honour the lock (PREVENT
    // on an empty drive is refused, and reset and attach clear it).
    // Removal raises NO unit attention.  The CDU-541 manual 4.1.3 lists exactly
    // four causes -- power-on, reset, *insertion* of a caddy with successful TOC
    // recovery, and MODE SELECT from another initiator -- and its UNIT ATTENTION
    // table has no code for removal.  An empty bay is a persistent NOT READY
    // state instead, handled in scsi_run_cmd for as long as it lasts.  That lifetime
    // is the point: a UNIT ATTENTION is a one-shot cleared by the first CHECK
    // CONDITION, so a guest that ejected, took one error and retried used to
    // find the second command succeeding against an empty drive.
    scsi_notify_media(scsi, id, false);
    return 1;
}

// The three phase lines, as ANSI X3.131-1986 Table 5-1 encodes them.

bool scsi_bus_req(const scsi_t *scsi) {
    scsi_bus_settle_poll((scsi_t *)scsi);
    return scsi && scsi->bus.req;
}

bool scsi_bus_bsy(const scsi_t *scsi) {
    return scsi && scsi->bus.bsy;
}

int scsi_get_bus_phase(const scsi_t *scsi) {
    scsi_bus_settle_poll((scsi_t *)scsi);
    return scsi ? (int)scsi->bus.phase : 0;
}

// The settle poll moves only REQ, never the phase, so an inspection reads the
// phase as it stands.
int scsi_get_bus_phase_peek(const scsi_t *scsi) {
    return scsi ? (int)scsi->bus.phase : 0;
}

int scsi_get_bus_target(const scsi_t *scsi) {
    return scsi ? scsi->bus.target : -1;
}

int scsi_get_bus_initiator(const scsi_t *scsi) {
    return scsi ? scsi->bus.initiator : -1;
}

bool scsi_device_present(const scsi_t *scsi, unsigned which) {
    return scsi_device_type(scsi, which) != scsi_dev_none;
}

// Whether a medium is in the slot: its image (not stored, so nothing on a
// load can disagree with it).
bool scsi_device_medium_present(const scsi_t *scsi, unsigned which) {
    if (!scsi || which > 7)
        return false;
    return scsi->device_images[which] != NULL;
}

struct image *scsi_device_image(const scsi_t *scsi, unsigned which) {
    if (!scsi || which > 7 || scsi->devices[which].type == scsi_dev_none)
        return NULL;
    return scsi->device_images[which];
}
