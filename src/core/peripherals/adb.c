// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// adb.c
// The ADB (Apple Desktop Bus) every ADB family shares: its keyboard
// (address 2) and mouse (address 3), their registers, and the bus-level
// command dispatch each machine's transceiver drives (adb.h).  The
// transceivers are elsewhere: the II family's VIA-side one in
// adb_transceiver.c, Egret and Cuda over adb_mcu_link.c, the IIfx's SWIM
// IOP in iop_swim.c.

// ============================================================================
// Includes
// ============================================================================

#include "adb.h"
#include "checkpoint.h"
#include "host_input.h"
#include "key_queue.h"
#include "keyboard.h"
#include "log.h"
#include "object.h"
#include "ring.h"
#include "value.h"

#include <assert.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

// ============================================================================
// Constants and Macros
// ============================================================================

LOG_CLASS(adb_bus, .role = "adb");

// Default ADB device addresses assigned at power-on
#define KBD_DEFAULT_ADDR   2
#define MOUSE_DEFAULT_ADDR 3

// Default handler IDs.  The keyboard answers as an Apple Standard Keyboard
// ($01) although it sends the Extended Keyboard's key codes (an Extended
// Keyboard is $02, $03 with separate right-hand modifier codes); the mouse
// is the classic single-button Apple mouse ($01).
#define KBD_HANDLER_ID          0x01
#define KBD_HANDLER_ID_EXTENDED 0x02
#define MOUSE_HANDLER_ID        0x01

// The other handler ID the classic two-byte Apple Desktop Bus Mouse answers
// to: $02 is the 200 cpi variant of the same report format.
#define MOUSE_HANDLER_ID_200CPI 0x02

// Handler $04: the Apple Extended Mouse protocol.  Register 0 grows to four
// bytes -- buttons 2-5 and delta bits 7-12 in bytes 2 and 3 -- and Register 1
// holds an 8-byte device record (ID, resolution, class, button count).  The
// Cursor Device Manager in the 1992-and-later ROMs (CrsrDevReInit)
// asks every mouse for it, reads Register 1, and decodes the wide deltas in
// CrsrDevHandleADB, so one report can carry a whole frame's motion.
#define MOUSE_HANDLER_ID_EXTENDED 0x04

// The extended mouse's Register 1 record: what CrsrDevReInit copies into its
// CrsrDevRec.  72 counts per inch is the resolution it assumes for a plain
// handler-1 mouse, so one count is still one pixel; class 1 is classMouse.
static const uint8_t k_mouse_reg1[8] = {'g', 's', 'm', 's', 0x00, 72, 0x01, 0x01};

// The widest delta a 4-byte extended report carries: 13-bit two's complement.
#define MOUSE_EXT_DELTA_MAX 4095

// ADB command byte bit-field masks
#define CMD_ADDR_MASK 0xF0 // bits 7-4: target device address
#define CMD_TYPE_MASK 0x0C // bits 3-2: command type
#define CMD_REG_MASK  0x03 // bits 1-0: register number

// ADB command type codes (bits 3-2 of command byte)
#define CMD_TYPE_SENDRESET 0x00
#define CMD_TYPE_FLUSH     0x01
#define CMD_TYPE_LISTEN    0x02
#define CMD_TYPE_TALK      0x03

// Keyboard event queue size (ring buffer capacity)
// Mouse events waiting for their turn (adb_mouse_event): 16 button changes
// with motion between them
#define MOUSE_QUEUE_SIZE 32

// Keyboard idle response: no key event
#define KBD_NO_KEY 0xFF

// Mouse idle response bytes: no movement, button up
#define MOUSE_IDLE_B1 0x80 // bit 7 = 1 (button up), bits 6-0 = Y delta = 0
#define MOUSE_IDLE_B2 0x80 // bit 7 = 1 (reserved), bits 6-0 = X delta = 0

// ============================================================================
// Type Definitions (Private)
// ============================================================================

// Tracks the current ADB address and handler ID for a single device
typedef struct {
    uint8_t address;
    uint8_t handler;
    // Register 3 bit 13, Service Request enable.  Real per-device state, not
    // a constant: Guide 2e p. 326 -- "To disable a device's ability to
    // send a Service Request signal, set bit 13 in register 3 to 0 by using a
    // Listen Register 3 command with a Device Handler ID of $00... To enable
    // the Service Request ability, set this bit to 1."  Powers up set
    // (Table 8-15 marks bit 14 "always 1 if not used" and bit 13 the SRQ
    // enable; a device that never had it turned off can service-request).
    bool srq_enabled;
} adb_device_t;

// One mouse event waiting for its turn: a button change, or motion made at
// the level the event before it left, and the motion that came with it.
// `keys_ahead` is how many of the oldest queued key transitions the host made
// before a button change (see adb_next_input).
struct adb_mouse_ev {
    bool button;
    bool change;
    uint8_t keys_ahead;
    int dx, dy;
};

// The bus and its two devices; plain data first, so the checkpoint boundary
// at offsetof(adb_t, scheduler) covers it
struct adb {
    // === Plain data (checkpointed via memcpy up to `scheduler`) ===

    // The reply the last Talk prepared (8 bytes: an ADB register's most; the
    // extended mouse sends 4, its Register 1 record 8) and its length (0: no
    // device answered)
    uint8_t reply_buf[8];
    int reply_len;

    // Keyboard event queue (ADB Register 0 bytes), and how many of its oldest
    // bytes a prepared Talk R0 reply already carries (kbd_peeked): they stay
    // in the queue until the reply is delivered (kbd_commit), so a Talk the
    // host aborts before fetching anything leaves them to be re-presented.
    key_queue_t kbd_queue;
    uint8_t kbd_peeked;

    // Tracks which ADB keys are currently held to suppress auto-repeat
    bool kbd_pressed[128];
    // Register 2's LED bits (2:0, 0 = lit) as the host last wrote them with
    // Listen R2; until it does, LED 2 follows the Caps Lock key
    uint8_t kbd_leds;
    bool kbd_leds_written;
    // When each held key went down (a running count), so a re-report after
    // a bus reset or Flush replays the holds in the order they were made.
    uint32_t kbd_press_seq[128];
    uint32_t kbd_press_count;

    // Mouse state: deltas accumulated since last Talk R0; reset after each report
    int mouse_dx;
    int mouse_dy;
    bool mouse_button; // current button state (true = pressed)
    bool mouse_data_pending; // set by adb_mouse_event, cleared after auto-poll delivery
    // The button's level changed and no Talk R0 has carried it yet
    bool mouse_button_unreported;
    // The key transitions queued ahead of that change (adb_mouse_ev)
    uint8_t mouse_button_keys_ahead;
    // Host events that must not share a report with what is already there:
    // anything that follows an unreported button change, and a button change
    // that follows more motion than one report carries.  Each waits its
    // turn, so a press and release quicker than the host's poll are two
    // reports, not none, and each happens where the pointer was.  More motion
    // merges into a motion entry at the tail.  Empty whenever the host polls
    // faster than the input changes, which keeps the single-state behaviour
    // exactly.
    RING(struct adb_mouse_ev, MOUSE_QUEUE_SIZE) mouse_queue;
    // The host has read Register 1 while the mouse is in handler $04: its
    // driver knows the extended format, so reports may use the wide deltas.
    // MkLinux DR3 selects handler $04 for its middle and right buttons but
    // never reads Register 1 and decodes only bits 0-6 of each delta, so
    // until then reports stay within the classic +-63 (adb_mouse.c, POS()).
    bool mouse_ext_identified;

