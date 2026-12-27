// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// gpu_link.h
// The emulator's side of a card's WebGPU worker transport, shared by every
// card that draws through one (the Voodoo2, the Rage 128): the op ring the
// card writes records into, the control words the worker answers in, and
// the waits with their deadline, after which the worker counts as lost and
// the card's own rasteriser draws.  The card keeps only its op encoders and
// what losing the worker means to its own state (on_lost).
//
// The control words are the same in both cards' protocols
// (voodoo2_gpu_protocol.h, rage128_gpu_protocol.h); each card checks its
// indices against these.

#ifndef GPU_LINK_H
#define GPU_LINK_H

#include "mailbox/mailbox_ring.h"

#include <stdbool.h>
#include <stdint.h>

// Control words (32-bit indices into the shared control block).
#define GPU_LINK_C_HEAD   6 // emulator -> worker: bytes published
#define GPU_LINK_C_TAIL   7 // worker -> emulator: bytes consumed
#define GPU_LINK_C_ACK    9 // worker: sequence of the last request completed
#define GPU_LINK_C_STATUS 10 // worker: GPU_LINK_STATUS_*

#define GPU_LINK_STATUS_ATTACHED 1u
#define GPU_LINK_STATUS_LOST     2u // the GPUDevice was lost

typedef struct gpu_link {
    volatile uint32_t *ctrl; // the shared control block
    mbx_ring_t ring; // the op ring (mailbox_ring.h): HEAD/TAIL in ctrl
    double ack_ms; // how long a wait may last before the worker counts as lost
    // What losing the worker means to the card: called each time it is found
    // lost, `first` the first time (the card logs then); the GPU handles the
    // card held are gone.
    void (*on_lost)(void *card, const char *why, bool first);
    // Optional: an acknowledgement wait of `ms` ended (the card's own
    // long-wait report).
    void (*on_ack_wait)(void *card, uint32_t seq, double ms);
    void *card;
    bool lost, warned_lost;
    uint64_t n_lost;
    // The waits on the worker: for the ring to have room, for a request's
    // acknowledgement.
    uint64_t n_wait_ring, n_wait_ack;
    double ms_wait_ring, ms_wait_ack, ms_wait_max;
} gpu_link_t;

// The worker is gone: drop to the card's rasteriser for good (logged once).
void gpu_link_mark_lost(gpu_link_t *l, const char *why);
// Whether the worker is gone, checking its status word.
bool gpu_link_worker_lost(gpu_link_t *l);
// Publish every record written so far and wake the worker.
void gpu_link_publish(gpu_link_t *l);
// Reserve a record of `len` bytes (header included) that does not wrap,
// waiting (with the deadline) for the worker to free room.  Its ring offset,
// or UINT32_MAX when the worker is lost.
uint32_t gpu_link_reserve(gpu_link_t *l, uint32_t kind, uint32_t len);
// Emit a fixed-size record of `n_words` words.
bool gpu_link_emit(gpu_link_t *l, uint32_t kind, const uint32_t *words, uint32_t n_words);
// Publish and wait until the worker has acknowledged request `seq`.
bool gpu_link_wait_ack(gpu_link_t *l, uint32_t seq);

// The control words, and a record's payload.
static inline uint32_t gpu_link_load(const gpu_link_t *l, int word) {
    return mbx_load(l->ctrl, word);
}
static inline void gpu_link_store(gpu_link_t *l, int word, uint32_t v) {
    mbx_store(l->ctrl, word, v);
}
static inline uint8_t *gpu_link_payload(gpu_link_t *l, uint32_t at) {
    return mbx_payload(&l->ring, at);
}

#endif // GPU_LINK_H
