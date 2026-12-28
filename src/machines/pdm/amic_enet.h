// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// amic_enet.h
// The AMIC's Ethernet DMA (amic_enet.c): the datapath between the MACE core
// in Curio and the AMIC's DMA window on the Power Macintosh 6100/7100/8100.
//
//   * Receive: a ring of 192 pages of 256 bytes at window +$0000.  The
//     engine stores each frame from the start of the page at the head
//     pointer: the frame (FCS included) at page + 8, then the four MACE
//     receive-status bytes at page + 0 in the order RFS1 RFS0 RFS3 RFS2,
//     then it moves the head past the frame's pages and sets the channel's
//     interrupt flag.  Software consumes pages and moves the tail; head ==
//     tail is an empty ring.  A frame that would run the head into the tail
//     stops the channel with OVRRUN set; the frame waits in the MACE.
//   * Transmit: two register sets, each a 12-bit byte count with a fixed
//     2 KB buffer (set 0 at window +$14000, set 1 at +$14800).  A set whose
//     count is non-zero is loaded; while RUN is set the engine hands each
//     loaded set's bytes to the MACE transmit FIFO with an EOF, zeroes the
//     count and sets the interrupt flag.  The control register's bits 5/6
//     read 1 while set 0/1 is empty.
//
// The register offsets are those of the AMIC DMA register file
// ($50F31000 + offset).  Timing and interrupts are the AMIC's: the caller
// paces the steps and recomputes its interrupt summary after every call.
//
// Contract: docs/internals/machines/pdm/amic.md, "Ethernet DMA"; the
// hardware: docs/reference/machines/pdm/amic.md.

#ifndef GS_MACHINES_PDM_AMIC_ENET_H
#define GS_MACHINES_PDM_AMIC_ENET_H

#include "dma_mem.h"

#include <stdbool.h>
#include <stdint.h>

struct mace;

// Register offsets in the AMIC DMA register file
#define AMIC_ENET_TX_CTRL 0x0C20u // transmit control/status
#define AMIC_ENET_RX_CTRL 0x1028u // receive control/status
#define AMIC_ENET_RX_HEAD 0x1030u // receive head page (the engine's)
#define AMIC_ENET_RX_TAIL 0x1034u // receive tail page (software's)
#define AMIC_ENET_TX_CNT0 0x1044u // set 0 count, high byte (+1 low byte)
#define AMIC_ENET_TX_CNT1 0x1054u // set 1 count, high byte (+1 low byte)

// Control bits (the AMIC channel vocabulary)
#define AMIC_ENET_RST    0x01u // reset: stops the channel, clears its flags
#define AMIC_ENET_RUN    0x02u
#define AMIC_ENET_IE     0x08u
#define AMIC_ENET_SET0   0x20u // transmit: set 0 empty (read-only)
#define AMIC_ENET_SET1   0x40u // transmit: set 1 empty (read-only)
#define AMIC_ENET_OVRRUN 0x40u // receive: the ring was full (write 1 to clear)
#define AMIC_ENET_IF     0x80u // interrupt flag (write 1 to clear)

// Window layout
#define AMIC_ENET_RX_PAGES    192u // the receive ring, page indices 0..$BF
#define AMIC_ENET_PAGE        256u
#define AMIC_ENET_RX_HDR      8u // status (4) and four unused bytes before the frame
#define AMIC_ENET_TX_BUF      0x14000u // set 0's buffer; set 1's follows
#define AMIC_ENET_TX_BUF_SIZE 0x800u

// The engine's registers: plain data, saved with the AMIC's register file.
typedef struct amic_enet_regs {
    uint8_t rx_ctrl, rx_head, rx_tail;
    uint8_t tx_ctrl;
    uint16_t tx_count[2];
    uint8_t tx_next; // the set the engine serves first
    uint8_t reserved;
} amic_enet_regs_t;

// The engine as built: its registers (the AMIC's), the MACE core it feeds
// and drains, and the memory port its window is reached through.
typedef struct amic_enet {
    amic_enet_regs_t *r;
    struct mace *mace;
    dma_mem_port_t mem;
} amic_enet_t;

// /RESET: both channels stopped, the ring empty, both sets empty.
void amic_enet_reset(amic_enet_t *e);

// The register file.  `peek` reads without side effects (a read of the
// transmit control register clears its interrupt flag).
uint8_t amic_enet_read(amic_enet_t *e, uint32_t off, bool peek);
void amic_enet_write(amic_enet_t *e, uint32_t off, uint8_t value);
// True when `off` is one of the engine's registers.
bool amic_enet_decodes(uint32_t off);

// The receive channel can take the frame waiting in the MACE now.
bool amic_enet_rx_wanted(const amic_enet_t *e);
// Store the waiting frame in the ring at `window` (the DMA window's
// physical base); false when none moved (channel stopped, nothing waiting,
// or the ring full -- which sets OVRRUN and the interrupt flag).
bool amic_enet_rx_step(amic_enet_t *e, uint32_t window);

// A loaded set waits and the MACE takes a frame now.
bool amic_enet_tx_wanted(const amic_enet_t *e);
// Hand the next loaded set to the MACE; false when none moved.
bool amic_enet_tx_step(amic_enet_t *e, uint32_t window);

// The channels' interrupt requests, IF & IE: bit 4 receive, bit 5 transmit
// (their bits in the AMIC's DMA flag summary).
uint8_t amic_enet_irq_bits(const amic_enet_t *e);

#endif // GS_MACHINES_PDM_AMIC_ENET_H
