// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// object_order.h
// The order weights (object_set_order) of the root's children and of the
// machine node's children, in one table.  The SYSTEM tab lists them in this
// order.  It is display order only: power-on and reset visit the tree in
// attach order, which is the build's (object_power_on_tree).
//
// Siblings sort by (order, attach sequence), so two siblings that share a
// weight fall to whichever was attached first: the build's order, the same
// at a boot and at a restore of the same description.  Weights are not
// unique: via1 and via2 share one, and the nodes that take none (the
// interrupt router, the board, appletalk, the printers, and some families'
// controllers: cops, cuda, the IOPs) keep the default 0 and sort first in
// attach order.  Children inside one device keep local small numbers (a
// card's fb / monitor / regs / dac); those never meet siblings from elsewhere.
//
// The root's order is asserted by integration object-model-reorg, and the
// machine's is what the web frontend's SYSTEM tab shows: a renumbering must
// keep the sequence.

#ifndef OBJECT_ORDER_H
#define OBJECT_ORDER_H

// Children of the root (object_root()), in display order
enum {
    OBJ_ORDER_MACHINE = 0, // the machine sorts first
    OBJ_ORDER_CHECKPOINT = 20,
    OBJ_ORDER_PACING = 21,
    OBJ_ORDER_PREDECODE = 22,
    OBJ_ORDER_JIT = 23,
    OBJ_ORDER_RECORDER = 24,
    OBJ_ORDER_FILES = 30,
    OBJ_ORDER_LOG = 50,
    OBJ_ORDER_SHELL = 60,
    OBJ_ORDER_CATALOG = 70,
    OBJ_ORDER_APPLETALK = 100,
};

// Children of the machine node (machine_object()), in display order.  The
// printers (imagewriter) keep the default weight 0 and sort first.  A
// family's node of a given role (its I/O controller, its floppy) takes the
// role's weight: no machine has two.
enum {
    OBJ_ORDER_SCHEDULER = 9, // machine.scheduler, just before the CPU
    OBJ_ORDER_CPU = 10,
    OBJ_ORDER_DSP = 15, // the AV boards' DSP3210
    OBJ_ORDER_MEMORY = 20,
    OBJ_ORDER_ROM = 30,
    OBJ_ORDER_VIA = 40, // via1 and via2 share it: the same node kind, attached in index order
    OBJ_ORDER_DEBUG = 41, // machine.debug
    OBJ_ORDER_HOST_BRIDGE = 44, // grackle
    OBJ_ORDER_IO_CONTROLLER = 45, // rbv, oss, gc, amic, heathrow, psc
    OBJ_ORDER_NVRAM = 46,
    OBJ_ORDER_SCC = 50,
    OBJ_ORDER_RTC = 60,
    OBJ_ORDER_ADB = 70,
    OBJ_ORDER_FLOPPY = 80,
    OBJ_ORDER_SCSI = 90, // the primary bus (machine.scsi)
    OBJ_ORDER_SCSI_SECONDARY = 91, // scsi2, the Gossamer's atapi bus
    OBJ_ORDER_PROFILE = 92, // the Lisa's ProFile (hd)
    OBJ_ORDER_ATA = 93,
    OBJ_ORDER_ETHERNET = 94, // bmac
    OBJ_ORDER_NUBUS = 100,
    OBJ_ORDER_PCI = 101,
    OBJ_ORDER_SOUND = 110,
    OBJ_ORDER_SCREEN = 120,
    OBJ_ORDER_BOARD = 121, // the ANS's board node (keyswitch, power supplies)
    OBJ_ORDER_LCD = 122, // the ANS's front-panel LCD
    OBJ_ORDER_VIDEO = 123, // the on-board display
    OBJ_ORDER_VIDEO_IN = 125, // the AV boards' video input (vdc)
    OBJ_ORDER_AUDIO_IN = 126, // the AV boards' audio input
    OBJ_ORDER_POWER = 130, // the Lisa's soft power switch
};

#endif // OBJECT_ORDER_H
