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

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// One category for the whole checkpoint path.  This file used "checkpoint"
// while checkpoint.c uses "ckpt" and system.c reached for "ckpt" inline, so
// `log.set checkpoint 2` turned up a third of the subsystem and the other
// two thirds stayed silent.
LOG_USE_CATEGORY_NAME("ckpt")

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
        LOG(1, "checkpoint_machine_set: cannot create root %s", machine_root());
        checkpoint_machine_forget_identity(prev_dir);
        return -1;
    }
    g_machine_dir = str_printf("%s/%s-%s", machine_root(), machine_id, created);
    if (!g_machine_dir) {
        checkpoint_machine_forget_identity(prev_dir);
        return -1;
    }
    if (mkdir_p(g_machine_dir) != 0) {
        LOG(1, "checkpoint_machine_set: cannot create machine dir %s", g_machine_dir);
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
    free(g_machine_dir);
    g_machine_dir = gs_strdup(dir);
    if (!g_machine_dir)
        return -1;
    return mkdir_p(g_machine_dir);
}

// The manifest's image list, one image a bay holds at a time.
typedef struct {
    char *buf; // NULL once an append failed
    bool first;
    int index;
} manifest_images_t;

static void manifest_image(struct object *node, image_t *img, void *ud) {
    (void)node;
    manifest_images_t *m = ud;
    if (!m->buf)
        return;
    char *base_esc = json_escape_dup(img->filename ? img->filename : "");
    char *inst_esc = json_escape_dup((img->writable && img->instance_path) ? img->instance_path : "");
    char *grown = NULL;
    if (base_esc && inst_esc)
        grown =
            str_printf("%s%s\n    { \"index\": %d, \"base_path\": \"%s\", \"size\": %llu, \"instance_path\": \"%s\" }",
                       m->buf, m->first ? "" : ",", m->index, base_esc, (unsigned long long)img->raw_size, inst_esc);
    free(base_esc);
    free(inst_esc);
    free(m->buf);
    m->buf = grown;
    m->first = false;
    m->index++;
}

int checkpoint_machine_write_manifest(const config_t *cfg) {
    if (!g_machine_dir)
        return -1;
    // Defer to a JSON build inline.  Keep the schema shallow and stable.
    char *path = str_printf("%s/manifest.json", g_machine_dir);
    if (!path)
        return -1;

    // Compose a manifest reflecting the build + currently-attached images.
    // We avoid pulling JSON dependencies; the schema is small enough to write
    // by hand.
    char *body = NULL;
    char *id_esc = json_escape_dup(g_machine_id);
    char *created_esc = json_escape_dup(g_machine_created);
    char *build_esc = json_escape_dup(build_id_get());
    if (!id_esc || !created_esc || !build_esc) {
        free(id_esc);
        free(created_esc);
        free(build_esc);
        free(path);
        return -1;
    }
    char *prefix = str_printf(
        "{\n  \"schema\": 1,\n  \"machine_id\": \"%s\",\n  \"created\": \"%s\",\n  \"build\": { \"id\": \"%s\" },\n",
        id_esc, created_esc, build_esc);
    free(id_esc);
    free(created_esc);
    free(build_esc);
    if (!prefix) {
        free(path);
        return -1;
    }

    const char *model_id = "";
    uint32_t ram_bytes = 0;
    if (cfg && cfg->machine && cfg->machine->id) {
        model_id = cfg->machine->id;
        ram_bytes = memory_ram_size(cfg->memory_map);
    }
    char *model_esc = json_escape_dup(model_id);
    if (!model_esc) {
        free(prefix);
        free(path);
        return -1;
    }
    char *machine = str_printf("  \"machine\": { \"model\": \"%s\", \"ram_bytes\": %u },\n", model_esc, ram_bytes);
    free(model_esc);
    if (!machine) {
        free(prefix);
        free(path);
        return -1;
    }

    // Image list, built by appending: the images the machine's bays hold, so
    // the copying costs nothing, and there is no capacity arithmetic to get
    // wrong -- the hand-grown buffer this replaces overran on a failed
    // realloc.  A failure writes no manifest rather than a truncated one.
    manifest_images_t m = {.buf = gs_strdup("  \"images\": ["), .first = true};
    if (cfg)
        image_nodes_each(machine_object(), manifest_image, &m);
    char *img_buf = m.buf;
    if (img_buf) {
        char *closed = str_printf("%s%s]\n", img_buf, m.first ? "" : "\n  ");
        free(img_buf);
        img_buf = closed;
    }
    if (!img_buf) {
        free(prefix);
        free(machine);
        free(path);
        return -1;
    }

    body = str_printf("%s%s%s}\n", prefix, machine, img_buf);
    free(prefix);
    free(machine);
    free(img_buf);
    if (!body) {
        free(path);
        return -1;
    }

    int rc = file_write_atomic(path, body, strlen(body));
    free(body);
    free(path);
    if (rc != 0)
        LOG(1, "checkpoint_machine: failed to write manifest");
    return rc;
}
