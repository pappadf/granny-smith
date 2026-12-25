// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// scsi_internal.h
// Shared internals for the SCSI subsystem (controller + device modules).

#ifndef SCSI_INTERNAL_H
#define SCSI_INTERNAL_H

#include "common.h"
#include "image.h"
#include "image_class.h"
#include "scsi.h"
#include "scsi_msgsession.h"

#include <stdbool.h>
#include <stdint.h>

// ============================================================================
// Constants and Macros
// ============================================================================

// Register offsets (NCR 5380, active-low accent notation from [5])
#define CDR   0 // current scsi data register
#define ODR   0 // output data register
#define ICR   1 // initiator command register
#define MR    2 // mode register
#define TCR   3 // target command register
#define CSR   4 // current scsi bus status register
#define SER   4 // select enable register
#define BSR   5 // bus and status register
#define DMA   5 // start dma send
#define TDMA  6 // start dma target receive
#define IDR   6 // input data register
#define IDMA  7 // start dma initiator receive
#define RESET 7 // reset parity/interrupt

// Initiator command register bits
#define ICR_DB  0x01 // assert data bus
#define ICR_ATN 0x02 // assert ATN
#define ICR_SEL 0x04
#define ICR_BSY 0x08
#define ICR_ACK 0x10
#define ICR_LA  0x20
#define ICR_AIP 0x40
#define ICR_RST 0x80

// Mode register bits
#define MR_ARBITRATE 0x01
#define MR_DMA       0x02
#define MR_TARGET    0x40 // target mode

// Target command register bits (NCR 5380 S6.4, register 3).  The manual spells
// the low four "ASSERT <signal>"; bits 0-2 carry the same MSG/C-D/I-O encoding
// the wire uses, which is why scsi_phase_match() can compare them against
// CSR[4..2] shifted down by two.
#define TCR_IO  0x01 // bit 0: assert I/O
#define TCR_CD  0x02 // bit 1: assert C/D
#define TCR_MSG 0x04 // bit 2: assert MSG
#define TCR_REQ 0x08 // bit 3: assert REQ ("no meaning when operating as an Initiator")
// Bit 7 is an NCR 53C80 extension, not a 5380 bit: "The NCR 53C80 uses bit 7 of
// this register to determine when the last byte of a DMA transfer is sent to
// the SCSI bus.  This flag is necessary since the End of DMA bit in the Bus and
// Status Register only reflects when the last byte was received from the DMA."
#define TCR_LBS 0x80 // bit 7: last byte sent (53C80)

// Current SCSI bus status register bits
#define CSR_SEL 0x02
#define CSR_IO  0x04
#define CSR_CD  0x08
#define CSR_MSG 0x10
#define CSR_REQ 0x20
#define CSR_BSY 0x40
#define CSR_RST 0x80

// Bus and status register bits (NCR 5380/53C80 BSR, read-only register 5)
#define BSR_ACK  0x01 // bit 0: ACK sensed on bus
#define BSR_ATN  0x02 // bit 1: ATN sensed on bus
#define BSR_BE   0x04 // bit 2: busy error (unexpected loss of BSY)
#define BSR_PM   0x08 // bit 3: phase match (bus phase matches TCR)
#define BSR_INT  0x10 // bit 4: interrupt request active (/IRQ asserted)
#define BSR_PE   0x20 // bit 5: parity error
#define BSR_DR   0x40 // bit 6: DMA request (data ready for DMA transfer)
#define BSR_EDMA 0x80 // bit 7: end of DMA

