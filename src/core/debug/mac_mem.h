// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// mac_mem.h
// Side-effect-free reads and writes of Mac-world addresses (low-memory
// globals and the like) for the debugger's Macintosh views.  An address is
// a 68K logical one, resolved through debug_mac_xlate (identity on 68K
// machines; the relocated low memory of the PowerPC machines), and accessed
// through the memory layer's debug path: no bus errors, no device side
// effects, no logpoint hooks.  With no machine, reads give 0 and writes do
// nothing.  The one set of these accessors (debug_mac.c, watch.c, debug.c).

#ifndef MAC_MEM_H
#define MAC_MEM_H

#include "debug.h" // debug_mac_xlate
#include "memory.h" // memory_debug_read_* / memory_debug_write_*
#include "system.h" // system_memory

#include <stdint.h>

// Read a byte / word / long at Mac-world address `addr`
static inline uint8_t mac_read8(uint32_t addr) {
    return system_memory() ? memory_debug_read_uint8(debug_mac_xlate(addr)) : 0;
}
static inline uint16_t mac_read16(uint32_t addr) {
    return system_memory() ? memory_debug_read_uint16(debug_mac_xlate(addr)) : 0;
}
static inline uint32_t mac_read32(uint32_t addr) {
    return system_memory() ? memory_debug_read_uint32(debug_mac_xlate(addr)) : 0;
}

// Write a byte / word / long at Mac-world address `addr`.  The translation
// is load-bearing on the PowerPC machines: an untranslated write to $0828
// lands in the framebuffer carve-out instead of MTemp.
static inline void mac_write8(uint32_t addr, uint8_t value) {
    if (system_memory())
        memory_debug_write_uint8(debug_mac_xlate(addr), value);
}
static inline void mac_write16(uint32_t addr, uint16_t value) {
    if (system_memory())
        memory_debug_write_uint16(debug_mac_xlate(addr), value);
}
static inline void mac_write32(uint32_t addr, uint32_t value) {
    if (system_memory())
        memory_debug_write_uint32(debug_mac_xlate(addr), value);
}

#endif // MAC_MEM_H
