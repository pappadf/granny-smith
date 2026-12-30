// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// The storage engine, and a quick save's pair of disks and state file, when
// the host dies at any point.
//
// Every write, truncation, sync, creation and rename the real storage.c and
// io_worker.c make is recorded while a random guest writes, commits, saves,
// ejects and rolls back.  Then the files are put together again as a host
// that died during each of those calls would have left them, two ways:
//
//   killed     the process died: what it had written is there, in order, the
//              call under way cut short
//   power cut  the host died: of what no sync covers, any 512-byte sectors
//              are there and any not, whatever the order, and a file may
//              have its new length and zeros in it; of the directory's
//              changes since its last sync, a first part is there
//
// and the disks opened.  A disk must be at the last commit, or, when the call
// was part of a commit, at the new one; a state file must be whole, no older
// than the last whose publish returned, and every disk must open at the
// commit it names.

#include "host_file.h"
#include "test_assert.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// === The recorder ============================================================

typedef enum { OP_CREATE, OP_WRITE, OP_TRUNCATE, OP_SYNC, OP_RENAME, OP_UNLINK, OP_SYNC_DIR } op_kind_t;

typedef struct {
    op_kind_t kind;
    int file; // the file (not its name: a rename keeps it)
    int name, to; // names, for the directory's changes
    off_t off; // write: where; truncate: the length
    size_t len;
    uint8_t *data;
} op_t;

#define DIR_NAME  "_crash_sandbox"
#define LIVE_DIR  DIR_NAME "/live"
#define CRASH_DIR DIR_NAME "/crash"
#define MAX_NAMES 8
#define MAX_FDS   1024

static op_t *g_ops;
static int g_n_ops, g_cap_ops;
static bool g_recording;
static int g_n_files;
static char g_names[MAX_NAMES][64]; // paths under LIVE_DIR
static int g_n_names;
static int g_at[MAX_NAMES]; // the file each name is now, or -1
static int g_fd_file[MAX_FDS]; // the file each descriptor is of, or -1

static op_t *record(op_kind_t kind, int file) {
    if (g_n_ops == g_cap_ops) {
        g_cap_ops = g_cap_ops ? 2 * g_cap_ops : 1024;
        g_ops = realloc(g_ops, (size_t)g_cap_ops * sizeof *g_ops);
        ASSERT_TRUE(g_ops != NULL);
    }
    op_t *o = &g_ops[g_n_ops++];
    *o = (op_t){.kind = kind, .file = file, .name = -1, .to = -1};
    return o;
}

static int name_of(const char *path) {
    for (int i = 0; i < g_n_names; i++)
        if (strcmp(g_names[i], path) == 0)
            return i;
    ASSERT_TRUE(g_n_names < MAX_NAMES);
    snprintf(g_names[g_n_names], sizeof g_names[0], "%s", path);
    g_at[g_n_names] = -1;
    return g_n_names++;
}

// A file was opened: a descriptor of it, and its creation when it is new.
static void note_open(const char *path, int fd, bool existed, bool truncated) {
    if (!g_recording || fd < 0)
        return;
    ASSERT_TRUE(fd < MAX_FDS);
    int n = name_of(path);
    if (!existed || g_at[n] < 0) {
        g_at[n] = g_n_files++;
        record(OP_CREATE, g_at[n])->name = n;
    } else if (truncated) {
        record(OP_TRUNCATE, g_at[n]);
    }
    g_fd_file[fd] = g_at[n];
}

static void note_write(int fd, const void *data, size_t len, off_t off) {
    if (!g_recording || !len)
        return;
    op_t *o = record(OP_WRITE, g_fd_file[fd]);
    o->off = off;
    o->len = len;
    o->data = malloc(len);
    ASSERT_TRUE(o->data != NULL);
    memcpy(o->data, data, len);
}

static int crash_open(const char *path, int flags, ...) {
    va_list ap;
    va_start(ap, flags);
    int mode = (flags & O_CREAT) ? va_arg(ap, int) : 0;
    va_end(ap);
    bool existed = access(path, F_OK) == 0;
    int fd = open(path, flags, mode);
    note_open(path, fd, existed, (flags & O_TRUNC) != 0);
    return fd;
}