// SCSI command opcodes
#define CMD_TEST_UNIT_READY  0x00
#define CMD_REZERO_UNIT      0x01
#define CMD_REQUEST_SENSE    0x03
#define CMD_FORMAT_UNIT      0x04
#define CMD_READ             0x08
#define CMD_WRITE            0x0A
#define CMD_SEEK_6           0x0B
#define CMD_INQUIRY          0x12
#define CMD_MODE_SELECT      0x15
#define CMD_RESERVE          0x16
#define CMD_RELEASE          0x17
#define CMD_MODE_SENSE       0x1A
#define CMD_START_STOP_UNIT  0x1B
#define CMD_SEND_DIAGNOSTIC  0x1D
#define CMD_PREVENT_ALLOW    0x1E
#define CMD_READ_CAPACITY    0x25
#define CMD_READ_10          0x28
#define CMD_WRITE_10         0x2A
#define CMD_SEEK_10          0x2B
#define CMD_WRITE_VERIFY     0x2E
#define CMD_VERIFY           0x2F
#define CMD_READ_SUB_CHANNEL 0x42
#define CMD_READ_TOC         0x43
#define CMD_READ_HEADER      0x44
#define CMD_PLAY_AUDIO_10    0x45
#define CMD_PLAY_AUDIO_MSF   0x47
#define CMD_PAUSE_RESUME     0x4B
#define CMD_READ_12          0xA8
#define CMD_MODE_SENSE_10    0x5A

// Sony vendor commands (CDU-8002 proprietary)
#define CMD_SONY_READ_TOC        0xC1
#define CMD_SONY_PLAYBACK_STATUS 0xC4
#define CMD_SONY_PAUSE           0xC5
#define CMD_SONY_PLAY_TRACK      0xC6
#define CMD_SONY_PLAY_MSF        0xC7
#define CMD_SONY_PLAY_AUDIO      0xC8
#define CMD_SONY_PLAYBACK_CTRL   0xC9

// SCSI messages
#define MSG_CMD_COMPLETE 0x00

// SCSI status codes
#define STATUS_GOOD            0x00
#define STATUS_CHECK_CONDITION 0x02

// Sense keys
#define SENSE_NO_SENSE        0x00
#define SENSE_NOT_READY       0x02
#define SENSE_MEDIUM_ERROR    0x03
#define SENSE_ILLEGAL_REQUEST 0x05
#define SENSE_UNIT_ATTENTION  0x06
#define SENSE_DATA_PROTECT    0x07
// "MISCOMPARE.  Indicates that the source data did not match the data read
// from the medium" (X3.131-1994 table 69).  The one result a VERIFY with
// BytChk set can report that a plain medium verification cannot.
#define SENSE_MISCOMPARE 0x0E

