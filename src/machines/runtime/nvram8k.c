// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// nvram8k.c
// See nvram8k.h.

#include "nvram8k.h"
#include "description.h"

#include "byte_store.h"
#include "checkpoint.h"
#include "log.h"
#include "machine.h"
#include "object.h"
#include "object_order.h"

#include <stdlib.h>
#include <string.h>

LOG_USE_CATEGORY_NAME("nvram");

void nvram8k_clear(nvram8k_t *nv) {
    if (nv->p.blank || !nv->p.defaults)
        memset(nv->bytes, 0, sizeof nv->bytes);
    else
        of_nvram_factory(nv->bytes, nv->p.defaults);
}

static nvram8k_t *nvram_of(struct object *self) {
    return (nvram8k_t *)object_data(self);
}

// The banked store read flat: byte i is bank i/32, cell i%32.  The same
// shape as machine.rtc.pram on the 68k machines (peek/poke/dump/snapshot/
// restore), so a row can pin what lives here -- the Mac OS XPRAM image at
// +$1300 (the display depth, the startup device) and Open Firmware's
// environment in the top bank -- without driving a control panel.
static uint8_t *nvram_store(struct object *self) {
    nvram8k_t *nv = nvram_of(self);
    return nv ? nv->bytes : NULL;
}

// peek/poke/dump/snapshot/restore: the shared byte-store methods.
static const byte_store_ops_t nvram8k_ops = {
    .store = nvram_store,
    .size = OF_NVRAM_SIZE,
    .what = "nvram",
    .missing = "nvram not available",
};
BYTE_STORE_METHODS(nvram_method, nvram8k_ops)

// clear(): the battery pull (the Network Server's machine.board.clear_nvram()
// is the same call).
static DEF_METHOD(nvram_method_clear) {
    nvram8k_t *nv = nvram_of(self);
    if (!nv)
        return val_err("nvram not available");
    nvram8k_clear(nv);
    LOG(1, "NVRAM cleared (battery removed)");
    return val_bool(true);
}

// The named fields: what a row or the frontend actually wants to pin,
// written into the store the way the firmware or Mac OS itself writes it.

static const arg_decl_t nvram_getenv_args[] = {
    {.name = "name", .kind = VK_STRING, .doc = "Open Firmware variable, e.g. \"boot-device\""},
};
static const arg_decl_t nvram_setenv_args[] = {
    {.name = "name",  .kind = VK_STRING, .doc = "Open Firmware variable"                 },
    {.name = "value", .kind = VK_STRING, .doc = "true/false, a hex number, or the string"},
};

// getenv(name): the variable as printenv shows it.
static DEF_METHOD(nvram_method_getenv) {
    uint8_t *nv = nvram_store(self);
    if (!nv)
        return val_err("nvram not available");
    char buf[OF_NVRAM_OF_SIZE + 1];
    if (of_nvram_getenv(nv, argv[0].s, buf, sizeof(buf)) == OF_VAR_NONE)
        return val_err("nvram.getenv: no variable '%s' (or no valid Open Firmware partition)", argv[0].s);
    return val_str(buf);
}

// setenv(name, value): what Open Firmware's setenv writes.
static DEF_METHOD(nvram_method_setenv) {
    uint8_t *nv = nvram_store(self);
    if (!nv)
        return val_err("nvram not available");
    const char *err = of_nvram_setenv(nv, argv[0].s, argv[1].s);
    if (err)
        return val_err("nvram.setenv %s: %s", argv[0].s, err);
    return val_none();
}

// startup_disk: Mac OS's default startup device as a SCSI ID; -1 = none.
static DEF_GETTER(nvram_attr_startup_disk) {
    uint8_t *nv = nvram_store(self);
    return val_int(nv ? of_nvram_startup_scsi(nv) : -1);
}

static DEF_SETTER(nvram_attr_startup_disk_set) {
    nvram8k_t *nv = nvram_of(self);
    bool ok = true;
    int64_t id = val_as_i64(&in, &ok);
    value_free(&in);
    if (!nv || !nv->p.defaults)
        return val_err("nvram not available");
    if (!ok || id < -1 || id > 6)
        return val_err("nvram.startup_disk: a SCSI ID 0..6, or -1 for no default");
    of_nvram_set_startup_scsi(nv->bytes, (int)id, nv->p.defaults);
    return val_none();
}

static DEF_GETTER(nvram_attr_size) {
    (void)self;
    return val_uint(4, OF_NVRAM_SIZE);
}

static const arg_decl_t nvram_peek_args[] = {
    {.name = "addr", .kind = VK_UINT, .presentation_flags = VFLAG_HEX, .doc = "byte offset (0..$1FFF)"},
};
static const arg_decl_t nvram_poke_args[] = {
    {.name = "addr", .kind = VK_UINT, .presentation_flags = VFLAG_HEX, .doc = "byte offset (0..$1FFF)"},
    {.name = "bytes", .kind = VK_BYTES, .doc = "1..N bytes to write (use the :N integer-width suffix)"},
};
static const arg_decl_t nvram_dump_args[] = {
    {.name = "addr", .kind = VK_UINT, .presentation_flags = VFLAG_HEX, .doc = "byte offset (0..$1FFF)"},
    {.name = "n", .kind = VK_UINT, .doc = "byte count"},
};
static const arg_decl_t nvram_restore_args[] = {
    {.name = "bytes", .kind = VK_BYTES, .doc = "8192-byte buffer (typically from nvram.snapshot)"},
};

