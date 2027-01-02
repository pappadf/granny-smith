// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// card_slots.h
// What NuBus (nubus_class.c) and PCI (pci_class.c) slots share, the
// object-model half of the card-registry layer (card_registry.h).
//
// A slot is an object the build engine makes: `<holder>.slot[N]`, an entry of
// the object that decodes the bus's slot space (machine.nubus, a NuBus bridge,
// a PCI host bridge), one per slot the machine declares, populated or not.  A
// populated one has its card as its `card` child, an object of the card's own
// class, which the slot's children() declares; an empty one has none.  Nothing
// seats a card after the build: a slot is built with the card its seat names.
//
// Every slot keeps a record (card_slot_t) that says what it was built from and
// reaches its card; the machine lists its slot records by slot number
// (config_t.card_slot), which is how the machine-wide questions are answered
// without a bus object: which display the monitor shows, what the
// checkpoint's description says the slots hold, which ROM each card runs, and
// what a power cycle does to the cards.  No machine has both buses, and slot
// numbers are unique on a machine.

#ifndef CARD_SLOTS_H
#define CARD_SLOTS_H

// === Includes ===

#include "card_registry.h" // card_entry_check_fn
#include "line.h"
#include "machine_params.h" // slot_opts_t
#include "object.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct config;
struct display;

// === Type Definitions ===

struct card_slot;

// What a bus's slot answers about its card: each bus's card hooks, reached
// through one signature, so the policies built on them (a power cycle, the
// display the monitor shows) are written once, here.  Every hook is
// optional.
typedef struct card_slot_ops {
    // The display the card produces now, or NULL (none, or not producing).
    struct display *(*display)(struct card_slot *s);
    // The card holds the monitor whatever the configuration connected it to
    // (a pass-through 3D card while it drives the output).
    bool (*holds_monitor)(struct card_slot *s);
    // The ROM chip image the card runs, for the checkpoint to carry: false for
    // no card, or a ROM the build makes again.
    bool (*rom)(const struct card_slot *s, const uint8_t **data, size_t *size, const char **path);
    // The card's /RESET (NuBus) or RST# (PCI): its registers to power-on.
    void (*reset)(struct card_slot *s);
    // The card's own power-on (machine.restart), when it overrides the
    // default card_slots_power_cycle applies.  NULL: the default.
    bool (*power_on)(struct card_slot *s);
    // The card's own VRAM: its size, with the buffer in *base; 0 for none.
    size_t (*vram)(struct card_slot *s, uint8_t **base);
} card_slot_ops_t;

// One slot's record: the slot node's instance data.
typedef struct card_slot {
    struct config *cfg; // the machine it is in (card_slot_register)
    int number; // the slot number, as `slot[N]` indexes it
    int bus; // the bus it is on, by the family's index (0 for NuBus)
    // What the checkpoint's description says about the slot: `described`
    // false where it says nothing (an empty PCI socket the document did not
    // name).  NuBus seats are always definite.
    bool described;
    slot_opts_t seat;
    void *card; // the seated card (nubus_card_t, pci_device_t); NULL: empty
    struct object *node; // the slot node
    struct object *fb; // the card's framebuffer node (NULL: no display)
    const card_slot_ops_t *ops;
    // The slot's interrupt request (NuBus /NMRQ, a PCI slot's strapped INTx),
    // true while the card requests.  The card drives it (card_slot_drive_irq);
    // the board or bridge that aggregates the slots' requests is its receiver,
    // joined in the family's connect (card_slots_connect_irq).  The level
    // rides the card's checkpoint block (card_slot_save_irq): several cards
    // keep no pending bit of their own to re-derive it from, and the receiver
    // keeps only the latch the guest reads.
    line_t irq;
    void (*irq_rx_fn)(void *rx, int slot, bool level);
    void *irq_rx;
} card_slot_t;

// === Operations ===

// Put slot `s` in the list of the machine it is in (its construct), or take
// it out (its destroy).
void card_slot_register(struct config *cfg, card_slot_t *s);
void card_slot_unregister(struct config *cfg, card_slot_t *s);

// The machine's slot record for `number`, or NULL.
card_slot_t *card_slot_find(struct config *cfg, int number);

// The card in slot `number` drives its interrupt request.  Every drive
// reaches the receiver, a repeated level included: a card re-asserts its
// request on each event that raises it (each VBL), and the receiver latches
// it each time, as it latches the hardware's level.  Unconnected, nothing.
void card_slot_drive_irq(struct config *cfg, int number, bool level);

// A load puts the request's level back without telling the receiver, which
// restores its own latch.
void card_slot_restore_irq(struct config *cfg, int number, bool level);

// The request's level in a checkpoint: the bus's card class writes it at the
// head of each card's block (ahead of the card's own records, which a card's
// check reads to the end of the block) and a load puts it back
// (card_slot_restore_irq).  A card outside any slot record saves and loads a
// low line.  card_slot_check_irq is the pure check's step over the record.
void card_slot_save_irq(struct config *cfg, int number, struct checkpoint *cp);
void card_slot_load_irq(struct config *cfg, int number, struct checkpoint *cp);
bool card_slot_check_irq(struct checkpoint *cp, const char *path);

// Join every slot's interrupt request to the board or bridge that aggregates
// them: `fn(rx, slot, level)` on each drive.  For the family's connect; a
// NULL `fn` disconnects them (a machine being destroyed).
void card_slots_connect_irq(struct config *cfg, void (*fn)(void *rx, int slot, bool level), void *rx);