    // Device register 3 state (address + handler ID) for keyboard and mouse
    adb_device_t kbd;
    adb_device_t mouse;

    // Aborted-mouse-Talk recovery.  prepare_mouse_reply consumes the deltas it
    // reports, but a host may walk away from a Talk without fetching the reply
    // (the Mac ROM's SRQ scan does, through the VIA-side transceiver); these
    // fields let adb_reply_abandoned put them back.  (The keyboard's bytes are
    // only peeked until delivery: kbd_peeked.)
    bool reply_from_mouse; // reply_buf holds freshly-consumed mouse deltas
    int mouse_reply_dx, mouse_reply_dy; // the consumed deltas (for abort restore)
    bool mouse_reply_unreported; // mouse_button_unreported before the reply (for abort restore)

    // === Connections and pointers last (not checkpointed) ===
    struct scheduler *scheduler;
    // Fired when a device gets new data (adb_data)
    pulse_t data;
    struct object *bus_object; // the bus's node, once attached
};

// ============================================================================
// Forward Declarations
// ============================================================================

static void adb_reset(adb_t *adb);

// ============================================================================
// Static Helpers
// ============================================================================

// A device has new data: the machine's transceiver hears it (adb_data)
static void device_data_arrived(adb_t *adb) {
    pulse_fire(&adb->data, 0);
}

// `n` of the oldest queued key transitions are gone: that many fewer stand
// ahead of each button change waiting.
static void keys_ahead_drop(adb_t *adb, unsigned n) {
    uint8_t *k = &adb->mouse_button_keys_ahead;
    *k = (uint8_t)(*k > n ? *k - n : 0);
    for (unsigned i = 0; i < ring_count(&adb->mouse_queue); i++) {
        k = &ring_at(&adb->mouse_queue, i).keys_ahead;
        *k = (uint8_t)(*k > n ? *k - n : 0);
    }
}

// Queue one key transition under key_queue.h's full-queue policy; the bytes
// a prepared reply already carries are never displaced.
static void kbd_enqueue(adb_t *adb, uint8_t byte) {
    switch (key_queue_push(&adb->kbd_queue, &byte, 1, adb->kbd_peeked, key_seq_len_one)) {
    case KEY_PUSHED:
        break;
    case KEY_PUSHED_DROPPED_PRESS:
        LOG_OBJ(adb->bus_object, 1, "kbd_queue full, dropped the oldest key-down to make room for release $%02X", byte);
        keys_ahead_drop(adb, 1);
        break;
    case KEY_PUSHED_DROPPED_DUP:
        keys_ahead_drop(adb, 1);
        LOG_OBJ(adb->bus_object, 1, "kbd_queue full of releases, dropped a duplicate $%02X", byte);
        break;
    case KEY_REFUSED_PRESS:
        LOG_OBJ(adb->bus_object, 1, "kbd_queue full, refusing key-down $%02X rather than displace a queued release",
                byte);
        return;
    case KEY_REFUSED_FULL:
        LOG_OBJ(adb->bus_object, 1, "kbd_queue full of distinct releases, refusing $%02X", byte);
        return;
    }
    device_data_arrived(adb);
}

// True when no keyboard byte waits beyond those a prepared reply carries
static bool kbd_queue_empty(const adb_t *adb) {
    return ring_count(&adb->kbd_queue) <= adb->kbd_peeked;
}

// The keyboard bytes a prepared reply carries were delivered: they leave
// the queue
static void kbd_commit(adb_t *adb) {
    unsigned n = adb->kbd_peeked;
    if (n > ring_count(&adb->kbd_queue))
        n = ring_count(&adb->kbd_queue);
    ring_remove_at(&adb->kbd_queue, 0, n);
    keys_ahead_drop(adb, n);
    adb->kbd_peeked = 0;
}

// Clears the keyboard queue (does not reset pressed[] — call adb_reset for that)
static void kbd_queue_reset(adb_t *adb) {
    keys_ahead_drop(adb, ring_count(&adb->kbd_queue));
    ring_clear(&adb->kbd_queue);
    adb->kbd_peeked = 0;
}

// Encodes a clamped delta into ADB's 7-bit signed format (2's complement)
static uint8_t encode_delta(int clamped) {
    return (uint8_t)(clamped & 0x7F);
}

// Returns true if there is mouse or keyboard data worth reporting via auto-poll.
static bool has_pending_data(const adb_t *adb) {
    return !kbd_queue_empty(adb) || adb->mouse_data_pending;
}

// Returns true if the device at `addr` both has data AND is allowed to say so
// unasked -- Register 3 bit 13, the Service Request enable.  This is what the
// bit MEANS: as real per-device state, a device with it clear must stop
// triggering the SRQ path, or the state is cosmetic readback and
// the host's SetSRQ has no effect.  A device with SRQ off is still polled and
// still answers; it simply cannot interrupt to announce itself.
static bool device_can_service_request(const adb_t *adb, uint8_t addr);

// Returns true if the device at the given ADB address has unreported data.
// On real hardware, a device with no pending data simply doesn't respond to
// Talk R0 — the transceiver sees a timeout and stays quiet.  For the mouse
// that means motion or a button CHANGE: a button held still is reported once,
// by the report of the press, and every report after it carries the level.
static bool device_has_pending_data(const adb_t *adb, uint8_t addr) {
    if (addr == adb->kbd.address)
        return !kbd_queue_empty(adb);
    if (addr == adb->mouse.address)
        return adb->mouse_data_pending;
    return false;
}

static bool device_can_service_request(const adb_t *adb, uint8_t addr) {
    if (addr == adb->kbd.address)
        return !kbd_queue_empty(adb) && adb->kbd.srq_enabled;
    if (addr == adb->mouse.address) {
        // NEW data only: motion or a button change, the same data that
        // makes the mouse answer Talk R0.
        return adb->mouse_data_pending && adb->mouse.srq_enabled;
    }
    return false;
}

// ADB virtual key codes of the keys that Register 2 reports.  Caps Lock is the
// one that matters for booting Copland: on a real Apple keyboard it is a
// mechanically LOCKING switch, and so is the only one that can already be down
// when the machine is powered on.  Two consequences, both modelled: the OS can
// read the latch here (this register is the only place it is visible as state),
// and the latch survives a bus reset (see adb_reset).
#define ADB_KEY_DELETE   0x33
#define ADB_KEY_CAPSLOCK 0x39
#define ADB_KEY_CONTROL  0x36
#define ADB_KEY_SHIFT    0x38
#define ADB_KEY_OPTION   0x3A
#define ADB_KEY_COMMAND  0x37
#define ADB_KEY_CLEAR    0x47 // keypad Clear, doubles as Num Lock
#define ADB_KEY_F14      0x6B // doubles as Scroll Lock

