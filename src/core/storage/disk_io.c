// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// disk_io.c
// The disk thread: read-ahead and write-behind.  See disk_io.h.

#include "disk_io.h"

#include "fs_layout.h"
#include "platform.h" // host_time_ms
#include "source.h"
#include "storage.h"
#include "storage_dio.h"

#include "log.h"
LOG_USE_CATEGORY_NAME("storage");

#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// The layout index comes from the file-system readers, which a unit suite of
// the storage engine alone does not link: weak, so such a build reads ahead
// sequentially only.
fs_layout_t *fs_layout_build(source_t *src) __attribute__((weak));
void fs_layout_free(fs_layout_t *l) __attribute__((weak));
const layout_extent_t *fs_layout_find(const fs_layout_t *l, uint64_t off) __attribute__((weak));
void fs_layout_fork_ranges(const fs_layout_t *l, uint32_t file, uint8_t fork, uint64_t from, uint64_t window,
                           layout_range_fn fn, void *ctx) __attribute__((weak));

// ============================================================================
// Tunables
// ============================================================================

#define DIO_SLOTS 64 // storages registered at once
#define DIO_RING  1024 // guest reads noted, not yet seen by the thread
#define DIO_PRED  512 // predicted ranges waiting

#define DIO_FORK_WINDOW  (1u << 20) // file-aware: this much of a fork past what was read
#define DIO_SIBLINGS     4 // file-aware: the next files of the folder whose heads are read
#define DIO_HEAD         SOURCE_CACHE_CHUNK // ...this much of each of their forks
#define DIO_SEQ_AHEAD    (4 * SOURCE_CACHE_CHUNK) // sequential: this much after a read that follows the last
#define DIO_STEP         (4 * SOURCE_CACHE_CHUNK) // a prediction is read this much at a time, writes between
#define DIO_INDEX_QUIET  2000.0 // ms: a rebuild waits for the catalog to stop changing this long
#define DIO_INDEX_PERIOD 5000.0 // ms: and comes at most this often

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

// One registered storage.  The predictor fields are the thread's alone.
typedef struct {
    storage_t *s;
    uint32_t id;
    uint64_t last_end; // the block after the previous read
    bool layout_tried;
    fs_layout_t *layout;
    uint8_t *touched; // per file of the layout: read before (its siblings were predicted)
    bool index_dirty; // the guest wrote the catalog or extents file since the index was built
    double meta_write_ms, built_ms;
    int busy; // the thread is working on it, nested calls counted (reg_mu)
    bool cancel; // unregistering: an index build in progress gives up (atomic)
    bool build_due; // an index (re)build is waiting
    bool build_cancelled; // the last build gave up (a rollback, a restore): try again
    uint64_t build_read; // bytes the build in progress has read, for servicing writes meanwhile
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
    bool any_dirty; // a slot's index awaits a rebuild
    bool any_build; // a slot has build_due set
    int mode;
    disk_io_stats_t st; // (mu)
} g = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .cv = PTHREAD_COND_INITIALIZER,
    .reg_mu = PTHREAD_MUTEX_INITIALIZER,
    .reg_cv = PTHREAD_COND_INITIALIZER,
    .mode = DISK_IO_FILES,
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

static void slot_free(slot_t *slot) {
    if (slot->layout)
        fs_layout_free(slot->layout);
    free(slot->touched);
    free(slot);
}

void disk_io_unregister(uint32_t id) {
    slot_t *slot = NULL;
    pthread_mutex_lock(&g.reg_mu);
    for (int i = 0; i < DIO_SLOTS; i++)
        if (g.slots[i] && g.slots[i]->id == id) {
            slot = g.slots[i];
            g.slots[i] = NULL;
        }
    // Whatever the thread is doing on it ends before the storage does (an
    // index build gives up at its next read)
    if (slot)
        __atomic_store_n(&slot->cancel, true, __ATOMIC_RELAXED);
    while (slot && slot->busy)
        pthread_cond_wait(&g.reg_cv, &g.reg_mu);
    pthread_mutex_unlock(&g.reg_mu);
    if (slot)
        slot_free(slot);
}

