// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// checkpoint_machine.c
// Implementation of per-machine checkpoint directory bookkeeping.

#include "checkpoint_machine.h"

#include "build_id.h"
#include "checkpoint.h"
#include "common.h"
#include "host_file.h"
#include "image.h"
#include "image_class.h"
#include "image_internal.h"
#include "log.h"
#include "machine_profile.h" // machine_object
#include "media.h"
#include "memory.h"
#include "out.h"
#include "platform.h"
#include "scheduler.h"
#include "status.h"
#include "system_internal.h"
#include "vbuf.h"
#include "event/event.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// One class for the whole checkpoint path, so `log.set class=checkpoint
// level=2` turns all of it up (it once logged under three names).
LOG_USE_CLASS(checkpoint);

static char *s_machine_id = NULL;
static char *s_machine_created = NULL;
static char *s_machine_dir = NULL;
static char *s_machine_root = NULL; // defaults to "/opfs/checkpoints"

static const char *machine_root(void) {
    return s_machine_root ? s_machine_root : "/opfs/checkpoints";
}

int checkpoint_machine_set_root(const char *root) {
    // Once the identity is set, its directory exists and writable images may
    // already keep their deltas in it: moving the root then would split the
    // machine's state between two trees.  Set the root first.
    if (s_machine_id) {
        LOG(1, "checkpoint_machine_set_root: refused, the machine directory %s is in use", s_machine_dir);
        return -EEXIST;
    }
    free(s_machine_root);
    s_machine_root = root ? gs_strdup(root) : NULL;
    return 0;
}

// Undo a partial checkpoint_machine_set so a retry is possible, putting
// back the directory that was in place before it (a verbatim
// checkpoint_machine_set_dir, or none).
static void checkpoint_machine_forget_identity(char *prev_dir) {
    free(s_machine_id);
    free(s_machine_created);
    free(s_machine_dir);
    s_machine_id = NULL;
    s_machine_created = NULL;
    s_machine_dir = prev_dir;
}

int checkpoint_machine_set(const char *machine_id, const char *created) {
    if (!machine_id || !*machine_id || !created || !*created)
        return -EINVAL;
    if (s_machine_id) {
        // Already set — second call is a programming error.  Tolerate
        // exact-match repeat (idempotent for tests that re-init).
        if (strcmp(s_machine_id, machine_id) == 0 && strcmp(s_machine_created, created) == 0)
            return 0;
        LOG(1, "checkpoint_machine_set: refusing to rotate id mid-process (had %s-%s, asked %s-%s)", s_machine_id,
            s_machine_created, machine_id, created);
        return -EINVAL;
    }
    // Every failure below rolls the identity back.
    //
    // It used to assign the globals FIRST and then return -1 from four later
    // points with them populated and s_machine_dir unset -- after which the
    // "at most once per process" guard above rejected every subsequent call.
    // So a transient OPFS mkdir failure left the process with no machine
    // directory and no way to establish one: quick checkpoints and image
    // deltas disabled for the session, behind a single level-1 log line, and
    // the documented recovery is a page reload.
    //
    // A directory set verbatim (checkpoint_machine_set_dir, headless
    // --checkpoint-dir) is replaced by the identity's own; it was overwritten
    // without being freed.  Keep it until the new one exists.
    char *prev_dir = s_machine_dir;
    s_machine_dir = NULL;
    s_machine_id = gs_strdup(machine_id);
    s_machine_created = gs_strdup(created);
    if (!s_machine_id || !s_machine_created) {
        checkpoint_machine_forget_identity(prev_dir);
        return -ENOMEM;
    }
    // Ensure parent + machine dir exist.
    if (mkdir_p(machine_root()) != 0) {
        LOG(0, "checkpoint_machine_set: cannot create root %s", machine_root());
        checkpoint_machine_forget_identity(prev_dir);
        return -EINVAL;
    }
    s_machine_dir = str_printf("%s/%s-%s", machine_root(), machine_id, created);
    if (!s_machine_dir) {
        checkpoint_machine_forget_identity(prev_dir);
        return -ENOMEM;
    }
    if (mkdir_p(s_machine_dir) != 0) {
        LOG(0, "checkpoint_machine_set: cannot create machine dir %s", s_machine_dir);
        checkpoint_machine_forget_identity(prev_dir);
        return -EINVAL;
    }
    free(prev_dir);
    return 0;
}

const char *checkpoint_machine_dir(void) {
    return s_machine_dir;
}

