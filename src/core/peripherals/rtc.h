// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// rtc.h
// Public interface for Real-Time Clock (RTC) emulation.

#ifndef RTC_H
#define RTC_H

// === Includes ===
#include "checkpoint.h"
#include "common.h"
#include "line.h"
#include "scheduler.h"

#include <stdbool.h>
#include <stdint.h>

// === Forward Declarations ===

// === Type Definitions ===
struct rtc;
typedef struct rtc rtc_t;

// The PRAM a machine powers up with (pram.md §4, §8).  A real Mac's PRAM is
// battery-backed and has almost always booted before; ours is created with
// the machine.  So the RTC initialises it to a store that has: the XPRAM
// validity token, the ROM family's own Start Manager table and MMFlags, and
// the Start Manager's "no dynamic drive wait" bit.  The low 20-byte SysParam
// block is left INVALID on purpose, so each ROM still writes its own
// defaults there (they differ per family, pram.md §9.2).  One table per ROM
// family, from measurement; the machine layer owns them (pram_defaults.c).
// An Open Firmware machine's NVRAM reuses the applier for its PRAM partition
// (of_nvram.h).
typedef struct pram_byte {
    uint8_t addr;
    uint8_t value;
} pram_byte_t;

// How MMFlags' addressing bit is configurable on a ROM family.
typedef enum pram_addressing {
    PRAM_ADDRESSING_FIXED = 0, // one mode only (a 68000, a PowerPC): no option
    PRAM_ADDRESSING_SELECTABLE, // a 32-bit-clean ROM: either mode
    PRAM_ADDRESSING_MODE32, // a "dirty" ROM: 32-bit only with MODE32 installed
} pram_addressing_t;

typedef struct pram_defaults {
    uint32_t xpram_token; // $0C..$0F, big-endian: 'NuMc' ('Bugs' on the Plus)
    const uint8_t *startmgr; // PRAMInitTbl for $76..$89 (20 bytes), or NULL
    uint8_t mmflags; // $8A: the value the ROM's own cold init writes
    uint8_t mmflags_booted; // bits a booted System leaves set in $8A, ORed in
    // SysParam, logical $00..$13 (the original 20 bytes), as this ROM's own
    // PRAMInit writes it into an invalid store.  Not applied at construction
    // (a fresh store stays invalid, so the ROM runs its own init); the
    // configuration's seeding step writes it whole, valid, around the
    // records it chooses (config_seed.h).  NULL: no Mac OS SysParam.
    const uint8_t *sysparam;
    // Any other byte the ROM's cold init writes outside SysParam and the
    // table above (the PCI ROMs' $B1), so a valid token loses nothing.
    const pram_byte_t *extra;
    uint8_t n_extra;
    // Whether the machine can run Mac OS in either addressing mode, chosen
    // by MMFlags bit 0 (pram.md §4.3): the configuration's "addressing"
    // option exists only where this is not FIXED, and its default is the
    // mode `mmflags` selects -- the ROM's own.
    pram_addressing_t addressing;
} pram_defaults_t;

#define PRAM_STARTMGR_BASE 0x76 // PRAMInitTbl's place in XPRAM
#define PRAM_STARTMGR_LEN  20
#define PRAM_MMFLAGS       0x8A
#define PRAM_STARTMGR_WAIT 0x01 // Start Manager wait byte
// $01 bit 7: disable the dynamic startup-drive wait.  Set at construction:
// a deliberate departure from a factory-fresh chip, whose first boot
// waits up to 20 s for drives to spin up.  A row that wants that path
// clears the bit after construction and keeps the token; a 68k machine
// clears it when a medium goes into its startup bay before it first runs
// (machine_startup_medium_inserted, config_seed.c).
#define PRAM_STARTMGR_NO_WAIT 0x80

// MMFlags bit 0 selects 32-bit addressing; a System that has booted in 32-bit
// mode leaves bit 2 set with it ($05, 7.6 and 8.1 measured), and rewrites
// the byte and restarts when it finds them otherwise.
#define PRAM_MMFLAGS_32BIT        0x01
#define PRAM_MMFLAGS_32BIT_BOOTED 0x05

// Write `d` into a 256-byte PRAM image.  Everything else is left as it is.
void pram_defaults_apply(uint8_t pram[256], const pram_defaults_t *d);

// === Lifecycle (Constructor / Destructor / Checkpoint) ===

struct object; // `node`: the one the build engine made, or NULL (object_claim)
// `extended` selects the chip variant: true for the 256-byte XPRAM RTC used
// by the Plus, SE, SE/30 and the whole Mac II family; false only for the
// 20-byte RTC of the 128K and 512K (Apple part 343-0040).  Note the 512K
// *enhanced* already carries the 256-byte part — Guide to the Macintosh Family
// Hardware 2e p.2270: "The RTC in the Macintosh 128K and 512K computers also
// contains 20 bytes of RAM ... The RTC in the 512K enhanced and later
// Macintosh computers contains 256 bytes."  So this is "128K/512K only", not
// "pre-Plus".
//
// It changes how the legacy one-byte PRAM commands map onto physical PRAM
// bytes so the XPRAM 'NuMc' signature ($0C..$0F) doesn't collide with the
// SysParam block.
//
// NO MACHINE SELECTS false TODAY — all four call sites pass true.  Kept
// because it is the only record in the code of the 512Ke transition, which
// both primary sources document and a future compact machine will need.  Note
// the flag is also only HALF honoured: legacy_pram_addr() consults it, but the
// extended-command path (read_ext/write_ext) indexes all 256 bytes regardless,
// so a 20-byte machine would still have working extended commands it must not
// have.  Fix that before wiring one up.
//
// `defaults` is the PRAM the machine powers up with (NULL: all zero -- the
// Open Firmware machines, whose Mac OS keeps its PRAM in their NVRAM
// instead, of_nvram.h); a checkpoint restores over it.
// `seconds` is the clock's power-on value, a parameter: the description's
// `clock`, which the resolver took from the host (rtc_host_local_seconds).
rtc_t *rtc_init(struct object *node, struct scheduler *scheduler, bool extended, const pram_defaults_t *defaults,
                uint32_t seconds);