static ssize_t crash_pwrite(int fd, const void *data, size_t len, off_t off) {
    ssize_t n = pwrite(fd, data, len, off);
    if (n > 0)
        note_write(fd, data, (size_t)n, off);
    return n;
}

static int crash_ftruncate(int fd, off_t len) {
    int rc = ftruncate(fd, len);
    if (rc == 0 && g_recording)
        record(OP_TRUNCATE, g_fd_file[fd])->off = len;
    return rc;
}

static int crash_rename(const char *from, const char *to) {
    int rc = rename(from, to);
    if (rc == 0 && g_recording) {
        int a = name_of(from), b = name_of(to);
        op_t *o = record(OP_RENAME, g_at[a]);
        o->name = a;
        o->to = b;
        g_at[b] = g_at[a];
        g_at[a] = -1;
    }
    return rc;
}

static int crash_unlink(const char *path) {
    int rc = unlink(path);
    if (rc == 0 && g_recording) {
        int n = name_of(path);
        record(OP_UNLINK, g_at[n])->name = n;
        g_at[n] = -1;
    }
    return rc;
}

// Syncs are recorded and not made: what they promise is the replay's business.
static int crash_sync(int fd) {
    if (g_recording)
        record(OP_SYNC, g_fd_file[fd]);
    return 0;
}
static int crash_sync_parent(const char *path) {
    (void)path;
    if (g_recording)
        record(OP_SYNC_DIR, -1);
    return 0;
}

static FILE *crash_fopen(const char *path, const char *mode) {
    bool existed = access(path, F_OK) == 0;
    FILE *f = fopen(path, mode);
    if (f)
        note_open(path, fileno(f), existed, mode[0] == 'w');
    return f;
}

static size_t crash_fwrite(const void *data, size_t size, size_t n, FILE *f) {
    size_t put = fwrite(data, size, n, f);
    if (put && g_recording) {
        off_t end = ftello(f);
        note_write(fileno(f), data, put * size, end - (off_t)(put * size));
    }
    return put;
}

#define open(...)             crash_open(__VA_ARGS__)
#define pwrite                crash_pwrite
#define ftruncate             crash_ftruncate
#define rename                crash_rename
#define unlink                crash_unlink
#define fopen                 crash_fopen
#define fwrite                crash_fwrite
#define host_file_sync        crash_sync
#define host_file_sync_parent crash_sync_parent
#define LOG_FOLD_BYTES        1000u // so that the workloads fold the journal often
#ifdef CRASH_ENGINE // another engine's source, to see this test against it
#include CRASH_ENGINE
#else
#include "../../../../src/core/storage/storage.c"
#endif
#include "../../../../src/core/io/io_worker.c"
#undef open
#undef pwrite
#undef ftruncate
#undef rename
#undef unlink
#undef fopen
#undef fwrite

// === The replay ==============================================================

static uint32_t g_seed = 1;
static uint32_t rnd(uint32_t n) {
    g_seed ^= g_seed << 13;
    g_seed ^= g_seed >> 17;
    g_seed ^= g_seed << 5;
    return g_seed % n;
}

typedef struct {
    uint8_t *data;
    size_t len, cap;
} image_bytes_t;

static void bytes_resize(image_bytes_t *b, size_t len) {
    if (len > b->cap) {
        b->cap = len + len / 2 + 4096;
        b->data = realloc(b->data, b->cap);
        ASSERT_TRUE(b->data != NULL);
    }
    if (len > b->len)
        memset(b->data + b->len, 0, len - b->len);
    b->len = len;
}

static void bytes_write(image_bytes_t *b, const op_t *o, size_t from, size_t to) {
    if (from >= to)
        return;
    if (b->len < (size_t)o->off + to)
        bytes_resize(b, (size_t)o->off + to);
    memcpy(b->data + o->off + from, o->data + from, to - from);
}

typedef enum {
    KILLED, // the call under way not begun
    KILLED_MID_CALL, // half of it done
    POWER_NOTHING, // what no sync covers is lost
    POWER_ALL, // it is all there but the call under way, which is in part
    POWER_RANDOM, // any part of it
    N_MODELS
} crash_model_t;
#define RANDOM_TRIALS 5

static image_bytes_t *g_files; // reused between crashes
static int g_cap_files;

