// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// debug_mac.h
// Mac-specific debugging interface: trap names, global variable lookup, and process inspection.

#ifndef DEBUG_MAC_H
#define DEBUG_MAC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Returns the name of a Mac OS A-trap opcode ("_GetResource"), or "_XXXX"
// hex for an unknown one.  A known name points into the static table; an
// unknown one is written into `buf` (8 bytes suffice) and `buf` returned.
// Defined in mac_traps_data.c, beside its table.
const char *debug_mac_atrap_name(uint16_t trap, char *buf, size_t buf_size);

// Whether Macintosh trap names and low-memory globals apply to the machine
// being debugged.  The emulator installs g_debug_mac_world_fn (debug.c:
// debug.mac.mode, "auto" = every Macintosh, and a Lisa only while it runs
// MacWorks); with none installed -- the standalone tools, the unit tests --
// they always apply.  The disassembler shows a line-A word as LINEA when
// they do not.  Both defined in mac_traps_data.c.
extern bool (*g_debug_mac_world_fn)(void);
bool debug_mac_naming_active(void);

// Initializes the Mac debug subsystem

// Prints process information (same as 'pi' debugger command)
void debug_mac_print_process_info(void);

// Looks up a global variable address by name, returns 0 if not found
uint32_t debug_mac_lookup_global_address(const char *name);

// Reverse-lookup: given an address, return the global's name (or NULL).
// Used by the `re` disassembler to annotate absolute-address operands in
// the low-memory globals range.  Returns a pointer to the static name
// string (no caller-side free).
const char *debug_mac_lookup_global_name(uint32_t address);

// Prints target 68K backtrace by walking stack frames
void debug_mac_print_target_backtrace(void);

// Prints current Mac application process info with header
void debug_mac_print_process_info_header(void);

#endif // DEBUG_MAC_H
