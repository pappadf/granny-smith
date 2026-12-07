// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// card_view.h
// The views a card kind declares under its card node.
//
// A view presents part of its card's data (an accelerator's queue, a RAMDAC,
// a register file): it has no lifecycle and is never saved, and it is a child
// of the card whose data it shows.  A kind lists its views in its
// declaration (nubus_card_kind_t.views, pci_card_kind_t.views); the bus's
// card object attaches them as it is built and deletes them with the card.
// The generic layer never tests card identity to find them.

#ifndef CARD_VIEW_H
#define CARD_VIEW_H

#include <stdbool.h>

struct class_desc;
struct object;

// One view: its name under the card, its class, its label and order, and
// whether it is kept out of the default SYSTEM tree (an advanced view).  A
// list ends at the entry whose `name` is NULL.
typedef struct card_view {
    const char *name;
    const struct class_desc *cls;
    const char *label;
    int order;
    bool advanced;
} card_view_t;

// Attach `views` under `card_node`, each with instance data `data` (the
// card's state the views present).
void card_views_attach(struct object *card_node, const card_view_t *views, void *data);

#endif // CARD_VIEW_H
