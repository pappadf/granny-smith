// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// ragepro.h
// What a board says about the ATI Rage Pro soldered to it (ragepro.c).

#ifndef RAGEPRO_H
#define RAGEPRO_H

#include "pci_card.h"

#include <stdint.h>

// The chip revisions fitted, as the PCI header and CONFIG_CHIP_ID give them.
#define RAGEPRO_REVISION_PRO   0x5Cu // 3D Rage Pro
#define RAGEPRO_REVISION_TURBO 0x7Cu // Rage Pro Turbo, what the card is built as

// `dev`, a Rage Pro, is of `revision` (one of the above).  Before the machine
// runs.
void ragepro_set_revision(pci_device_t *dev, uint8_t revision);

#endif // RAGEPRO_H
