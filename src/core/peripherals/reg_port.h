// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// reg_port.h
// A chip's register interface in its own terms: a register number as the
// chip's datasheet numbers its register-select pins or register file, and
// the chip's native data width.  The chip knows no address, byte lane or
// board: the object that decodes it (a board's I/O island, an I/O chip, a
// bridge) owns all of that and calls the port.

#ifndef GS_CORE_PERIPHERALS_REG_PORT_H
#define GS_CORE_PERIPHERALS_REG_PORT_H

#include <stdbool.h>
#include <stdint.h>

// An 8-bit chip's registers.  `peek` is an inspection: the value a read
// would return, with none of its side effects.  The DMA-acknowledge entries
// serve a /DACK cycle, which addresses no register; NULL for a chip with
// none (a DACK row then reads the island's unmapped value and drops the
// write).
typedef struct reg_port8 {
    uint8_t (*read)(void *chip, unsigned reg, bool peek);
    void (*write)(void *chip, unsigned reg, uint8_t value);
    uint8_t (*dack_read)(void *chip, bool peek);
    void (*dack_write)(void *chip, uint8_t value);
} reg_port8_t;

#endif // GS_CORE_PERIPHERALS_REG_PORT_H
