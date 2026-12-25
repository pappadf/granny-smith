// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// slot_irq.c
// The VIA2 /SLOTIRQ aggregate shared by the GLUE and MCU families.  See the
// header.

#include "slot_irq.h"

#include "via.h"

#include <stdio.h>

void slot_irq_init(slot_irq_t *s) {
    s->mask = 0;
    for (int i = 0; i < 7; i++)
        s->pin[i] = (line_t){.level = true, .idle = true};
    s->irq = (line_t){.level = true, .idle = true};
}

void slot_irq_connect(slot_irq_t *s, via_t *via2) {
    for (int i = 0; i < 7; i++)
        via_connect_pin(&s->pin[i], via2, 0, i);
    via_connect_ctl(&s->irq, via2, 0, 0);
}

void slot_irq_source(slot_irq_t *s, int pa_bit, bool active) {
    if (pa_bit < 0 || pa_bit > 6)
        return;
    uint8_t bit = (uint8_t)(1u << pa_bit);
    s->mask = active ? (s->mask | bit) : (s->mask & (uint8_t)~bit);
    line_set(&s->pin[pa_bit], !active); // active-low line
    line_set(&s->irq, s->mask == 0); // /SLOTIRQ = OR of sources
}

void slot_irq_loaded(slot_irq_t *s) {
    for (int i = 0; i < 7; i++)
        line_restore(&s->pin[i], !(s->mask & (1u << i)));
    line_restore(&s->irq, s->mask == 0);
}

uint8_t slot_irq_mask_from_via(const via_t *via2) {
    // Active-low lines: a low pin is a requesting source
    return (uint8_t)(~via_port_input(via2, 0) & SLOT_IRQ_SOURCES);
}

bool slot_irq_consistent(void *ctx, char *why, size_t n) {
    const slot_irq_check_t *c = ctx;
    if (!c || !c->via2 || !*c->via2 || !c->mask)
        return true;
    uint8_t pins = slot_irq_mask_from_via(*c->via2);
    if (pins == *c->mask)
        return true;
    snprintf(why, n, "the board's /SLOTIRQ mask is $%02X, VIA2's port-A pins say $%02X", *c->mask, pins);
    return false;
}
