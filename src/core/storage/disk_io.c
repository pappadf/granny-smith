// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// disk_io.c
// The disk thread: read-ahead and write-behind.  See disk_io.h.

#include "disk_io.h"

#include "source.h"
#include "storage.h"
#include "storage_dio.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

// ============================================================================
// Tunables
// ============================================================================

#define DIO_SLOTS 64 // storages registered at once
#define DIO_RING  1024 // guest reads noted, not yet seen by the thread
#define DIO_PRED  512 // predicted ranges waiting

// A read that starts where the previous one ended is followed by a read of
// this much ahead of it
#define DIO_AHEAD (4 * SOURCE_CACHE_CHUNK)

// ============================================================================
// State
// ============================================================================

typedef struct {
    uint32_t id;
    uint64_t first, count;
} note_t;

typedef struct {
    uint32_t id;
    uint64_t off, len; // bytes of the disk
} pred_t;

// One registered storage.
typedef struct {
    storage_t *s;
    uint32_t id;
    uint64_t last_end; // the block after the previous read (the thread's)
    bool busy; // the thread is working on it (reg_mu)
} slot_t;

static struct {
    pthread_t thread;
    bool running;
    // The thread's queue: notes, wakes and quit (mu)
    pthread_mutex_t mu;
    pthread_cond_t cv;
    note_t ring[DIO_RING];
    unsigned head, tail; // tail - head notes, mod DIO_RING
    bool kicked;
    bool quit;
    // The registry (reg_mu; reg_cv: a slot stopped being busy)
    pthread_mutex_t reg_mu;
    pthread_cond_t reg_cv;
    slot_t *slots[DIO_SLOTS];
    uint32_t next_id;
    // Predictions (the thread's alone)
    pred_t pred[DIO_PRED];
    unsigned ph, pt;
    bool readahead;
    disk_io_stats_t st; // (mu)
} g = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .cv = PTHREAD_COND_INITIALIZER,
    .reg_mu = PTHREAD_MUTEX_INITIALIZER,
    .reg_cv = PTHREAD_COND_INITIALIZER,
    .readahead = true,
};

// ============================================================================
// Registry
// ============================================================================

uint32_t disk_io_register(storage_t *s) {
    if (!g.running || !s)
        return 0;
    slot_t *slot = calloc(1, sizeof(*slot));
    if (!slot)
        return 0;
    pthread_mutex_lock(&g.reg_mu);
    uint32_t id = 0;
    for (int i = 0; i < DIO_SLOTS; i++) {
        if (!g.slots[i]) {
            id = ++g.next_id;
            slot->s = s;
            slot->id = id;
            g.slots[i] = slot;
            break;
        }
    }
    pthread_mutex_unlock(&g.reg_mu);
    if (!id)
        free(slot);
    return id;
}

void disk_io_unregister(uint32_t id) {
    slot_t *slot = NULL;
    pthread_mutex_lock(&g.reg_mu);
    for (int i = 0; i < DIO_SLOTS; i++)
        if (g.slots[i] && g.slots[i]->id == id) {
            slot = g.slots[i];
            g.slots[i] = NULL;
        }
    // Whatever the thread is doing on it ends before the storage does
    while (slot && slot->busy)
        pthread_cond_wait(&g.reg_cv, &g.reg_mu);
    pthread_mutex_unlock(&g.reg_mu);
    free(slot);
}

// Run `fn` on slot `id` with its storage locked (storage_dio_lock: no
// rollback, restore or load runs meanwhile), unless it is gone.  The slot is
// marked busy, so an unregister waits for `fn`; no registry lock is held
// while the storage's lock is waited for.
static void with_slot(uint32_t id, void (*fn)(slot_t *slot, void *arg), void *arg) {
    pthread_mutex_lock(&g.reg_mu);
    slot_t *slot = NULL;
    for (int i = 0; i < DIO_SLOTS && !slot; i++)
        if (g.slots[i] && g.slots[i]->id == id)
            slot = g.slots[i];
    if (slot)
        slot->busy = true;
    pthread_mutex_unlock(&g.reg_mu);
    if (!slot)
        return;
    storage_dio_lock(slot->s);
    fn(slot, arg);
    storage_dio_unlock(slot->s);
    pthread_mutex_lock(&g.reg_mu);
    slot->busy = false;
    pthread_cond_broadcast(&g.reg_cv);
    pthread_mutex_unlock(&g.reg_mu);
}

// The ids registered now.
static int registered_ids(uint32_t ids[DIO_SLOTS]) {
    int n = 0;
    pthread_mutex_lock(&g.reg_mu);
    for (int i = 0; i < DIO_SLOTS; i++)
        if (g.slots[i])
            ids[n++] = g.slots[i]->id;
    pthread_mutex_unlock(&g.reg_mu);
    return n;
}

// ============================================================================
// Notes and wakes (emulator thread)
// ============================================================================

void disk_io_note_read(uint32_t id, uint64_t first, uint64_t count) {
    if (!id || !g.readahead)
        return;
    pthread_mutex_lock(&g.mu);
    g.st.notes++;
    if (g.tail - g.head >= DIO_RING) {
        g.st.notes_dropped++;
    } else {
        g.ring[g.tail++ % DIO_RING] = (note_t){id, first, count};
        pthread_cond_signal(&g.cv);
    }
    pthread_mutex_unlock(&g.mu);
}

