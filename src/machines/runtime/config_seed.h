// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// config_seed.h
// The parameter-memory records that follow from a configuration: non-volatile
// state, set by the construct of the chip that holds the store, from the
// description (the RTC's from its parameters, rtc_params_t.seed; an Open
// Firmware NVRAM's and the Lisa's by their holders' constructs).  A restore's
// load replaces them; a reset or a power cycle never sees them, after which
// the store is the guest's.
//
// Two stores carry the same 256-byte Mac OS PRAM image: the RTC's (68k Macs,
// the PDM Power Macs) and the XPRAM partition of an Open Firmware machine's
// NVRAM.  The records are the same bytes in both; only where they are written
// differs.

#ifndef GS_MACHINES_RUNTIME_CONFIG_SEED_H
#define GS_MACHINES_RUNTIME_CONFIG_SEED_H

#include <stdbool.h>
#include <stdint.h>

#include "machine_config_decl.h"
#include "machine_params.h"
#include "rtc.h"

struct hw_profile;

// The parameter-memory records of every machine whose Mac OS PRAM is the
// RTC's, as the RTC's construction parameter (rtc_params_t.seed): the default
// startup device (Start Manager record, SCSI driver refnum), SysParam (valid,
// with AppleTalk's on/off state as port B use and the mouse tracking slowed
// to no acceleration), the addressing mode (MMFlags bit 0) and each NuBus
// card's startup video mode (its slot record, from the seat its slot is
// built with).  Pure: a function of the profile and the description (and
// its slot table).
void mac_pram_seed(const struct hw_profile *profile, const machine_desc_t *d, const machine_slots_t *slots,
                   rtc_pram_seed_t *seed);

// Write the same SysParam (AppleTalk record, mouse tracking) into a 256-byte
// XPRAM image (an Open Firmware machine's NVRAM partition), around the
// SysParam of `pram` (the family's measured defaults).  The startup device
// there is the family's own of_nvram_set_startup_scsi.
void mac_seed_xpram_sysparam(uint8_t xpram[256], const machine_desc_t *d, const pram_defaults_t *pram);

// mac_seed_startup_scsi_id's two answers that are not an ID (sentinels,
// not errors).
#define SEED_STARTUP_NONE  (-1) // "no default", or a device on another bus
#define SEED_STARTUP_UNSET (-2) // the configuration says nothing: keep the factory record

// The startup SCSI ID the configuration names on the bus the ROM's record
// addresses (the profile's first storage bus), SEED_STARTUP_NONE or
// SEED_STARTUP_UNSET.
int mac_seed_startup_scsi_id(const struct hw_profile *profile, const machine_desc_t *d);

// The bus and unit of the configuration's startup device, whose bay the
// description names by path; NULL with none.
const storage_bus_decl_t *mac_seed_startup_bus(const struct hw_profile *profile, const machine_desc_t *d,
                                               int *unit);

struct of_nvram_defaults;

// The head of an Open Firmware machine's seeding, done by the construct of
// the chip that holds the NVRAM: the SysParam records into the NVRAM's XPRAM
// partition (mac_seed_xpram_sysparam, around d->pram) and, when the
// configuration names a SCSI startup device on bus "scsi", the family's
// startup record (of_nvram_set_startup_scsi).
void mac_seed_of_nvram(uint8_t *nv, const struct hw_profile *profile, const machine_desc_t *desc,
                       const struct of_nvram_defaults *d);

// The tail of that seeding: the configuration's own Open Firmware variables
// ("nvram"), applied last so its boot-device wins over the records before.
// machine_config_resolve set each on a factory store already, so a failure
// here is a bug and is logged.
void mac_seed_of_config_vars(uint8_t *nv, const machine_desc_t *d);

#endif // GS_MACHINES_RUNTIME_CONFIG_SEED_H