// The host's current local time as Mac seconds: what a resolver seeds a new
// machine's clock with.  The Mac RTC holds local time, not UTC: the OS shows
// the counter as-is and keeps the zone separately (the Map control panel's
// offset in extended PRAM).
uint32_t rtc_host_local_seconds(void);
// Load a saved RTC over one as built (rtc_checkpoint's block).
void rtc_load(rtc_t *rtc, checkpoint_t *checkpoint);

void rtc_delete(rtc_t *rtc);

void rtc_checkpoint(rtc_t *restrict rtc, checkpoint_t *checkpoint);

// === Operations ===

void rtc_input(rtc_t *restrict rtc, bool disable, bool clock, bool data);

// The clock and parameter RAM as a companion microcontroller keeps them
// (Egret, Cuda): an interface; rtc_store_ops is the RTC's own, its peer the
// rtc_t.  A holder's unconnected default (its own table) reads zero and
// drops writes.
typedef struct rtc_store_ops {
    uint32_t (*get_seconds)(void *peer);
    void (*set_seconds)(void *peer, uint32_t mac_seconds);
    uint8_t (*pram_read)(void *peer, uint8_t addr);
    void (*pram_write)(void *peer, uint8_t addr, uint8_t value);
} rtc_store_ops_t;
typedef struct rtc_store {
    const rtc_store_ops_t *ops;
    void *peer;
} rtc_store_t;
extern const rtc_store_ops_t rtc_store_ops;

// The RTC's outputs, connected by the board: the serial data pin it drives
// (VIA1 PB0 on the transceiver-RTC machines; every bit it shifts out is
// driven, rtc_deselect releases it high) and its 1 Hz output (one pulse a
// second; VIA1 CA2 there).  Unconnected on the Egret and Cuda machines.
line_t *rtc_data(rtc_t *rtc);
pulse_t *rtc_one_hz(rtc_t *rtc);

// /CE went high without a clock edge: the VIA driving it was reset, so the
// line floats to its pull-up.  The serial interface drops whatever transfer
// was in flight and releases the data line; the clock line floats high too,
// so the chip takes it as high (no edge until the guest drives it low).  The clock and PRAM are
// battery-backed and untouched -- the chip itself is not on /RESET.
void rtc_deselect(rtc_t *rtc);

// The VIA1 port-B bit assignment for the RTC is the same on every machine
// that wires it there -- PB0 rtcData, PB1 rtcClk, PB2 rtcEnb (active low, so
// it is `disable` in rtc_input's terms).  Six machines were each unpacking it
// inline, identically.  NULL-tolerant: the caller need not test cfg->rtc.
void rtc_via1_pb_output(rtc_t *restrict rtc, uint8_t port_b);

// Override the wall clock with an absolute Mac-epoch (1904) seconds value.
// Used by the `set-time` script command to make boot deterministic.
void rtc_set_seconds(rtc_t *restrict rtc, uint32_t mac_seconds);

// === Object-model accessors =================================================
//
// Read-only views and a controlled PRAM-write helper for the `rtc`
// object class. The PRAM read/write helpers honor the write-protect
// bit the same way the chip-level command stream does, so writes via
// the new path can't bypass software's read-only setting.

uint32_t rtc_get_seconds(const rtc_t *rtc);
bool rtc_get_read_only(const rtc_t *rtc);
uint8_t rtc_pram_read(const rtc_t *rtc, uint8_t addr);
// Returns true on success, false if the byte was rejected (read-only).
bool rtc_pram_write(rtc_t *rtc, uint8_t addr, uint8_t value);

// Put the 256 parameter-RAM bytes back to the content rtc_init gave them:
// zeroed, then the family's pram_defaults_t.  A hardware reset of the store
// (the Network Server's fail-safe button), so the write-protect bit does
// not gate it; the clock counter is not touched.
void rtc_pram_reset(rtc_t *rtc);

// The RTC's node in the machine's tree (its checkpoint block is keyed by
// the node's path, checkpoint_blocks.h).
struct object *rtc_object(rtc_t *self);

// What a configuration writes into parameter memory when the machine is built
// (config_seed.h): each byte becomes (byte & keep) | set over the factory
// defaults.  A construction parameter, so non-volatile state is set by
// construct from the description: a load replaces it, and a power cycle or a
// reset never sees it.
typedef struct rtc_pram_seed {
    uint8_t keep[256];
    uint8_t set[256];
} rtc_pram_seed_t;

// The RTC as the build engine makes it (machine_build.h): extended (the
// 256-byte PRAM) or not, its factory defaults and, when `seeded`, the
// configuration's records over them.  The board connects its outputs
// (rtc_data, rtc_one_hz).
typedef struct rtc_params {
    bool extended;
    const pram_defaults_t *defaults;
    bool seeded;
    rtc_pram_seed_t seed;
    uint32_t seconds; // the clock's power-on value (the description's `clock`)
} rtc_params_t;
struct class_desc;
extern const struct class_desc rtc_class;

#endif // RTC_H
