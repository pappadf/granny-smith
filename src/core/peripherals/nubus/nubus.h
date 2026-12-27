// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// nubus.h
// NuBus -- a library with no state: the card-kind registry and slot-entry
// validation, the monitor and mode tables, slot address arithmetic, and the
// slots and cards the build engine makes.
//
// The object that decodes slot space holds the slots: `machine.nubus` (class
// `nubus`) where the board's glue decodes it (GLUE, MDU, OSS, AV), the NuBus
// bridge `machine.board.nubus_bridge` where the board has one (YANCC and Kiwi
// on the MCU and MEMC boards, BART on PDM).  Each slot is that object's entry
// `slot[N]`, and the card in it the slot's `card` child, an object of the
// card's own class, which the slot's children() declares from the seat the
// build options give it (nubus_emit_slots).  The holder decodes its slots'
// space (nubus_decode_claim): each card declares the regions it answers
// (nubus_card_ops_t.regions) and the holder's claim resolves a page through
// the slot to them.

#ifndef NUBUS_H
#define NUBUS_H

#include "card.h"
#include "checkpoint.h"
#include "common.h"
#include "value.h"
#include <stdbool.h>
#include <stdint.h>

struct config;
struct checkpoint;
struct display;
struct object;
struct object_emit;
struct machine_slots;
typedef struct config config_t;
typedef struct checkpoint checkpoint_t;
typedef struct display display_t;

// Slot-table kinds.
typedef enum nubus_slot_kind {
    NUBUS_SLOT_ABSENT = 0, // physical absence — bus errors on access
    NUBUS_SLOT_EMPTY, // electrically decoded as empty (GLUE rule) but NOT
                      // user-populatable — no connector (SE/30 $9..$B)
    NUBUS_SLOT_BUILTIN, // machine populates with a fixed card (e.g. SE/30 slot $E)
    NUBUS_SLOT_SOCKET, // physical connector — user-populatable; behaves
                       // exactly like EMPTY when no card is configured.
                       // A machine may declare any number of sockets.
} nubus_slot_kind_t;

// One entry in a machine's slot table.  Sentinel-terminated arrays end at
// the entry whose `slot` is 0.  The machine declares TOPOLOGY only — which
// slots exist, which hold a soldered-down builtin pseudo-card, which are
// user-configurable, and what card a configurable slot ships with by
// default.  Which cards *fit* a configurable slot is not a machine fact:
// it is computed from each card kind's declared attachment
// (nubus_card_fits_socket).
typedef struct nubus_slot_decl {
    int slot; // $9..$E (0 ends the array)
    nubus_slot_kind_t kind;
    const char *builtin_card_id; // BUILTIN: card-id resolved via nubus_card_find()
    const char *default_card; // SOCKET: factory-default population when the
                              // boot document names no card (NULL = ships empty)
    // BUILTIN video that scans out of main RAM (the IIci's and IIsi's RBV):
    // its frame buffer is the bottom of RAM, which the card takes when it is
    // built, before its checkpoint part is read.
    bool fb_in_ram;
    // SOCKET: Apple's name for it on this machine ("NuBus slot 4" on a IIci,
    // "NuBus slot C" on a Quadra), what catalog.profile shows; the slot ID
    // becomes the detail.
    const char *label;
    // SOCKET: Apple's recommended order for the slot an added card goes in
    // (lowest first); 0 = after every slot that has one, in table order.
    int fill_order;
    // SOCKET: another slot ($9..$E) that cannot be used while this one is
    // (a shared opening or connector); 0 = none.
    int excludes;
} nubus_slot_decl_t;

// True iff card kind `kind` may be seated in slot `s`.  Compatibility is
// COMPUTED — the machine declares topology, the card declares its physical
// attachment (card_attach_t); nobody enumerates (machine, card) pairs.
// Today's rule is the bus standard's: any NuBus-attach card fits any
// user-configurable slot.  Shared by the catalog.profile encoder and
// the boot document's slot validation so the two can never diverge.
bool nubus_card_fits_socket(const nubus_slot_decl_t *s, const nubus_card_kind_t *kind);

