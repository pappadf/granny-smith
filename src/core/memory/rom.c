// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// rom.c
// ROM content identity, file I/O, and the rom.* object-model surface.  The
// table of known ROMs lives in rom_table.c.
//
// The ROM is a construction argument: machine.boot reads and validates the
// file and the machine is built with it (the description names it by content); a running
// machine's ROM is never swapped.  Multiple machines can share the same ROM
// image (the SE/30, IIcx, and IIx all run the universal ROM), so
// rom.identify(path) returns the *list* of compatible models — the user is the
// source of truth.

#include "rom.h"
#include "codec.h"
#include "description.h"
#include "gs_assert.h"
#include "host_file.h" // file_write_atomic
#include "out.h"
#include "source.h"

#include "machine_profile.h"
#include "memory.h"
#include "object.h"
#include "object_order.h"
#include "system.h"
#include "system_internal.h"
#include "value.h"
#include "vfs.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ============================================================================
// Content identity
// ============================================================================

#define LISA_ROM_SIZE      (16 * 1024) // interleaved image size
#define LISA_RESET_SSP     0x00000480u // first longword of every Lisa ROM
#define LISA_CHECK_WORD    0x3FFE // ROMTST's LAST: the word that zeroes the sum
#define PPC_ROM_SIZE       (4u * 1024 * 1024) // Old World image size
#define PPC_68K_HALF       0x300000u // end of the span the header sum covers
#define PPC_CONFIGINFO_PTR 0x300080u // BE32 offset of ConfigInfo from 0x300000
#define PPC_CONFIGINFO_LEN 0x28u // eight lane sums + the 64-bit sum
#define PPC_SUM64_OFFSET   0x20u // ROMCheckSum64 within ConfigInfo

// The classic Mac ROM sum: big-endian 16-bit words over [from, to), mod 2^32.
static uint32_t word_sum(const uint8_t *data, size_t from, size_t to) {
    uint32_t sum = 0;
    for (size_t i = from; i + 1 < to; i += 2)
        sum += RD_BE16(data + i); // one word into the running sum
    return sum;
}

// Absolute offset of a 4 MiB image's ConfigInfo block, or 0 when the pointer
// at 0x300080 does not land on a doubleword inside the PowerPC megabyte.
static size_t ppc_configinfo(const uint8_t *data) {
    uint32_t off = RD_BE32(data + PPC_CONFIGINFO_PTR);
    if (off % 8 != 0 || (uint64_t)off + PPC_CONFIGINFO_LEN > PPC_ROM_SIZE - PPC_68K_HALF)
        return 0;
    return PPC_68K_HALF + off;
}

// Apple's 64-bit sum: big-endian doublewords over the whole image except the
// 40-byte ConfigInfo record that stores it.
static uint64_t ppc_sum64(const uint8_t *data, size_t ci) {
    uint64_t sum = 0;
    for (size_t i = 0; i < PPC_ROM_SIZE; i += 8) {
        if (i >= ci && i < ci + PPC_CONFIGINFO_LEN)
            continue; // the record itself is not summed
        sum += RD_BE64(data + i);
    }
    return sum;
}

// Byte-lane sums over the same range, for naming the chip of a bad dump.
static void ppc_lane_sums(const uint8_t *data, size_t ci, uint32_t lanes[8]) {
    memset(lanes, 0, 8 * sizeof(uint32_t));
    for (size_t i = 0; i < PPC_ROM_SIZE; i++) {
        if (i >= ci && i < ci + PPC_CONFIGINFO_LEN)
            continue;
        lanes[i & 7] += data[i]; // lane = byte position within the doubleword
    }
}

// The Lisa boot ROM's own test (ROMTST): add each word and rotate left one
// bit, then add the check word; an intact ROM leaves zero.
static uint16_t lisa_rotating_sum(const uint8_t *data) {
    uint16_t sum = 0;
    for (size_t i = 0; i < LISA_CHECK_WORD; i += 2) {
        sum = (uint16_t)(sum + RD_BE16(data + i)); // ADD (A0)+,D0
        sum = (uint16_t)((sum << 1) | (sum >> 15)); // ROL #1,D0
    }
    return (uint16_t)(sum + RD_BE16(data + LISA_CHECK_WORD));
}

