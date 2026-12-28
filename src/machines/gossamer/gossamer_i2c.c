// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// gossamer_i2c.c
// The I2C bus behind Cuda on the beige G3 — the only I2C master the ROM
// and every driver use (Apple AppleCuda IIC calls; NetBSD cuda.c).  It
// carries:
//
//   * three SDRAM SPD EEPROMs, one per DIMM slot, at 7-bit $50/$51/$52
//     (8-bit $A0/$A2/$A4).  The boot program sizes RAM from them and from
//     nothing else: an empty slot NAKs (Cuda answers with an error
//     packet), a populated one returns the JEDEC SDRAM SPD bytes the ROM
//     turns into Grackle bank registers.  "A machine with no valid SPD
//     data does not size its RAM";
//   * the personality card's ID EEPROM at 7-bit $53 (8-bit $A6), from
//     which Open Firmware builds the /perch node (Whisper: `0F AA 55 AA
//     "Whisper" 00 .. 02`, the rest of the first 32 bytes zero, then $FF);
//   * the TDA7433 audio processor at 8-bit $8A, written by every audio
//     driver when /perch exists.  On the beige G3 it sits between the codec
//     and the jacks: the codec passes sound through its output A (its
//     driver keeps output C muted), and the TDA7433's volume and front
//     attenuators set what the internal speaker plays (gos_tda7433_gains).
//
// The SPD image is the JEDEC 168-pin SDRAM layout (bytes 0-63), built
// from the DIMM geometry the profile's RAM size decomposes into: PC66
// class parts (10 ns tCK, CAS latency 2/3 — the developer note's "100
// MHz/10 ns or faster ... CAS latency of 3 ... burst length at least 4"),
// four internal banks, 64 data bits, no parity/ECC.

#include "gossamer.h"

#include "checkpoint.h"
#include "chip_classes.h"
#include "cuda.h"
#include "log.h"
#include "machine_build.h"
#include "machine_irq.h"

#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

LOG_CLASS(i2c_bus);

#define SPD_ADDR0    0xA0u // 8-bit address of DIMM 0's SPD; DIMM k at +2k
#define PERCH_ADDR   0xA6u
#define TDA7433_ADDR 0x8Au
// Its registers (the subaddress byte's low bits; bit 4 auto-increments):
// the input register's bits 1:0 select the input (3 = none: mute), the
// volume's low 7 bits are 32 - dB (0 = +32 dB, $20 = 0 dB, $6F = -79 dB),
// and each speaker attenuator's bits 4:0 are 1.5 dB steps (0 to -37.5 dB)
// with bit 5 muting the channel.  Registers 3 and 5 (left and right front)
// feed the internal speaker, 4 and 6 (rear) the line-out jack.
#define TDA7433_INPUT    0u
#define TDA7433_VOLUME   1u
#define TDA7433_TONE     2u
#define TDA7433_ATT_LF   3u
#define TDA7433_ATT_RF   5u
#define TDA7433_ATT_MUTE 0x20u

// One standard DIMM type, by size: rows/columns of its 64-Mbit/128-Mbit
// SDRAM parts, sides, bytes per side.  4 internal banks, x8 organisation
// (8 chips per 64-bit side).
typedef struct dimm_type {
    uint32_t mb;
    uint8_t sides, rows, cols;
} dimm_type_t;

static const dimm_type_t k_dimm_types[] = {
    {256, 2, 12, 10}, // 2 x 128 MB (128-Mbit parts)
    {128, 2, 12, 9 }, // 2 x 64 MB (64-Mbit x8)
    {64,  1, 12, 9 }, // 1 x 64 MB
    {32,  1, 12, 8 }, // 1 x 32 MB (reported as x8 parts, like the others: spd[13])
};

// Bytes per side of a geometry: 2^(rows+cols) locations x 4 banks x 8 bytes.
static uint32_t side_bytes(uint8_t rows, uint8_t cols) {
    return (1u << (rows + cols)) * 4u * 8u;
}