// Re-reports every key that is still held on Register 0 after something has
// cleared the keyboard's idea of what it last sent — a bus reset or a Flush.
// A matrix-scanning keyboard reports a change against its own cleared state,
// so a switch that is still closed produces a fresh key-down on the next
// scan.  For Caps Lock that switch is mechanically locking; for any other key
// it is a finger holding it down through the reset, which is exactly what the
// power-on key combinations are: Command-Option-O-F (Open Firmware),
// Command-Option-P-R (zap PRAM), Shift (extensions off).  The person presses
// the keys, then the power button; the ROM's ADB init comes afterwards and
// can only learn about them from this re-report.
//
// Both events need it, and the second is the one that is easy to miss.  The
// ROM's ADB init does SendReset, enumerates by shuffling addresses through 15,
// and then Flushes each device to drop stale data — so a key-down replayed at
// the reset is thrown away a few hundred microseconds later and never reaches
// software.
//
// This behaviour is deduced rather than documented, so here is the argument.
// Copland's boot blocks decide with `btst #1,($017B).w`, KeyMap's bit for key
// 0x39; classic Mac OS builds KeyMap only from the Register 0 transition
// stream, and this ROM issues zero Talk R2 commands across a whole boot
// (measured).  Apple's own instructions are "put down the Caps Lock key" and
// then restart, and that worked on the real machines.  For all three to be
// true, the keyboard must report a still-latched Caps Lock after the ADB init
// has cleared it — there is no other path from the switch to that bit.  The
// claim is falsifiable and was falsified in the useful direction: with this,
// the latch diverts the boot into the NuKernel loader; without it, the machine
// starts System 7.5 and the bit is never set.  The beige G3's Open Firmware
// makes the same argument for momentary keys: it builds its key map from the
// Register 0 stream after its own ADB reset, and Command-Option-O-F held from
// power-on stops it at the prompt only with the held keys re-reported.
//
// The keys come back in the order they went down.  Firmware that looks for a
// combination can test it on the last key's key-down — the beige G3's Open
// Firmware stops at its prompt for Command-Option-O-F only when F arrives
// after O — and a person holding a combination pressed it in that order.
static void kbd_rereport_held(adb_t *adb, const char *why) {
    bool sent[128] = {false};
    for (;;) {
        int next = -1;
        for (unsigned k = 0; k < 128; k++)
            if (adb->kbd_pressed[k] && !sent[k] && (next < 0 || adb->kbd_press_seq[k] < adb->kbd_press_seq[next]))
                next = (int)k;
        if (next < 0)
            return;
        sent[next] = true;
        LOG_OBJ(adb->bus_object, 3, "%s: key $%02X is still held: re-reporting the key-down", why, next);
        kbd_enqueue(adb, (uint8_t)next);
    }
}

// Where the keyboard and mouse currently live on the bus (Listen R3 moves
// them; see adb.h).
uint8_t adb_keyboard_address(adb_t *adb) {
    return adb ? adb->kbd.address : 2;
}

uint8_t adb_mouse_address(adb_t *adb) {
    return adb ? adb->mouse.address : 3;
}

uint16_t adb_device_mask(const adb_t *adb) {
    if (!adb)
        return 0;
    return (uint16_t)((1u << (adb->kbd.address & 0x0F)) | (1u << (adb->mouse.address & 0x0F)));
}

// True if address `addr` is in `mask` (adb_device_mask's layout); a zero
// mask means none was given, so nothing is excluded.
static bool addr_in_mask(uint16_t mask, uint8_t addr) {
    return mask == 0 || (mask & (1u << addr)) != 0;
}

bool adb_device_has_data(const adb_t *adb, uint8_t addr) {
    return adb && device_has_pending_data(adb, addr);
}

int adb_next_input(const adb_t *adb) {
    // Only a button change is ordered against the keys: motion on its own is
    // not, and with only one of the two waiting there is nothing to order
    if (!adb || kbd_queue_empty(adb))
        return ADB_NO_INPUT_ORDER;
    unsigned ahead;
    if (adb->mouse_button_unreported) {
        ahead = adb->mouse_button_keys_ahead;
    } else {
        // The first change still queued; motion before it only has to be
        // reported first
        unsigned i = 0, n = ring_count(&adb->mouse_queue);
        while (i < n && !ring_at(&adb->mouse_queue, i).change)
            i++;
        if (i == n)
            return ADB_NO_INPUT_ORDER;
        ahead = ring_at(&adb->mouse_queue, i).keys_ahead;
    }
    return ahead > adb->kbd_peeked ? adb->kbd.address : adb->mouse.address;
}

// The model's stand-in for the ADB bus's Service Request line, which nothing
// here drives: a device with data AND Register 3 bit 13 set is a device that
// would be pulling SRQ low (see adb.h).
bool adb_srq(const adb_t *adb, uint16_t mask, uint8_t except) {
    if (!adb)
        return false;
    for (uint8_t addr = 0; addr < 16; addr++) {
        if (addr == except || !addr_in_mask(mask, addr))
            continue;
        if (device_can_service_request(adb, addr))
            return true;
    }
    return false;
}

// The Register 0 report the device at `addr` sends: the extended mouse's is
// 4 bytes, everything else's 2.
int adb_report_bytes(const adb_t *adb, uint8_t addr) {
    if (adb && addr == adb->mouse.address && adb->mouse.handler == MOUSE_HANDLER_ID_EXTENDED)
        return 4;
    return 2;
}

// Resets all ADB devices to power-on defaults and clears all data queues
static void adb_reset(adb_t *adb) {
    LOG_OBJ(adb->bus_object, 2, "adb_reset: resetting all devices to defaults");

    adb->kbd.address = KBD_DEFAULT_ADDR;
    adb->kbd.handler = KBD_HANDLER_ID;
    adb->kbd.srq_enabled = true;
    adb->kbd_leds = 0x07; // all off
    adb->kbd_leds_written = false;
    adb->mouse.address = MOUSE_DEFAULT_ADDR;
    adb->mouse.handler = MOUSE_HANDLER_ID;
    adb->mouse.srq_enabled = true;

    kbd_queue_reset(adb);

    // A bus reset releases nothing the user is still holding: kbd_pressed[]
    // is the physical switch state (a latched Caps Lock, a finger on a key),
    // so it is kept, Register 2 keeps reporting it, and the scan after the
    // reset re-reports each held key on Register 0 (kbd_rereport_held).
    kbd_rereport_held(adb, "reset");

    adb->mouse_dx = 0;
    adb->mouse_dy = 0;
    adb->mouse_button = false;
    adb->mouse_data_pending = false;
    adb->mouse_button_unreported = false;
    adb->mouse_button_keys_ahead = 0;
    ring_clear(&adb->mouse_queue);
    adb->mouse_ext_identified = false;

    adb->reply_len = 0;
}

// Returns the device record for the given ADB address, or NULL if unknown
static adb_device_t *find_device(adb_t *adb, uint8_t addr) {
    if (addr == adb->kbd.address)
        return &adb->kbd;
    if (addr == adb->mouse.address)
        return &adb->mouse;
    return NULL;
}

