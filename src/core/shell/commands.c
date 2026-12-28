// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// commands.c
// The command table (commands.h): built-in commands, user commands
// (shell.command.add), and the `shell.command` node.

#include "commands.h"

#include "status.h"
#include "value.h"
#include "vbuf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The built-in commands: common shell verbs for the methods behind them.
// A target resolves when its node exists (scheduler, machine and debug only
// while a machine runs).
static const struct {
    const char *name, *target;
} k_builtin[] = {
    {"ls",     "files.ls"              },
    {"cat",    "files.cat"             },
    {"cp",     "files.cp"              },
    {"mv",     "files.mv"              },
    {"rm",     "files.rm"              },
    {"mkdir",  "files.mkdir"           },
    {"cd",     "files.cd"              },
    {"pwd",    "files.pwd"             },
    {"run",    "machine.scheduler.run" },
    {"stop",   "machine.scheduler.stop"},
    {"reset",  "machine.reset"         },
    {"step",   "machine.debug.step"    },
    {"disasm", "machine.debug.disasm"  },
};
#define N_BUILTIN (sizeof(k_builtin) / sizeof(k_builtin[0]))

// User commands, in declaration order.
typedef struct {
    char *name;
    char *target;
} user_cmd_t;

static user_cmd_t *s_user;
static size_t s_user_count, s_user_cap;

// Longest target path, NUL included.
#define TARGET_MAX 256

// What builtin_index returns when no command has the name.
#define CMD_INDEX_NONE (-1)

static int builtin_index(const char *name) {
    for (size_t i = 0; i < N_BUILTIN; i++)
        if (strcmp(k_builtin[i].name, name) == 0)
            return (int)i;
    return CMD_INDEX_NONE;
}

static int user_index(const char *name) {
    for (size_t i = 0; i < s_user_count; i++)
        if (strcmp(s_user[i].name, name) == 0)
            return (int)i;
    return CMD_INDEX_NONE;
}

// The method node `path` names, if it names one.
static bool method_node(const char *path, node_t *out) {
    node_t n = object_resolve(object_root(), path);
    if (!node_valid(n) || !n.member || n.member->kind != MK_METHOD)
        return false;
    if (out)
        *out = n;
    return true;
}

int shell_command_define(const char *name, const char *target, char *err, size_t err_size) {
    if (object_validate_name(name, err, err_size) != STATUS_OK)
        return -EINVAL;
    if (strlen(name) >= SHELL_NAME_MAX) {
        snprintf(err, err_size, "'%s' is longer than %d characters", name, SHELL_NAME_MAX - 1);
        return -EINVAL;
    }
    if (strlen(target) >= TARGET_MAX) {
        snprintf(err, err_size, "the target path is longer than %d characters", TARGET_MAX - 1);
        return -EINVAL;
    }
    if (builtin_index(name) >= 0) {
        snprintf(err, err_size, "'%s' is a built-in command", name);
        return -EINVAL;
    }
    if (node_valid(object_resolve(object_root(), name))) {
        snprintf(err, err_size, "'%s' is already a path at the root", name);
        return -EEXIST;
    }
    node_t n = object_resolve(object_root(), target);
    if (!node_valid(n)) {
        snprintf(err, err_size, "'%s' did not resolve", target);
        return -EINVAL;
    }
    if (!n.member || n.member->kind != MK_METHOD) {
        snprintf(err, err_size, "'%s' is not a method (a command runs a method; use alias for a value)", target);
        return -EINVAL;
    }
    char *nm = strdup(name), *tg = strdup(target);
    if (!nm || !tg) {
        free(nm);
        free(tg);
        snprintf(err, err_size, "out of memory");
        return -ENOMEM;
    }
    int i = user_index(name);
    if (i >= 0) {
        free(s_user[i].name);
        free(s_user[i].target);
        s_user[i] = (user_cmd_t){nm, tg};
        return 0;
    }
    if (s_user_count == s_user_cap) {
        user_cmd_t *grown = (user_cmd_t *)gs_grow(s_user, &s_user_cap, s_user_count + 1, sizeof(*grown), 8);
        if (!grown) {
            free(nm);
            free(tg);
            snprintf(err, err_size, "out of memory");
            return -ENOMEM;
        }
        s_user = grown;
    }
    s_user[s_user_count++] = (user_cmd_t){nm, tg};
    return 0;
}

int shell_command_remove(const char *name, char *err, size_t err_size) {
    if (builtin_index(name) >= 0) {
        snprintf(err, err_size, "'%s' is a built-in command", name);
        return -EINVAL;
    }
    int i = user_index(name);
    if (i < 0) {
        snprintf(err, err_size, "no command '%s'", name);
        return -EINVAL;
    }
    free(s_user[i].name);
    free(s_user[i].target);
    memmove(&s_user[i], &s_user[i + 1], (s_user_count - (size_t)i - 1) * sizeof(*s_user));
    s_user_count--;
    return 0;
}

bool shell_command_lookup(const char *word, node_t *out, char *target, size_t target_size) {
    if (!word || !*word)
        return false;
    char path[TARGET_MAX];
    int b = builtin_index(word);
    if (b >= 0) {
        snprintf(path, sizeof(path), "%s", k_builtin[b].target);
    } else {
        int i = user_index(word);
        if (i >= 0)
            snprintf(path, sizeof(path), "%s", s_user[i].target);
        if (i < 0)
            return false;
    }
    if (!method_node(path, out))
        return false;
    if (target && target_size)
        snprintf(target, target_size, "%s", path);
    return true;
}