// The class of a card node: `base` (the bus's card members, lifecycle and
// build operations) named `name` with role `role` and the event types
// `events` its device registers (NULL: none), one per name for the life of
// the process.
const class_desc_t *card_slot_class_named(const class_desc_t *base, const char *name, const char *role,
                                          const event_decl_t *events);

// A restored seat holds as a boot's entry would, bar the ROM file (the
// card's comes with the description): true, else false with the reason
// logged.  `check` is the bus's entry check over `slots`; `bus` names the
// slot in the log ("NuBus", "PCI"), its number in hex when `hex`.
bool card_slot_seat_valid(slot_opts_t *seat, card_entry_check_fn check, const void *slots, const char *model,
                          const char *bus, bool hex);

// A slot node's destroy: takes its record out of the machine's list and
// frees the node's state, whose first member is the record.
void card_slot_destroy(void *state, struct config *cfg);

// The fields every bus's slot entry carries, for its build ops: what it
// seats and whether a restore's description named it.  `type` is the bus's
// slot-params struct, with a `plan.seat` (slot_opts_t) and a `definite`.
#define CARD_SLOT_PARAM_FIELDS(type)                                                                                   \
    PARAM_FIELD(type, plan.seat.card, PARAM_STR, "seat_card"),                                                         \
        PARAM_FIELD(type, plan.seat.empty, PARAM_BOOL, "seat_empty"),                                                  \
        PARAM_FIELD(type, definite, PARAM_BOOL, "definite")

// The fields every bus's card entry carries: its seat.  `type` is the bus's
// card-params struct, with a `seat` (slot_opts_t).
#define CARD_SEAT_PARAM_FIELDS(type)                                                                                   \
    PARAM_FIELD(type, seat.slot, PARAM_INT, "seat_slot"), PARAM_FIELD(type, seat.card, PARAM_STR, "seat_card"),        \
        PARAM_FIELD(type, seat.video_mode, PARAM_STR, "seat_video_mode"),                                              \
        PARAM_FIELD(type, seat.rom, PARAM_STR, "seat_rom"),                                                            \
        PARAM_FIELD(type, seat.monitor, PARAM_STR, "seat_monitor"),                                                    \
        PARAM_FIELD(type, seat.sense, PARAM_UINT, "seat_sense"),                                                       \
        PARAM_FIELD(type, seat.connected, PARAM_BOOL, "seat_connected")

// The slot hooks (card_slot_ops_t) every bus answers from its card's own
// operations the same way: slot_display, slot_reset, slot_power_on and
// slot_vram, for cards of struct `card_type`, whose `ops` has `display`,
// `reset`, `power_on` and `vram`.  Each bus's class file stamps them once.
#define CARD_SLOT_HOOKS(card_type)                                                                                     \
    /* The display the card produces now (NULL: none) */                                                               \
    static struct display *slot_display(card_slot_t *s) {                                                              \
        card_type *card = s->card;                                                                                     \
        return card->ops && card->ops->display ? card->ops->display(card) : NULL;                                      \
    }                                                                                                                  \
    /* The bus's reset line reaches the card */                                                                        \
    static void slot_reset(card_slot_t *s) {                                                                           \
        card_type *card = s->card;                                                                                     \
        if (card->ops && card->ops->reset)                                                                             \
            card->ops->reset(card, s->cfg);                                                                            \
    }                                                                                                                  \
    /* The card's own power-on; a card with no hooks has nothing the power held */                                     \
    static bool slot_power_on(card_slot_t *s) {                                                                        \
        card_type *card = s->card;                                                                                     \
        if (!card->ops)                                                                                                \
            return true;                                                                                               \
        if (!card->ops->power_on)                                                                                      \
            return false;                                                                                              \
        card->ops->power_on(card, s->cfg);                                                                             \
        return true;                                                                                                   \
    }                                                                                                                  \
    /* The card's VRAM, its buffer in *base (0: none) */                                                               \
    static size_t slot_vram(card_slot_t *s, uint8_t **base) {                                                          \
        card_type *card = s->card;                                                                                     \
        return card->ops && card->ops->vram ? card->ops->vram(card, base) : 0;                                         \
    }

// The slot node's `number` and `empty` attributes, for each bus's slot class.
value_t card_slot_attr_number(struct object *self, const struct member *m);
value_t card_slot_attr_empty(struct object *self, const struct member *m);

// Delete the nodes a card attached under its own node (its views: `config`,
// `framebuffer`, a kind's own), leaving the engine's children to the engine.
void card_slot_delete_views(struct object *card_node);

// --- The machine's slots ------------------------------------------------------

// The ROM the card in `slot` runs, for the checkpoint to carry (see
// card_slot_ops_t.rom).
bool card_slots_rom(struct config *cfg, int slot, const uint8_t **data, size_t *size, const char **path);

// The display the monitor shows: a card that holds it, else the card the
// configuration connected it to (its seat's `connected`), else NULL.
struct display *card_slots_display(struct config *cfg);

// Whether a card of the machine has the monitor, showing something or not.
bool card_slots_display_connected(struct config *cfg);

// A power cycle, every card in slot order: its own power_on, or the
// default -- a card with VRAM comes up as a cold one does (power-on
// registers, VRAM lost, the raster black) rather than showing the last
// session's picture until its ROM redraws.
void card_slots_power_cycle(struct config *cfg);

#endif // CARD_SLOTS_H
