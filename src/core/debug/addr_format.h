// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// addr_format.h
// Unified address parsing and formatting for logical/physical addresses.
// Provides Motorola-convention $ hex prefix and L:/P: address space qualifiers.

#ifndef ADDR_FORMAT_H
#define ADDR_FORMAT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Address space qualifier
typedef enum {
    ADDR_SPACE_LOGICAL, // default — address as seen by CPU (MMU-translated)
    ADDR_SPACE_PHYSICAL // physical bus address (bypass MMU)
} addr_space_t;

// Parse an address string with optional L:/P: prefix and $/0x notation.
// Returns true on success, fills out addr and space.
// Handles: "$408000", "0x408000", "L:$408000", "P:0x408000", "408000", and
// "$pc"/"$d0"-style 68K register names (debug_cpu_register_value).
// Bare numbers without prefix are parsed as hexadecimal.
bool parse_address(const char *str, uint32_t *addr_out, addr_space_t *space_out);

// Format a logical address for display: "$XXXXXXXX" while the MMU is off,
// "L:$XXXXXXXX P:$XXXXXXXX" (or "P:????????" when it does not translate)
// while it is on.  Used by disasm, examine, etc.  Returns the number of
// characters written.
int format_address_pair(char *buf, size_t buf_size, uint32_t logical_addr);

#endif // ADDR_FORMAT_H