// Flushes the data buffer for the device at the given ADB address
static void flush_device(adb_t *adb, uint8_t addr) {
    if (addr == adb->kbd.address) {
        LOG_OBJ(adb->bus_object, 3, "flush_device: flushing keyboard at addr %d", addr);
        kbd_queue_reset(adb);
        kbd_rereport_held(adb, "flush_device");
    } else if (addr == adb->mouse.address) {
        LOG_OBJ(adb->bus_object, 3, "flush_device: flushing mouse at addr %d", addr);
        adb->mouse_dx = 0;
        adb->mouse_dy = 0;
        // Clear the pending flag too, or device_has_pending_data() keeps
        // reporting data and the next Talk R0 delivers a zero-delta report
        // the host did not ask for.  Guide 2e: "Any user input data being
        // stored by the device ... are lost."
        //
        // mouse_button is deliberately NOT cleared: a held button is the
        // switch's state, not buffered input, so the next report (on motion)
        // still carries it.  For the same reason the queued events' motion
        // is dropped but the switch ends at the level the last one left.
        if (!ring_empty(&adb->mouse_queue)) {
            adb->mouse_button = ring_back(&adb->mouse_queue).button;
            ring_clear(&adb->mouse_queue);
        }
        adb->mouse_button_unreported = false;
        adb->mouse_data_pending = false;
    } else {
        LOG_OBJ(adb->bus_object, 3, "flush_device: unknown device at addr %d, ignoring", addr);
    }
}

// True when the host changed the mouse button between the oldest queued key
// transition and the one after it, and that change is still unreported.
static bool button_change_splits_keys(const adb_t *adb) {
    if (adb->mouse_button_unreported && adb->mouse_button_keys_ahead == 1)
        return true;
    for (unsigned i = 0; i < ring_count(&adb->mouse_queue); i++)
        if (ring_at(&adb->mouse_queue, i).change && ring_at(&adb->mouse_queue, i).keys_ahead == 1)
            return true;
    return false;
}

// Populates reply_buf with up to 2 pending keyboard key bytes, or 0xFF 0xFF
// if none.  Two transitions with a button change between them do not share a
// report: Command down, click, Command up is a Command-click only if the
// Command key's release is not told before the click.  The bytes are peeked, not taken: they leave the queue when the
// reply is delivered (kbd_commit), so a Talk the host aborts (the ROM probes
// during its SRQ scan but never fetches the reply) re-presents them.
static void prepare_kbd_reply(adb_t *adb) {
    unsigned avail = ring_count(&adb->kbd_queue);
    if (avail > 1 && button_change_splits_keys(adb))
        avail = 1;
    adb->kbd_peeked = (uint8_t)(avail < 2 ? avail : 2);
    adb->reply_buf[0] = avail > 0 ? ring_at(&adb->kbd_queue, 0) : KBD_NO_KEY;
    // Pad with 0xFF if only one key is queued; otherwise deliver the second
    adb->reply_buf[1] = avail > 1 ? ring_at(&adb->kbd_queue, 1) : KBD_NO_KEY;
    adb->reply_len = 2;
}

// The deltas one report can carry on an axis: 7-bit signed, or 13-bit once
// an extended-mouse driver has identified the device
static void mouse_delta_range(const adb_t *adb, int *lo, int *hi) {
    bool wide = adb->mouse.handler == MOUSE_HANDLER_ID_EXTENDED && adb->mouse_ext_identified;
    *lo = wide ? -MOUSE_EXT_DELTA_MAX - 1 : -64;
    *hi = wide ? MOUSE_EXT_DELTA_MAX : 63;
}

// True when a button change that comes with motion (dx, dy) can go in the
// next report: everything before it, the motion still accumulated, must fit
// there too.  With no motion left before it, it always can.
static bool mouse_change_fits(const adb_t *adb, int dx, int dy) {
    if (adb->mouse_dx == 0 && adb->mouse_dy == 0)
        return true;
    int lo, hi;
    mouse_delta_range(adb, &lo, &hi);
    int x = adb->mouse_dx + dx, y = adb->mouse_dy + dy;
    return x >= lo && x <= hi && y >= lo && y <= hi;
}

// Take from the queue what the next report can carry: motion up to the next
// button change, and that change once the motion before it fits beside it.
static void mouse_queue_advance(adb_t *adb) {
    while (!adb->mouse_button_unreported && !ring_empty(&adb->mouse_queue)) {
        struct adb_mouse_ev ev = ring_at(&adb->mouse_queue, 0);
        if (ev.change) {
            if (!mouse_change_fits(adb, ev.dx, ev.dy))
                return;
            adb->mouse_button = ev.button;
            adb->mouse_button_unreported = true;
            adb->mouse_button_keys_ahead = ev.keys_ahead;
        }
        adb->mouse_dx += ev.dx;
        adb->mouse_dy += ev.dy;
        ring_drop(&adb->mouse_queue);
    }
}

// Populates reply_buf with Mouse Register 0 data.
// Only the portion of the delta the report can carry is consumed -- 7-bit
// signed, or 13-bit once an extended-mouse driver has identified the device
// -- and the remainder stays in the accumulator for subsequent polls.
static void prepare_mouse_reply(adb_t *adb) {
    mouse_queue_advance(adb);
    adb->mouse_reply_unreported = adb->mouse_button_unreported;
    adb->mouse_button_unreported = false;

    bool ext = adb->mouse.handler == MOUSE_HANDLER_ID_EXTENDED;
    int lo, hi, remain_dy, remain_dx;
    mouse_delta_range(adb, &lo, &hi);
    int dy = input_clamp_delta(adb->mouse_dy, lo, hi, &remain_dy);
    int dx = input_clamp_delta(adb->mouse_dx, lo, hi, &remain_dx);

    // Byte 1: bit 7 = button (1=up, 0=down); bits 6-0 = signed Y delta
    uint8_t btn_bit = adb->mouse_button ? 0x00 : 0x80; // active-low button
    adb->reply_buf[0] = btn_bit | encode_delta(dy);
    // Byte 2: bit 7 = 1 (reserved for 2nd button, always 1 on single-button mouse)
    adb->reply_buf[1] = 0x80 | encode_delta(dx);
    adb->reply_len = 2;
    if (ext) {
        // Bytes 3-4, the extended format (CrsrDevHandleADB):
        //   b2 y9 y8 y7 b3 x9 x8 x7  /  b4 y12 y11 y10 b5 x12 x11 x10
        // Buttons 2-5 up (1); the delta bits are the two's-complement high
        // bits, all copies of the sign while the delta fits in 7 bits.
        adb->reply_buf[2] = (uint8_t)(0x88 | ((dy >> 3) & 0x70) | ((dx >> 7) & 0x07));
        adb->reply_buf[3] = (uint8_t)(0x88 | ((dy >> 6) & 0x70) | ((dx >> 10) & 0x07));
        adb->reply_len = 4;
    }

    // Keep only the unconsumed remainder
    adb->mouse_dy = remain_dy;
    adb->mouse_dx = remain_dx;

    // Savepoint the consumed deltas so an aborted Talk (ROM probes during
    // its SRQ scan but never fetches the reply) can put them back — a real
    // mouse keeps its accumulated motion until the host actually reads it.
    // Without this the re-poll rebuilds the report from the zeroed
    // accumulators and the movement is lost (frozen cursor), and a report
    // that carried only a button change is not re-presented at all.
    adb->reply_from_mouse = true;
    adb->mouse_reply_dx = dx;
    adb->mouse_reply_dy = dy;

    // Clear the pending flag if all deltas have been consumed and no queued
    // event waits for the next report
    if (remain_dy == 0 && remain_dx == 0 && ring_empty(&adb->mouse_queue))
        adb->mouse_data_pending = false;
}