// Decompose the RAM size into at most three DIMMs, largest first.
static void carve_dimms(gos_i2c_t *bus, config_t *cfg) {
    gos_dimm_t *const *dimm = bus->dimm;
    for (unsigned k = 0; k < GOS_DIMMS; k++) {
        dimm[k]->side_bytes = 0;
        dimm[k]->sides = dimm[k]->rows = dimm[k]->cols = 0;
    }
    uint32_t left_mb = memory_ram_size(cfg->memory_map) >> 20;
    for (unsigned k = 0; k < GOS_DIMMS && left_mb; k++) {
        for (size_t t = 0; t < sizeof(k_dimm_types) / sizeof(k_dimm_types[0]); t++) {
            const dimm_type_t *d = &k_dimm_types[t];
            // Take the largest module that fits and leaves a remainder the
            // remaining slots can still hold (<= 256 MB each).
            unsigned slots_after = GOS_DIMMS - k - 1;
            if (d->mb > left_mb || left_mb - d->mb > slots_after * 256u)
                continue;
            dimm[k]->sides = d->sides;
            dimm[k]->rows = d->rows;
            dimm[k]->cols = d->cols;
            dimm[k]->side_bytes = side_bytes(d->rows, d->cols);
            left_mb -= d->mb;
            break;
        }
    }
    if (left_mb)
        LOG(0, "RAM size %u MB does not decompose into three SDRAM DIMMs; %u MB is not presented",
            memory_ram_size(cfg->memory_map) >> 20, left_mb);
}

// The JEDEC SDRAM SPD bytes for one DIMM.
static void build_spd(uint8_t *spd, const gos_dimm_t *d) {
    memset(spd, 0xFF, GOS_SPD_SIZE);
    memset(spd, 0, 128);
    uint32_t mb_side = d->side_bytes >> 20;
    spd[0] = 0x80; // bytes written by the manufacturer
    spd[1] = 0x08; // log2(total EEPROM bytes) = 256
    spd[2] = 0x04; // memory type: SDRAM
    spd[3] = d->rows; // row address bits
    spd[4] = d->cols; // column address bits
    spd[5] = d->sides; // module rows (physical banks)
    spd[6] = 64; // data width
    spd[7] = 0;
    spd[8] = 0x01; // LVTTL
    spd[9] = 0xA0; // tCK at the highest CAS latency: 10.0 ns
    spd[10] = 0x60; // tAC: 6 ns
    spd[11] = 0x00; // no parity / ECC
    spd[12] = 0x80; // refresh: 15.625 us, self-refresh
    spd[13] = 0x08; // primary SDRAM width x8
    spd[14] = 0x00; // no ECC width
    spd[15] = 0x01; // tCCD 1 clock
    spd[16] = 0x8F; // burst lengths 1, 2, 4, 8, full page
    spd[17] = 0x04; // four internal banks
    spd[18] = 0x06; // CAS latencies 2 and 3
    spd[19] = 0x01; // CS latency 0
    spd[20] = 0x01; // WE latency 0
    spd[21] = 0x00; // unbuffered
    spd[22] = 0x0E; // precharge-all, auto-precharge, early RAS#
    spd[23] = 0xA0; // tCK at CL-1
    spd[24] = 0x60;
    spd[27] = 0x14; // tRP 20 ns
    spd[28] = 0x10; // tRRD 16 ns
    spd[29] = 0x14; // tRCD 20 ns
    spd[30] = 0x32; // tRAS 50 ns
    // Module-row density: one bit per power of two from 4 MB (bit 0).
    uint8_t dens = 0;
    for (unsigned b = 0; b < 8; b++)
        if ((4u << b) == mb_side)
            dens = (uint8_t)(1u << b);
    spd[31] = dens;
    spd[32] = 0x20; // command/address setup
    spd[33] = 0x10;
    spd[34] = 0x20; // data setup
    spd[35] = 0x10;
    spd[62] = 0x12; // SPD revision 1.2
    uint32_t sum = 0;
    for (int i = 0; i < 63; i++)
        sum += spd[i];
    spd[63] = (uint8_t)sum;
    memcpy(&spd[73], "GS-SDRAM-PC66", 13); // module part number (ASCII)
}

