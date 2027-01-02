// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// Unit tests for argument-value completion (src/core/shell/cmd_complete.c).
//
// Filesystem candidates are offered for a string argument declared VFLAG_PATH,
// and only for one: an argument merely NAMED `path` (an object path, say)
// gets none.  The VFS is a stub directory holding `disk.img` and `roms/`.

#include "alias.h"
#include "cmd_complete.h"
#include "commands.h"
#include "object.h"
#include "test_assert.h"
#include "value.h"
#include "vfs.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// === Stubs =====================================================================

struct vfs_dir {
    int pos;
};
static struct vfs_dir g_dir;
static int g_opendir_calls;
// When nonzero the stub directory instead lists g_big_n entries, each name
// twice ("e0", "e0", "e1", "e1", ...), to exercise dedup and the bound.
static int g_big_n;

static int stub_readdir(vfs_dir_t *d, vfs_dirent_t *out) {
    static const char *const names[] = {"disk.img", "roms"};
    if (g_big_n) {
        if (d->pos >= 2 * g_big_n)
            return 0;
        memset(out, 0, sizeof(*out));
        snprintf(out->name, sizeof(out->name), "e%d", d->pos / 2); // every name twice
        out->has_stat = true;
        out->st.mode = VFS_MODE_FILE;
        d->pos++;
        return 1;
    }
    if (d->pos >= 2)
        return 0;
    memset(out, 0, sizeof(*out));
    snprintf(out->name, sizeof(out->name), "%s", names[d->pos]);
    out->has_stat = true;
    out->st.mode = d->pos == 1 ? VFS_MODE_DIR : VFS_MODE_FILE;
    d->pos++;
    return 1;
}
static void stub_closedir(vfs_dir_t *d) {
    (void)d;
}
static const vfs_backend_t g_backend = {.scheme = "stub", .readdir = stub_readdir, .closedir = stub_closedir};

int vfs_opendir(const char *path, vfs_dir_t **out, const vfs_backend_t **be) {
    (void)path;
    g_opendir_calls++;
    g_dir.pos = 0;
    *out = &g_dir;
    *be = &g_backend;
    return 0;
}
int vfs_stat(const char *path, vfs_stat_t *out) {
    (void)path;
    (void)out;
    return -1;
}

// === Toy tree ===================================================================

static value_t method_none(struct object *self, const member_t *m, int argc, const value_t *argv) {
    (void)self;
    (void)m;
    (void)argc;
    (void)argv;
    return val_none();
}

static const arg_decl_t load_args[] = {
    {.name = "image", .kind = VK_STRING, .presentation_flags = VFLAG_PATH, .doc = "Image file"},
};
static const arg_decl_t resolve_args[] = {
    {.name = "path", .kind = VK_STRING, .doc = "Object path"},
};
static const arg_decl_t copy_args[] = {
    {.name = "src", .kind = VK_STRING, .presentation_flags = VFLAG_PATH,     .doc = "Source"},
    {.name = "dst", .kind = VK_STRING, .validation_flags = OBJ_ARG_OPTIONAL, .doc = "Label" },
};
static const member_t tool_members[] = {
    {.kind = MK_METHOD,
     .name = "load",
     .doc = "Load",
     .method = {.args = load_args, .nargs = 1, .result = VK_NONE, .fn = method_none}   },
    {.kind = MK_METHOD,
     .name = "resolve",
     .doc = "Resolve",
     .method = {.args = resolve_args, .nargs = 1, .result = VK_NONE, .fn = method_none}},
    {.kind = MK_METHOD,
     .name = "copy",
     .doc = "Copy",
     .method = {.args = copy_args, .nargs = 2, .result = VK_NONE, .fn = method_none}   },
};
static const class_desc_t tool_class = {.name = "tool", .members = tool_members, .n_members = 3};

// A collection container with two entries: `dev[0]`, `dev[1]`
static const class_desc_t unit_class = {.name = "unit", .members = NULL, .n_members = 0};
static struct object *g_units[2];
static struct object *unit_get(struct object *self, int i) {
    (void)self;
    return (i >= 0 && i < 2) ? g_units[i] : NULL;
}
static int unit_next(struct object *self, int prev) {
    (void)self;
    return prev + 1 < 2 ? prev + 1 : -1;
}
static const collection_desc_t unit_entries = {
    .name = "units",
    .doc = "Units",
    .entries_doc = "A unit",
    .entry = &unit_class,
    .by_index = {.get = unit_get, .next = unit_next}
};

