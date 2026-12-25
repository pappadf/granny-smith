// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// key_queue.h
// The queue of key-transition bytes a keyboard holds for its host to fetch,
// and the one policy for what goes when it is full.  The Plus keyboard
// (keyboard.c) and the ADB keyboard (adb.c) both use it.
//
// WHICH BYTES GO WHEN THE QUEUE IS FULL decides whether the guest loses a
// character or is left with a stuck modifier, and the two are not close.  A
// release is a key code with bit 7 set, so a dropped RELEASE leaves the guest
// holding a key it will never see let go: for Shift that silently converts
// every character after it.  A dropped PRESS costs one character.  So:
//   - a release always gets in, at the cost of the oldest press still queued;
//   - with only releases queued, an identical release already waiting is
//     dropped instead (it changes nothing);
//   - a press that will not fit is refused rather than displacing anything;
//   - every other case (a queue of distinct releases: more keys held than a
//     keyboard has) refuses.
// A transition can be several bytes (the Plus keypad prefixes): the policy
// works on whole transitions, told apart by the caller's `seq_len`, so a
// prefix is never separated from its code.  Dropping a press leaves its own
// release to be delivered unpaired, which a guest treats as a release of a
// key it does not think is held: harmless, the benign direction.
//
// A ring (ring.h), so it sits in the device's checkpointed prefix.  All
// producers and the consumer run on the emulator thread.

#ifndef KEY_QUEUE_H
#define KEY_QUEUE_H

#include "ring.h"

#include <stdbool.h>
#include <stdint.h>

#define KEY_QUEUE_DEPTH 128

typedef RING(uint8_t, KEY_QUEUE_DEPTH) key_queue_t;

// The length of the transition that starts `i` positions above the bottom
// (at least 1; never past the newest byte)
typedef unsigned (*key_seq_len_fn)(const key_queue_t *q, unsigned i);

// One byte per transition (ADB)
static inline unsigned key_seq_len_one(const key_queue_t *q, unsigned i) {
    (void)q, (void)i;
    return 1;
}

typedef enum {
    KEY_PUSHED, // queued, nothing displaced
    KEY_PUSHED_DROPPED_PRESS, // queued at the cost of the oldest queued press
    KEY_PUSHED_DROPPED_DUP, // queued at the cost of an identical queued release
    KEY_REFUSED_PRESS, // a press that does not fit
    KEY_REFUSED_FULL, // a release with nothing it may displace
} key_push_t;

// Drop the oldest whole transition whose last byte satisfies `want`, looking
// only above the bottom `keep` bytes (bytes a reply has already shown the
// host); false when there is none.
static inline bool key_queue_drop_first(key_queue_t *q, unsigned keep, key_seq_len_fn seq_len,
                                        bool (*want)(uint8_t last, uint8_t arg), uint8_t arg) {
    for (unsigned i = keep; i < ring_count(q);) {
        unsigned n = seq_len(q, i);
        if (want(ring_at(q, i + n - 1), arg)) {
            ring_remove_at(q, i, n);
            return true;
        }
        i += n;
    }
    return false;
}

static inline bool key_byte_is_press(uint8_t b, uint8_t arg) {
    (void)arg;
    return (b & 0x80u) == 0;
}

static inline bool key_byte_same(uint8_t b, uint8_t arg) {
    return b == arg;
}

// Queue the `n`-byte transition `seq` under the policy above.  `keep` bytes
// at the bottom are never displaced.
static inline key_push_t key_queue_push(key_queue_t *q, const uint8_t *seq, unsigned n, unsigned keep,
                                        key_seq_len_fn seq_len) {
    uint8_t code = seq[n - 1];
    bool release = (code & 0x80u) != 0;
    key_push_t how = KEY_PUSHED;
    while (ring_depth(q) - ring_count(q) < n) {
        if (!release)
            return KEY_REFUSED_PRESS;
        if (key_queue_drop_first(q, keep, seq_len, key_byte_is_press, 0))
            how = KEY_PUSHED_DROPPED_PRESS;
        else if (key_queue_drop_first(q, keep, seq_len, key_byte_same, code))
            how = KEY_PUSHED_DROPPED_DUP;
        else
            return KEY_REFUSED_FULL;
    }
    for (unsigned i = 0; i < n; i++)
        (void)ring_push(q, seq[i]);
    return how;
}

#endif // KEY_QUEUE_H