// True iff `kind` may be seated in slot `s`, socket or built in: a socket
// takes any card that fits it, a built-in slot only its declared card.  The
// one rule catalog.profile lists choices by and the slot entries are checked
// against.
bool nubus_card_fits_slot(const nubus_slot_decl_t *s, const nubus_card_kind_t *kind);

// Check one slot entry against the machine's slot table: the slot takes a
// card, the card exists and fits, its video mode / custom geometry / ROM /
// monitor are its own, it takes no options -- and with `roms_final`, that a
// card the entry names finds a declaration ROM, Apple's or its substitute.
// machine.boot checks the document's entries with it, a restore the entries
// its checkpoint carries.  On false, `why` says what is wrong (`model` names
// the machine in it).
bool nubus_slot_entry_check(const nubus_slot_decl_t *slots, const char *model, const slot_opts_t *e, bool roms_final,
                            char *why, size_t why_len);

// Does a card of kind `k` built from entry `e` run its substitute ROM?  When
// the entry asks for it, its custom geometry needs it, or Apple's ROM is not
// offered -- and never for a kind without one.  The resolver decides it once
// (machine_slots_resolve) and writes it into the entry; the build and every
// later reader take the entry's `substitute` as it stands.
bool nubus_entry_substitute(const nubus_card_kind_t *k, const slot_opts_t *e);

// The monitors kind `k` drives with the ROM it runs: the substitute ROM's
// when that carries fewer than the card.
const nubus_monitor_t *nubus_kind_monitors(const nubus_card_kind_t *k, bool substitute);

// The monitor row entry `e` names (its `monitor`), or NULL with none plugged
// in or for a card without video.
const nubus_monitor_t *nubus_entry_monitor(const nubus_card_kind_t *k, const slot_opts_t *e);

// Give entry `e` a monitor when it names none yet: its video mode's row,
// else the first row its card drives, with that row's sense code.  A card
// without video keeps none.
void nubus_entry_default_monitor(const nubus_card_kind_t *k, slot_opts_t *e);

// Standard slot space base for slot s (s ∈ $9..$E):
//   $9 → $F9000000, $A → $FA000000, …, $E → $FE000000
static inline uint32_t nubus_slot_base(int slot) {
    return 0xF0000000u | ((uint32_t)slot << 24);
}

// The card's 24-bit ("minor slot") window seen from standard slot space:
// slot offset $s00000, NUBUS_MINOR_SLOT_SIZE bytes ($F9900000 for slot $9).
// In 24-bit mode the Slot Manager hands a video card's driver the base
// $Fss00000; the ROM's MMU setup lets supervisor writes through it reach
// NuBus unchanged, so they arrive at this offset of the slot rather than at
// the VRAM at the slot's bottom.  A display card mirrors its frame buffer
// here (nubus_region_alias_sized); its register pages keep precedence.
#define NUBUS_MINOR_SLOT_SIZE 0x100000u
static inline uint32_t nubus_minor_slot_base(int slot) {
    return nubus_slot_base(slot) | ((uint32_t)slot << 20);
}

// Super slot space base for slot s (256 MB each).  Reserved for future
// use; v1 doesn't register these regions for any of the cards we ship.
//   $9 → $90000000, $A → $A0000000, …, $E → $E0000000
static inline uint32_t nubus_super_slot_base(int slot) {
    return ((uint32_t)slot << 28);
}

