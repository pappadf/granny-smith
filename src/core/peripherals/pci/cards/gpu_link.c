// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// gpu_link.c
// The emulator's side of a card's WebGPU worker transport (see gpu_link.h).

#include "gpu_link.h"

#include "breadcrumb.h"
#include "platform.h"
#include "platform_hooks.h"

#include <string.h>

void gpu_link_mark_lost(gpu_link_t *l, const char *why) {
    bool first = !l->warned_lost;
    l->warned_lost = true;
    l->lost = true;
    l->n_lost++;
    if (l->on_lost)
        l->on_lost(l->card, why, first);
}

bool gpu_link_worker_lost(gpu_link_t *l) {
    if (l->lost)
        return true;
    uint32_t st = gpu_link_load(l, GPU_LINK_C_STATUS);
    if (st != GPU_LINK_STATUS_ATTACHED) {
        gpu_link_mark_lost(l, st == GPU_LINK_STATUS_LOST ? "the GPU device was lost" : "the GPU worker detached");
        return true;
    }
    return false;
}

void gpu_link_publish(gpu_link_t *l) {
    if (!mbx_unpublished(&l->ring))
        return;
    mbx_publish(&l->ring);
    platform_wake(&l->ctrl[GPU_LINK_C_HEAD]);
}

// A wait on the worker ends: count it (the perf lines, the breadcrumbs).
static void wait_done(gpu_link_t *l, crumb_phase_t outer, double t0, uint64_t *n, double *ms) {
    double dt = host_time_ms() - t0;
    (*n)++;
    *ms += dt;
    if (dt > l->ms_wait_max)
        l->ms_wait_max = dt;
    crumb_gpu_wait(dt);
    crumb_leave(outer);
}

uint32_t gpu_link_reserve(gpu_link_t *l, uint32_t kind, uint32_t len) {
    uint32_t at = mbx_reserve(&l->ring, kind, len);
    if (at != UINT32_MAX)
        return at;
    // The waits bound real elapsed TIME (host_time_ms), not wakeups: a worker
    // draining a backlog acks continuously, and every notify ends a 20 ms
    // wait early.
    double t0 = host_time_ms();
    crumb_phase_t outer = crumb_enter(CRUMB_GPU_RING);
    for (;;) {
        uint32_t tail = gpu_link_load(l, GPU_LINK_C_TAIL);
        at = mbx_reserve(&l->ring, kind, len);
        if (at != UINT32_MAX)
            break;
        if (gpu_link_worker_lost(l))
            break;
        gpu_link_publish(l); // the worker can only free what it can see
        platform_wait(&l->ctrl[GPU_LINK_C_TAIL], tail, 20);
        platform_gpu_keepalive(); // the page's stall watch: busy, not dead
        if (host_time_ms() - t0 > l->ack_ms) {
            gpu_link_mark_lost(l, "the GPU worker stopped consuming the op ring");
            at = UINT32_MAX;
            break;
        }
    }
    wait_done(l, outer, t0, &l->n_wait_ring, &l->ms_wait_ring);
    return at;
}

bool gpu_link_emit(gpu_link_t *l, uint32_t kind, const uint32_t *words, uint32_t n_words) {
    uint32_t at = gpu_link_reserve(l, kind, 8u + 4u * n_words);
    if (at == UINT32_MAX)
        return false;
    memcpy(gpu_link_payload(l, at), words, 4u * n_words);
    return true;
}

static bool wait_ack_inner(gpu_link_t *l, uint32_t seq, double t0) {
    for (;;) {
        uint32_t ack = gpu_link_load(l, GPU_LINK_C_ACK);
        if ((int32_t)(ack - seq) >= 0) {
            if (l->on_ack_wait)
                l->on_ack_wait(l->card, seq, host_time_ms() - t0);
            return true;
        }
        if (gpu_link_worker_lost(l))
            return false;
        platform_wait(&l->ctrl[GPU_LINK_C_ACK], ack, 20);
        platform_gpu_keepalive(); // the page's stall watch: busy, not dead
        if (host_time_ms() - t0 > l->ack_ms) {
            gpu_link_mark_lost(l, "the GPU worker stopped answering");
            return false;
        }
    }
}

bool gpu_link_wait_ack(gpu_link_t *l, uint32_t seq) {
    gpu_link_publish(l);
    double t0 = host_time_ms();
    crumb_phase_t outer = crumb_enter(CRUMB_GPU_ACK);
    bool ok = wait_ack_inner(l, seq, t0);
    wait_done(l, outer, t0, &l->n_wait_ack, &l->ms_wait_ack);
    return ok;
}