// Additional sense codes (ASC)
#define ASC_NO_ASC               0x00
#define ASC_WRITE_FAULT          0x03
#define ASC_INVALID_OPCODE       0x20
#define ASC_LBA_OUT_OF_RANGE     0x21
#define ASC_INVALID_FIELD_IN_CDB 0x24
#define ASC_LUN_NOT_SUPPORTED    0x25 // LOGICAL UNIT NOT SUPPORTED
// 26h, for a bad value inside the DATA OUT parameter list rather than the CDB.
// X3.131-1994 S8.2.8 makes it MODE SELECT's answer to a field reported as not
// changeable, an unsupported block descriptor value, or a page length that does
// not match MODE SENSE; the CDU-541 manual S5.2.2 names it for both of the
// cases that drive has.
#define ASC_INVALID_FIELD_IN_PARAM_LIST 0x26
// X3.131-1994 table 71: 1Dh/00h MISCOMPARE DURING VERIFY OPERATION, for
// device types "D W O" -- direct-access among them.
#define ASC_MISCOMPARE_VERIFY  0x1D
#define ASC_WRITE_PROTECTED    0x27
#define ASC_NOT_READY_TO_READY 0x28
// "Power on, reset or BUS DEVICE RESET occurred" -- the third of the three
// codes the CDU-541 manual lists under UNIT ATTENTION (6h), and what a bus
// reset raises on every target (ANSI X3.131-1986 S6.1.3).
#define ASC_POWER_ON_OR_RESET  0x29
#define ASC_MEDIUM_NOT_PRESENT 0x3A
// The SONY caddy drives (the AppleCD SC Plus's CDU-8002 and the families
// before SCSI-2 tray loading, scsi_cdrom.c) speak the CDU-541 manual's sense
// vocabulary, not SCSI-2's.  That manual's NOT READY (2h) table has no 0x3A at
// all -- an empty bay is vendor code 0xB0, "Caddy not inserted in drive"
// (CDU-541 SCSI manual, sense code tables).  Apple's CD-ROM driver was written
// against these drives, so 0xB0 is what it expects to see from them.
#define ASC_SONY_CADDY_NOT_INSERTED 0xB0
// Refusing an eject because PREVENT MEDIUM REMOVAL is latched.  CDU-541 manual
// S5.2.33: "the sense key will be set to ILLEGAL REQUEST, and the additional
// sense code set to PREVENT BIT SET", which its ILLEGAL REQUEST (5h) table
// numbers 0x80.  SCSI-2's 0x53/0x02 MEDIUM REMOVAL PREVENTED is a different
// vocabulary and does not appear anywhere in this drive's tables.
#define ASC_SONY_PREVENT_BIT_SET 0x80
// The SCSI-2 counterpart, for the tray drives: X3.131-1994 table 71,
// 53h/02h MEDIUM REMOVAL PREVENTED, device types "DT WR OM".
#define ASC_MEDIUM_LOAD_EJECT_FAILED  0x53
#define ASCQ_MEDIUM_REMOVAL_PREVENTED 0x02
#define ASC_INCOMPATIBLE_MEDIUM       0x30
// X3.131-1994 table 71: 11h/00h UNRECOVERED READ ERROR -- the READ-side
// counterpart of WRITE FAULT, for an in-range read the backing store failed.
#define ASC_UNRECOVERED_READ_ERROR 0x11

// FORMAT UNIT's defect list header: reserved, reserved, then a 16-bit length
// of the defect descriptors that follow (X3.131-1986 table 8-5).  The target
// reads this much before it knows how long the DATA OUT phase really is.
#define SCSI_FORMAT_DEFECT_HEADER 4

// Block size and buffer limits
#define BLOCK_SIZE 512
#define BUF_LIMIT  (BLOCK_SIZE * 256)
// Largest CDB cmd_size() can ask for: a group 5 (twelve-byte) command.  This
// only sizes the expected-byte count for the COMMAND phase; buf.data itself is
// a BUF_LIMIT allocation, so the slot costs nothing.
#define MAX_CMD_SIZE 12

// ============================================================================
// Type Definitions
// ============================================================================

// SCSI bus phases are declared in the public scsi.h (external bus
// masters need them for the bus-master helpers).

// SCSI device type (HD vs CD-ROM)
enum scsi_device_type {
    scsi_dev_none = 0,
    scsi_dev_hd,
    scsi_dev_cdrom,
};

// Forward typedef (matches scsi.h)
typedef struct scsi scsi_t;

// SCSI controller state (NCR 5380 emulation)
// Per-slot back-link stored on scsi_t so each device entry object's
// instance_data can recover (scsi, slot) in one indirection.
typedef struct {
    struct scsi *scsi;
    int slot;
} scsi_device_link_t;

typedef struct scsi_5380 scsi_5380_t;

struct scsi {