// Identity of `data` under the per-kind rule, honouring a matched row's
// exceptions when `row` is given.
static void identity_eval(const uint8_t *data, size_t size, const rom_info_t *row, rom_identity_t *out) {
    memset(out, 0, sizeof(*out));
    if (!data || size < 8 || size % 2 != 0) {
        out->kind = ROM_KIND_NONE;
        snprintf(out->reason, sizeof(out->reason), "not a ROM image");
        return;
    }

    // Lisa / Macintosh XL: 16 KB starting with the reset SSP.
    if (size == LISA_ROM_SIZE && RD_BE32(data) == LISA_RESET_SSP) {
        out->kind = ROM_KIND_LISA;
        snprintf(out->id, sizeof(out->id), "%04x", RD_BE16(data + LISA_CHECK_WORD));
        out->intact = lisa_rotating_sum(data) == 0;
        if (!out->intact)
            snprintf(out->reason, sizeof(out->reason), "checksum does not verify (check the chip pair)");
        return;
    }

    uint32_t stored = RD_BE32(data); // the header sum every Mac ROM starts with

    // Old World PowerPC: 4 MiB with a ConfigInfo record in the last megabyte.
    if (size == PPC_ROM_SIZE) {
        out->kind = ROM_KIND_PPC;
        size_t ci = ppc_configinfo(data);
        if (!ci) {
            snprintf(out->id, sizeof(out->id), "%08x", stored);
            snprintf(out->reason, sizeof(out->reason), "no ConfigInfo");
            return;
        }
        uint64_t stored64 = RD_BE64(data + ci + PPC_SUM64_OFFSET);
        snprintf(out->id, sizeof(out->id), "%08x-%016llx", stored, (unsigned long long)stored64);
        bool ok32 = word_sum(data, 4, PPC_68K_HALF) == stored; // the 68k half
        bool ok64 = (row && (row->flags & ROM_F_NO_SUM64)) || ppc_sum64(data, ci) == stored64;
        out->intact = ok32 && ok64;
        if (!ok32) {
            snprintf(out->reason, sizeof(out->reason), "68k section does not verify");
        } else if (!ok64) {
            // Name the byte lanes (chips) whose recomputed sum differs.
            uint32_t lanes[8];
            ppc_lane_sums(data, ci, lanes);
            char list[24] = "";
            size_t n = 0;
            for (int i = 0; i < 8; i++) {
                if (lanes[i] != RD_BE32(data + ci + 4 * i))
                    n += (size_t)snprintf(list + n, sizeof(list) - n, "%s%d", n ? ", " : "", i);
            }
            if (n)
                snprintf(out->reason, sizeof(out->reason), "PowerPC section does not verify (byte lanes %s)", list);
            else
                snprintf(out->reason, sizeof(out->reason), "PowerPC section does not verify");
        }
        return;
    }

    // Mac 68k: the header sum over the whole image, or a row's shorter span.
    out->kind = ROM_KIND_MAC68K;
    snprintf(out->id, sizeof(out->id), "%08x", stored);
    size_t span = (row && row->checksum_span && row->checksum_span < size) ? row->checksum_span : size;
    out->intact = word_sum(data, 4, span) == stored;
    if (!out->intact)
        snprintf(out->reason, sizeof(out->reason), "checksum does not verify");
}

void rom_identity_compute(const uint8_t *data, size_t size, rom_identity_t *out) {
    identity_eval(data, size, NULL, out);
}

const rom_info_t *rom_lookup(const char *id, size_t size) {
    if (!id || !*id)
        return NULL;
    for (size_t i = 0; i < rom_table_count; i++) {
        if (rom_table[i].rom_size == size && strcmp(rom_table[i].id, id) == 0)
            return &rom_table[i];
    }
    return NULL;
}