// Populates reply_buf with Register 3 (Guide 2e Table 8-15, p. 322):
//
//   15    reserved, must be 0
//   14    exceptional event, device specific; always 1 if not used
//   13    Service Request enable; 1 = enabled
//   12    reserved, must be 0
//   11-8  device address
//   7-0   device handler ID
//
// So an ordinary idle device answers $6X; $0X -- bits 14 and 13 both clear --
// would mean "an exceptional event is in progress and I cannot
// service-request".  The specific value $6X is DERIVED from the
// table rather than quoted: the Guide has register-0 and register-2 content
// tables per device (8-4, 8-7, 8-8, 8-10, 8-11) but no register-3 one.
static void prepare_reg3_reply(adb_t *adb, const adb_device_t *dev) {
    uint8_t hi = 0x40; // bit 14: no exceptional event
    if (dev->srq_enabled)
        hi |= 0x20; // bit 13
    adb->reply_buf[0] = (uint8_t)(hi | (dev->address & 0x0F));
    adb->reply_buf[1] = dev->handler;
    adb->reply_len = 2;
}

// Populates reply_buf with Keyboard Register 2 (modifier keys + LEDs).
//
// Layout per docs/reference/hardware/adb.md "Register 2 (Modifier Keys)": a 0 bit
// means the key is DOWN or the LED is ON; every unused/reserved bit reads 1.
// The modifier bits are derived from kbd_pressed[] rather than kept as separate
// state, so a key held with `keyboard.down` stays reported until `keyboard.up`
// — which is exactly how a locking Caps Lock behaves.
static void prepare_kbd_reg2_reply(adb_t *adb) {
    uint16_t reg2 = 0xFFFF; // nothing pressed, no LED lit

    // Bit N clears while the corresponding key is held.
    if (adb->kbd_pressed[ADB_KEY_DELETE])
        reg2 &= (uint16_t) ~(1u << 14);
    if (adb->kbd_pressed[ADB_KEY_CAPSLOCK])
        reg2 &= (uint16_t) ~(1u << 13);
    if (adb->kbd_pressed[ADB_KEY_CONTROL])
        reg2 &= (uint16_t) ~(1u << 11);
    if (adb->kbd_pressed[ADB_KEY_SHIFT])
        reg2 &= (uint16_t) ~(1u << 10);
    if (adb->kbd_pressed[ADB_KEY_OPTION])
        reg2 &= (uint16_t) ~(1u << 9);
    if (adb->kbd_pressed[ADB_KEY_COMMAND])
        reg2 &= (uint16_t) ~(1u << 8);
    if (adb->kbd_pressed[ADB_KEY_CLEAR])
        reg2 &= (uint16_t) ~(1u << 7);
    if (adb->kbd_pressed[ADB_KEY_F14])
        reg2 &= (uint16_t) ~(1u << 6);

    // The LEDs the host set with Listen R2; before it has, LED 2 (Caps Lock)
    // follows the key and LEDs 1 and 3 stay off.
    if (adb->kbd_leds_written)
        reg2 = (uint16_t)((reg2 & ~0x07u) | (adb->kbd_leds & 0x07u));
    else if (adb->kbd_pressed[ADB_KEY_CAPSLOCK])
        reg2 &= (uint16_t) ~(1u << 1);

    adb->reply_buf[0] = (uint8_t)(reg2 >> 8);
    adb->reply_buf[1] = (uint8_t)(reg2 & 0xFF);
    adb->reply_len = 2;
}

// Configures a "no device" reply: nothing answers the Talk
static void prepare_no_device_reply(adb_t *adb) {
    // reply_len=0: no device drives the bus, and the transceiver sees the
    // timeout
    adb->reply_len = 0;
}

// Prepares the reply buffer for a Talk command targeting the given address + register
static void prepare_talk_reply(adb_t *adb, uint8_t addr, uint8_t reg) {
    // A previous reply's device data not put back by adb_reply_abandoned was
    // taken; prepare_mouse_reply re-sets reply_from_mouse when it consumes
    // data.
    adb_reply_taken(adb);

    if (reg == 0) {
        // On real ADB hardware, a device with no new data does not drive the
        // bus in response to Talk R0 — the transceiver sees a timeout.  This
        // is critical for the ROM's SRQ scan: after SRQ, the ROM polls each
        // registered device in turn; only the device with pending data should
        // respond.  Idle devices must timeout so the scan advances.
        if (!device_has_pending_data(adb, addr)) {
            LOG_OBJ(adb->bus_object, 3, "talk R0 addr=%d: no pending data (timeout)", addr);
            prepare_no_device_reply(adb);
        } else if (addr == adb->kbd.address) {
            prepare_kbd_reply(adb);
            LOG_OBJ(adb->bus_object, 3, "talk R0 kbd: [%02X %02X]", adb->reply_buf[0], adb->reply_buf[1]);
        } else if (addr == adb->mouse.address) {
            prepare_mouse_reply(adb);
            LOG_OBJ(adb->bus_object, 3, "talk R0 mouse: [%02X %02X]", adb->reply_buf[0], adb->reply_buf[1]);
        } else {
            LOG_OBJ(adb->bus_object, 3, "talk R0 unknown addr=%d: no device", addr);
            prepare_no_device_reply(adb);
        }
    } else if (reg == 3) {
        adb_device_t *dev = find_device(adb, addr);
        if (dev) {
            prepare_reg3_reply(adb, dev);
            LOG_OBJ(adb->bus_object, 3, "talk R3 addr=%d: [%02X %02X]", addr, adb->reply_buf[0], adb->reply_buf[1]);
        } else {
            LOG_OBJ(adb->bus_object, 3, "talk R3 unknown addr=%d: no device", addr);
            prepare_no_device_reply(adb);
        }
    } else if (reg == 1 && addr == adb->mouse.address && adb->mouse.handler == MOUSE_HANDLER_ID_EXTENDED) {
        // The extended mouse's device record.  Reading it is what tells the
        // mouse its driver knows the extended format (mouse_ext_identified).
        memcpy(adb->reply_buf, k_mouse_reg1, sizeof k_mouse_reg1);
        adb->reply_len = (int)sizeof k_mouse_reg1;
        adb->mouse_ext_identified = true;
        LOG_OBJ(adb->bus_object, 3, "talk R1 mouse: extended device record");
    } else if (reg == 2 && addr == adb->kbd.address) {
        // Keyboard Register 2 is a state register, not an event queue: it
        // always answers, whether or not any key has changed since the last
        // poll.  This is how the OS learns that Caps Lock is latched.
        prepare_kbd_reg2_reply(adb);
        LOG_OBJ(adb->bus_object, 3, "talk R2 kbd: [%02X %02X]", adb->reply_buf[0], adb->reply_buf[1]);
    } else {
        // Register 1 exists only on the extended mouse, and only the keyboard
        // implements Register 2; anything else reads as no device.
        LOG_OBJ(adb->bus_object, 1, "talk R%d addr=%d: unimplemented register", reg, addr);
        prepare_no_device_reply(adb);
    }
}