void disk_io_kick(void) {
    if (!g.running)
        return;
    pthread_mutex_lock(&g.mu);
    g.kicked = true;
    pthread_cond_signal(&g.cv);
    pthread_mutex_unlock(&g.mu);
}

// ============================================================================
// Read-ahead (the thread)
// ============================================================================

// A guest read: when it starts where the previous one ended, queue the next
// DIO_AHEAD bytes after it (from the next unit boundary: the unit it ends
// in, the guest has just read).
static void predict(slot_t *slot, void *arg) {
    const note_t *n = arg;
    bool follows = n->first == slot->last_end;
    slot->last_end = n->first + n->count;
    if (!follows || !storage_dio_base_size(slot->s))
        return;
    uint64_t end = (n->first + n->count) * storage_dio_block_size(slot->s);
    uint64_t next = (end + SOURCE_CACHE_CHUNK - 1) / SOURCE_CACHE_CHUNK * SOURCE_CACHE_CHUNK;
    if (g.pt != g.ph) {
        const pred_t *p = &g.pred[(g.pt - 1) % DIO_PRED];
        if (p->id == slot->id && next >= p->off && next + DIO_AHEAD <= p->off + p->len)
            return; // the previous prediction covers it
    }
    if (g.pt - g.ph >= DIO_PRED)
        g.ph++; // full: the oldest prediction is the least likely to help now
    g.pred[g.pt++ % DIO_PRED] = (pred_t){slot->id, next, DIO_AHEAD};
    pthread_mutex_lock(&g.mu);
    g.st.predicted++;
    pthread_mutex_unlock(&g.mu);
}

// Read one prediction ahead.
static void prefetch(slot_t *slot, void *arg) {
    const pred_t *p = arg;
    int got = storage_dio_prefetch(slot->s, p->off, p->len);
    if (got > 0) {
        pthread_mutex_lock(&g.mu);
        g.st.prefetched += (uint64_t)got;
        pthread_mutex_unlock(&g.mu);
    }
}

// ============================================================================
// The thread
// ============================================================================

static void write_back(slot_t *slot, void *arg) {
    (void)arg;
    storage_dio_write_back(slot->s);
}

static void *thread_main(void *arg) {
    (void)arg;
    // Everything this thread reads is read ahead: it fills the image cache
    // without counting as anyone's use of it (source.h)
    source_cache_set_speculative(true);
    note_t notes[64];
    uint32_t ids[DIO_SLOTS];
    for (;;) {
        pthread_mutex_lock(&g.mu);
        while (!g.quit && !g.kicked && g.head == g.tail && g.ph == g.pt)
            pthread_cond_wait(&g.cv, &g.mu);
        bool quit = g.quit;
        g.kicked = false;
        int nn = 0;
        while (g.head != g.tail && nn < (int)(sizeof notes / sizeof notes[0]))
            notes[nn++] = g.ring[g.head++ % DIO_RING];
        pthread_mutex_unlock(&g.mu);

        // 1. Writes first: a guest write waits only for room in the queue,
        // a barrier for all of it
        int ni = registered_ids(ids);
        for (int i = 0; i < ni; i++)
            with_slot(ids[i], write_back, NULL);
        if (quit)
            break; // every write is on disk; read-ahead no longer matters

        // 2. What the guest read: predictions
        for (int i = 0; i < nn; i++)
            with_slot(notes[i].id, predict, &notes[i]);

        // 3. One prediction read, then back for writes and reads
        if (g.ph != g.pt && g.readahead) {
            pred_t p = g.pred[g.ph++ % DIO_PRED];
            with_slot(p.id, prefetch, &p);
        } else {
            g.ph = g.pt;
        }
    }
    return NULL;
}

// ============================================================================
// Lifecycle
// ============================================================================

bool disk_io_start(void) {
    if (g.running)
        return true;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256u << 10);
    g.quit = false;
    g.running = true; // before the thread runs: a storage may register at once
    if (pthread_create(&g.thread, &attr, thread_main, NULL) != 0) {
        g.running = false;
        pthread_attr_destroy(&attr);
        return false;
    }
    pthread_attr_destroy(&attr);
    return true;
}

void disk_io_stop(void) {
    if (!g.running)
        return;
    pthread_mutex_lock(&g.mu);
    g.quit = true;
    pthread_cond_signal(&g.cv);
    pthread_mutex_unlock(&g.mu);
    pthread_join(g.thread, NULL);
    // Registered storages write on the emulator thread from now on; their
    // slots stay until they unregister
    g.running = false;
    g.ph = g.pt = 0;
    g.head = g.tail = 0;
}

bool disk_io_running(void) {
    return g.running;
}

void disk_io_set_readahead(bool on) {
    g.readahead = on;
}

bool disk_io_readahead(void) {
    return g.readahead;
}

void disk_io_stats(disk_io_stats_t *out) {
    pthread_mutex_lock(&g.mu);
    *out = g.st;
    pthread_mutex_unlock(&g.mu);
}