static void build_tree(void) {
    object_root_reset();
    object_attach(object_root(), object_new(&tool_class, NULL, "tool"));
    for (int i = 0; i < 2; i++)
        g_units[i] = object_new(&unit_class, NULL, NULL);
    object_attach(object_root(), object_collection_new(&unit_entries, NULL, "dev"));
}

static struct completion g_out;

static void complete(const char *line) {
    completion_free(&g_out);
    g_opendir_calls = 0;
    shell_complete(line, (int)strlen(line), &g_out);
}

static bool has(const char *item) {
    for (int i = 0; i < g_out.count; i++)
        if (strcmp(g_out.items[i], item) == 0)
            return true;
    return false;
}

// === Tests =====================================================================

TEST(test_val_path_argument_gets_files) {
    build_tree();
    complete("tool.load ");
    ASSERT_TRUE(g_opendir_calls == 1);
    ASSERT_TRUE(has("disk.img"));
    ASSERT_TRUE(has("roms/"));
    ASSERT_EQ_INT(COMP_KIND_VALUE, g_out.kinds[0]);
}

TEST(test_argument_named_path_without_flag_gets_none) {
    build_tree();
    complete("tool.resolve ");
    ASSERT_TRUE(g_opendir_calls == 0);
    ASSERT_TRUE(!has("disk.img"));
}

TEST(test_flag_not_name_decides_per_slot) {
    build_tree();
    complete("tool.copy d");
    ASSERT_TRUE(g_opendir_calls == 1);
    ASSERT_TRUE(has("disk.img"));
    // `dst` would have matched the old name heuristic; it is not VFLAG_PATH.
    complete("tool.copy disk.img ");
    ASSERT_TRUE(g_opendir_calls == 0);
    ASSERT_TRUE(!has("disk.img"));
}

TEST(test_command_word_completes_and_takes_its_methods_arguments) {
    build_tree();
    shell_command_clear_user();
    char err[200];
    ASSERT_TRUE(shell_command_define("ld", "tool.load", err, sizeof(err)) == 0);
    // A command is a word at the start of a line, with its method's doc.
    complete("l");
    ASSERT_TRUE(has("ld"));
    // Its arguments are the method's: `image` is VFLAG_PATH.
    complete("ld ");
    ASSERT_TRUE(g_opendir_calls == 1);
    ASSERT_TRUE(has("disk.img"));
    ASSERT_TRUE(g_out.has_context && strcmp(g_out.ctx_method, "tool.load") == 0);
    // A target that is not a method, or a root path as the name, is refused.
    ASSERT_TRUE(shell_command_define("tl", "tool", err, sizeof(err)) < 0);
    ASSERT_TRUE(shell_command_define("tool", "tool.load", err, sizeof(err)) < 0);
    shell_command_clear_user();
}

// Positions in a command line (this suite links without the script engine,
// which classifies Lua lines; shell-terminal covers those).
TEST(test_command_line_positions) {
    build_tree();
    complete("to");
    ASSERT_TRUE(has("tool."));
    ASSERT_EQ_INT(0, g_out.start);
    // `;` does not end a statement: the word after it is still an argument
    // of tool.load, which takes one.
    complete("tool.load a; to");
    ASSERT_TRUE(!has("tool."));
    complete("tool.load a;to");
    ASSERT_TRUE(!has("tool."));
    // A `name=` word does not count as a positional: the next word is `src`.
    complete("tool.copy dst=x ");
    ASSERT_TRUE(has("disk.img"));
    ASSERT_EQ_INT(0, g_out.ctx_arg_index);
    // Nothing inside a string or a comment.
    complete("tool.load \"d");
    ASSERT_EQ_INT(0, g_out.count);
    complete("tool.load x # to");
    ASSERT_EQ_INT(0, g_out.count);
    complete("tool.load x -- to");
    ASSERT_EQ_INT(0, g_out.count);
    // A `#` inside a word is not a comment.
    complete("tool.load a#b ");
    ASSERT_TRUE(!has("tool."));
}