int checkpoint_machine_set_dir(const char *dir) {
    if (!dir || !*dir)
        return -EINVAL;
    // Installed only once it exists: on failure the previous directory stays
    // in force, rather than a name that does not exist.
    char *nd = gs_strdup(dir);
    if (!nd || mkdir_p(nd) != 0) {
        free(nd);
        return -ENOMEM;
    }
    free(s_machine_dir);
    s_machine_dir = nd;
    return 0;
}

// `s` as a quoted JSON string (NULL as ""); an allocation failure marks `b`.
static void put_json_string(vbuf_t *b, const char *s) {
    char *esc = json_escape_dup(s ? s : "");
    if (!esc) {
        b->oom = true;
        return;
    }
    vbuf_appendf(b, "\"%s\"", esc);
    free(esc);
}

// The manifest's image list, one image a bay holds at a time.
typedef struct {
    vbuf_t *b;
    int index;
} manifest_images_t;

static void manifest_image(struct object *node, image_t *img, void *ud) {
    (void)node;
    manifest_images_t *m = ud;
    vbuf_appendf(m->b, "%s\n    { \"index\": %d, \"base_path\": ", m->index ? "," : "", m->index);
    put_json_string(m->b, img->filename ? img->filename : "");
    vbuf_appendf(m->b, ", \"size\": %llu, \"instance_path\": ", (unsigned long long)img->raw_size);
    put_json_string(m->b, (img->writable && img->instance_path) ? img->instance_path : "");
    vbuf_append_str(m->b, " }");
    m->index++;
}

int checkpoint_machine_write_manifest(const config_t *cfg) {
    if (!s_machine_dir)
        return -EINVAL;
    // A shallow, stable schema, built in one buffer: the machine's identity
    // and build, its model, and the images its bays hold.  An allocation
    // that fails anywhere marks the buffer (vbuf_t.oom), and then no
    // manifest is written rather than a truncated one.
    const char *model_id = "";
    uint32_t ram_bytes = 0;
    if (cfg && cfg->machine && cfg->machine->id) {
        model_id = cfg->machine->id;
        ram_bytes = memory_ram_size(cfg->memory_map);
    }
    vbuf_t b = {0};
    vbuf_append_str(&b, "{\n  \"schema\": 1,\n  \"machine_id\": ");
    put_json_string(&b, s_machine_id);
    vbuf_append_str(&b, ",\n  \"created\": ");
    put_json_string(&b, s_machine_created);
    vbuf_append_str(&b, ",\n  \"build\": { \"id\": ");
    put_json_string(&b, build_id_get());
    vbuf_append_str(&b, " },\n  \"machine\": { \"model\": ");
    put_json_string(&b, model_id);
    vbuf_appendf(&b, ", \"ram_bytes\": %u },\n  \"images\": [", ram_bytes);
    manifest_images_t m = {.b = &b};
    if (cfg)
        image_nodes_each(machine_object(), manifest_image, &m);
    vbuf_appendf(&b, "%s]\n}\n", m.index ? "\n  " : "");
    char *path = str_printf("%s/manifest.json", s_machine_dir);
    char *body = b.oom ? NULL : vbuf_take(&b);
    vbuf_free(&b);
    if (!path || !body) {
        free(path);
        free(body);
        return -ENOMEM;
    }

    int rc = file_write_atomic(path, body, strlen(body));
    free(body);
    free(path);
    if (rc != 0)
        LOG(0, "checkpoint_machine: failed to write manifest");
    return rc;
}

// === The machine's checkpoints in its directory ==============================
//
// The quick checkpoint (state.checkpoint) and its policy, clearing the
// directory, finding a valid checkpoint: file work in the machine's
// checkpoint directory, the same on every platform.  The platform keeps the
// triggers (the page going hidden, the auto-checkpoint tick).

#define QUICK_CHECKPOINT_PATH_MAX        512
#define QUICK_CHECKPOINT_MIN_INTERVAL_MS 750.0

static void system_quick_checkpoint_written(bool ok, double ms, const char *error);

static double s_last_quick_checkpoint_ms = 0.0;
static bool s_quick_verbose = false;
static bool s_quick_write_reported = false; // the write callback reported a failure itself
static char s_quick_final_path[QUICK_CHECKPOINT_PATH_MAX];

// Build "<machine_dir>/state.checkpoint" into out_path.  STATUS_E_NOENT
// when no machine dir is set, STATUS_E_RANGE when the path does not fit.
static status_t build_state_checkpoint_path(char *out_path, size_t out_len) {
    const char *dir = checkpoint_machine_dir();
    if (!dir)
        return STATUS_E_NOENT;
    int written = snprintf(out_path, out_len, "%s/state.checkpoint", dir);
    return (written > 0 && (size_t)written < out_len) ? STATUS_OK : STATUS_E_RANGE;
}

