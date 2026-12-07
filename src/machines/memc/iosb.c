// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// iosb.c
// The IOSB's own configuration registers and its SCSI-DREQ wire into VIA2
// -- see iosb.h.

#include "iosb.h"
#include "description.h"

#include "checkpoint.h"
#include "log.h"
#include "object.h"
#include "system.h"

#include <stdlib.h>
#include <string.h>

LOG_USE_CATEGORY_NAME("board");

// The revision the chip reports in bits 7-5 of $300.  The ROM's own uses of
// the field only distinguish revision 0 from later parts; a shipping board
// carries a later part.
#define IOSB_REVISION 1u

void iosb_init(iosb_t *iosb, bool bus_33mhz) {
    memset(iosb->regs, 0, sizeof iosb->regs);
    iosb->dreq = line_input_none();
    iosb->regs[IOSB_REG_CONFIG][0] = bus_33mhz ? 0x00u : 0x01u;
    iosb->regs[IOSB_REG_REV][0] = (uint8_t)(IOSB_REVISION << 5);
}

const line_t **iosb_dreq(iosb_t *iosb) {
    return &iosb->dreq;
}

uint8_t iosb_reg_read(iosb_t *iosb, uint32_t win_off) {
    uint32_t reg = (win_off >> 8) & (IOSB_REG_COUNT - 1);
    uint8_t v = iosb->regs[reg][win_off & 1u];
    // The revision bits are the part's, not the register's.
    if (reg == IOSB_REG_REV && (win_off & 1u) == 0)
        v = (uint8_t)((v & 0x1Fu) | (IOSB_REVISION << 5));
    return v;
}

void iosb_reg_write(iosb_t *iosb, uint32_t win_off, uint8_t value) {
    uint32_t reg = (win_off >> 8) & (IOSB_REG_COUNT - 1);
    iosb->regs[reg][win_off & 1u] = value;
    LOG(2, "IOSB $%03X = $%02X", win_off & 0x7FFu, value);
}

uint8_t iosb_via2_ifr(const iosb_t *iosb, uint8_t ifr) {
    bool dreq = line_get(iosb->dreq);
    return (uint8_t)((ifr & ~0x01u) | (dreq ? 0x01u : 0x00u));
}

void iosb_checkpoint(const iosb_t *iosb, checkpoint_t *cp) {
    system_write_checkpoint_data(cp, iosb->regs, sizeof iosb->regs, "iosb.regs");
}

void iosb_restore(iosb_t *iosb, checkpoint_t *cp) {
    system_read_checkpoint_data(cp, iosb->regs, sizeof iosb->regs, "iosb.regs");
}

// The register file is the IOSB's block (the DREQ wiring is the board's).
static void iosb_life_save(void *obj, checkpoint_t *cp) {
    iosb_checkpoint(obj, cp);
}
static void iosb_life_load(void *obj, checkpoint_t *cp) {
    iosb_restore(obj, cp);
}
static const object_life_t iosb_life = {.save = iosb_life_save, .load = iosb_life_load};

// Built by the engine (machine_build.h): the registers at power-on for the
// board's bus clock.
static void *iosb_build_construct(struct object *self, const void *params, struct config *cfg) {
    (void)self;
    (void)cfg;
    iosb_t *iosb = calloc(1, sizeof *iosb);
    if (iosb)
        iosb_init(iosb, ((const iosb_params_t *)params)->bus_33mhz);
    return iosb;
}
static void iosb_build_destroy(void *state, struct config *cfg) {
    (void)cfg;
    free(state);
}
// The IOSB's entry
static const param_field_t iosb_fields[] = {
    PARAM_FIELD(iosb_params_t, bus_33mhz, PARAM_BOOL, "bus_33mhz"),
};
static const object_build_ops_t iosb_build = {.fields = iosb_fields,
                                              .n_fields = sizeof iosb_fields / sizeof iosb_fields[0],
                                              .construct = iosb_build_construct,
                                              .destroy = iosb_build_destroy};

const class_desc_t iosb_class = {
    .build = &iosb_build,
    .params_size = sizeof(iosb_params_t),
    .name = "iosb",
    .doc = "The IOSB's configuration registers: bus clock, pseudo-DMA timing, revision, brightness, watchdog",
    .life = &iosb_life,
};