// Run `fn` on slot `id`, unless it is gone, with its storage locked when
// `lock` (storage_dio_lock: no rollback, restore or load runs meanwhile).
// The slot is marked busy, so an unregister waits for `fn`; no registry lock
// is held while the storage's lock is waited for.
static void with_slot_ex(uint32_t id, void (*fn)(slot_t *slot, void *arg), void *arg, bool lock) {
    pthread_mutex_lock(&g.reg_mu);
    slot_t *slot = NULL;
    for (int i = 0; i < DIO_SLOTS && !slot; i++)
        if (g.slots[i] && g.slots[i]->id == id)
            slot = g.slots[i];
    if (slot)
        slot->busy++;
    pthread_mutex_unlock(&g.reg_mu);
    if (!slot)
        return;
    if (lock)
        storage_dio_lock(slot->s);
    fn(slot, arg);
    if (lock)
        storage_dio_unlock(slot->s);
    pthread_mutex_lock(&g.reg_mu);
    slot->busy--;
    pthread_cond_broadcast(&g.reg_cv);
    pthread_mutex_unlock(&g.reg_mu);
}

static void with_slot(uint32_t id, void (*fn)(slot_t *slot, void *arg), void *arg) {
    with_slot_ex(id, fn, arg, true);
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
    if (!id || g.mode == DISK_IO_OFF)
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
// Predictions (the thread)
// ============================================================================

// Queue [off, off + len) of slot `id`'s disk to be read ahead, in steps.
static void predict_range(uint32_t id, uint64_t off, uint64_t len) {
    if (len == 0)
        return;
    if (g.pt != g.ph) {
        const pred_t *p = &g.pred[(g.pt - 1) % DIO_PRED];
        if (p->id == id && off >= p->off && off + len <= p->off + p->len)
            return; // the previous prediction covers it
    }
    pthread_mutex_lock(&g.mu);
    g.st.predicted++;
    pthread_mutex_unlock(&g.mu);
    for (uint64_t at = off; at < off + len; at += DIO_STEP) {
        if (g.pt - g.ph >= DIO_PRED)
            g.ph++; // full: the oldest prediction is the least likely to help now
        uint64_t n = off + len - at < DIO_STEP ? off + len - at : DIO_STEP;
        g.pred[g.pt++ % DIO_PRED] = (pred_t){id, at, n};
    }
}

typedef struct {
    uint32_t id;
} range_ctx_t;

static void range_cb(void *ctx, uint64_t disk_off, uint64_t len) {
    predict_range(((range_ctx_t *)ctx)->id, disk_off, len);
}

static void write_back(slot_t *slot, void *arg);

// Write every disk's queued writes now (from inside a long index build, so
// they do not wait for it).
static void write_back_all(void) {
    uint32_t ids[DIO_SLOTS];
    int n = 0;
    pthread_mutex_lock(&g.reg_mu);
    for (int i = 0; i < DIO_SLOTS; i++)
        if (g.slots[i])
            ids[n++] = g.slots[i]->id;
    pthread_mutex_unlock(&g.reg_mu);
    for (int i = 0; i < n; i++)
        with_slot(ids[i], write_back, NULL);
}

// A byte source over the slot's storage as the guest sees it, for the index
// build.  It reads without the storage's lock, so it gives up when the slot
// is unregistered or a rollback, restore or load starts, and it writes the
// disks' queued writes every so often.
static int64_t dio_src_read(source_t *src, uint64_t off, void *buf, size_t len) {
    slot_t *slot = src->ctx;
    storage_t *s = slot->s;
    if (__atomic_load_n(&slot->cancel, __ATOMIC_RELAXED))
        return -ECANCELED;
    uint64_t size = storage_dio_block_count(s) * storage_dio_block_size(s);
    if (off >= size)
        return 0;
    if (len > size - off)
        len = (size_t)(size - off);
    slot->build_read += len;
    if (slot->build_read >= DIO_STEP) {
        slot->build_read = 0;
        write_back_all();
    }
    int rc = storage_dio_read(s, off, buf, len);
    if (rc == -ECANCELED)
        slot->build_cancelled = true;
    return rc != 0 ? rc : (int64_t)len;
}

static uint64_t dio_src_size(source_t *src) {
    storage_t *s = ((slot_t *)src->ctx)->s;
    return storage_dio_block_count(s) * storage_dio_block_size(s);
}

static const char *dio_src_key(source_t *src) {
    (void)src;
    return "disk-io:layout";
}

static source_tier_t dio_src_tier(source_t *src) {
    (void)src;
    return GS_TIER_RANDOM;
}

static void dio_src_close(source_t *src) {
    (void)src;
}

static const source_ops_t dio_src_ops = {dio_src_read, dio_src_size, dio_src_key, dio_src_tier, dio_src_close, NULL};

// (Re)build slot's index, without the storage's lock (with_slot_ex).  Its
// own reads fill the image cache with the partition map, the catalog and
// the extents file: the metadata read-ahead.
static void build_index(slot_t *slot, void *arg) {
    (void)arg;
    slot->build_due = false;
    if (!fs_layout_build)
        return; // (not linked: sequential read-ahead only)
    slot->build_cancelled = false;
    slot->build_read = 0;
    // (cleared first: a write the build services meanwhile may stale it again)
    slot->index_dirty = false;
    source_t *src = source_new(&dio_src_ops, slot, NULL);
    fs_layout_t *l = src ? fs_layout_build(src) : NULL;
    source_release(src);
    slot->built_ms = host_time_ms();
    if (!l && slot->build_cancelled) {
        // Interrupted by a rollback or a restore: again once things are quiet
        slot->index_dirty = true;
        slot->meta_write_ms = slot->built_ms;
        g.any_dirty = true;
    }
    if (!l)
        return; // (a stale index stays: it only mispredicts)
    uint8_t *touched = calloc(l->n_files ? l->n_files : 1, 1);
    if (!touched) {
        fs_layout_free(l);
        return;
    }
    if (slot->layout)
        fs_layout_free(slot->layout);
    free(slot->touched);
    slot->layout = l;
    slot->touched = touched;
    pthread_mutex_lock(&g.mu);
    g.st.indexes++;
    g.st.index_extents = l->n_ext;
    pthread_mutex_unlock(&g.mu);
    LOG(2, "disk thread: indexed %zu volume(s), %zu files, %zu extents", l->volumes, l->n_files, l->n_ext);
}

// The file-aware prediction for a read of [off, end): false when the read
// is in no file (the sequential one applies then).
static bool predict_files(slot_t *slot, uint64_t off, uint64_t end) {
    const fs_layout_t *l = slot->layout;
    const layout_extent_t *e = fs_layout_find(l, off);
    if (!e)
        return false;
    range_ctx_t rc = {slot->id};
    // The rest of this fork
    uint64_t upto = end < e->disk_off + e->len ? end : e->disk_off + e->len;
    uint64_t logical_end = e->logical_off + (upto - e->disk_off);
    fs_layout_fork_ranges(l, e->file, e->fork, logical_end, DIO_FORK_WINDOW, range_cb, &rc);
    if (slot->touched[e->file] || e->fork == LAYOUT_META)
        return true;
    // First read of this file: its other fork, and the next files of its folder
    slot->touched[e->file] = 1;
    fs_layout_fork_ranges(l, e->file, e->fork == LAYOUT_DATA ? LAYOUT_RSRC : LAYOUT_DATA, 0, DIO_HEAD, range_cb, &rc);
    uint32_t dir = l->files[e->file].dir;
    for (size_t f = e->file + 1, k = 0; dir && f < l->n_files && k < DIO_SIBLINGS && l->files[f].dir == dir; f++, k++) {
        fs_layout_fork_ranges(l, (uint32_t)f, LAYOUT_DATA, 0, DIO_HEAD, range_cb, &rc);
        fs_layout_fork_ranges(l, (uint32_t)f, LAYOUT_RSRC, 0, DIO_HEAD, range_cb, &rc);
    }
    return true;
}

static void predict(slot_t *slot, void *arg) {
    const note_t *n = arg;
    storage_t *s = slot->s;
    uint32_t bs = storage_dio_block_size(s);
    if (!storage_dio_base_size(s))
        return; // a blank disk: no base to read ahead
    if (!slot->layout_tried && g.mode == DISK_IO_FILES && bs == STORAGE_BLOCK_SIZE) {
        slot->layout_tried = true; // (built next, outside the storage's lock)
        slot->build_due = true;
        g.any_build = true;
    }
    bool follows = n->first == slot->last_end;
    slot->last_end = n->first + n->count;
    uint64_t off = n->first * bs, end = (n->first + n->count) * bs;
    if (g.mode == DISK_IO_FILES && slot->layout && predict_files(slot, off, end))
        return;
    if (follows) {
        uint64_t next = (end + SOURCE_CACHE_CHUNK - 1) / SOURCE_CACHE_CHUNK * SOURCE_CACHE_CHUNK;
        predict_range(slot->id, next, DIO_SEQ_AHEAD);
    }
}

// Read one step of a prediction ahead.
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
// Write-behind and index upkeep (the thread)
// ============================================================================

// storage_dio_write_back's `written`: a write into the catalog or the
// extents file makes the index stale.
static void written(void *ctx, uint32_t lba) {
    slot_t *slot = ctx;
    if (!slot->layout || slot->index_dirty)
        return;
    const layout_extent_t *e = fs_layout_find(slot->layout, (uint64_t)lba * storage_dio_block_size(slot->s));
    if (e && e->fork == LAYOUT_META) {
        slot->index_dirty = true;
        slot->meta_write_ms = host_time_ms();
        g.any_dirty = true;
    }
}

static void write_back(slot_t *slot, void *arg) {
    (void)arg;
    storage_dio_write_back(slot->s, written, slot);
}

static void maybe_rebuild(slot_t *slot, void *arg) {
    bool *still = arg;
    if (!slot->index_dirty)
        return;
    double now = host_time_ms();
    if (now - slot->meta_write_ms >= DIO_INDEX_QUIET && now - slot->built_ms >= DIO_INDEX_PERIOD) {
        slot->build_due = true;
        g.any_build = true;
    } else {
        *still = true;
    }
}

static void build_if_due(slot_t *slot, void *arg) {
    if (slot->build_due)
        build_index(slot, arg);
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
        while (!g.quit && !g.kicked && g.head == g.tail && g.ph == g.pt && !g.any_build) {
            if (g.any_dirty) {
                struct timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                ts.tv_sec += 1;
                pthread_cond_timedwait(&g.cv, &g.mu, &ts);
                break;
            }
            pthread_cond_wait(&g.cv, &g.mu);
        }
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

        // 3. Indexes the guest's writes made stale
        if (g.any_dirty) {
            bool still = false;
            for (int i = 0; i < ni; i++)
                with_slot(ids[i], maybe_rebuild, &still);
            g.any_dirty = still;
        }

        // 4. Index builds, each without its storage's lock (it is long: a
        // rollback or a restore makes it give up instead of waiting for it)
        if (g.any_build) {
            g.any_build = false;
            for (int i = 0; i < ni; i++)
                with_slot_ex(ids[i], build_if_due, NULL, false);
        }

        // 5. One predicted run, then back for writes and reads
        if (g.ph != g.pt && g.mode != DISK_IO_OFF) {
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

void disk_io_set_readahead(int mode) {
    if (mode >= DISK_IO_OFF && mode <= DISK_IO_FILES)
        g.mode = mode;
}

int disk_io_readahead(void) {
    return g.mode;
}

void disk_io_stats(disk_io_stats_t *out) {
    pthread_mutex_lock(&g.mu);
    *out = g.st;
    pthread_mutex_unlock(&g.mu);
}