// Put CRASH_DIR's files together as a crash during operation `at` leaves them.
static void crash_build(int at, crash_model_t model) {
    bool power = model >= POWER_NOTHING;
    if (g_cap_files < g_n_files) {
        g_files = realloc(g_files, (size_t)g_n_files * sizeof *g_files);
        memset(g_files + g_cap_files, 0, (size_t)(g_n_files - g_cap_files) * sizeof *g_files);
        g_cap_files = g_n_files;
    }
    int *synced = calloc((size_t)g_n_files, sizeof *synced); // ops before this one are on the disk
    int dir_synced = 0, names[MAX_NAMES];
    ASSERT_TRUE(synced != NULL);
    for (int i = 0; i < g_n_files; i++)
        g_files[i].len = 0;
    for (int i = 0; i < MAX_NAMES; i++)
        names[i] = -1;
    int dir_ops = 0;
    for (int i = 0; i < at; i++) {
        if (g_ops[i].kind == OP_SYNC)
            synced[g_ops[i].file] = i;
        else if (g_ops[i].kind == OP_SYNC_DIR)
            dir_synced = i;
        else if (g_ops[i].kind == OP_CREATE || g_ops[i].kind == OP_RENAME || g_ops[i].kind == OP_UNLINK)
            dir_ops++;
    }
    // Of the directory's unsynced changes a first part is there
    int unsynced = 0;
    for (int i = dir_synced; i < at; i++)
        unsynced += g_ops[i].kind == OP_CREATE || g_ops[i].kind == OP_RENAME || g_ops[i].kind == OP_UNLINK;
    int dir_keep = dir_ops;
    if (power)
        dir_keep -= model == POWER_NOTHING ? unsynced : model == POWER_ALL ? 0 : (int)rnd((uint32_t)unsynced + 1);
    int kept = 0;
    for (int i = 0; i <= at && i < g_n_ops; i++) {
        const op_t *o = &g_ops[i];
        bool now = i == at;
        bool certain = !now && (!power || (o->file >= 0 && i < synced[o->file]));
        bool here = certain || (!now && model == POWER_ALL) || (model == POWER_RANDOM && rnd(4) != 0);
        switch (o->kind) {
        case OP_WRITE: {
            image_bytes_t *b = &g_files[o->file];
            if (certain || (!now && model == POWER_ALL)) {
                bytes_write(b, o, 0, o->len);
            } else if (now && model == KILLED_MID_CALL) {
                bytes_write(b, o, 0, o->len / 2);
            } else if (model == POWER_RANDOM || (now && model == POWER_ALL)) {
                // Sector by sector; the length may have grown past what is there
                if (rnd(2) && b->len < (size_t)o->off + o->len)
                    bytes_resize(b, (size_t)o->off + o->len);
                uint32_t odds = 1 + rnd(4);
                for (size_t from = 0; from < o->len;) {
                    size_t to = from + 512 - ((size_t)o->off + from) % 512;
                    if (to > o->len)
                        to = o->len;
                    if (rnd(5) < odds)
                        bytes_write(b, o, from, to);
                    from = to;
                }
            }
            break;
        }
        case OP_TRUNCATE:
            if (here)
                bytes_resize(&g_files[o->file], (size_t)o->off);
            break;
        case OP_CREATE:
        case OP_RENAME:
        case OP_UNLINK:
            if (now || kept++ >= dir_keep)
                break;
            if (o->kind != OP_CREATE)
                names[o->name] = -1;
            if (o->kind != OP_UNLINK)
                names[o->kind == OP_RENAME ? o->to : o->name] = o->file;
            break;
        default:
            break;
        }
    }
    free(synced);
    for (int i = 0; i < g_n_names; i++) {
        char path[128];
        snprintf(path, sizeof path, "%s%s", CRASH_DIR, g_names[i] + strlen(LIVE_DIR));
        unlink(path);
        if (names[i] < 0)
            continue;
        FILE *f = fopen(path, "wb");
        ASSERT_TRUE(f != NULL);
        image_bytes_t *b = &g_files[names[i]];
        ASSERT_TRUE(b->len == 0 || fwrite(b->data, b->len, 1, f) == 1);
        fclose(f);
    }
}

// === The guest ===============================================================

#define BLOCKS   448 // seven clusters
#define DISKS    2
#define MAX_GEN  64
#define MAX_STEP 200

