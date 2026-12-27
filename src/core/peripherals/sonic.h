// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// sonic.h
// National Semiconductor DP83932 SONIC Ethernet controller — the Quadra
// generation's NIC, machine-independent so the later NIC-equipped machines
// can reuse it.
//
// Scope: the full 16-bit register file with the semantics Apple's ROM
// self-tests pin (OS/StartMgr/UnivTestEnv/SONIC_*.c — register bit-march
// quirks, CAM load/readback via descriptor DMA, interrupt mask/status gating,
// MAC/ENDEC/transceiver loopback through the real RRA/RDA/TDA linked-list
// buffer management, DP83932B datasheet §3/§4), and the cable: a
// non-loopback transmission goes on the attached link, and a frame off the
// cable (sonic_wire_rx) passes the address filter into the receive buffers.

#ifndef SONIC_H
#define SONIC_H

#include "checkpoint.h"
#include "dma_mem.h"
#include "ether_common.h"
#include "line.h"

#include <stdbool.h>
#include <stdint.h>

typedef struct sonic sonic_t;

// Bus-master memory hooks: SONIC DMAs descriptors and packet data to/from
// guest-PHYSICAL memory (no IOMMU on this family).  Width is 1, 2, or 4 bytes;
// values are big-endian guest data in host integers. When no hooks are
// installed the chip uses the machine bus (memory_phys_read* /
// memory_phys_write*); unit tests install mock hooks over a flat buffer.
// (The pair of typedefs that used to live here is now the shared
// dma_mem_port_t -- one port type for every bus-master engine.)

sonic_t *sonic_init(void);
// Load a saved SONIC over one as built (sonic_checkpoint's block).
void sonic_load(sonic_t *s, checkpoint_t *cp);
void sonic_delete(sonic_t *s);
void sonic_checkpoint(sonic_t *s, checkpoint_t *cp);

// The INT output, active high (line.h); wired active-low to VIA2 PA0 on the
// Quadras by the machine.
line_t *sonic_irq(sonic_t *s);
void sonic_set_memory_port(sonic_t *s, const dma_mem_port_t *port); // copied; NULL unbinds

// Register file access (reg = RA5..RA0, i.e. the byte offset already
// divided by the board's 4-byte register spacing).
uint16_t sonic_reg_read(sonic_t *s, uint32_t reg);
void sonic_reg_write(sonic_t *s, uint32_t reg, uint16_t value);

// Hardware reset (power-on / RESET line).
void sonic_hard_reset(sonic_t *s);

// The cable (ether_common.h): the link the transmitter puts each frame on
// (not in a loopback mode; NULL: none), and the link whose far end delivers
// into sonic_wire_rx.
void sonic_attach_wire(sonic_t *s, const ether_link_t *wire);
ether_link_t sonic_rx_link(sonic_t *s);

// A frame arrives on the cable (destination address first, no FCS).  It
// passes the receiver's enable and the address filter (promiscuous,
// broadcast, all-multicast, the CAM) and goes through the receive buffer
// management, or is dropped; true when it was delivered.
bool sonic_wire_rx(sonic_t *s, const uint8_t *frame, int len);

#endif // SONIC_H