// The board bus-error window, as every NuBus Macintosh draws it: an access
// with no responder anywhere in expansion space ends in the watchdog's bus
// error rather than floating to $FF.
//
// LO IS STANDARD SLOT SPACE, and an attempt to extend it to super-slot space
// was REFUTED BY TEST -- worth recording, because the argument for extending
// it was good and still lost.
//
// It is tempting to read the three different windows as "three separate
// policies for the same architectural question", and the tree looks
// like it has already decided: the AV pair start at $A0, covering super-slot
// space, and PDM's BART explicitly claims super-slot space for empty slots so
// they fault (bart.c:318) -- with bart.c:300 recording "there read $FF
// instead of faulting" as a bug it had to fix.  Two families modelling it,
// one of them with a fixed bug behind it, reads like the other nine being a
// gap.
//
// They are not.  Lowering the nine boards to $90000000 breaks suite-se30,
// suite-iicx and suite-iici outright -- iicx-gc-beep and iici-701-fd stop
// matching -- so something on those machines legitimately reads super-slot
// space and expects the bus to float.  Taking PDM's fact and applying it to
// nine other boards is the classic mistake of carrying one machine's evidence
// to another, in the direction that is harder to see: the evidence was real,
// it was just evidence about a different machine.  The per-board question
// belongs to a float-or-fault audit that reads each board's own address map.
//
// These are the same arithmetic as nubus_slot_base above, spelled as constant
// expressions because a board descriptor is a static initialiser and a
// `static inline` call is not constant.  The _Static_asserts in nubus.c keep
// the two spellings honest.
#define NUBUS_BERR_LO 0xF9000000u // == nubus_slot_base(0x9)

// Standard slot space through slot $E inclusive.
#define NUBUS_BERR_HI 0xFEFFFFFFu // == nubus_slot_base(0xE) + 0xFFFFFF

// ...except where slot $E is not expansion space.  The SE/30's $E is its PDS,
// and the machine has always excluded it.
#define NUBUS_BERR_HI_EXCL_SLOT_E 0xFDFFFFFFu // == nubus_slot_base(0xD) + 0xFFFFFF

// === Slots ==================================================================

// What one slot that takes a card is built with (nubus_plan_slots): the card
// it seats (NULL: empty) and the definite seat -- what the card is built from
// and what the checkpoint's description says.  A function of the build
// options and the profile alone: the resolver (machine_slots_resolve)
// decided each seat's ROM.
typedef struct nubus_slot_plan {
    const nubus_slot_decl_t *decl;
    const nubus_card_kind_t *kind;
    slot_opts_t seat;
} nubus_slot_plan_t;

// Plan every slot of `slots` that takes a card (a socket or a builtin), from
// the build options (see nubus_emit_slots).  At most `max`, the count
// returned.  Pure.
int nubus_plan_slots(const nubus_slot_decl_t *slots, const struct machine_slots *o, nubus_slot_plan_t *out, int max);

// Whether a restore's seat holds as a boot's entry would, bar the ROM file
// (logged when it does not).
bool nubus_slot_seat_valid(const nubus_slot_decl_t *slots, const char *model, slot_opts_t *seat);

// Declare the slots of `slots` that take a card, as entries `slot[N]` of the
// object at `place` (a path under the machine node; NULL: the emitter), each
// with the card its seat names as its `card` child.  A boot seats the
// document's entry for a slot (validated by machine_slots_resolve), else its
// declared builtin / default card, so a machine boots as many cards as its
// sockets carry configuration for (multi-display); each seat is made definite:
// which declaration ROM its card runs, and the monitor on its connector --
// built-in video the build's monitor and connection, a socket's card the
// monitor its entry chose or its default.  A restore seats the definite seats
// its description gives, as they stand.  For a children().
void nubus_emit_slots(struct object_emit *e, const char *place, const nubus_slot_decl_t *slots,
                      const struct machine_slots *o);

// The `nubus` object that decodes slot space where the board's glue does
// (machine.nubus), its slots its children: emit it as the family's child
// `nubus` with these parameters.
typedef struct nubus_params {
    const nubus_slot_decl_t *slots;
    const struct machine_slots *opts;
} nubus_params_t;
extern const struct class_desc nubus_class;

// The decode of slot space by the object that holds the slots (machine.nubus,
// or the board's NuBus bridge): a level-1 claim of each slot it declares, its
// standard ($Fs000000, 16 MB) and super slot space ($s0000000, 256 MB), each
// page resolved through the slot to the regions its card declares
// (nubus_card_ops_t.regions).  Pages no card answers are declined: the level
// beneath (a bridge's empty-slot window) or the board's bus-error window
// says what they do.  The holder claims in its construct and frees the
// decode in its destroy.
typedef struct nubus_decode nubus_decode_t;
nubus_decode_t *nubus_decode_claim(config_t *cfg);
void nubus_decode_free(nubus_decode_t *d);