const rom_info_t *rom_lookup_other_size(const char *id, size_t size) {
    if (!id || !*id)
        return NULL;
    for (size_t i = 0; i < rom_table_count; i++) {
        if (rom_table[i].rom_size != size && strcmp(rom_table[i].id, id) == 0)
            return &rom_table[i];
    }
    return NULL;
}

const rom_info_t *rom_identify_data(const uint8_t *data, size_t size, rom_identity_t *out) {
    rom_identity_t local;
    rom_identity_t *id = out ? out : &local;
    identity_eval(data, size, NULL, id);
    const rom_info_t *info = rom_lookup(id->id, size);
    // A known ROM whose own checksum covers less than the plain rule assumes
    // is re-verified under its row's exception.
    if (info && (info->checksum_span || info->flags))
        identity_eval(data, size, info, id);
    return info;
}

// One model a ROM boots: its rank, and its place in the registry, which
// orders models of equal rank.
typedef struct {
    const char *id;
    int rank;
    size_t at;
} rom_model_t;

// The models naming the ROM `id`, sorted by rank then registry order.
static size_t models_of(const char *id, rom_model_t *out, size_t max) {
    size_t count = 0, n = 0;
    const hw_profile_t *const *list = machine_list(&count);
    for (size_t i = 0; id && i < count; i++) {
        for (const profile_rom_t *r = list[i]->roms; r && r->id; r++) {
            if (strcmp(r->id, id) != 0)
                continue;
            if (n < max) {
                size_t j = n++;
                // insertion sort: a handful of models per ROM
                while (j > 0 && out[j - 1].rank > r->rank) {
                    out[j] = out[j - 1];
                    j--;
                }
                out[j] = (rom_model_t){.id = list[i]->id, .rank = r->rank, .at = i};
            }
            break;
        }
    }
    return n;
}

size_t rom_models(const rom_info_t *info, const char **out, size_t max) {
    rom_model_t m[ROM_MODELS_MAX];
    size_t n = info ? models_of(info->id, m, ROM_MODELS_MAX) : 0;
    for (size_t i = 0; out && i < n && i < max; i++)
        out[i] = m[i].id;
    if (out && n < max)
        out[n] = NULL;
    return n;
}

bool rom_boots_model(const rom_info_t *info, const char *model_id) {
    const char *ids[ROM_MODELS_MAX + 1];
    size_t n = rom_models(info, ids, ROM_MODELS_MAX + 1);
    for (size_t i = 0; model_id && i < n; i++)
        if (strcmp(ids[i], model_id) == 0)
            return true;
    return false;
}

bool rom_is_supported(const rom_info_t *info) {
    return rom_models(info, NULL, 0) > 0;
}

bool rom_models_check(char *why, size_t why_len) {
    size_t count = 0;
    const hw_profile_t *const *list = machine_list(&count);
    for (size_t i = 0; i < count; i++) {
        for (const profile_rom_t *r = list[i]->roms; r && r->id; r++) {
            const rom_info_t *info = NULL;
            for (size_t k = 0; k < rom_table_count && !info; k++)
                if (strcmp(rom_table[k].id, r->id) == 0)
                    info = &rom_table[k];
            if (!info) {
                snprintf(why, why_len, "%s names ROM %s, which is not in the table", list[i]->id, r->id);
                return false;
            }
            if (info->rom_size != list[i]->rom_size) {
                snprintf(why, why_len, "%s names ROM %s, which is not its ROM size", list[i]->id, r->id);
                return false;
            }
            rom_model_t m[ROM_MODELS_MAX + 1];
            size_t n = models_of(r->id, m, ROM_MODELS_MAX + 1);
            if (n > ROM_MODELS_MAX) {
                snprintf(why, why_len, "ROM %s boots more than %d models", r->id, ROM_MODELS_MAX);
                return false;
            }
            for (size_t j = 0; j < n; j++) {
                if (m[j].rank != (int)j) {
                    snprintf(why, why_len, "ROM %s: the ranks of its models are not 0..%zu", r->id, n - 1);
                    return false;
                }
            }
            // Two ROMs of one model are told apart by their variant labels,
            // so every model/ROM pair reads differently in a menu.
            for (const profile_rom_t *o = r + 1; o->id; o++) {
                const rom_info_t *other = rom_lookup(o->id, list[i]->rom_size);
                if (!info->variant || !info->variant[0] || !other || !other->variant ||
                    strcmp(info->variant, other->variant) == 0) {
                    snprintf(why, why_len, "%s boots ROMs %s and %s, which no distinct variant labels tell apart",
                             list[i]->id, r->id, o->id);
                    return false;
                }
            }
        }
    }
    return true;
}