// The commits a disk had after a step of the test, and the operations the step
// was between: a crash in there may leave the ones of the step before.
typedef struct {
    int begun, done;
    uint64_t last; // the last commit's generation
    uint64_t oldest; // the last published one's
    int kept[MAX_GEN]; // by generation: which of disk_t.commit it is
} step_t;

// One disk as the guest sees it, with everything it ever committed.
typedef struct {
    storage_t *storage;
    char delta[64], journal[64]; // under LIVE_DIR
    uint32_t block_size;
    uint8_t now[BLOCKS]; // each block's content, as a number; 0: never written
    uint8_t (*commit)[BLOCKS]; // commit[0]: the blank disk
    int n_commits;
    step_t *step; // step[0]: the blank disk
    int n_steps;
} disk_t;

static disk_t g_disk[DISKS];

static void content(uint8_t *b, uint32_t bs, uint32_t lba, uint8_t v) {
    if (!v) {
        memset(b, 0, bs);
        return;
    }
    for (uint32_t i = 0; i < bs; i++)
        b[i] = (uint8_t)(v * 31 + lba * 7 + i * (1 + v % 5) + (i >> 8));
}

static storage_t *disk_open_at(const disk_t *d, const char *dir, bool resume) {
    char delta[128], journal[128];
    snprintf(delta, sizeof delta, "%s%s", dir, d->delta + strlen(LIVE_DIR));
    snprintf(journal, sizeof journal, "%s%s", dir, d->journal + strlen(LIVE_DIR));
    storage_config_t c = {.delta_path = delta,
                          .journal_path = journal,
                          .block_count = BLOCKS,
                          .block_size = d->block_size,
                          .resume = resume};
    storage_t *s = NULL;
    status_t rc = storage_new(&c, &s);
    return rc == STATUS_OK ? s : NULL;
}

// Whether the storage holds exactly `want`.
static bool disk_holds(const disk_t *d, storage_t *s, const uint8_t *want) {
    uint8_t got[STORAGE_MAX_BLOCK_SIZE], b[STORAGE_MAX_BLOCK_SIZE];
    for (uint32_t lba = 0; lba < BLOCKS; lba++) {
        if (storage_read_block(s, (uint64_t)lba * d->block_size, got) != STATUS_OK)
            return false;
        content(b, d->block_size, lba, want[lba]);
        if (memcmp(got, b, d->block_size) != 0)
            return false;
    }
    return true;
}

static void guest_writes(disk_t *d, int runs) {
    uint8_t b[STORAGE_MAX_BLOCK_SIZE];
    while (runs-- > 0) {
        // Mostly the same few places, as a file system writes its own tables
        uint32_t lba = rnd(3) ? rnd(24) : rnd(BLOCKS);
        for (uint32_t n = 1 + rnd(rnd(6) ? 5 : 100); n && lba < BLOCKS; n--, lba++) {
            uint8_t v = (uint8_t)(1 + rnd(255));
            content(b, d->block_size, lba, v);
            ASSERT_TRUE(storage_write_block(d->storage, (uint64_t)lba * d->block_size, b) == STATUS_OK);
            d->now[lba] = v;
        }
    }
}

// The step the disk is in now.
static step_t *step_now(disk_t *d) {
    return &d->step[d->n_steps - 1];
}

static step_t *step_begin(disk_t *d) {
    ASSERT_TRUE(d->n_steps < MAX_STEP);
    d->step[d->n_steps] = d->step[d->n_steps - 1];
    d->n_steps++;
    step_now(d)->begun = g_n_ops;
    return step_now(d);
}

static void step_end(disk_t *d) {
    step_now(d)->done = g_n_ops;
}

static void guest_commit(disk_t *d) {
    step_t *st = step_begin(d);
    ASSERT_TRUE(storage_clear_rollback(d->storage) == STATUS_OK);
    uint64_t gen = storage_generation(d->storage);
    if (gen != st->last) {
        ASSERT_TRUE(gen == st->last + 1 && gen < MAX_GEN);
        st->last = gen;
        st->kept[gen] = d->n_commits;
        memcpy(d->commit[d->n_commits++], d->now, sizeof d->now);
    }
    step_end(d);
}

static void guest_published(disk_t *d) {
    step_begin(d)->oldest = step_now(d)->last;
    storage_published(d->storage);
    step_end(d);
}

static void sandbox_remove(void) {
    rm_tree(DIR_NAME);
}

