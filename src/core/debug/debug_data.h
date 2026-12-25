// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// debug_data.h
// The classic Mac OS reference tables the debugger and the offline tools
// (tools/disasm, tools/dump) share: low-memory globals (mac_globals_data.c)
// and A-trap names (mac_traps_data.c).  One declaration of each table's
// type, so no translation unit re-declares its shape.

#ifndef DEBUG_DATA_H
#define DEBUG_DATA_H

#include <stddef.h>
#include <stdint.h>

// === Low-memory globals ======================================================

// One named low-memory global.  The table keeps Inside Macintosh's own
// entries, in address order, so several names can cover the same bytes
// (an alias, or a region marker spanning its fields); a size <= 0 marks
// a region with no fixed size.
typedef struct mac_global_info {
    const char *name;
    uint32_t address;
    int size; // bytes
    const char *description;
} mac_global_info_t;

extern const mac_global_info_t mac_global_vars[];
extern const size_t mac_global_vars_count;

// Find a global by name, ignoring case (MMU32bit finds MMU32Bit).  A name the
// table lists twice resolves to its first entry in table order.  O(log n).
// NULL when unknown.
const mac_global_info_t *mac_global_find(const char *name);

// The globals the emulator's own code reads (the machine watch, Mac OS
// detection), by id: their addresses come from the table above, so the
// table is the one place that knows them.
typedef enum mac_global_id {
    MG_TICKS, // Ticks
    MG_CUR_AP_NAME, // CurApName
    MG_DS_ERR_CODE, // DSErrCode
    MG_ROM_BASE, // ROMBase
    MG_SYS_ZONE, // SysZone
    MG_APPL_ZONE, // ApplZone
    MG_COUNT
} mac_global_id_t;

// The address of global `id` (resolved once, at program load)
uint32_t mac_global_addr(mac_global_id_t id);

// === A-traps =================================================================

// One A-trap opcode and its name.  The table is sorted by `trap`, strictly
// ascending (mac_traps_data.c looks it up by binary search), and lists every
// flag-bit variant of an OS trap explicitly ($A02E, $A12E, ... for _BlockMove).
typedef struct mac_trap_info {
    const char *name;
    uint16_t trap;
} mac_trap_info_t;

extern const mac_trap_info_t macos_atraps[];
extern const size_t macos_atraps_count;

#endif // DEBUG_DATA_H