// The Mode-24 slot window of the 68020/68030 NuBus boards that have one (the
// IIcx, IIx, II and II FDHD, IIci, IIfx): physical $00s00000-$00sFFFFF shows
// the first megabyte of the frame buffer of the card in slot s, above the
// board's installed low RAM (`ram_top`, which wins below it).  A board claims
// it through its slots' holder at level 2, over the RAM's claim.  A board
// whose own decode covers the window (the Macintosh II's AMU) only says it
// exists (nubus_decode_mode24) and answers its pages with
// nubus_decode_mode24_resolve.
#define NUBUS_MODE24_BASE 0x00900000u
#define NUBUS_MODE24_END  0x00F00000u
void nubus_decode_claim_mode24(nubus_decode_t *d, uint32_t ram_top);
void nubus_decode_mode24(nubus_decode_t *d, uint32_t ram_top);
struct decode_side;
void nubus_decode_mode24_resolve(nubus_decode_t *d, uint32_t page, struct decode_side *rd, struct decode_side *wr);

// The card in `slot`, or NULL (empty, or no such slot).
nubus_card_t *nubus_slot_card(config_t *cfg, int slot);

// Parse/validate a "WxHxD" custom-mode spec (shared by boot validation
// and card_init).  Returns false with *err set (static string) on a
// malformed or out-of-range spec.
bool nubus_custom_mode_parse(const char *spec, uint32_t *out_w, uint32_t *out_h, uint32_t *out_d, const char **err);

// True iff `id` names a video mode in any registered card's catalog.
// Boot-document validation for machine.boot's video_mode= argument.
bool nubus_video_mode_known(const char *id);

// The declaration of `slot` in `slots`, or NULL.
const nubus_slot_decl_t *nubus_slot_decl_find(const nubus_slot_decl_t *slots, int slot);

// Per-slot IRQ assertion.  The bus aggregates and drives VIA2 PA[0..5]
// (active-low) plus pulses CA1 on the umbrella transition.
void nubus_assert_irq(nubus_card_t *card);
void nubus_deassert_irq(nubus_card_t *card);

// Every registered card-driver id (catalog.nubus_cards).
value_t nubus_cards_list(void);

// A card's VBL.  Each card with an on_vbl runs its own frame event at its
// own raster's refresh (ops->frame_ns), not the machine's 60.15 Hz tick: a
// 13" RGB card interrupts at 66.67 Hz, a Portrait at 75 Hz.  The event type
// is registered as the card is built (nubus_card_attach_frames) and armed at
// power-on (nubus_card_start_frames; a load takes it from the queue).  Each
// frame is due one period after the last, from the cycle it was due at.
void nubus_card_attach_frames(nubus_card_t *card);
void nubus_card_start_frames(nubus_card_t *card);
// The card's frame period now, in ns (ops->frame_ns, else MAC_VBL_PERIOD_NS).
uint64_t nubus_card_frame_ns(nubus_card_t *card);
// Where the card's raster is now, from scheduler time and its frame event:
// true inside vertical blanking, with *line (optional) the line being
// scanned, counting from the first active line.  `vactive` is the raster's
// height, `vtotal` its total lines (0: a plausible blank, display_beam).
// The sync status bits a driver polls follow this, so a poll for an edge
// takes the frame time it takes on hardware.
bool nubus_card_beam(nubus_card_t *card, uint32_t vactive, uint32_t vtotal, uint32_t *line);

// NuBus /RESET from the bridge that drives it (BART's reset register): each
// of the machine's slot cards to power-on via ops->reset.  The board's /RESET
// net reaches the cards as objects (their class's reset).
void nubus_reset_cards(config_t *cfg);

#endif // NUBUS_H