static void guest_start(uint32_t seed) {
    g_seed = seed;
    sandbox_remove();
    ASSERT_TRUE(mkdir_p(LIVE_DIR) == 0 && mkdir_p(CRASH_DIR) == 0);
    for (int i = 0; i < g_n_ops; i++)
        free(g_ops[i].data);
    g_n_ops = g_n_files = g_n_names = 0;
    g_recording = true;
    for (int i = 0; i < DISKS; i++) {
        disk_t *d = &g_disk[i];
        free(d->commit);
        free(d->step);
        memset(d, 0, sizeof *d);
        d->block_size = i ? 532 : 512; // the second as a ProFile's
        d->commit = calloc(MAX_STEP, sizeof *d->commit);
        d->step = calloc(MAX_STEP, sizeof *d->step);
        ASSERT_TRUE(d->commit && d->step);
        d->n_commits = d->n_steps = 1;
        snprintf(d->delta, sizeof d->delta, LIVE_DIR "/%d.delta", i);
        snprintf(d->journal, sizeof d->journal, LIVE_DIR "/%d.journal", i);
    }
}

// Close the disk and open it again: at its last commit, or, `resume`, as it is.
static void disk_reopen(disk_t *d, bool resume) {
    if (resume)
        ASSERT_TRUE(storage_close_clean(d->storage) == STATUS_OK);
    else
        ASSERT_TRUE(storage_delete(d->storage) == STATUS_OK);
    d->storage = disk_open_at(d, LIVE_DIR, resume);
    ASSERT_TRUE(d->storage != NULL);
}

// A machine restored: the disk again, at a commit that may not be its last.
static void disk_restore(disk_t *d, uint64_t gen) {
    step_t *st = step_begin(d);
    disk_reopen(d, false);
    ASSERT_TRUE(storage_rollback_to(d->storage, gen) == STATUS_OK);
    st->last = st->oldest = gen;
    memcpy(d->now, d->commit[st->kept[gen]], sizeof d->now);
    ASSERT_TRUE(disk_holds(d, d->storage, d->now));
    step_end(d);
}

static void disk_close(disk_t *d) {
    storage_delete(d->storage);
    d->storage = NULL;
}

static int g_crashes;
#define CRASH_FAIL(at, model, ...)                                                                                     \
    do {                                                                                                               \
        fprintf(stderr, "crash at operation %d of %d (kind %d), model %d: ", at, g_n_ops,                              \
                at < g_n_ops ? (int)g_ops[at].kind : -1, (int)(model));                                                \
        fprintf(stderr, __VA_ARGS__);                                                                                  \
        fprintf(stderr, "\n");                                                                                         \
        ASSERT_TRUE(0);                                                                                                \
    } while (0)

// Every crash: each operation, each model.
#define EACH_CRASH(at, model, trial)                                                                                   \
    for (int at = 0; at <= g_n_ops; at++)                                                                              \
        for (int model = 0; model < N_MODELS; model++)                                                                 \
            for (int trial = 0; trial < (model == POWER_RANDOM ? RANDOM_TRIALS : 1); trial++)

// === Tests ===================================================================

