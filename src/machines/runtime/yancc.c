// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// yancc.c
// The YANCC/Kiwi NuBus controller register file -- see yancc.h.

#include "yancc.h"

#include "checkpoint.h"
#include "chip_classes.h"
#include "log.h"
#include "machine_build.h"
#include "nubus.h"
#include "regfile.h"

#include <stdlib.h>
#include <string.h>

LOG_CLASS(yancc);

static bool err_level(void *drv) {
    return yancc_err_irq(drv);
}

void yancc_init(yancc_t *y, const char *name) {
    y->name = name;
    y->err = (line_t){.compute = err_level, .drv = y}; // unconnected until the board connects it
}

void yancc_reset(yancc_t *y) {
    bool was = yancc_err_irq(y);
    memset(y->regs, 0, sizeof y->regs);
    y->touched = 0;
    // A request pending at /RESET goes away with the flag.
    if (was)
        line_notify(&y->err);
}

bool yancc_err_irq(const yancc_t *y) {
    return (y->regs[YANCC_BIT_ERR] & 1u) && (y->regs[YANCC_BIT_ERR_EN] & 1u);
}

uint8_t yancc_read(yancc_t *y, uint32_t off, bool peek, uint32_t pc) {
    uint32_t idx = (off >> 2) % YANCC_REG_COUNT;
    uint32_t v = y->regs[idx];
    // Log-once per register: the read path sets the bit too, or a register
    // the ROM only reads would log on every read.
    if (!peek && !(y->touched & (1ull << idx))) {
        y->touched |= 1ull << idx;
        LOG(4, "%s read  $%04X -> $%08X (pc=%08X)", y->name, off, v, pc);
    }
    return be_lane8(v, off & 3u);
}

void yancc_write(yancc_t *y, uint32_t off, uint8_t value, uint32_t pc) {
    uint32_t idx = (off >> 2) % YANCC_REG_COUNT;
    bool was = yancc_err_irq(y);
    be_lane8_set(&y->regs[idx], off & 3u, value);
    LOG(4, "%s write $%04X = $%08X (pc=%08X)", y->name, off, y->regs[idx], pc);
    y->touched |= 1ull << idx;
    bool now = yancc_err_irq(y);
    // The level-7 request follows the AND of the flag and its enable.
    if (now != was)
        line_notify(&y->err);
}

// ============================================================
// The object (machine_build.h): machine.board.nubus_bridge
// ============================================================

// The bridge's block: the YANCC / Kiwi register file (the board re-derives
// the error request; the log-once bitmap is logging state, not the chip's).
static void part_save_yancc(void *obj, checkpoint_t *cp) {
    yancc_t *y = obj;
    CP_ARRAY(system_write_checkpoint_data, cp, y->regs);
}
static void part_load_yancc(void *obj, checkpoint_t *cp) {
    yancc_t *y = obj;
    CP_ARRAY(system_read_checkpoint_data, cp, y->regs);
}
// The bridge is on the NuBus /RESET: its register file clears, and an error
// request pending at reset no longer holds level 7.
static void yancc_life_reset(void *self) {
    yancc_reset((yancc_t *)self);
}
static const object_life_t yancc_life = {.save = part_save_yancc, .load = part_load_yancc, .reset = yancc_life_reset};

// Built by the engine (machine_build.h): the register file at reset, named
// for its log lines, and the bridge's claim of its slots' space; the board
// connects its error request.
static void *yancc_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    yancc_t *y = calloc(1, sizeof *y);
    if (!y)
        return NULL;
    yancc_init(y, *(const char *const *)params);
    y->slots = nubus_decode_claim(cfg);
    return y;
}
static void yancc_build_destroy(void *state, config_t *cfg) {
    (void)cfg;
    yancc_t *y = state;
    nubus_decode_free(y->slots);
    free(y);
}
// The bridge's entry: which chip it is
static const param_field_t yancc_fields[] = {
    {.name = "chip", .kind = PARAM_CSTR, .offset = 0, .size = sizeof(const char *)},
};
static const object_build_ops_t yancc_build = {.fields = yancc_fields,
                                               .n_fields = sizeof yancc_fields / sizeof yancc_fields[0],
                                               .construct = yancc_build_construct,
                                               .destroy = yancc_build_destroy};

const class_desc_t yancc_class = {
    .build = &yancc_build,
    .params_size = sizeof(const char *),
    .name = "yancc",
    .doc = "The NuBus bridge (YANCC, or Kiwi): its register file; decodes slot space",
    .life = &yancc_life,
};