shell_head_t shell_word_resolve(const char *word, size_t len, node_t *out, char *target, size_t target_size) {
    if (len == 0 || len >= SHELL_NAME_MAX)
        return SHELL_HEAD_NONE;
    char name[SHELL_NAME_MAX];
    memcpy(name, word, len);
    name[len] = '\0';
    if (shell_command_lookup(name, out, target, target_size))
        return SHELL_HEAD_COMMAND;
    return SHELL_HEAD_NONE;
}

shell_head_t shell_head_resolve(const char *word, size_t len, node_t *out, char *target, size_t target_size) {
    if (len == 0 || len >= SHELL_NAME_MAX)
        return SHELL_HEAD_NONE;
    char name[SHELL_NAME_MAX];
    memcpy(name, word, len);
    name[len] = '\0';
    node_t n = object_resolve(object_root(), name);
    if (node_valid(n)) {
        if (out)
            *out = n;
        return SHELL_HEAD_PATH;
    }
    return shell_word_resolve(name, len, out, target, target_size);
}

void shell_command_each(shell_command_fn fn, void *ud) {
    for (size_t i = 0; i < N_BUILTIN; i++)
        if (!fn(k_builtin[i].name, k_builtin[i].target, true, ud))
            return;
    // Iterate a copy: the callback may add or remove commands.
    size_t n = s_user_count;
    user_cmd_t *copy = n ? (user_cmd_t *)calloc(n, sizeof(*copy)) : NULL;
    for (size_t i = 0; copy && i < n; i++)
        copy[i] = (user_cmd_t){strdup(s_user[i].name), strdup(s_user[i].target)};
    bool go = true;
    for (size_t i = 0; copy && i < n; i++) {
        if (go && copy[i].name && copy[i].target)
            go = fn(copy[i].name, copy[i].target, false, ud);
        free(copy[i].name);
        free(copy[i].target);
    }
    free(copy);
}

void shell_command_clear_user(void) {
    for (size_t i = 0; i < s_user_count; i++) {
        free(s_user[i].name);
        free(s_user[i].target);
    }
    s_user_count = 0;
}

// === shell.command ============================================================

static DEF_METHOD(method_command_add) {
    char err[200];
    if (shell_command_define(argv[0].s, argv[1].s, err, sizeof(err)) < 0)
        return val_err("command: %s", err);
    return val_none();
}

static DEF_METHOD(method_command_remove) {
    char err[200];
    if (shell_command_remove(argv[0].s, err, sizeof(err)) < 0)
        return val_err("command: %s", err);
    return val_none();
}

typedef struct {
    value_t *items;
    size_t len, cap;
} list_acc_t;

static bool list_collect(const char *name, const char *target, bool builtin, void *ud) {
    list_acc_t *acc = (list_acc_t *)ud;
    node_t n;
    bool ok = method_node(target, &n);
    value_map_builder_t *b = val_map_new();
    val_map_put(b, "name", val_str(name));
    val_map_put(b, "target", val_str(target));
    val_map_put(b, "doc", val_str(ok && n.member->doc ? n.member->doc : ""));
    val_map_put(b, "builtin", val_bool(builtin));
    val_map_put(b, "available", val_bool(ok));
    return val_list_push(&acc->items, &acc->len, &acc->cap, val_map_finish(b));
}

static DEF_METHOD(method_command_list) {
    list_acc_t acc = {0};
    shell_command_each(list_collect, &acc);
    return val_list(acc.items, acc.len);
}

static const arg_decl_t command_add_args[] = {
    {.name = "name", .kind = VK_STRING, .doc = "The word typed bare"       },
    {.name = "path", .kind = VK_STRING, .doc = "Path of the method it runs"},
};
static const arg_decl_t command_remove_args[] = {
    {.name = "name", .kind = VK_STRING, .doc = "A user command's word"},
};

static const member_t shell_command_members[] = {
    {.kind = MK_METHOD,
     .name = "add",
     .examples = EXAMPLES("shell.command.add ll files.list"),
     .doc = "Declare a user command: NAME runs the method at PATH",
     .method = {METHOD_ARGS(command_add_args), .result = VK_NONE, .fn = method_command_add}      },
    {.kind = MK_METHOD,
     .name = "remove",
     .examples = EXAMPLES("shell.command.remove ll"),
     .doc = "Remove a user command",
     .method = {METHOD_ARGS(command_remove_args), .result = VK_NONE, .fn = method_command_remove}},
    {.kind = MK_METHOD,
     .name = "list",
     .examples = EXAMPLES("shell.command.list"),
     .doc = "Every command, built-ins first",
     .method = {.result_doc = "[{name, target, doc, builtin, available}]; available: the target is a method "
                              "right now",
                .args = NULL,
                .nargs = 0,
                .result = VK_LIST,
                .fn = method_command_list}                                                       },
};

const class_desc_t shell_command_class = {
    .name = "command",
    .doc = "Commands: bare words that run a method (ls, cd, run, …)",
    .members = shell_command_members,
    .n_members = sizeof(shell_command_members) / sizeof(shell_command_members[0]),
};