// A call written with parentheses: the argument the cursor is in, by its
// commas; those of a nested call or a string are not this call's.
TEST(test_call_arguments_have_a_context) {
    build_tree();
    complete("tool.copy(");
    ASSERT_TRUE(g_out.has_context && strcmp(g_out.ctx_method, "tool.copy") == 0);
    ASSERT_EQ_INT(0, g_out.ctx_arg_index);
    complete("tool.copy(\"a,b\", ");
    ASSERT_TRUE(g_out.has_context);
    ASSERT_EQ_INT(1, g_out.ctx_arg_index);
    complete("tool.copy(f(1, 2), \"");
    ASSERT_EQ_INT(1, g_out.ctx_arg_index);
    complete("tool.copy({src=");
    ASSERT_TRUE(g_out.has_context);
    ASSERT_EQ_INT(-1, g_out.ctx_arg_index);
    complete("tool.copy(1, 2)");
    ASSERT_TRUE(!g_out.has_context);
}

// Binding names resolve case-sensitively, so completion matches them the
// same way: `$P<Tab>` must not offer `$pc`, which would not resolve.
TEST(test_binding_completion_is_case_sensitive) {
    build_tree();
    char err[128];
    ASSERT_EQ_INT(0, alias_add_user("pcx", "tool", err, sizeof(err)));
    complete("tool.load $pc");
    ASSERT_TRUE(has("$pcx"));
    complete("tool.load $PC");
    ASSERT_TRUE(!has("$pcx"));
    alias_remove_user("pcx", err, sizeof(err));
    object_root_reset();
}

// qsort comparator over candidate strings.
static int cmp_str(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

// True when no candidate string appears twice in g_out.
static bool all_distinct(void) {
    const char **copy = malloc((size_t)g_out.count * sizeof(*copy));
    if (!copy)
        return false;
    memcpy(copy, g_out.items, (size_t)g_out.count * sizeof(*copy));
    qsort(copy, (size_t)g_out.count, sizeof(*copy), cmp_str);
    bool ok = true;
    for (int i = 1; i < g_out.count && ok; i++)
        ok = strcmp(copy[i - 1], copy[i]) != 0; // sorted: a duplicate is adjacent
    free(copy);
    return ok;
}

// Every repeated candidate is dropped, whatever the set's size, and the
// sanity bound cuts a huge set at CMD_MAX_COMPLETIONS with `truncated`.
TEST(test_dedup_and_bound_on_large_sets) {
    build_tree();
    g_big_n = 3000; // under the bound once deduplicated
    complete("tool.load ");
    ASSERT_EQ_INT(3001, g_out.count); // the entries plus the `image=` name
    ASSERT_TRUE(!g_out.truncated);
    ASSERT_TRUE(all_distinct());
    ASSERT_TRUE(has("e0") && has("e2999"));
    g_big_n = CMD_MAX_COMPLETIONS + 500; // over it
    complete("tool.load ");
    ASSERT_EQ_INT(CMD_MAX_COMPLETIONS, g_out.count);
    ASSERT_TRUE(g_out.truncated);
    ASSERT_TRUE(all_distinct());
    // The prefix filter still applies before dedup.
    g_big_n = 3000;
    complete("tool.load e299");
    ASSERT_EQ_INT(11, g_out.count); // e299, e2990..e2999
    ASSERT_TRUE(all_distinct());
    g_big_n = 0;
    completion_free(&g_out);
}

// A collection offers its entries as `dev[N]`, the canonical spelling, after
// `dev.` and inside an open `dev[`
TEST(test_collection_entries_complete_as_brackets) {
    build_tree();
    complete("dev.");
    ASSERT_TRUE(has("dev[0]") && has("dev[1]"));
    complete("dev[");
    ASSERT_TRUE(has("dev[0]") && has("dev[1]"));
    complete("dev[1");
    ASSERT_TRUE(has("dev[1]") && !has("dev[0]"));
    object_root_reset();
}

// A VFLAG_PATH argument given by name completes like a positional one
TEST(test_named_path_argument_completes) {
    build_tree();
    complete("tool.load image=");
    ASSERT_TRUE(has("disk.img"));
    // Case-sensitive file names: `D` does not offer `disk.img`
    complete("tool.load D");
    ASSERT_TRUE(!has("disk.img"));
    object_root_reset();
}

int main(void) {
    RUN(test_command_line_positions);
    RUN(test_call_arguments_have_a_context);
    RUN(test_val_path_argument_gets_files);
    RUN(test_argument_named_path_without_flag_gets_none);
    RUN(test_flag_not_name_decides_per_slot);
    RUN(test_command_word_completes_and_takes_its_methods_arguments);
    RUN(test_binding_completion_is_case_sensitive);
    RUN(test_dedup_and_bound_on_large_sets);
    RUN(test_collection_entries_complete_as_brackets);
    RUN(test_named_path_argument_completes);
    return 0;
}