    /* Plain POD fields first (no pointers) */
    struct {
        scsi_phase_t phase;
        scsi_phase_t saved_phase; // phase before MESSAGE OUT (phase_resume returns to it)
        int initiator;
        int target;
        // REQ and BSY are bus signals, not chip state.  They used to be
        // stored only inside the 5380's CSR, which is why the bus wrote that
        // register on every phase change.
        bool req;
        bool bsy;
        // The byte the target is currently presenting on the data lines --
        // the status byte, then the completion message.  Also wire state: the
        // 5380 returns it from CDR, the external-initiator API reads it
        // directly, and it used to be stored in the 5380's register.
        uint8_t data;
        uint8_t saved_data; // the status or message byte presented before MESSAGE OUT
        // A target does not turn a WRITE command into a data phase the instant
        // the last CDB byte lands: it has to prepare.  Our model used to, which
        // is the whole reason the 5380 grew a primer gate -- A/UX writes a
        // blind $00 to the pseudo-DMA port immediately after issuing the
        // command, long before any real disk is ready, and on real hardware
        // that byte goes nowhere because the target has not entered DATA OUT
        // and is not asserting REQ.  Here it landed as payload byte 0 and
        // shifted the transfer.
        //
        // So the transition is scheduled instead.  `data_out_pending` is the
        // window between "the CDB is complete" and "the target is ready for
        // data"; REQ is low throughout it, and a byte offered with REQ low is
        // not transferred -- that is the handshake, not a heuristic.
        bool data_out_pending;
        uint64_t data_out_ready_cy; // cpu cycle at which the target is ready
    } bus;

    struct { // information about current/pending command
        uint8_t opcode; // opcode
        int lun; // logical unit number
        // Unsigned, because every CDB field they hold is.  These were `int`,
        // and a 10-byte decode building `data[2] << 24` overflowed it for any
        // byte >= 0x80 -- undefined behaviour, and UBSan says so:
        //
        //   scsi_bus.c:719: left shift of 128 by 24 places cannot be
        //   represented in type 'int'
        //
        // It produced the right answer anyway, because scsi_blocks_ok casts
        // back through uint32_t and carries a comment explaining why it has
        // to.  Fixing the type removes the need for that compensation, and
        // makes the %u the LOG lines already use correct rather than lucky.
        //
        // tl is 32 bits rather than the CDB's 16 so the same is true of it and
        // so the assignments below do not narrow.
        uint32_t lba; // logical block address
        uint32_t tl; // transfer length
    } cmd;

    // The device records: plain data (the media they hold are in
    // device_images[], below the saved block), saved whole with the rest.
    struct {
        unsigned char vendor_id[8 + 1];
        unsigned char product_id[16 + 1];
        unsigned char revision[4 + 1];
        enum scsi_device_type type;
        bool read_only;
        uint16_t block_size; // 512 for HD, 2048 for CD-ROM (switchable)
        // What block_size returns to on a hard RESET.  MODE SELECT can change
        // the live one at runtime -- A/UX switches the CD-ROM to 512-byte
        // blocks that way -- and ANSI X3.131-1986 S5.2.2.1 requires a reset to
        // "Return any SCSI device operating modes (MODE SELECT, PREVENT/ALLOW
        // MEDIUM REMOVAL commands, etc) to their default conditions".
        uint16_t default_block_size;
        bool unit_attention; // pending UNIT ATTENTION
        bool prevent_removal; // PREVENT/ALLOW MEDIUM REMOVAL state
        struct {
            uint8_t key; // sense key
            uint8_t asc; // additional sense code
            uint8_t ascq; // additional sense code qualifier
        } sense;
    } devices[8];

    // A loopback/terminator card fitted to the bus.  A property of the WIRE --
    // a card is plugged in or it is not -- even though the only thing that can
    // observe it is a chip reading its own data register.  Last field of the
    // plain-data block, so it rides the single checkpoint write with the rest.
    bool loopback;

    /* Buffer metadata and pointer (data is a pointer, so placed after POD fields)
     * Note: max/size are part of the non-pointer metadata but the struct contains
     * a pointer, so buf is placed after the POD region and handled separately.
     */
    struct { // buffer to hold incoming/outgoing data
        uint8_t *data; // byte array
        size_t max; // expected byte count for the active phase
        size_t size; // bytes currently staged (data-out) / remaining (data-in)
        size_t cap; // allocated capacity of `data` (>= BUF_LIMIT, grows on demand)
        size_t pos; // data-in read cursor: index of the next byte to deliver
    } buf;