const char *rom_kind_name(rom_kind_t kind) {
    switch (kind) {
    case ROM_KIND_MAC68K:
        return "mac68k";
    case ROM_KIND_PPC:
        return "ppc";
    case ROM_KIND_LISA:
        return "lisa";
    default:
        return "";
    }
}

// ============================================================================
// File I/O
// ============================================================================

// Largest file read as a ROM: far above any Mac ROM (4 MiB), well below
// anything that would strain memory.
#define ROM_FILE_MAX (64u * 1024u * 1024u)

// Read an entire ROM file into a fresh buffer. Caller frees on success.  The
// path goes through the VFS, so a ROM may be a member of an archive or a
// file inside a disk image (roms.zip/Plus.rom).
int rom_file_read(const char *path, size_t cap, uint8_t **out, size_t *out_size) {
    *out = NULL;
    *out_size = 0;
    if (!path || !*path)
        return -ENOENT;
    int err = 0;
    source_t *s = source_open_path(path, GS_FORK_DATA, &err);
    if (!s)
        return err ? err : -ENOENT;
    uint64_t size = source_size(s);
    *out_size = size > SIZE_MAX ? SIZE_MAX : (size_t)size;
    size_t got = 0;
    int rc = source_read_all(s, cap, out, &got);
    source_release(s);
    return rc;
}

uint8_t *rom_read_file(const char *filename, size_t *out_size, bool quiet) {
    uint8_t *rom_data = NULL;
    size_t file_size = 0;
    int rc = rom_file_read(filename, ROM_FILE_MAX, &rom_data, &file_size);
    if (rc != 0 || file_size == 0) {
        free(rom_data);
        if (!quiet)
            out_printf("Failed to read ROM file: %s\n", filename);
        return NULL;
    }
    *out_size = file_size;
    return rom_data;
}

int rom_probe_file(const char *path, rom_file_info_t *out) {
    if (!out)
        return -EINVAL;
    memset(out, 0, sizeof(*out));
    if (!path || !*path)
        return -EINVAL;
    size_t file_size = 0;
    uint8_t *data = rom_read_file(path, &file_size, true);
    if (!data)
        return -EINVAL;
    out->info = rom_identify_data(data, file_size, &out->identity);
    out->lisa_chip = rom_lisa_chip(data, file_size);
    free(data);
    out->size = file_size;
    return 0;
}

// ============================================================================
// Lisa / Macintosh XL two-chip ROM interleaving
// ============================================================================

// Interleave two 8 KB byte-slice chips into a 16-bit-wide ROM image:
// even bytes ← high-byte chip (D8–D15), odd bytes ← low-byte chip (D0–D7).
// `out` must hold 2 * min(hi_size, lo_size) bytes. (docs/reference/machines/lisa/lisa.md §16)
void rom_interleave_pair(const uint8_t *hi, size_t hi_size, const uint8_t *lo, size_t lo_size, uint8_t *out) {
    size_t n = hi_size < lo_size ? hi_size : lo_size;
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = hi[i]; // even byte = high data byte
        out[2 * i + 1] = lo[i]; // odd byte = low data byte
    }
}