// The path of the machine's current valid quick checkpoint, in a static
// buffer, or NULL when there is none (or it is from another build).
const char *find_valid_checkpoint_path(void) {
    static char path_buf[QUICK_CHECKPOINT_PATH_MAX];
    if (build_state_checkpoint_path(path_buf, sizeof(path_buf)) != STATUS_OK)
        return NULL;
    struct stat st;
    if (stat(path_buf, &st) != 0)
        return NULL;
    // Reject checkpoints from a different build (incompatible state layout)
    if (!checkpoint_validate_build_id(path_buf))
        return NULL;
    return path_buf;
}

// Say that a quick checkpoint (an autosave) was not written: without it the
// page never learns, and a reload resumes an older state.  `error` is the
// reason in words.
static void quick_checkpoint_failed_event(const char *error) {
    char esc[256];
    if (json_escape(error ? error : "", esc, sizeof esc) < 0)
        snprintf(esc, sizeof esc, "the checkpoint could not be written");
    event_emitf(GS_EVENT_NOTIFY, "{\"event\":\"checkpoint_failed\",\"error\":\"%s\"}", esc);
}

// A quick checkpoint's failure in words.
static const char *quick_checkpoint_status_text(status_t rc) {
    switch (rc) {
    case STATUS_E_NOMEM:
        return "out of memory";
    case STATUS_E_IO:
        return "the file could not be written";
    default:
        return "the state could not be saved";
    }
}

status_t system_quick_checkpoint(const char *reason, bool verbose, bool rate_limit) {
    // No machine configured → nothing to save, like the idle and
    // no-directory cases below (a hidden tab before any boot lands here).
    scheduler_t *sched = system_scheduler();
    if (!sched) {
        if (verbose)
            out_printf("[checkpoint] no machine, nothing to save\n");
        return STATUS_OK;
    }

    // Skip checkpointing when the emulator is idle — nothing meaningful to save
    if (!scheduler_is_running(sched) && cpu_instr_count() == 0)
        return STATUS_OK;

    // No machine identity yet → nothing to save under.
    if (!checkpoint_machine_dir()) {
        if (verbose)
            out_printf("[checkpoint] no machine directory set, skipping quick checkpoint\n");
        return STATUS_OK;
    }

    double now = host_time_ms();
    if (rate_limit && s_last_quick_checkpoint_ms > 0.0) {
        double delta = now - s_last_quick_checkpoint_ms;
        if (delta >= 0.0 && delta < QUICK_CHECKPOINT_MIN_INTERVAL_MS)
            return STATUS_OK;
    }

    char final_path[QUICK_CHECKPOINT_PATH_MAX];
    char tmp_path[QUICK_CHECKPOINT_PATH_MAX];
    status_t rc = build_state_checkpoint_path(final_path, sizeof(final_path));
    if (rc != STATUS_OK)
        return rc;
    int wn = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", final_path);
    if (wn <= 0 || (size_t)wn >= sizeof(tmp_path))
        return STATUS_E_RANGE;

    // Settle the sprint counters so the checkpoint captures an exact
    // instruction count.  Not a stop: the machine's run state is saved as
    // it is, and no mode ends (the run-state event would otherwise report
    // a pause the user never asked for).
    cpu_reschedule(sched);

    // The previous save's write is still in flight on the I/O worker: the
    // buffer is its, and a save now would have nothing to save into.  Skip
    // (the rate limit already says "not yet").
    if (checkpoint_quick_in_flight())
        return STATUS_OK;

    // Serialise here (the guest state is this thread's); the write and the
    // rename over final_path run on the I/O worker, which reports through
    // system_quick_checkpoint_written -- or, without a worker, inline and
    // before system_checkpoint returns.
    s_quick_verbose = verbose;
    s_quick_write_reported = false;
    snprintf(s_quick_final_path, sizeof s_quick_final_path, "%s", final_path);
    rc = system_checkpoint_publish(tmp_path, final_path, system_quick_checkpoint_written);
    if (rc != STATUS_OK && s_quick_write_reported) {
        // The inline publish failed and its callback has already said so
        // (system_quick_checkpoint_written): report it once.
        unlink(tmp_path);
        return rc;
    }
    if (rc != STATUS_OK) {
        LOG_ALERT("checkpoint (%s) failed: %s (status %d, %s)", reason ? reason : "background",
                  quick_checkpoint_status_text(rc), rc, tmp_path);
        unlink(tmp_path);
        if (verbose)
            out_printf("[checkpoint] quick checkpoint failed (%s)\n", reason ? reason : "background");
        else
            // An autosave (an explicit snapshot answers its caller instead).
            quick_checkpoint_failed_event(quick_checkpoint_status_text(rc));
        return rc;
    }
    s_last_quick_checkpoint_ms = now;
    return STATUS_OK;
}