    // The NCR 5380 driving this bus, or NULL on the machines that have none.
    // The Quadras, the AVs, the PowerMacs and the Network Servers all used to
    // carry a full 5380 register file inside this struct and never touch it,
    // because the chip and the wire were one allocation.
    //
    // This is the bus knowing what is attached to it, which is the direction
    // the dependency should run.  The other three controllers need no such
    // pointer: they are pure clients, driving the bus through scsi.h and
    // reading it through scsi_get_bus_phase().
    // ---- NOT saved -------------------------------------------------------

    // The medium in each slot.  Held out here rather than inside devices[] so
    // that array stays pure plain data and rides in the single block above --
    // a pointer in the middle of it is what forced this file's checkpoint to
    // be a hand-written per-field loop, and what let fields be forgotten.
    // The filename is saved separately and the image re-opened on restore.
    image_t *device_images[8];

    // The CD-ROM drive model at each target: NULL for a target that is not a
    // CD-ROM drive, or one whose identity matches no descriptor (it answers as
    // the SONY SCSI-1 family, the behaviour every drive had before models).
    // A construction parameter (the description's drive model), so it stays
    // out of the saved block and a load leaves it as the build seated it.
    const scsi_cd_drive_t *cd_drive[8];

    // The bays the machine's configuration declares on this bus
    // (scsi_declare_bay): each is a device[n] object whether or not a medium
    // is in it.  Configuration, so not saved: a restore builds them again
    // from the description.
    struct {
        bool declared;
        bool cd; // a CD-ROM drive's bay, else a hard disk's
        char label[64]; // "ID 0 · Internal hard disk bay"
        char position[112]; // "Internal SCSI · ID 0 · Internal hard disk bay"
    } bays[8];

    // The controller's class operations (scsi_set_controller): what the bus
    // calls when its selection time-out fires.  Static wiring, set when the
    // controller is attached; the armed time-out itself is the bus's pending
    // event in the scheduler's block.
    const scsi_controller_ops_t *controller_ops;

    // The machine's scheduler (NULL in the unit suites, which have no time):
    // the bus's events are its, registered when the bus is built.
    struct scheduler *sched;
    sched_event_t ev_drq_service, ev_status_irq, ev_select_timeout; // its event types (scheduler handles)

    scsi_5380_t *chip5380;

    struct object *object; // top-level scsi node
    void *controller; // the chip that drives the bus when it is not the 5380 (a 53C96), or NULL
    struct object *bus_object; // scsi.bus child
    struct object *devices_object; // scsi.device collection
    struct object *device_objects[8]; // per-slot entry objects
    image_node_t image_nodes[8]; // each device as a bay: this bus and the slot (image_class.h)
    // Per-slot back-link used as instance_data on each device entry
    // object so accessors can recover (scsi, slot) cheaply.
    scsi_device_link_t device_links[8];

    // Log state, after the saved prefix and never saved: a command in flight
    // across a load ends with span 0
    struct {
        uint32_t cmd_span; // the command in flight (0: none)
        uint32_t op_span; // the controller operation that started it (its parent)
        int pending_select; // target of a selection nobody answered (-1: none)
        bool in_rw; // a READ or WRITE logs its own data record, with host time
        uint32_t bytes_in, bytes_out; // data moved by the command in flight
        uint8_t signals; // the BSY/REQ levels last logged (0xFF: none yet)
    } log;
};

// The controller operation running on `bus` (a 53C96 sequence command, a
// MESH sequence, a SCRIPTS run, a DMA transfer), as the parent span of the
// bus commands it starts; 0 when it ends
void scsi_bus_set_op_span(scsi_t *bus, uint32_t span);

// Logs a selection nobody answered (the 5380, whose driver times out itself)
void scsi_bus_log_select_timeout(scsi_t *bus, int target);