// One disk: whatever the crash, it opens at the last commit or the one being
// made, it can be written, committed and opened again, and every commit from
// the last published on can be returned to -- and no older one is offered
// that is no longer what it was.
TEST(storage_crash_leaves_the_last_or_the_new_commit) {
    for (uint32_t seed = 1; seed <= 4; seed++) {
        guest_start(seed * 7919);
        disk_t *d = &g_disk[seed % DISKS];
        d->storage = disk_open_at(d, LIVE_DIR, false);
        ASSERT_TRUE(d->storage != NULL);
        for (int round = 0; round < 24; round++) {
            guest_writes(d, 1 + (int)rnd(6));
            if (rnd(8) == 0) // ejected and inserted again
                disk_reopen(d, true);
            if (rnd(8) == 0) {
                ASSERT_TRUE(storage_apply_rollback(d->storage) == STATUS_OK);
                memcpy(d->now, d->commit[step_now(d)->kept[step_now(d)->last]], sizeof d->now);
            }
            guest_commit(d);
            guest_writes(d, (int)rnd(3));
            if (rnd(2))
                guest_published(d);
            else if (rnd(3) == 0)
                disk_restore(d, step_now(d)->oldest);
            ASSERT_TRUE(disk_holds(d, d->storage, d->now));
        }
        disk_close(d);
        g_recording = false;

        EACH_CRASH(at, model, trial) {
            uint32_t replay = g_seed;
            crash_build(at, model);
            g_crashes++;
            int before = 0;
            while (before + 1 < d->n_steps && d->step[before + 1].done <= at)
                before++;
            bool during = before + 1 < d->n_steps && d->step[before + 1].begun <= at;
            storage_t *s = disk_open_at(d, CRASH_DIR, false);
            if (!s)
                CRASH_FAIL(at, model, "the disk does not open (last commit %d)", (int)d->step[before].last);
            uint64_t gen = storage_generation(s);
            const step_t *st = NULL;
            for (int i = before; !st && i <= before + during; i++)
                if (gen == d->step[i].last && disk_holds(d, s, d->commit[d->step[i].kept[gen]]))
                    st = &d->step[i];
            if (!st)
                CRASH_FAIL(at, model, "at commit %d, which is not commit %d as it was made%s", (int)gen,
                           (int)d->step[before].last, during ? ", nor what comes next" : "");
            // Still a disk: a write to it, committed, is there when it opens again
            uint8_t want[BLOCKS], b[STORAGE_MAX_BLOCK_SIZE];
            memcpy(want, d->commit[st->kept[gen]], sizeof want);
            for (uint32_t lba = 3; lba < BLOCKS; lba += 100) {
                content(b, d->block_size, lba, want[lba] = 0x5A);
                ASSERT_TRUE(storage_write_block(s, (uint64_t)lba * d->block_size, b) == STATUS_OK);
            }
            ASSERT_TRUE(storage_clear_rollback(s) == STATUS_OK);
            storage_delete(s);
            // Every kept commit, newest first, each in a session of its own
            // (once a publish has been reported, back to that one)
            uint64_t oldest = d->step[before + during].oldest;
            s = disk_open_at(d, CRASH_DIR, false);
            if (!s || !disk_holds(d, s, want))
                CRASH_FAIL(at, model, "what was committed after the recovery is lost");
            for (uint64_t g = gen; g + 1 > oldest; g--) {
                if (storage_rollback_to(s, g) != STATUS_OK || !disk_holds(d, s, d->commit[st->kept[g]]))
                    CRASH_FAIL(at, model, "cannot return to commit %d (published %d, last %d)", (int)g, (int)oldest,
                               (int)gen);
                storage_delete(s);
                s = disk_open_at(d, CRASH_DIR, false);
                if (!s || !disk_holds(d, s, d->commit[st->kept[g]]))
                    CRASH_FAIL(at, model, "commit %d is not there once returned to", (int)g);
            }
            storage_delete(s);
            // An older one, from the same crash again: refused, or still right
            if (oldest) {
                uint64_t g = rnd((uint32_t)oldest);
                uint32_t next = g_seed;
                g_seed = replay;
                crash_build(at, model);
                g_seed = next;
                s = disk_open_at(d, CRASH_DIR, false);
                ASSERT_TRUE(s != NULL);
                if (storage_rollback_to(s, g) == STATUS_OK && !disk_holds(d, s, d->commit[st->kept[g]]))
                    CRASH_FAIL(at, model, "commit %d is offered and is not what it was (published %d)", (int)g,
                               (int)oldest);
                storage_delete(s);
            }
        }
    }
    printf("  %d crashes\n", g_crashes);
}