// One chip holds every other byte of the image, so each opens with its share
// of the reset vectors every Lisa ROM starts with: the SSP $00000480 and a PC
// in the ROM at $FExxxx (00 00 04 80 00 FE ..).  The high-byte chip starts
// 00 04 00 (the even bytes), the low-byte chip 00 80 FE (the odd ones).
rom_lisa_chip_t rom_lisa_chip(const uint8_t *data, size_t size) {
    static const uint8_t high[] = {0x00, 0x04, 0x00}; // even bytes of 00 00 04 80 00 FE
    static const uint8_t low[] = {0x00, 0x80, 0xFE}; // odd bytes of the same
    if (!data || size != LISA_ROM_SIZE / 2)
        return ROM_LISA_CHIP_NONE;
    if (memcmp(data, high, sizeof(high)) == 0)
        return ROM_LISA_CHIP_HIGH;
    if (memcmp(data, low, sizeof(low)) == 0)
        return ROM_LISA_CHIP_LOW;
    return ROM_LISA_CHIP_NONE;
}

// Read two Lisa/XL ROM chip files and interleave them into a fresh 16 KB image.
// The two chips' high/low roles differ between the H pair (0175=HI, 0176=LO)
// and the 3A pair (0347=HI, 0346=LO), so this loader is order-independent: it
// tries path_a as the high-byte chip first and, if the result is not a valid
// Lisa ROM, swaps the roles. Returns a malloc'd buffer (caller frees) of
// *out_size bytes, or NULL on any read/size/identification failure.
uint8_t *rom_load_lisa_pair(const char *path_a, const char *path_b, size_t *out_size) {
    if (!path_a || !path_b || !out_size)
        return NULL;

    size_t a_size = 0, b_size = 0;
    uint8_t *a = rom_read_file(path_a, &a_size, false);
    if (!a)
        return NULL;
    uint8_t *b = rom_read_file(path_b, &b_size, false);
    if (!b) {
        free(a);
        return NULL;
    }

    uint8_t *combined = NULL;
    // Each chip must be exactly half the 16 KB image.
    if (a_size == LISA_ROM_SIZE / 2 && b_size == LISA_ROM_SIZE / 2) {
        combined = malloc(LISA_ROM_SIZE);
        if (combined) {
            // Try a=HI/b=LO; if that orientation fails the boot ROM's own
            // self-check, reinterleave with the chips swapped (the check
            // covers both chips, so a swapped pair never passes it).
            rom_identity_t id;
            rom_interleave_pair(a, a_size, b, b_size, combined);
            rom_identity_compute(combined, LISA_ROM_SIZE, &id);
            if (id.kind != ROM_KIND_LISA || !id.intact) {
                rom_interleave_pair(b, b_size, a, a_size, combined);
                rom_identity_compute(combined, LISA_ROM_SIZE, &id);
                // Neither orientation verifies: keep the order as given.
                if (id.kind != ROM_KIND_LISA || !id.intact)
                    rom_interleave_pair(a, a_size, b, b_size, combined);
            }
        }
    } else {
        out_printf("Lisa ROM: each chip must be %d bytes (got %zu and %zu)\n", LISA_ROM_SIZE / 2, a_size, b_size);
    }

    free(a);
    free(b);
    if (!combined)
        return NULL;
    rom_identity_t id;
    rom_identity_compute(combined, LISA_ROM_SIZE, &id);
    if (id.kind != ROM_KIND_LISA || !id.intact)
        out_printf("Warning: interleaved image does not pass the Lisa/XL boot ROM self-check\n");
    *out_size = LISA_ROM_SIZE;
    return combined;
}

// ============================================================================
// Object-model class descriptor
// ============================================================================

static DEF_GETTER(rom_attr_path) {
    const char *s = memory_rom_filename(system_memory());
    return val_str(s ? s : "");
}

static DEF_GETTER(rom_attr_loaded) {
    return val_bool(memory_rom_filename(system_memory()) != NULL);
}