// ============================================================================
// The NCR 5380
// ============================================================================
//
// A controller attached to a bus, exactly like the 53C96, the 53C825 SCRIPTS
// engine and MESH.  It used to BE the bus: this register file and all of the
// pin, DMA and priming state below lived inside struct scsi.
struct scsi_5380 {
    // ---- plain data, saved as one block ----------------------------------
    // Everything up to the first pointer is written in a single
    // system_write_checkpoint_data() call, the same shape via_t, scc_t and
    // rtc_t use.  Adding a field here is enough to make it survive a restore;
    // adding one below the line is a deliberate statement that it should not.
    // The stored registers.  CSR and the current data are bus state, built on
    // read (csr_from_bus, bus.data); BSR keeps only its latched bits here.
    struct {
        uint8_t odr;
        uint8_t icr;
        uint8_t mr;
        uint8_t tcr;
        uint8_t ser;
        uint8_t bsr;
    } reg;

    // Tracked output pin states (active-low: true = asserted = pin driven low)
    bool irq_active;
    bool drq_active;
    // Buffer size at the last DRQ re-pulse; used to detect the host beginning
    // to drain a block so the re-pulse stops (one wake per block).
    uint32_t drq_pulse_last_size; // fixed width: saved
    // Internal end-of-DMA flag (phase changed while DMA active)
    bool end_of_dma;
    // A latched SCSI bus RST interrupt.  NCR 5380 design manual S8.3: "The NCR
    // 5380 generates an interrupt when the RST signal (pin 16) transitions to
    // true. ... This interrupt also occurs after setting the ASSERT RST bit
    // (port 1, bit 7).  THIS INTERRUPT CANNOT BE DISABLED."  Held separately
    // from the DMA-mode sources because it is the one source that does not
    // consult the Mode Register -- a reset has just cleared MR, so deriving it
    // from MR is how it went missing.  Cleared by reading the Reset
    // Parity/Interrupt register (S6.9), like the other latches.
    bool rst_irq;
    // The /IRQ latch (S6.9: held until the Reset Parity/Interrupt read or a
    // chip reset).  The DMA-mode sources set it on an edge, not a level: a
    // phase mismatch when REQ goes true (S8.5) and the end of DMA (S8.2).  The
    // prev_* fields are the bus state at the last evaluation, from which
    // scsi_update_irq detects those edges.
    bool irq_latch;
    bool prev_req;
    bool prev_eop;
    uint8_t prev_phase;
    // Arbitration in progress: ICR bit 6 on a read, from MR.ARBITRATE being set
    // until it is reset (S6.2)
    bool aip;
    bool dma_write_armed;
    bool dma_out_engine_started;
    uint8_t cdr_pipeline[3];
    int cdr_idx;
    // The MESSAGE OUT the initiator is sending and the target's reply to it
    // (scsi_msgsession.c, the conversation MESH and the 53C8xx hold too).
    // Plain data, so a checkpoint between two message bytes keeps the bytes.
    scsi_msgsession_t msg;

    // ---- NOT saved -------------------------------------------------------
    // Runtime pointers: set when the machine is built.  Its DRQ
    // service event type is registered when the chip is attached
    // (scsi_5380_attach), on the bus's scheduler.
    scsi_t *bus;
    line_t irq_line; // the /IRQ output, active high (ncr5380_irq_line)
    line_t drq_line; // the DRQ output, active high (ncr5380_drq_line)
};

// ============================================================================
// The seam between the bus (scsi_bus.c) and the NCR 5380 (scsi.c)
// ============================================================================
//
// These two lists ARE the coupling, written down so it can be seen and reduced.
// Every other controller -- the 53C96, the 53C825 SCRIPTS engine, MESH -- needs
// none of the first list: they drive the bus through the initiator API in
// scsi.h (select / push / pop / status / message / release) and read phase
// through scsi_get_bus_phase().  The 5380 needs twelve bus internals because it
// grew up inside the bus's own translation unit rather than as a client of it.
//
// Narrowing the first list is the measure of progress on that.