// A delta as earlier builds kept it, of version `version`: blocks 0..79
// committed, 5 and 70 overwritten in place since, their preimages in the
// journal.  Written, synced, and the operations so far on the disk.
static void write_legacy(disk_t *d, int version) {
    const size_t bm = BLOCKS / 8, clusters = BLOCKS / 64;
    const size_t data = version == 1 ? 24 + 2 * bm : 512;
    size_t len = data + (version == 1 ? 80 : 128) * 512;
    uint8_t *f = calloc(1, len), entry[4 + 512];
    ASSERT_TRUE(f != NULL);
    memcpy(f, "GSDL", 4);
    f[4] = (uint8_t)version;
    WR_LE64(f + 8, BLOCKS);
    WR_LE32(f + 16, 512);
    uint8_t *bits = f + (version == 1 ? 24 : 64);
    if (version == 2) {
        WR_LE32(f + 20, 64);
        WR_LE64(f + 24, clusters);
        WR_LE64(f + 32, 2);
        WR_LE64(f + 48, 2);
        for (size_t copy = 0; copy < 2; copy++) // cluster 0 in the second slot, 1 in the first
            for (size_t c = 0; c < 2; c++)
                WR_LE32(bits + 2 * bm + (copy * clusters + c) * 4, c ? 1 : 2);
    }
    for (uint32_t lba = 0; lba < 80; lba++) {
        bits[lba / 8] |= (uint8_t)(1u << lba % 8);
        bits[bm + lba / 8] |= (uint8_t)(1u << lba % 8);
        d->now[lba] = (uint8_t)(lba + 1);
        size_t at = version == 1 ? lba : lba < 64 ? 64 + lba : lba - 64;
        content(f + data + at * 512, 512, lba, lba == 5 || lba == 70 ? 0xEE : d->now[lba]);
    }
    memcpy(d->commit[0], d->now, sizeof d->now);
    FILE *file = crash_fopen(d->delta, "wb");
    ASSERT_TRUE(file && crash_fwrite(f, len, 1, file) == 1);
    crash_sync(fileno(file));
    fclose(file);
    file = crash_fopen(d->journal, "wb");
    ASSERT_TRUE(file != NULL);
    for (uint32_t lba = 5; lba <= 70; lba += 65) {
        WR_LE32(entry, lba);
        content(entry + 4, 512, lba, d->now[lba]);
        ASSERT_TRUE(crash_fwrite(entry, sizeof entry, 1, file) == 1);
    }
    crash_sync(fileno(file));
    fclose(file);
    crash_sync_parent(d->delta);
    free(f);
}

// An earlier build's delta is brought to this one's form as it is opened:
// whatever the crash, it opens at its commit, or at the one made after.
TEST(legacy_delta_survives_a_crash_while_it_is_converted) {
    g_crashes = 0;
    for (int version = 1; version <= 2; version++) {
        guest_start(77);
        disk_t *d = &g_disk[0];
        write_legacy(d, version);
        int first = g_n_ops;
        ASSERT_TRUE((d->storage = disk_open_at(d, LIVE_DIR, false)) != NULL);
        ASSERT_TRUE(disk_holds(d, d->storage, d->now));
        guest_writes(d, 5);
        guest_commit(d);
        guest_writes(d, 5);
        disk_close(d);
        g_recording = false;
        const step_t *made = &d->step[1];
        for (int at = first; at <= g_n_ops; at++)
            for (int model = 0; model < N_MODELS; model++)
                for (int trial = 0; trial < (model == POWER_RANDOM ? 4 * RANDOM_TRIALS : 1); trial++) {
                    crash_build(at, model);
                    g_crashes++;
                    storage_t *s = disk_open_at(d, CRASH_DIR, false);
                    if (!s)
                        CRASH_FAIL(at, model, "the version-%d disk does not open", version);
                    bool is_old = disk_holds(d, s, d->commit[0]), is_new = disk_holds(d, s, d->commit[1]);
                    if (!(is_old && at < made->done) && !(is_new && at >= made->begun))
                        CRASH_FAIL(at, model, "the version-%d disk is at neither commit", version);
                    storage_delete(s);
                }
    }
    printf("  %d crashes\n", g_crashes);
}

// A state file: which save it is, and the commit each disk is at in it, the
// rest filled so that a part of one cannot pass.
#define STATE_PATH  LIVE_DIR "/state.checkpoint"
#define STATE_BYTES (9 * 512 + 100)

static void state_fill(uint8_t *b, uint32_t save, const uint64_t *gens) {
    for (uint32_t i = 0; i < STATE_BYTES; i++)
        b[i] = (uint8_t)(save * 13 + i * 3 + (i >> 8));
    memcpy(b, &save, sizeof save);
    memcpy(b + 8, gens, DISKS * sizeof *gens);
}

