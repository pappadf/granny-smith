// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// checkpoint_machine.c
// Implementation of per-machine checkpoint directory bookkeeping.

#include "checkpoint_machine.h"

#include "build_id.h"
#include "common.h"
#include "image.h"
#include "image_class.h"
#include "image_internal.h"
#include "log.h"
#include "machine_profile.h" // machine_object
#include "memory.h"
#include "storage_util.h"
#include "system_internal.h"
#include "vbuf.h"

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

static char *g_machine_id = NULL;
static char *g_machine_created = NULL;
static char *g_machine_dir = NULL;
static char *g_machine_root = NULL; // defaults to "/opfs/checkpoints"

static const char *machine_root(void) {
    return g_machine_root ? g_machine_root : "/opfs/checkpoints";
}

int checkpoint_machine_set_root(const char *root) {
    // Once the identity is set, its directory exists and writable images may
    // already keep their deltas in it: moving the root then would split the
    // machine's state between two trees.  Set the root first.
    if (g_machine_id) {
        LOG(1, "checkpoint_machine_set_root: refused, the machine directory %s is in use", g_machine_dir);
        return -1;
    }
    free(g_machine_root);
    g_machine_root = root ? gs_strdup(root) : NULL;
    return 0;
}

// Undo a partial checkpoint_machine_set so a retry is possible, putting
// back the directory that was in place before it (a verbatim
// checkpoint_machine_set_dir, or none).
static void checkpoint_machine_forget_identity(char *prev_dir) {
    free(g_machine_id);
    free(g_machine_created);
    free(g_machine_dir);
    g_machine_id = NULL;
    g_machine_created = NULL;
    g_machine_dir = prev_dir;
}

int checkpoint_machine_set(const char *machine_id, const char *created) {
    if (!machine_id || !*machine_id || !created || !*created)
        return -1;
    if (g_machine_id) {
        // Already set — second call is a programming error.  Tolerate
        // exact-match repeat (idempotent for tests that re-init).
        if (strcmp(g_machine_id, machine_id) == 0 && strcmp(g_machine_created, created) == 0)
            return 0;
        LOG(1, "checkpoint_machine_set: refusing to rotate id mid-process (had %s-%s, asked %s-%s)", g_machine_id,
            g_machine_created, machine_id, created);
        return -1;
    }
    // Every failure below rolls the identity back.
    //
    // It used to assign the globals FIRST and then return -1 from four later
    // points with them populated and g_machine_dir unset -- after which the
    // "at most once per process" guard above rejected every subsequent call.
    // So a transient OPFS mkdir failure left the process with no machine
    // directory and no way to establish one: quick checkpoints and image
    // deltas disabled for the session, behind a single level-1 log line, and
    // the documented recovery is a page reload.
    //
    // A directory set verbatim (checkpoint_machine_set_dir, headless
    // --checkpoint-dir) is replaced by the identity's own; it was overwritten
    // without being freed.  Keep it until the new one exists.
    char *prev_dir = g_machine_dir;
    g_machine_dir = NULL;
    g_machine_id = gs_strdup(machine_id);
    g_machine_created = gs_strdup(created);
    if (!g_machine_id || !g_machine_created) {
        checkpoint_machine_forget_identity(prev_dir);
        return -1;
    }
    // Ensure parent + machine dir exist.
    if (mkdir_p(machine_root()) != 0) {
        LOG(0, "checkpoint_machine_set: cannot create root %s", machine_root());
        checkpoint_machine_forget_identity(prev_dir);
        return -1;
    }
    g_machine_dir = str_printf("%s/%s-%s", machine_root(), machine_id, created);
    if (!g_machine_dir) {
        checkpoint_machine_forget_identity(prev_dir);
        return -1;
    }
    if (mkdir_p(g_machine_dir) != 0) {
        LOG(0, "checkpoint_machine_set: cannot create machine dir %s", g_machine_dir);
        checkpoint_machine_forget_identity(prev_dir);
        return -1;
    }
    free(prev_dir);
    return 0;
}

const char *checkpoint_machine_dir(void) {
    return g_machine_dir;
}

int checkpoint_machine_set_dir(const char *dir) {
    if (!dir || !*dir)
        return -1;
    // Installed only once it exists: on failure the previous directory stays
    // in force, rather than a name that does not exist.
    char *nd = gs_strdup(dir);
    if (!nd || mkdir_p(nd) != 0) {
        free(nd);
        return -1;
    }
    free(g_machine_dir);
    g_machine_dir = nd;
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
    if (!g_machine_dir)
        return -1;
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
    put_json_string(&b, g_machine_id);
    vbuf_append_str(&b, ",\n  \"created\": ");
    put_json_string(&b, g_machine_created);
    vbuf_append_str(&b, ",\n  \"build\": { \"id\": ");
    put_json_string(&b, build_id_get());
    vbuf_append_str(&b, " },\n  \"machine\": { \"model\": ");
    put_json_string(&b, model_id);
    vbuf_appendf(&b, ", \"ram_bytes\": %u },\n  \"images\": [", ram_bytes);
    manifest_images_t m = {.b = &b};
    if (cfg)
        image_nodes_each(machine_object(), manifest_image, &m);
    vbuf_appendf(&b, "%s]\n}\n", m.index ? "\n  " : "");
    char *path = str_printf("%s/manifest.json", g_machine_dir);
    char *body = b.oom ? NULL : vbuf_take(&b);
    vbuf_free(&b);
    if (!path || !body) {
        free(path);
        free(body);
        return -1;
    }

    int rc = file_write_atomic(path, body, strlen(body));
    free(body);
    free(path);
    if (rc != 0)
        LOG(0, "checkpoint_machine: failed to write manifest");
    return rc;
}