// The running machine's ROM identity, computed once per memory map: the ROM
// of a running machine never changes, and identifying it sums up to 4 MiB
// twice, which rom.id, rom.intact and rom.name would each do per read.
static struct {
    uint64_t serial; // the map it describes (memory_map_serial; 0: none)
    const rom_info_t *info;
    rom_identity_t id;
} s_loaded_ident;

static const rom_info_t *loaded_rom_ident(memory_map_t *mem, rom_identity_t *id) {
    uint64_t serial = memory_map_serial(mem);
    if (s_loaded_ident.serial != serial) {
        s_loaded_ident.info = rom_identify_data(memory_rom_bytes(mem), memory_rom_size(mem), &s_loaded_ident.id);
        s_loaded_ident.serial = serial;
    }
    if (id)
        *id = s_loaded_ident.id;
    return s_loaded_ident.info;
}

// Identity of the loaded ROM's bytes; false when no ROM is loaded.
static bool loaded_rom_identity(rom_identity_t *id) {
    memory_map_t *mem = system_memory();
    if (!mem || !memory_rom_filename(mem))
        return false;
    loaded_rom_ident(mem, id);
    return true;
}

// rom.id → the loaded ROM's content id (rom.h), or "" when none is loaded.
// Answered from the same identification pass as rom.identify, so it always
// equals the id the ROM file identified as.
static DEF_GETTER(rom_attr_id) {
    rom_identity_t id;
    return val_str(loaded_rom_identity(&id) ? id.id : "");
}

// rom.intact → the loaded ROM's own checksum verifies.
static DEF_GETTER(rom_attr_intact) {
    rom_identity_t id;
    return val_bool(loaded_rom_identity(&id) && id.intact);
}

static DEF_GETTER(rom_attr_size) {
    return val_uint(4, memory_rom_size(system_memory()));
}

// rom.name → family name of the loaded ROM (e.g. "Universal IIx/IIcx/SE/30 ROM"),
// or empty string when no ROM is loaded or the ROM is not known.
static DEF_GETTER(rom_attr_name) {
    memory_map_t *mem = system_memory();
    if (!mem || !memory_rom_filename(mem))
        return val_str("");
    // Identify from ROM content, the same pass rom.identify runs on a file
    // (once per map).
    const rom_info_t *info = loaded_rom_ident(mem, NULL);
    return val_str(info ? info->family_name : "");
}

// rom.identify(path) → typed info map describing the ROM file:
//   { recognised, supported, compatible, name, variant, size, kind, id, intact,
//     reason, lisa_chip, expected_name, expected_size }
// recognised: the id is in the ROM table; supported: its row names at least
// one emulated model (compatible).  An unrecognised file still reports its
// kind, id, intact and reason.  id is the only field anything names a file by,
// and only when intact.  lisa_chip is "high" or "low" when the file is one chip
// of a two-chip Lisa / Macintosh XL ROM (half the image: never a ROM on its
// own), else "".  expected_name / expected_size name the known ROM whose id
// the file carries at another size (a truncated dump), else "" / 0.  Returns
// VK_ERROR if the path can not be opened (caller treats that as "no info,
// skip this entry").
static DEF_METHOD(rom_method_identify) {
    rom_file_info_t fi = {0};
    if (rom_probe_file(argv[0].s, &fi) != 0)
        return val_err("rom.identify: cannot read '%s'", argv[0].s);

    value_map_builder_t *b = val_map_new();
    val_map_put(b, "recognised", val_bool(fi.info != NULL));
    val_map_put(b, "supported", val_bool(rom_is_supported(fi.info)));
    value_t *compat = NULL;
    size_t n_compat = 0, cap_compat = 0;
    const char *models[ROM_MODELS_MAX + 1];
    size_t n_models = rom_models(fi.info, models, ROM_MODELS_MAX + 1);
    for (size_t i = 0; i < n_models; i++)
        val_list_push(&compat, &n_compat, &cap_compat, val_str(models[i]));
    val_map_put(b, "compatible", val_list(compat, n_compat));
    val_map_put(b, "name", val_str(fi.info ? fi.info->family_name : ""));
    // What tells this ROM apart from the other ROMs of its models; "" when
    // no other known ROM boots any of them.
    val_map_put(b, "variant", val_str(fi.info && fi.info->variant ? fi.info->variant : ""));
    val_map_put(b, "size", val_int((int64_t)fi.size));
    val_map_put(b, "kind", val_str(rom_kind_name(fi.identity.kind)));
    val_map_put(b, "id", val_str(fi.identity.id));
    val_map_put(b, "intact", val_bool(fi.identity.intact));
    val_map_put(b, "reason", val_str(fi.identity.reason));
    // Which chip of a two-chip Lisa ROM the file is, if any.
    const char *chip = fi.lisa_chip == ROM_LISA_CHIP_HIGH ? "high" : fi.lisa_chip == ROM_LISA_CHIP_LOW ? "low" : "";
    val_map_put(b, "lisa_chip", val_str(chip));
    // A file that carries a known ROM's id at another size: a dump cut short
    // or padded.  The ROM's name and size, so the refusal can say what the
    // file was meant to be (it is not recognised, and never stored as a ROM).
    const rom_info_t *near = fi.info ? NULL : rom_lookup_other_size(fi.identity.id, fi.size);
    val_map_put(b, "expected_name", val_str(near ? near->family_name : ""));
    val_map_put(b, "expected_size", val_int(near ? (int64_t)near->rom_size : 0));
    return val_map_finish(b);
}