// Applies a Listen's data bytes to the target device register
void adb_listen(adb_t *adb, uint8_t cmd, const uint8_t *data, int n) {
    if (!adb)
        return;
    uint8_t listen_addr = (cmd >> 4) & 0x0F;
    uint8_t listen_reg = cmd & CMD_REG_MASK;
    if (n < 2 || !data) {
        // Incomplete Listen data; the host must have aborted the transaction
        LOG_OBJ(adb->bus_object, 1, "adb_listen: only %d bytes received, ignoring", n < 0 ? 0 : n);
        return;
    }
    // A register write is two bytes; anything after them is dropped
    const uint8_t listen_buf[2] = {data[0], data[1]};

    if (listen_reg == 3) {
        // Register 3.  The handler byte selects a COMMAND, not a value to
        // store (ADB spec; both the ROM's enumeration and Copland's
        // FullProbe depend on it):
        //   $FE — change address (if no collision; none are modelled),
        //         PRESERVE the handler ID
        //   $00 — change address unconditionally, preserve the handler
        //   $FF — initiate self-test: no state change
        //   $FD — change address only if the activator is pressed: not
        //         modelled, no state change
        //   else — adopt the handler ID (a real device only adopts IDs it
        //         implements; ours adopt any plain ID), address unchanged
        // Storing $FE literally is how Copland's ADB server came to see
        // "not a mouse" when it read R3 back after a move, and dropped the
        // device — its boot console's "ADB device @ 0 = 3-FE" was this
        // model talking.
        adb_device_t *dev = find_device(adb, listen_addr);
        if (dev) {
            uint8_t new_addr = listen_buf[0] & 0x0F;
            uint8_t cmd_byte = listen_buf[1];
            switch (cmd_byte) {
            case 0x00:
                // The $00 form is the one the Guide ties bit 13 to
                // (p. 326): "To disable a device's ability to send a
                // Service Request signal, set bit 13 in register 3 to 0 by
                // using a Listen Register 3 command with a Device Handler ID
                // of $00... To enable the Service Request ability, set this
                // bit to 1."  So this form moves the address AND sets SRQ.
                LOG_OBJ(adb->bus_object, 2, "listen R3 addr=%d: move to addr=%d, SRQ %s (handler preserved)",
                        listen_addr, new_addr, (listen_buf[0] & 0x20) ? "on" : "off");
                dev->address = new_addr;
                dev->srq_enabled = (listen_buf[0] & 0x20) != 0;
                break;
            case 0xFE:
                // The collision-safe move.  Bit 13 is DELIBERATELY not taken
                // from this form.  Nothing in the Guide ties bit 13 to $FE --
                // p. 326 names $00 and only $00 -- and the two readings
                // are not symmetric in cost: if a host moves a device with
                // $FE and a bare address in bits 11-8, taking bit 13 from it
                // would silently switch that device's Service Request off and
                // its input would stop arriving unasked.  Leaving SRQ alone
                // here costs nothing if the guess is wrong, because the host
                // has the $00 form when it means to change the bit.
                LOG_OBJ(adb->bus_object, 2, "listen R3 addr=%d: move to addr=%d (handler and SRQ preserved)",
                        listen_addr, new_addr);
                dev->address = new_addr;
                break;
            case 0xFD:
            case 0xFF:
                LOG_OBJ(adb->bus_object, 3, "listen R3 addr=%d: command 0x%02X (no state change)", listen_addr,
                        cmd_byte);
                break;
            default:
                // A device adopts only the handler IDs it implements.  The
                // keyboard answers as $01 or $02 (it has no separate
                // right-hand modifier codes, so not $03).  The
                // mouse is the classic Apple mouse, $01/$02, and an Apple
                // Extended Mouse, $04.  In $04 it sends the extended report:
                // MkLinux DR3's driver asks for $04 and takes the middle and
                // right buttons from the extended bytes, so a two-byte report
                // there loses its button in X.
                if (dev == &adb->mouse && cmd_byte != MOUSE_HANDLER_ID && cmd_byte != MOUSE_HANDLER_ID_200CPI &&
                    cmd_byte != MOUSE_HANDLER_ID_EXTENDED) {
                    LOG_OBJ(adb->bus_object, 2,
                            "listen R3 addr=%d: handler 0x%02X not implemented by the mouse, kept 0x%02X", listen_addr,
                            cmd_byte, dev->handler);
                    break;
                }
                if (dev == &adb->kbd && cmd_byte != KBD_HANDLER_ID && cmd_byte != KBD_HANDLER_ID_EXTENDED) {
                    LOG_OBJ(adb->bus_object, 2,
                            "listen R3 addr=%d: handler 0x%02X not implemented by the keyboard, kept 0x%02X",
                            listen_addr, cmd_byte, dev->handler);
                    break;
                }
                LOG_OBJ(adb->bus_object, 2, "listen R3 addr=%d: handler 0x%02X adopted", listen_addr, cmd_byte);
                dev->handler = cmd_byte;
                if (dev == &adb->mouse)
                    adb->mouse_ext_identified = false; // a new driver: identified again by Register 1
                break;
            }
        } else {
            LOG_OBJ(adb->bus_object, 3, "listen R3 unknown addr=%d, ignoring", listen_addr);
        }
    } else if (listen_reg == 2 && listen_addr == adb->kbd.address) {
        // The keyboard's LEDs: bits 2:0 of Register 2's low byte, 0 = lit
        adb->kbd_leds = listen_buf[1] & 0x07;
        adb->kbd_leds_written = true;
        LOG_OBJ(adb->bus_object, 3, "listen R2 kbd: LEDs %X", adb->kbd_leds);
    } else {
        // A register the device has no writable state in: accept and discard
        LOG_OBJ(adb->bus_object, 3, "listen R%d addr=%d: no writable state, ignoring", listen_reg, listen_addr);
    }
}