// Quick saves of two disks: whatever the crash, the state file is whole, it is
// the last one published or the one being published, and each disk opens at
// the commit it names -- never one moment's disks under another's machine.
TEST(quick_save_crash_leaves_disks_and_state_of_one_moment) {
    g_crashes = 0;
    for (uint32_t seed = 1; seed <= 4; seed++) {
        guest_start(seed * 104729);
        enum { SAVES = 14 };
        uint64_t gens[SAVES + 1][DISKS] = {{0}};
        int held[SAVES + 1][DISKS] = {{0}}; // what each disk was, of disk_t.commit
        int published = 0;
        int begun[SAVES + 1] = {0}, done[SAVES + 1] = {0}; // done 0: never published
        uint8_t state[STATE_BYTES];
        for (int i = 0; i < DISKS; i++)
            ASSERT_TRUE((g_disk[i].storage = disk_open_at(&g_disk[i], LIVE_DIR, false)) != NULL);
        for (int save = 1; save <= SAVES; save++) {
            for (int i = 0; i < DISKS; i++) {
                if (rnd(5))
                    guest_writes(&g_disk[i], 1 + (int)rnd(5));
                guest_commit(&g_disk[i]);
                gens[save][i] = step_now(&g_disk[i])->last;
                held[save][i] = step_now(&g_disk[i])->kept[gens[save][i]];
            }
            // The guest runs on while the file is written
            guest_writes(&g_disk[rnd(DISKS)], (int)rnd(4));
            if (rnd(3) == 0) {
                // This save's file could not be written.  The guest runs on, or
                // the page is loaded again and resumes the last one.
                for (int i = 0; published && rnd(2) && i < DISKS; i++)
                    disk_restore(&g_disk[i], gens[published][i]);
                continue;
            }
            state_fill(state, (uint32_t)save, gens[save]);
            begun[save] = g_n_ops;
            char err[160];
            ASSERT_TRUE(io_write_publish(state, sizeof state, STATE_PATH ".tmp", STATE_PATH, err, sizeof err) == 0);
            done[save] = g_n_ops;
            published = save;
            guest_writes(&g_disk[rnd(DISKS)], (int)rnd(3));
            for (int i = 0; i < DISKS; i++)
                guest_published(&g_disk[i]);
        }
        for (int i = 0; i < DISKS; i++)
            disk_close(&g_disk[i]);
        g_recording = false;

        EACH_CRASH(at, model, trial) {
            crash_build(at, model);
            g_crashes++;
            int old = 0, next = 0;
            for (int save = 1; save <= SAVES; save++) {
                if (done[save] && done[save] <= at)
                    old = save;
                else if (done[save] && begun[save] <= at)
                    next = save;
            }
            uint8_t got[STATE_BYTES + 1] = {0};
            size_t len = 0;
            FILE *f = fopen(CRASH_DIR "/state.checkpoint", "rb");
            if (f) {
                len = fread(got, 1, sizeof got, f);
                fclose(f);
            }
            uint32_t save = 0;
            memcpy(&save, got, sizeof save);
            if (!f && !old)
                continue; // no save yet
            if (!f || (save != (uint32_t)old && save != (uint32_t)next) || save == 0)
                CRASH_FAIL(at, model, "the state file is save %d, not %d or %d", f ? (int)save : -1, old, next);
            state_fill(state, save, gens[save]);
            if (len != STATE_BYTES || memcmp(state, got, STATE_BYTES) != 0)
                CRASH_FAIL(at, model, "the state file of save %d is not whole", (int)save);
            for (int i = 0; i < DISKS; i++) {
                const disk_t *d = &g_disk[i];
                storage_t *s = disk_open_at(d, CRASH_DIR, false);
                if (!s)
                    CRASH_FAIL(at, model, "disk %d does not open", i);
                uint64_t last = storage_generation(s);
                if (storage_rollback_to(s, gens[save][i]) != STATUS_OK)
                    CRASH_FAIL(at, model, "disk %d is at commit %d; save %d, the state file, is with %d", i, (int)last,
                               (int)save, (int)gens[save][i]);
                if (!disk_holds(d, s, d->commit[held[save][i]]))
                    CRASH_FAIL(at, model, "disk %d is not as save %d left it", i, (int)save);
                storage_delete(s);
            }
        }
    }
    printf("  %d crashes\n", g_crashes);
}

int main(void) {
    RUN(storage_crash_leaves_the_last_or_the_new_commit);
    RUN(legacy_delta_survives_a_crash_while_it_is_converted);
    RUN(quick_save_crash_leaves_disks_and_state_of_one_moment);
    sandbox_remove();
    return 0;
}