// The bus at power-on: the DIMMs carved from the profile's RAM size and
// their SPD bytes, the TDA7433 at unity, the PERCH EEPROM image.
static void gos_i2c_init(gos_i2c_t *bus, config_t *cfg) {
    carve_dimms(bus, cfg);
    memset(bus->ptr, 0, sizeof(bus->ptr));
    for (unsigned k = 0; k < GOS_DIMMS; k++) {
        gos_dimm_t *d = bus->dimm[k];
        memset(d->spd, 0, sizeof(d->spd));
        if (d->side_bytes)
            build_spd(d->spd, d);
        LOG(2, "DIMM %u: %u side(s) of %u MB (rows %u cols %u)", k, d->sides, d->side_bytes >> 20, d->rows, d->cols);
    }
    // The TDA7433 at unity until a driver programs it: volume 0 dB (code
    // $20), tone flat, every attenuator at 0 dB and unmuted.
    gos_tda7433_t *tda = bus->tda7433;
    memset(tda->reg, 0, sizeof(tda->reg));
    tda->reg[TDA7433_VOLUME] = 0x20;
    tda->reg[TDA7433_TONE] = 0xFF;
    const uint8_t *id = gos_board(cfg)->perch_eeprom;
    gos_perch_t *perch = bus->perch;
    memset(perch->rom, 0xFF, sizeof(perch->rom));
    perch->present = false;
    if (id) {
        memset(perch->rom, 0, 32);
        memcpy(perch->rom, id, 16);
        perch->present = true;
    }
}

void gos_tda7433_gains(void *ctx, uint32_t *gl_x65536, uint32_t *gr_x65536, bool *mute) {
    const uint8_t *r = ((const gos_tda7433_t *)ctx)->reg;
    // Input code 3 selects no input: the driver's mute (it ORs 2 into its
    // input 1); both fronts muted is one too.
    if ((r[TDA7433_INPUT] & 3u) == 3u ||
        ((r[TDA7433_ATT_LF] & TDA7433_ATT_MUTE) && (r[TDA7433_ATT_RF] & TDA7433_ATT_MUTE)))
        *mute = true;
    if (*mute)
        return;
    double vol_db = 32.0 - (double)(r[TDA7433_VOLUME] & 0x7Fu);
    double l_db = vol_db - 1.5 * (double)(r[TDA7433_ATT_LF] & 0x1Fu);
    double r_db = vol_db - 1.5 * (double)(r[TDA7433_ATT_RF] & 0x1Fu);
    double gl = (r[TDA7433_ATT_LF] & TDA7433_ATT_MUTE) ? 0.0 : pow(10.0, l_db / 20.0);
    double gr = (r[TDA7433_ATT_RF] & TDA7433_ATT_MUTE) ? 0.0 : pow(10.0, r_db / 20.0);
    *gl_x65536 = (uint32_t)((double)*gl_x65536 * gl + 0.5);
    *gr_x65536 = (uint32_t)((double)*gr_x65536 * gr + 0.5);
}

// Which EEPROM an 8-bit address names (NULL = nobody answers).
static const uint8_t *eeprom_at(const gos_i2c_t *bus, uint8_t addr8) {
    uint8_t a = addr8 & 0xFEu;
    if (a >= SPD_ADDR0 && a < SPD_ADDR0 + 2u * GOS_DIMMS) {
        const gos_dimm_t *d = bus->dimm[(a - SPD_ADDR0) >> 1];
        return d->side_bytes ? d->spd : NULL;
    }
    if (a == PERCH_ADDR && bus->perch->present)
        return bus->perch->rom;
    return NULL;
}

// The address counter of the EEPROM an 8-bit address names (the DIMMs in
// slot order, then the PERCH card); call only for an address eeprom_at answers.
static uint8_t *eeprom_ptr(gos_i2c_t *bus, uint8_t addr8) {
    uint8_t a = addr8 & 0xFEu;
    if (a >= SPD_ADDR0 && a < SPD_ADDR0 + 2u * GOS_DIMMS)
        return &bus->ptr[(a - SPD_ADDR0) >> 1];
    return &bus->ptr[GOS_DIMMS];
}