// Whether the last quick checkpoint's publish failed (the write runs after
// system_quick_checkpoint returned; system_background_checkpoint answers
// with it).
static bool s_quick_publish_failed = false;

// The quick save's publish ended (emulator thread; checkpoint_set_publish's
// callback): the checkpoint_saved event goes out here.
static void system_quick_checkpoint_written(bool ok, double ms, const char *error) {
    s_quick_publish_failed = !ok;
    if (ok) {
        event_emitf(GS_EVENT_NOTIFY, "{\"event\":\"checkpoint_saved\",\"elapsed_ms\":%.2f}", ms);
        if (s_quick_verbose)
            out_printf("Checkpoint saved to %s (%.2f ms)\n", s_quick_final_path, ms);
    } else {
        s_quick_write_reported = true;
        LOG_ALERT("checkpoint write failed: %s (%s)", error ? error : "?", s_quick_final_path);
        out_printf("[checkpoint] quick checkpoint write failed: %s\n", error ? error : "?");
        // The write runs after the caller had its answer: say it, always.
        quick_checkpoint_failed_event(error ? error : "the file could not be written");
    }
}

int system_background_checkpoint(const char *reason) {
    // A snapshot promises a complete file when it returns: let a publish in
    // flight land first, save, and wait for this one's publish too.
    checkpoint_quick_wait();
    s_quick_publish_failed = false;
    status_t rc = system_quick_checkpoint(reason ? reason : "manual", true, false);
    checkpoint_quick_wait();
    // The file is complete only if its publish worked too: a write that
    // failed on the I/O worker is no snapshot.
    return rc == STATUS_OK && !s_quick_publish_failed ? 0 : -1;
}

// Clear checkpoint files inside the current machine directory: drops
// state.checkpoint, any leftover *.tmp, and (defensive) any legacy
// sequence-numbered *.checkpoint / *.pending / *.complete files, plus the
// image deltas and journals of the discarded state: a delta the checkpoint
// no longer refers to can never be reached again, and each session left
// one behind, a disk-sized file the browser's site data hid (#149).  The
// machine directory itself is left in place.
static int clear_checkpoint_files(void) {
    const char *dir_path = checkpoint_machine_dir();
    if (!dir_path)
        return 0;
    DIR *dir = opendir(dir_path);
    if (!dir)
        return 0;
    struct dirent *entry;
    int removed = 0;
    char path[QUICK_CHECKPOINT_PATH_MAX];
    while ((entry = readdir(dir)) != NULL) {
        const char *name = entry->d_name;
        if (!name || name[0] == '.')
            continue;
        bool match = false;
        if (strcmp(name, "state.checkpoint") == 0)
            match = true;
        else if (path_has_suffix(name, ".tmp"))
            match = true;
        else if (path_has_suffix(name, ".checkpoint"))
            match = true; // legacy
        else if (strstr(name, ".complete") || strstr(name, ".pending"))
            match = true; // legacy
        else if (path_has_suffix(name, ".delta") || path_has_suffix(name, ".journal"))
            match = true; // an image delta or journal, unless still open below
        if (match) {
            // A path cut short names some other file: never unlink that
            if (!path_join(path, sizeof(path), dir_path, name))
                continue;
            if (media_file_in_use(path))
                continue;
            if (unlink(path) == 0)
                removed++;
        }
    }
    closedir(dir);
    return removed;
}

int system_checkpoint_clear(void) {
    int removed = clear_checkpoint_files();
    out_printf("Cleared %d checkpoint file(s)\n", removed);
    return 0;
}

int system_register_machine(const char *machine_id, const char *created) {
    if (!machine_id || !created)
        return -EINVAL;
    int rc = checkpoint_machine_set(machine_id, created);
    if (rc != 0)
        out_printf("register_machine: failed to set %s-%s\n", machine_id, created);
    return rc;
}

// True when a valid background checkpoint exists to load.
bool system_checkpoint_probe(void) {
    return find_valid_checkpoint_path() != NULL;
}
