// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// ram_banks.h
// The banked-RAM decode every memory controller here shares, 68k and
// PowerPC alike: a controller places its DRAM banks (from its registers, or
// from the board's straps once), and the RAM shows as windows of host memory
// -- [base, base + len) shows `size` bytes from `host`, repeating, so an
// undersized bank aliases through its window (the boot ROMs size a bank by
// parking it on a window boundary and finding where its image repeats).
// Where two windows meet, the later one wins; a page no window covers is
// empty (reads 0, outside any bus-error range), so an empty bank never
// echoes a sizing probe's signature.  What differs per controller is only
// how its registers or straps yield the windows.
//
// The decode is a claim (memory.h) over the controller's reach: nothing
// until the first decode, then the windows of the last one -- a snapshot,
// so a register written while the decode is held (a ROM overlay over low
// memory) takes effect at the next decode, not at the next page lookup.
// Not saved: a controller decodes again from its restored registers.

#ifndef GS_MACHINES_RUNTIME_RAM_BANKS_H
#define GS_MACHINES_RUNTIME_RAM_BANKS_H

#include <stdbool.h>
#include <stdint.h>

struct memory;
struct memory_bus_err_window;

// === Constants ==============================================================

#define RAM_BANKS_WINDOWS 16

// === Type Definitions =======================================================

// One DRAM bank as a memory controller places it.
typedef struct ram_bank {
    uint32_t start; // the physical address the controller decodes it from
    uint32_t size; // installed bytes (0 = an empty bank)
    uint8_t *host; // its bytes
} ram_bank_t;

// One window of the decode: [base, base + len) shows `size` bytes from
// `host`, repeating (`size` a whole number of pages).
typedef struct ram_window {
    uint32_t base, len;
    uint8_t *host;
    uint32_t size;
} ram_window_t;

// A controller's RAM decode: the claim's owner.
typedef struct ram_banks {
    struct memory *map;
    uint32_t base, reach; // the claim's span
    bool decoded;
    int n;
    ram_window_t w[RAM_BANKS_WINDOWS];
    // Optional: the CPU's address decode the board declares with its RAM
    // (decode_claim_t.cpu_decode), and its owner.
    void (*cpu_decode)(void *owner, uint32_t *addr_mask, struct memory_bus_err_window *win);
    void *cpu_owner;
} ram_banks_t;

// === Lifecycle ==============================================================

// Register the claim over [base, base + reach) at board level, once, at
// construction.  Nothing shows until the first decode.
void ram_banks_claim(struct memory *map, ram_banks_t *r, uint32_t base, uint32_t reach, const char *name);

// The same, the claim also declaring the CPU's address decode (memory.h,
// decode_claim_t.cpu_decode), `fn` called with `owner`.
void ram_banks_claim_cpu(struct memory *map, ram_banks_t *r, uint32_t base, uint32_t reach, const char *name,
                         void (*fn)(void *owner, uint32_t *addr_mask, struct memory_bus_err_window *win), void *owner);

// === Operations =============================================================

// Decode: the RAM shows these windows from now on (at most
// RAM_BANKS_WINDOWS).  A CPU whose translation caches host pages (the 040
// MMU) is the caller's to flush.
void ram_banks_decode(ram_banks_t *r, const ram_window_t *w, int n);

// Decode a controller's bank placement.  A populated bank decodes from its
// start up to whichever populated bank starts next above it, or `window`
// bytes if none does, and mirrors its size through that span.  `span` (0:
// none) caps every bank's decode at the controller's reach.
void ram_banks_place(ram_banks_t *r, const ram_bank_t *banks, int count, uint32_t window, uint32_t span);

// The host page the decode shows at `addr`, NULL where nothing does (an
// inspection; the claim's resolve is the same lookup).
uint8_t *ram_banks_host(const ram_banks_t *r, uint32_t addr);

#endif // GS_MACHINES_RUNTIME_RAM_BANKS_H