// Bus internals the 5380 still reaches for.
size_t cmd_size(uint8_t opcode);
void command_complete(scsi_t *scsi);
uint8_t next_byte(scsi_t *scsi);
void phase_arbitration(scsi_t *scsi);
void phase_command(scsi_t *scsi);
void phase_free(scsi_t *scsi);
void phase_message_out(scsi_t *scsi);
void phase_resume(scsi_t *scsi);
const char *phase_name(int p);
void phase_selection(scsi_t *scsi);
void run_cmd(scsi_t *scsi);
bool scsi_buf_ensure(scsi_t *scsi, size_t bytes);

// 5380 services the bus calls back into.  Three of these are the chip's
// interrupt and DRQ wiring, which the bus pokes when a phase changes; the
// fourth is the pseudo-DMA byte path.  A bus that did not know which chip was
// attached would not need any of them -- see the notes in scsi_bus.c.
void scsi_cancel_drq_service(scsi_t *scsi);
void scsi_odr_auto_handshake_byte(scsi_t *scsi, uint8_t value);
void scsi_update_drq(scsi_t *scsi);
void scsi_update_irq(scsi_t *scsi);
void scsi_5380_entered_status(scsi_t *scsi, bool from_data_in);
void scsi_5380_entered_data_out(scsi_t *bus);
void scsi_5380_bus_freed(scsi_t *bus);
void scsi_5380_dma_push_byte(scsi_t *bus, uint8_t byte);
void scsi_bus_accept_data_out_byte(scsi_t *scsi, uint8_t value);
// Register the bus's own event types with its scheduler (scsi_init_named).
void scsi_bus_register_events(scsi_t *bus);

// ============================================================================
// Phase Transition Helpers (defined in scsi_bus.c, used by scsi_cdrom.c)
// ============================================================================

// Transition SCSI bus to data-in phase (target to initiator)
// Phase names, indexed by scsi_phase_t.  Defined in scsi_bus.c; the object
// model in scsi.c renders the enum from the same table.
extern const char *const SCSI_PHASE_NAMES[];

void phase_data_in(scsi_t *scsi, int bytes);

// Transition SCSI bus to data-out phase (initiator to target)
void phase_data_out(scsi_t *scsi, int bytes);

// Let a pending DATA OUT settle become visible if its time has come.  Called
// from every point that can observe the phase or offer a byte.
void scsi_bus_settle_poll(scsi_t *scsi);

// Transition SCSI bus to status phase
void phase_status(scsi_t *scsi, uint8_t status);

// Transition SCSI bus to message-in phase
void phase_message_in(scsi_t *scsi, uint8_t message);

// Arm a DATA IN phase for a response of `have` bytes against the allocation
// length `alloc` the CDB carried.  Returns the number of bytes armed; 0 means
// the bus went straight to STATUS GOOD and there is no buffer for the caller to
// fill.
//
// AUTHORITY: an allocation length is a ceiling, never a request.  ANSI
// X3.131-1986 says so once per command -- "the target shall terminate the DATA
// IN phase when allocation length bytes have been transferred or when all
// available data have been transferred to the initiator, whichever is less" --
// and the Sony CDU-541 manual S4.2.6 states it once for every CDB that carries
// one, in the section describing "the common parts of the CDB":
//
//   "An allocation length of zero indicates that no sense data will be
//    transferred.  This condition will not be considered as an error."
//
// So zero means zero.  It is a legal probe, not a cue to send the whole
// response (what five CD-ROM handlers used to do) and not a cue to substitute a
// default (INQUIRY substituted 36, REQUEST SENSE 18).  ANSI's REQUEST SENSE
// section is the one place that names a non-zero answer for a zero allocation
// -- "four bytes of sense data shall be transferred" -- but those four bytes
// are the NONEXTENDED sense format (Table 7-4), which this model does not
// implement: S7.1.2's implementors note frames it as how a target supporting
// both formats picks between them.  Returning four bytes of our extended ($70)
// block would be a truncated header, not that format, so zero is both the more
// faithful answer and the one the drive we advertise documents.
int scsi_data_in_alloc(scsi_t *scsi, int have, int alloc);