// rom.save(path) → write the running ROM's bytes, as the machine has them in
// memory, to `path` (replacing a file there).  The page stores the ROM a
// checkpoint opened from a file carries, so the ROM store holds it like any
// loaded ROM.  True on success.
static DEF_METHOD(rom_method_save) {
    memory_map_t *mem = system_memory();
    const uint8_t *bytes = mem ? memory_rom_bytes(mem) : NULL;
    uint32_t size = mem ? memory_rom_size(mem) : 0;
    if (!bytes || !size)
        return val_err("rom.save: no ROM is loaded");
    if (file_write_atomic(argv[0].s, bytes, size) != 0)
        return val_err("rom.save: cannot write '%s'", argv[0].s);
    return val_bool(true);
}

static const arg_decl_t rom_path_arg[] = {
    {.name = "path", .kind = VK_STRING, .presentation_flags = VFLAG_PATH, .doc = "ROM file path"},
};

static const member_t rom_members[] = {
    {.kind = MK_ATTR,
     .name = "path",
     .doc = "Path of the currently loaded ROM (empty if none)",
     .attr = {.type = VK_STRING, .get = rom_attr_path, .set = NULL}                                                                                                                  },
    {.kind = MK_ATTR,
     .name = "loaded",
     .doc = "True if a ROM has been loaded into the active machine",
     .attr = {.type = VK_BOOL, .get = rom_attr_loaded, .set = NULL}                                                                                                                  },
    {.kind = MK_ATTR,
     .name = "id",
     .doc = "Content id of the loaded ROM (its own stored checksum fields, lowercase hex)",
     .attr = {.type = VK_STRING, .get = rom_attr_id, .set = NULL}                                                                                                                    },
    {.kind = MK_ATTR,
     .name = "intact",
     .doc = "True if the loaded ROM's own checksum verifies",
     .attr = {.type = VK_BOOL, .get = rom_attr_intact, .set = NULL}                                                                                                                  },
    {.kind = MK_ATTR,
     .name = "size",
     .doc = "ROM region size in bytes",
     .attr = {.type = VK_UINT, .get = rom_attr_size, .set = NULL}                                                                                                                    },
    {.kind = MK_ATTR,
     .name = "name",
     .doc = "Family name of the loaded ROM (e.g. \"Universal IIx/IIcx/SE/30 ROM\")",
     .attr = {.type = VK_STRING, .get = rom_attr_name, .set = NULL}                                                                                                                  },
    {.kind = MK_METHOD,
     .name = "identify",
     .doc = "Return a typed info map for a ROM file (recognised/supported/compatible/name/"
            "variant/size/kind/id/intact/reason/lisa_chip/expected_name/expected_size)",    .method = {.args = rom_path_arg, .nargs = 1, .result = VK_MAP, .fn = rom_method_identify}},
    {.kind = MK_METHOD,
     .name = "save",
     .doc = "Write the running ROM's bytes to a file",
     .method = {.args = rom_path_arg, .nargs = 1, .result = VK_BOOL, .fn = rom_method_save}                                                                                          },
};