// Runs a command byte on the bus (see adb.h)
int adb_command(adb_t *adb, uint8_t cmd, uint8_t reply[8]) {
    if (!adb)
        return 0;
    uint8_t addr = (cmd >> 4) & 0x0F;
    uint8_t type = (cmd >> 2) & 0x03;
    uint8_t reg = cmd & 0x03;
    static const char *type_names[] = {"SendReset", "Flush", "Listen", "Talk"};

    LOG_OBJ(adb->bus_object, 3, "adb_command: cmd=0x%02X (%s R%d) addr=%d", cmd, type_names[type], reg, addr);

    // Clear any previous reply before processing the new command
    adb->reply_len = 0;

    if (cmd == 0x00) {
        // SendReset (broadcast) resets all devices to their default addresses
        adb_reset(adb);
        return 0;
    }

    switch (type) {
    case CMD_TYPE_SENDRESET:
        // Type-00 sub-commands: bits 1-0 distinguish SendReset from Flush.
        // Guide to the Macintosh Family Hardware 2e, Table 8-13 "Command byte
        // syntax" (p.315):
        //
        //     x x x x 0 0 0 0   SendReset      <- address bits IGNORED
        //     A3 A2 A1 A0 0 0 0 1   Flush      <- addressed
        //     ...
        //     Note: x = ignored
        //
        // and p.316: "The SendReset command causes all devices on the network
        // to reset to their power-on states."  So $30 and $00 are the same
        // command on the wire, and resetting every device for any $X0 is
        // correct rather than over-broad.  The Egret's command encoding
        // agrees: SendReset is %0000xxxx, the address field ignored.
        //
        // An earlier version of this comment cited Inside Mac V for "$X0
        // reserved for SendReset to addr X"; Table 8-13 contradicts that, and
        // narrowing $X0 to addr==0 would make the model refuse a valid
        // broadcast reset.
        //
        // Flush stays addressed: treating $X1 as a broadcast reset would wipe
        // the device-address remap set up by an earlier Listen-R3 — every Talk
        // poll after the Flush would see the original default addresses and
        // the OS would loop probing the same devices forever.
        if (reg == 1)
            flush_device(adb, addr);
        else
            adb_reset(adb);
        break;

    case CMD_TYPE_FLUSH:
        // Type-01 ($X4-$X7) is *Reserved* per Table 8-13 ("x x x x 0 1 x x"),
        // exactly as $X2 and $X3 are.  Flush is type-00 sub=01, handled above.
        // Mapping this to flush_device was a "defensive alias" that is not in
        // the spec: a host probing with $24 would get its keyboard buffer
        // flushed.  Log and ignore, the way an unimplemented encoding should.
        LOG_OBJ(adb->bus_object, 1, "ADB: reserved command type 01 ($%02X) ignored (Guide 2e Table 8-13)", cmd);
        break;

    case CMD_TYPE_LISTEN:
        // The data bytes follow (adb_listen)
        break;

    case CMD_TYPE_TALK:
        // Build the reply.  Address 0 is the host's own and no device answers
        // there, so a Talk to it gets the no-reply (timeout) path like any
        // other empty address -- deliberately not special-cased.
        prepare_talk_reply(adb, addr, reg);
        memcpy(reply, adb->reply_buf, sizeof adb->reply_buf);
        return adb->reply_len;
    }
    return 0;
}

// The last Talk's reply reached the host (see adb.h)
void adb_reply_taken(adb_t *adb) {
    if (!adb)
        return;
    kbd_commit(adb);
    adb->reply_from_mouse = false;
}

// The last Talk's reply was never fetched (see adb.h): what it took from its
// device goes back.  A real ADB device keeps unread data until the host
// reads it.
void adb_reply_abandoned(adb_t *adb) {
    if (!adb)
        return;
    if (adb->kbd_peeked) {
        // A Talk R0 to the keyboard: the bytes it peeked were never taken,
        // so they are re-presented next poll
        LOG_OBJ(adb->bus_object, 3, "aborted kbd Talk, re-presenting %d byte(s)", adb->kbd_peeked);
        adb->kbd_peeked = 0;
    } else if (adb->reply_from_mouse) {
        // Put the consumed deltas back into the accumulators (additive --
        // new motion may have arrived since the prepare)
        LOG_OBJ(adb->bus_object, 3, "aborted mouse Talk, restoring deltas (dx=%d dy=%d)", adb->mouse_reply_dx,
                adb->mouse_reply_dy);
        adb->mouse_dx += adb->mouse_reply_dx;
        adb->mouse_dy += adb->mouse_reply_dy;
        adb->mouse_button_unreported = adb->mouse_reply_unreported;
        adb->reply_from_mouse = false;
        adb->mouse_data_pending = true;
    } else {
        // A register read (Talk R2 / R3) consumes nothing, so there is
        // nothing to put back -- and no device gains data from it
        LOG_OBJ(adb->bus_object, 3, "aborted register Talk (reply_len=%d), nothing to restore", adb->reply_len);
    }
}

// Enqueues a host keyboard event into the ADB keyboard queue in Register 0 format.
// Bit 7 = key-up flag; bits 6-0 = ADB virtual key code.  Auto-repeat is suppressed.

void adb_keyboard_event(adb_t *adb, key_event_t event, int key) {
    LOG_OBJ(adb->bus_object, 3, "adb_keyboard_event: %s key=0x%02X", event == key_down ? "key_down" : "key_up", key);

    if (key < 0 || key >= 128) {
        LOG_OBJ(adb->bus_object, 1, "adb_keyboard_event: invalid key %d, ignoring", key);
        return;
    }

    if (event == key_down) {
        if (adb->kbd_pressed[key]) {
            // Suppress host auto-repeat: the OS manages key repeat itself
            LOG_OBJ(adb->bus_object, 4, "adb_keyboard_event: suppressing repeat for key 0x%02X", key);
            return;
        }
        adb->kbd_pressed[key] = true;
        adb->kbd_press_seq[key] = ++adb->kbd_press_count;
    } else {
        if (!adb->kbd_pressed[key]) {
            // Spurious key-up (key was never seen as down); discard to avoid confusion
            LOG_OBJ(adb->bus_object, 1, "adb_keyboard_event: spurious key_up for key 0x%02X, ignoring", key);
            return;
        }
        adb->kbd_pressed[key] = false;
    }

    // ADB Register 0 format: bit 7 = 1 for key-up, 0 for key-down; bits 6-0 = keycode
    uint8_t byte = (uint8_t)(key & 0x7F);
    if (event == key_up)
        byte |= 0x80;

    kbd_enqueue(adb, byte); // tells the transceiver (adb_data)
}

// The button level the host last asked for: the newest queued event's, or the
// current one when nothing is queued.
static bool mouse_latest_button(const adb_t *adb) {
    if (ring_empty(&adb->mouse_queue))
        return adb->mouse_button;
    return ring_back(&adb->mouse_queue).button;
}

// Records a host mouse event: updates accumulated deltas and current button
// state.  Deltas are reset to zero after each Talk R0 reply is delivered.
//
// A report says one button level and one motion, so what the host did in
// order stays in order only if a change and the motion around it are kept
// apart.  A button change the guest has not yet polled holds the line: what
// comes after it waits in mouse_queue, so a click shorter than the poll
// interval reaches the guest as a press report and then a release report,
// and the pointer does not leave before the button does.  A change also waits
// for the motion before it when that takes more than one report: reported at
// once, the press would land where the pointer was on the way.
//
// A real mouse needs none of this, because a hand is slow next to the host's
// ~11 ms poll.  Here the guest's time can run much slower than the hand's
// (a loaded host, a logpoint armed), and one guest poll then spans many host
// events.
void adb_mouse_event(adb_t *adb, bool button, int dx, int dy) {
    LOG_OBJ(adb->bus_object, 4, "adb_mouse_event: button=%d dx=%d dy=%d", button, dx, dy);

    bool button_changed = (button != mouse_latest_button(adb));
    if (!button_changed && dx == 0 && dy == 0)
        return; // nothing new
    uint8_t keys = (uint8_t)ring_count(&adb->kbd_queue);
    if (!ring_empty(&adb->mouse_queue) || adb->mouse_button_unreported ||
        (button_changed && !mouse_change_fits(adb, dx, dy))) {
        struct adb_mouse_ev *tail = ring_empty(&adb->mouse_queue) ? NULL : &ring_back(&adb->mouse_queue);
        if (tail && (ring_full(&adb->mouse_queue) || (!button_changed && !tail->change))) {
            // More motion for the newest event -- or no room, and the newest
            // event ends at this level
            if (button_changed) {
                tail->button = button;
                tail->change = true;
                tail->keys_ahead = keys;
            }
            tail->dx += dx;
            tail->dy += dy;
        } else {
            (void)ring_push(&adb->mouse_queue,
                            ((struct adb_mouse_ev){
                                .button = button, .change = button_changed, .keys_ahead = keys, .dx = dx, .dy = dy}));
        }
        LOG_OBJ(adb->bus_object, 4, "adb_mouse_event: queued (%u waiting)", ring_count(&adb->mouse_queue));
        adb->mouse_data_pending = true;
        device_data_arrived(adb);
        return;
    }

    adb->mouse_button = button;
    adb->mouse_dx += dx;
    adb->mouse_dy += dy;
    if (button_changed) {
        adb->mouse_button_unreported = true;
        adb->mouse_button_keys_ahead = keys;
    }

    // Motion or a button change is new data: the transceiver hears it
    adb->mouse_data_pending = true;
    device_data_arrived(adb);
}