static const member_t nvram_members[] = {
    {.kind = MK_ATTR,
     .name = "size",
     .doc = "Store size in bytes (256 banks of 32)",
     .attr = {.type = VK_UINT, .get = nvram_attr_size, .set = NULL}                                   },
    {.kind = MK_METHOD,
     .name = "peek",
     .doc = "Read one byte at a flat offset (XPRAM at $1300, Name Registry at $1400, Open Firmware at $1800)",
     .method = {.args = nvram_peek_args, .nargs = 1, .result = VK_UINT, .fn = nvram_method_peek}      },
    {.kind = MK_METHOD,
     .name = "poke",
     .doc = "Write 1..N bytes at a flat offset",
     .method = {.args = nvram_poke_args, .nargs = 2, .result = VK_NONE, .fn = nvram_method_poke}      },
    {.kind = MK_METHOD,
     .name = "dump",
     .doc = "Read N bytes starting at a flat offset",
     .method = {.args = nvram_dump_args, .nargs = 2, .result = VK_BYTES, .fn = nvram_method_dump}     },
    {.kind = MK_METHOD,
     .name = "snapshot",
     .doc = "Read the whole 8 KB store",
     .method = {.args = NULL, .nargs = 0, .result = VK_BYTES, .fn = nvram_method_snapshot}            },
    {.kind = MK_METHOD,
     .name = "restore",
     .doc = "Write the whole store from a snapshot",
     .method = {.args = nvram_restore_args, .nargs = 1, .result = VK_NONE, .fn = nvram_method_restore}},
    {.kind = MK_METHOD,
     .name = "clear",
     .doc = "Pull the battery: back to the store a new board carries (blank on the Network Server)",
     .method = {.args = NULL, .nargs = 0, .result = VK_BOOL, .fn = nvram_method_clear}                },
    {.kind = MK_METHOD,
     .name = "getenv",
     .doc = "Read an Open Firmware variable, as printenv shows it",
     .method = {.args = nvram_getenv_args, .nargs = 1, .result = VK_STRING, .fn = nvram_method_getenv}},
    {.kind = MK_METHOD,
     .name = "setenv",
     .doc = "Set an Open Firmware variable, as setenv does (repacks, re-checksums)",
     .method = {.args = nvram_setenv_args, .nargs = 2, .result = VK_NONE, .fn = nvram_method_setenv}  },
    {.kind = MK_ATTR,
     .name = "startup_disk",
     .doc = "Mac OS's default startup device as a SCSI ID (XPRAM $78-$7B); -1 = none",
     .attr = {.type = VK_INT, .get = nvram_attr_startup_disk, .set = nvram_attr_startup_disk_set}     },
};

// The store is its block.
static void nvram_life_save(void *self, checkpoint_t *cp) {
    system_write_checkpoint_data(cp, ((nvram8k_t *)self)->bytes, OF_NVRAM_SIZE);
}
static void nvram_life_load(void *self, checkpoint_t *cp) {
    system_read_checkpoint_data(cp, ((nvram8k_t *)self)->bytes, OF_NVRAM_SIZE);
}
static const object_life_t nvram_life = {.save = nvram_life_save, .load = nvram_life_load};

// The NVRAM is non-volatile: its content survives machine.restart (the power
// switch) because a restart never destroys the machine, and a new machine
// (machine.boot) gets a new part.  Nothing carries it across a teardown.  The
// new part holds what a new board carries (nvram8k_clear); a restore loads
// over it.
static void *nvram_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)cfg;
    nvram8k_t *nv = calloc(1, sizeof *nv);
    if (!nv)
        return NULL;
    nv->p = *(const nvram8k_params_t *)params;
    nvram8k_clear(nv);
    object_set_label(self, "NVRAM");
    object_set_order(self, OBJ_ORDER_NVRAM);
    return nv;
}
static void nvram_build_destroy(void *state, config_t *cfg) {
    (void)cfg;
    free(state);
}
// The store's entry (its defaults table is the model's)
static const param_field_t nvram_fields[] = {
    PARAM_FIELD(nvram8k_params_t, blank, PARAM_BOOL, "blank"),
};
static const object_build_ops_t nvram_build = {.fields = nvram_fields,
                                               .n_fields = sizeof nvram_fields / sizeof nvram_fields[0],
                                               .construct = nvram_build_construct,
                                               .destroy = nvram_build_destroy};

const class_desc_t nvram8k_class = {
    .build = &nvram_build,
    .params_size = sizeof(nvram8k_params_t),
    .life = &nvram_life,
    .name = "nvram8k",
    .doc = "The 8 KB Open Firmware NVRAM: read, write, snapshot, clear",
    .members = nvram_members,
    .n_members = sizeof(nvram_members) / sizeof(nvram_members[0]),
};