// scsi_data_in_alloc plus the fill: copies the first min(have, alloc) bytes
// of `src` into the freshly sized buffer in the same call, so no caller
// leaves DATA IN armed over an unfilled buffer.  Returns the length, as
// scsi_data_in_alloc does.
int scsi_data_in_copy(scsi_t *scsi, const void *src, int have, int alloc);

// Emit Apple's vendor-identification MODE SENSE page $30 into `buf`.  Shared by
// the hard-disk and CD-ROM paths; the identification STRING is not shared, and
// the reason is written out at the definition in scsi_bus.c.
int scsi_build_apple_page_30(uint8_t *buf, int page_control, const char *id, int id_len, int page_len);

// ============================================================================
// CD-ROM Device Functions (defined in scsi_cdrom.c, called from scsi.c)
// ============================================================================

// One MODE SENSE page a device answers: its code, whether only the 10-byte
// command has it, and the builder that writes it at `buf` for the page control
// value given, returning its length
typedef int (*scsi_mode_page_fn)(scsi_t *scsi, int target, int page_control, uint8_t *buf);
typedef struct {
    uint8_t code;
    bool ten_only;
    scsi_mode_page_fn build;
} scsi_mode_page_t;

// The longest MODE SENSE response either device builds (page 3Fh)
#define SCSI_MODE_SENSE_MAX 256

// The CD-ROM's MODE SENSE pages (scsi_cdrom.c), terminated by a NULL builder
extern const scsi_mode_page_t scsi_cdrom_mode_pages[];

// MODE SENSE(6) or (10) for the addressed device (scsi_bus.c)
void scsi_mode_sense(scsi_t *scsi, bool ten);

// Handle MODE SELECT(6) for CD-ROM device
void scsi_cdrom_mode_select(scsi_t *scsi);

// Handle REQUEST SENSE for any device
void scsi_cdrom_request_sense(scsi_t *scsi);

// Handle READ TOC command
void scsi_cdrom_read_toc(scsi_t *scsi);

// Sony vendor READ TOC (C1h) — CDU-541 TOC Data Format (6-byte descriptors).
void scsi_cdrom_read_toc_sony(scsi_t *scsi);

// Handle READ SUB-CHANNEL command
void scsi_cdrom_read_sub_channel(scsi_t *scsi);

// Handle READ HEADER command
void scsi_cdrom_read_header(scsi_t *scsi);

// Handle START/STOP UNIT command
void scsi_cdrom_start_stop_unit(scsi_t *scsi);

// Handle PREVENT/ALLOW MEDIUM REMOVAL command
void scsi_cdrom_prevent_allow(scsi_t *scsi);

// Set sense data for a device (used by scsi.c for shared error paths)
void scsi_set_sense(scsi_t *scsi, int target, uint8_t key, uint8_t asc, uint8_t ascq);

// Return CHECK CONDITION with sense data already set
void scsi_check_condition(scsi_t *scsi, uint8_t sense_key, uint8_t asc, uint8_t ascq);

// The firmware family of the CD-ROM drive at `target` (scsi_cdrom.c).  A
// CD-ROM target with no known drive model answers as the SONY SCSI-1 family.
const scsi_cd_family_t *scsi_cd_family_at(const scsi_t *scsi, int target);

// End the current command with the NOT READY answer `target` gives when it
// holds no medium: its drive family's code for a CD-ROM, SCSI-2's 3Ah MEDIUM
// NOT PRESENT for every other device (scsi_bus.c).
void scsi_check_no_medium(scsi_t *scsi, int target);

#endif // SCSI_INTERNAL_H