int gos_i2c_read(void *ctx, uint8_t addr8, bool has_sub, uint8_t sub, uint8_t *out, int max) {
    gos_i2c_t *bus = (gos_i2c_t *)ctx;
    const uint8_t *rom = eeprom_at(bus, addr8);
    if (!rom) {
        LOG(3, "read $%02X: no device (NAK)", addr8);
        return CUDA_I2C_NAK;
    }
    uint8_t *ptr = eeprom_ptr(bus, addr8);
    if (has_sub)
        *ptr = sub;
    // An EEPROM streams sequentially from its pointer (wrapping at 256)
    // for as long as the master keeps clocking; the host stops the Cuda
    // transfer once it has its count.  Serve as much as the reply buffer
    // holds: Open Firmware's /perch probe reads more than 32 bytes and
    // treats a short reply as a missing card.
    int n = max < GOS_SPD_SIZE ? max : GOS_SPD_SIZE;
    for (int i = 0; i < n; i++)
        out[i] = rom[(uint8_t)(*ptr + i)];
    if (n > 0)
        LOG(3, "read $%02X sub $%02X -> $%02X $%02X $%02X $%02X", addr8, *ptr, out[0], n > 1 ? out[1] : 0,
            n > 2 ? out[2] : 0, n > 3 ? out[3] : 0);
    *ptr = (uint8_t)(*ptr + n); // the counter advances with every byte clocked out
    return n;
}

bool gos_i2c_write(void *ctx, uint8_t addr8, const uint8_t *data, int len) {
    gos_i2c_t *bus = (gos_i2c_t *)ctx;
    if ((addr8 & 0xFEu) == TDA7433_ADDR) {
        // Subaddress bits 0-2 select the register; bit 4 set makes the
        // following data bytes auto-increment through the file.
        bool autoinc = (data[0] & 0x10u) != 0;
        for (int i = 1; i < len; i++) {
            unsigned reg = (data[0] + (autoinc ? (unsigned)(i - 1) : 0u)) & 7u;
            bus->tda7433->reg[reg] = data[i];
            LOG(3, "TDA7433 reg %u = $%02X", reg, data[i]);
            if (!autoinc && len > 2) {
                LOG(3, "TDA7433: %d more bytes without auto-increment dropped", len - 2);
                break;
            }
        }
        if (len < 2)
            LOG(3, "TDA7433 write (%d bytes)", len);
        return true;
    }
    if (!eeprom_at(bus, addr8)) {
        LOG(3, "write $%02X: no device (NAK)", addr8);
        return false;
    }
    // A write to an EEPROM sets its address pointer; data bytes after it
    // would program the part, which the write-protected SPDs ignore.  The
    // boot program's lone write — $E2 into register 3 of device $A0 at ROM
    // $FFF03334 — lands here and changes nothing.
    if (len >= 1)
        *eeprom_ptr(bus, addr8) = data[0];
    LOG(1, "write $%02X sub $%02X (%d data bytes ignored: write-protected)", addr8, len >= 1 ? data[0] : 0,
        len > 1 ? len - 1 : 0);
    return true;
}

// ============================================================
// The bus and its devices as the build engine makes them (machine_build.h):
// machine.board.grackle.heathrow.cuda.i2c with spd[0..2], personality_id
// and audio_processor, each a block of its own.
// ============================================================

// A plain allocation freed whole.
static void i2c_free_destroy(void *state, config_t *cfg) {
    (void)cfg;
    free(state);
}

// An SPD EEPROM's 256 bytes.
static void spd_life_save(void *self, checkpoint_t *cp) {
    system_write_checkpoint_data(cp, ((gos_dimm_t *)self)->spd, GOS_SPD_SIZE);
}
static void spd_life_load(void *self, checkpoint_t *cp) {
    system_read_checkpoint_data(cp, ((gos_dimm_t *)self)->spd, GOS_SPD_SIZE);
}
static const object_life_t spd_life = {.save = spd_life_save, .load = spd_life_load};
static void *dimm_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    (void)cfg;
    return calloc(1, sizeof(gos_dimm_t)); // the bus fills it in (gos_i2c_init)
}
static const object_build_ops_t dimm_build = {.construct = dimm_build_construct, .destroy = i2c_free_destroy};
static const class_desc_t gos_spd_class = {
    .build = &dimm_build,
    .life = &spd_life,
    .name = "spd_eeprom",
    .doc = "A DIMM's serial presence detect EEPROM",
};