static const class_desc_t rom_class = {
    .name = "rom",
    .doc = "The machine ROM: identity and integrity",
    .members = rom_members,
    .n_members = sizeof(rom_members) / sizeof(rom_members[0]),
};

// ============================================================================
// Lifecycle
// ============================================================================
//
// ROM is a process-singleton: there is exactly one rom object node at any
// time, regardless of how many emulator instances come and go. Both calls
// are idempotent — system_create on cold boot is the canonical caller, but
// nothing breaks if the call is repeated (e.g. from a checkpoint reload
// that creates a fresh emulator before destroying the old one).

static struct object *s_rom_object = NULL;

void rom_init(void) {
    if (s_rom_object)
        return;
    // The profiles' ROM claims are static data: a broken one is a build
    // defect, said once at start.
    char why[160] = "";
    bool ok = rom_models_check(why, sizeof why);
    GS_ASSERTF(ok, "machine profile ROM table: %s", why);
    (void)ok;
    s_rom_object = object_new(&rom_class, NULL, "rom");
    if (s_rom_object) {
        object_set_label(s_rom_object, "ROM");
        object_set_order(s_rom_object, OBJ_ORDER_ROM);
        object_attach(machine_object(), s_rom_object);
    }
}

// === The ROM in the machine's description ====================================

// Name `rom` by its content in the description's root (see the header).
void system_describe_rom(machine_desc_t *d, const rom_image_t *rom) {
    uint64_t crc = codec_crc64(0, rom->data, rom->size);
    char cid[ROM_CONTENT_ID_MAX], hex[17];
    rom_content_id(cid, sizeof cid, rom->size, crc);
    snprintf(hex, sizeof hex, "%016llx", (unsigned long long)crc);
    rom_identity_t id;
    rom_identify_data(rom->data, (uint32_t)rom->size, &id);
    value_map_builder_t *b = val_map_new();
    val_map_put(b, "id", val_str(cid));
    val_map_put(b, "size", val_int((int64_t)rom->size));
    val_map_put(b, "crc64", val_str(hex));
    val_map_put(b, "checksum", val_str(id.id));
    val_map_put(b, "path", val_str(rom->path ? rom->path : ""));
    val_map_put(b, "path2", val_str(rom->path2 ? rom->path2 : ""));
    desc_set(desc_root(d), "rom", val_map_finish(b));
}

// Whether the running machine's ROM was read from `path` or under it (see the header).
bool system_path_holds_rom(const char *path) {
    config_t *cfg = system_config();
    if (!cfg || !cfg->desc || !path || !*path)
        return false;
    const value_t *rom = desc_get(desc_root(cfg->desc), "rom");
    static const char *const keys[] = {"path", "path2"};
    size_t n = strlen(path);
    while (n > 1 && path[n - 1] == '/')
        n--; // a folder named with a trailing slash holds what it holds without one
    for (size_t i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        const value_t *v = value_map_get(rom, keys[i]);
        char abs[VFS_PATH_MAX];
        if (!v || v->kind != VK_STRING || !v->s || !v->s[0] || vfs_normalise_path(v->s, abs, sizeof abs) < 0)
            continue;
        // The file itself, or a folder above it.
        if (strncmp(abs, path, n) == 0 && (abs[n] == '\0' || abs[n] == '/' || (n == 1 && path[0] == '/')))
            return true;
    }
    return false;
}