bool adb_has_data(const adb_t *adb) {
    return adb && has_pending_data(adb);
}

pulse_t *adb_data(adb_t *adb) {
    return &adb->data;
}

// Injects mouse movement deltas without changing the current button state.
// Used by set-mouse to move the cursor through the ADB hardware path.
void adb_mouse_move(adb_t *adb, int dx, int dy) {
    adb_mouse_event(adb, mouse_latest_button(adb), dx, dy);
}

// Deltas queued but not yet consumed by a Talk R0 — closed-loop callers
// (host absolute-position tracking computes corrections against the
// guest's cursor globals) subtract these so corrections queued while the
// guest is still catching up are not injected twice.
void adb_mouse_pending(const adb_t *adb, int *dx, int *dy) {
    int sx = adb ? adb->mouse_dx : 0, sy = adb ? adb->mouse_dy : 0;
    // Motion still queued behind a button change counts too
    for (unsigned n = 0; adb && n < ring_count(&adb->mouse_queue); n++) {
        sx += ring_at(&adb->mouse_queue, n).dx;
        sy += ring_at(&adb->mouse_queue, n).dy;
    }
    if (dx)
        *dx = sx;
    if (dy)
        *dy = sy;
}

// True while key transitions wait in the keyboard's queue for a Talk R0.
bool adb_keyboard_input_pending(const adb_t *adb) {
    return adb && !kbd_queue_empty(adb);
}

// True while the keyboard holds a key transition the host has not read: one
// queued, or one a prepared Talk R0 reply carries that has not been fetched
// (kbd_peeked -- an aborted Talk re-presents it).  keyboard.type holds its
// next transition back until this is false, so each lands in a report of
// its own.
bool adb_keyboard_report_waiting(const adb_t *adb) {
    return adb && ring_count(&adb->kbd_queue) > 0;
}

// True while host mouse input waits for the guest: motion or a button
// change not yet carried by a Talk R0, or events queued behind one.
bool adb_mouse_input_pending(const adb_t *adb) {
    return adb && (adb->mouse_data_pending || !ring_empty(&adb->mouse_queue));
}

// One transaction run to completion (see adb.h): a transceiver that talks to
// the host in packets delivers a Talk's reply at once.
bool adb_transact(adb_t *adb, uint8_t cmd, const uint8_t *in_data, int in_data_len, uint8_t *out_data,
                  int *out_data_len) {
    if (!adb || !out_data || !out_data_len)
        return false;
    *out_data_len = 0;

    uint8_t type = (cmd >> 2) & 0x03;
    uint8_t reply[8];
    int n = adb_command(adb, cmd, reply);

    if (type == CMD_TYPE_TALK) {
        if (n == 0)
            return false; // no device at this address
        memcpy(out_data, reply, (size_t)n);
        *out_data_len = n;
        adb_reply_taken(adb); // delivered at once
        // A follow-up Talk on the same address with no new data returns
        // NoReply: devices only respond once per change
        adb->reply_len = 0;
        return true;
    }

    if (type == CMD_TYPE_LISTEN)
        adb_listen(adb, cmd, in_data, in_data_len);

    // SendReset / Flush ran in adb_command; no reply data
    return true;
}

// ============================================================================
// Lifecycle
// ============================================================================

// The checkpointed plain-data prefix, up to the first host pointer
CHECKPOINT_PREFIX(adb_t, scheduler);

// Creates the bus with its devices at their power-on defaults
adb_t *adb_init(struct scheduler *scheduler) {
    adb_t *adb = (adb_t *)calloc(1, sizeof(adb_t));
    if (!adb)
        return NULL;
    adb->scheduler = scheduler;
    // Set device register 3 defaults and clear all queues/deltas
    adb_reset(adb);
    return adb;
}

// Load a saved ADB over one as built: its plain-data state (the pointers
// stay as built).
void adb_load(adb_t *adb, checkpoint_t *checkpoint) {
    checkpoint_load_prefix(checkpoint, adb, adb_t);
    // The mouse queue's cursors index its ring and come from a file the
    // user supplies: out of range, the queued events are dropped
    if (!ring_valid(&adb->mouse_queue))
        ring_clear(&adb->mouse_queue);
    if (!ring_valid(&adb->kbd_queue) || adb->kbd_peeked > ring_count(&adb->kbd_queue))
        kbd_queue_reset(adb);
    if (adb->reply_len < 0 || adb->reply_len > (int)sizeof adb->reply_buf)
        adb->reply_len = 0;
}

// See adb.h.  The devices are adb_reset, which is also what an ADB SendReset
// does; a machine reset leaves them alone because they are not on the
// board's /RESET net, but a power cycle takes their power away.
void adb_power_on(adb_t *adb) {
    if (adb)
        adb_reset(adb);
}

// Frees the bus
void adb_delete(adb_t *adb) {
    if (!adb)
        return;
    object_destroy(&adb->bus_object);
    free(adb);
}

// Saves plain ADB state (up to the `scheduler` pointer) to a checkpoint
void adb_checkpoint(adb_t *restrict adb, checkpoint_t *checkpoint) {
    if (!adb || !checkpoint)
        return;
    checkpoint_save_prefix(checkpoint, adb, adb_t);
}

// ============================================================================
// The bus as an object
// ============================================================================

// The bus's lifecycle: its block, and a fresh machine's devices.
OBJECT_LIFE_POWER_ON(adb_bus_life, adb_t, adb_checkpoint, adb_load, adb_power_on);

// The bus carries the block: its devices' state and the reply in flight.
static const class_desc_t adb_bus_class = {
    .name = "adb_bus",
    .role = "adb",
    .doc = "The Apple Desktop Bus and the devices on it",
    .life = &adb_bus_life,
};

void adb_bus_made(struct object_emit *e) {
    object_emit_child(e, "adb", &adb_bus_class, NULL);
}

// Attach the bus (see the header).
struct object *adb_attach_bus(adb_t *adb, struct object *parent) {
    if (!adb || !parent || adb->bus_object)
        return adb ? adb->bus_object : NULL;
    adb->bus_object = object_new(&adb_bus_class, adb, "adb");
    if (adb->bus_object) {
        object_set_owned_elsewhere(adb->bus_object); // adb_delete deletes it, whoever parents it
        object_attach(parent, adb->bus_object);
    }
    return adb->bus_object;
}

// Take the bus off its parent, which is about to go (see the header).
void adb_detach_bus(adb_t *adb) {
    if (adb && adb->bus_object)
        object_detach(adb->bus_object);
}

struct object *adb_bus_object(adb_t *adb) {
    return adb ? adb->bus_object : NULL;
}