// The personality card's ID bytes and whether a card is fitted.
static void perch_life_save(void *self, checkpoint_t *cp) {
    gos_perch_t *p = self;
    CP_FIELD(system_write_checkpoint_data, cp, p->rom);
    CP_FIELD(system_write_checkpoint_data, cp, p->present);
}
static void perch_life_load(void *self, checkpoint_t *cp) {
    gos_perch_t *p = self;
    CP_FIELD(system_read_checkpoint_data, cp, p->rom);
    CP_FIELD(system_read_checkpoint_data, cp, p->present);
}
static const object_life_t perch_life = {.save = perch_life_save, .load = perch_life_load};
static void *perch_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    (void)cfg;
    return calloc(1, sizeof(gos_perch_t));
}
static const object_build_ops_t perch_build = {.construct = perch_build_construct, .destroy = i2c_free_destroy};
static const class_desc_t gos_perch_class = {
    .build = &perch_build,
    .life = &perch_life,
    .name = "perch_eeprom",
    .doc = "The personality card's ID EEPROM (Open Firmware's /perch)",
};

// The audio processor's registers.
static void tda_life_save(void *self, checkpoint_t *cp) {
    CP_FIELD(system_write_checkpoint_data, cp, ((gos_tda7433_t *)self)->reg);
}
static void tda_life_load(void *self, checkpoint_t *cp) {
    CP_FIELD(system_read_checkpoint_data, cp, ((gos_tda7433_t *)self)->reg);
}
static const object_life_t tda_life = {.save = tda_life_save, .load = tda_life_load};
static void *tda_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    (void)cfg;
    return calloc(1, sizeof(gos_tda7433_t));
}
static const object_build_ops_t tda_build = {.construct = tda_build_construct, .destroy = i2c_free_destroy};
static const class_desc_t gos_tda7433_class = {
    .build = &tda_build,
    .life = &tda_life,
    .name = "tda7433",
    .doc = "The TDA7433 audio processor between the codec and the speaker",
};

// The EEPROMs' address counters.
static void i2c_life_save(void *self, checkpoint_t *cp) {
    CP_FIELD(system_write_checkpoint_data, cp, ((gos_i2c_t *)self)->ptr);
}
static void i2c_life_load(void *self, checkpoint_t *cp) {
    CP_FIELD(system_read_checkpoint_data, cp, ((gos_i2c_t *)self)->ptr);
}

// The devices on the bus: the three DIMMs' SPD EEPROMs, the PERCH card's
// ID EEPROM and the audio processor.
static void i2c_build_children(const void *params, struct object_emit *e) {
    (void)params;
    for (int k = 0; k < GOS_DIMMS; k++)
        object_emit_entry(e, "spd", k, &gos_spd_class, NULL);
    object_emit_child(e, "personality_id", &gos_perch_class, NULL);
    object_emit_child(e, "audio_processor", &gos_tda7433_class, NULL);
}

// The bus over its devices, all at power-on; its block is the byte pointer.
static void *i2c_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    gos_i2c_t *bus = calloc(1, sizeof *bus);
    if (!bus)
        return NULL;
    for (int k = 0; k < GOS_DIMMS; k++)
        bus->dimm[k] = machine_built_state(cfg, machine_indexed_entry(cfg, self, "spd", k));
    bus->perch = machine_built_child(cfg, self, "personality_id");
    bus->tda7433 = machine_built_child(cfg, self, "audio_processor");
    gos_i2c_init(bus, cfg);
    return bus;
}
// Cuda's I2C bus on Gossamer: the DIMMs' SPD EEPROMs, the personality card's
// ID EEPROM and the audio processor.
// The bus's class is the shared i2c_bus: its block is these operations'.
static const object_life_t i2c_life = {.save = i2c_life_save, .load = i2c_life_load};
const object_build_ops_t gos_i2c_build_ops = {
    .children = i2c_build_children, .construct = i2c_build_construct, .destroy = i2c_free_destroy, .life = &i2c_life};
