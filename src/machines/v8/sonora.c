// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// sonora.c
// The Sonora chip kind of the V8 family (see v8.h): the decoder of
// the Macintosh LC III and its successors.  Sonora "integrates the functions
// of the V8 and SWIM chips" (Apple, *Macintosh LC III* Developer Note (1993),
// p. 7); the Ardbeg of the LC 520 family is the same decoder with a power
// register and the front-panel buttons added (Apple, *Macintosh LC 520*
// Developer Note (1993), p. 21).  What differs from the V8 is all here:
//
// Address map (LC III Developer Note Table 1-1, p. 7).  The hardware decodes
// 32-bit addresses only; 24-bit mode is the PMMU's remapping.  RAM from 0,
// up to 36 MB; ROM at $40800000 (the image repeats through the 256 MB ROM
// space, which is also the overlay's trigger); the I/O island at $50F00000;
// VRAM at $60B00000; the CPU ID register at $5FFFFFFC.  No 24-bit windows.
//
// RAM.  The RAM configuration register ($50F26001, the V8's expansion
// register) carries a SIMM size code per socket in bits 0-2 and 3-5 (bank
// size 2^(n-1) MB, as the ROM's sizing code counts it; 0 = empty), the
// built-in bank's presence in bit 6 and the PDS clock in bit 7.  Code 7 is the
// sizing configuration: every bank decodes on a 16 MB boundary (built-in RAM
// at 0, the first SIMM's two banks at 16 and 32 MB, the second socket's at 48
// and 64 MB) so the ROM can size each one by its wrap.  Any other value
// stitches the banks end to end from 0: the built-in 4 MB, then the SIMM
// (LC III Developer Note Table 1-2, p. 9: expansion RAM starts at $400000).
// Host RAM is laid out [built-in][SIMM], so the stitched decode is
// host-contiguous and the PMMU's plain `phys < ram_size` path serves it.
//
// VRAM.  512 KB soldered, a second 512 KB bank for the VRAM SIMM (not
// fitted here); the VRAM size register ($50F26004) only tells the decoder
// what the video driver found.  The second bank floats.
//
// Video control ($50F28000-$50F28002): the monitor code and blanking bit, the
// frame-buffer depth (0..4 = 1..16 bpp), and the sense lines -- the low three
// bits drive them (a 0 pulls a line low), the next three read them back.
// The ROM reads the built-in display's sense through this register to tell
// the boards that share a CPU ID apart (sense 6: the 14" LC 520 family;
// sense 2: the Color Classic II).

#include "v8.h"
#include "v8_internal.h"

#include "board_io.h"
#include "cpu.h"
#include "cpuid_page.h"
#include "log.h"
#include "mdu_io.h" // the island rows Sonora extends
#include "memory.h"
#include "rbv.h"
#include "sense_ext.h"

#include <stdlib.h>
#include <string.h>

LOG_USE_CLASS(v8_board);

#define MB (1024u * 1024u)

// ============================================================
// Register rows
// ============================================================

// $50F26004-$50F2600F: the registers Sonora adds after the RBV-style ones
// (VRAM size, CPU speed, the Ardbeg's power register): plain latches.
// The island's handler rows are owner rows: their context is the board.
static uint8_t sonora_misc_read(void *owner, uint32_t win_off, uint32_t addr) {
    (void)addr;
    v8_state_t *st = owner;
    return st->sonora.misc[win_off % sizeof st->sonora.misc];
}

static void sonora_misc_write(void *owner, uint32_t win_off, uint32_t addr, uint8_t value) {
    (void)addr;
    LOG(4, "Sonora register $%02X = $%02X", (unsigned)(4 + win_off), value);
    v8_state_t *st = owner;
    st->sonora.misc[win_off % sizeof st->sonora.misc] = value;
}

// The sense lines as the monitor presents them under the current drive
// (vd_sense: 0 drives a line low).  A monitor in the indexed extended range
// reads as no-connect until the host drives one line, then answers the
// extended probe (sense_ext.h).
static uint8_t sonora_sense_lines(v8_state_t *st) {
    uint8_t sense = v8_video_sense(st), drive = st->sonora.vd_sense & 7u, lines;
    uint8_t ext = sense == V8_SENSE_INDEXED_VGA    ? MAC_SENSE_EXT_VGA
                  : sense == V8_SENSE_INDEXED_16IN ? MAC_SENSE_EXT_GF
                                                   : 0;
    if (ext && mac_sense_extended(ext, drive, &lines))
        return lines;
    return (uint8_t)((ext ? 7u : sense) & drive & 7u);
}

// $50F28000-: the video control registers.
static uint8_t sonora_vctl_read(void *owner, uint32_t win_off, uint32_t addr) {
    (void)addr;
    v8_state_t *st = owner;
    switch (win_off) {
    case 0:
        return st->sonora.vd_mode;
    case 1:
        return st->sonora.vd_colr;
    case 2:
        return (uint8_t)((sonora_sense_lines(st) << 4) | (st->sonora.vd_sense & 7u));
    default:
        return 0xFF;
    }
}

static void sonora_vctl_write(void *owner, uint32_t win_off, uint32_t addr, uint8_t value) {
    (void)addr;
    v8_state_t *st = owner;
    switch (win_off) {
    case 0:
        LOG(4, "Sonora video mode = $%02X", value);
        st->sonora.vd_mode = value;
        v8_video_set_mode(st, value & 0x0Fu);
        v8_video_set_blank(st, (value & 0x80u) != 0); // bit 7 switches the video off
        break;
    case 1:
        LOG(4, "Sonora video depth = $%02X", value);
        st->sonora.vd_colr = value;
        v8_video_set_depth(st, value & 0x07u);
        break;
    case 2:
        st->sonora.vd_sense = value;
        break;
    default:
        break;
    }
}

// The $50F00000 island: the MDU's rows (mdu_io.h) -- the V8's island --
// plus Sonora's extra registers ahead of the RBV-style row they sit inside
// (first match wins) and the video control block at $28000.  Handler rows
// name no device (0), as memc.c's do: Sonora's own registers are not the
// pseudo-VIA2's.  $0A000 is where the decoder selects a SONIC Ethernet
// controller: none of the modelled boards fits one, so nothing acknowledges
// and the cycle times out (a .berr row, faulting at window_base -- the
// island base -- plus the offset), which is how the ROM's Ethernet probe
// (run on the 33 MHz Vail board, whose ProductInfo marks the SONIC valid)
// learns it is absent.
//   base     end      device penalty             xform            rd  wr     name
const board_io_range_t sonora_io_ranges_tbl[] = {
    MAC_IO_ROW_VIA1,
    MAC_IO_ROW_SCC,
    MAC_IO_ROW_SCSI_DRQ,
    {0x0A000, 0x0C000, 0, MAC_IO_DEV_PENALTY, BOARD_IO_NORMAL, NULL, NULL, "sonic", .berr = 1},
    MAC_IO_ROW_SCSI_REG,
    MAC_IO_ROW_SCSI_BLIND,
    MAC_IO_ROW_ASC,
    MAC_IO_ROW_SWIM("swim2"),
    MAC_IO_ROW_VDAC("ariel"),
    {0x26004, 0x26010, 0, MAC_IO_DEV_PENALTY, BOARD_IO_NORMAL, NULL, NULL, "sonora_regs", .read_at = sonora_misc_read,
      .write_at = sonora_misc_write},
    MAC_IO_ROW_RBV("sonora_via2"),
    {0x28000, 0x28004, 0, MAC_IO_DEV_PENALTY, BOARD_IO_NORMAL, NULL, NULL, "sonora_video", .read_at = sonora_vctl_read,
      .write_at = sonora_vctl_write},
    {0}, // sentinel
};

// ============================================================
// RAM
// ============================================================

// The SIMM's banks: a 2, 8 or 32 MB SIMM is two banks of half its size, the
// others one bank (LC III Developer Note Table 1-2).
static uint32_t sonora_simm_bank(const v8_state_t *st) {
    uint32_t s = st->simm_size;
    return (s == 2 * MB || s == 8 * MB || s == 32 * MB) ? s / 2 : s;
}

// The host byte of one bank at `a`, when [addr, addr + span) holds the bank
// repeating `size`; NULL outside it.
static uint8_t *sonora_bank_at(uint32_t a, uint32_t addr, uint32_t span, uint8_t *host, uint32_t size) {
    if (!size || a < addr || a - addr >= span)
        return NULL;
    return host + ((a - addr) % size);
}

// The RAM space as the decoded configuration register places it, for one
// page (the claim's resolve): nothing until the first decode.
static void sonora_resolve_ram(void *owner, uint32_t page, decode_side_t *rd, decode_side_t *wr) {
    v8_state_t *st = owner;
    *rd = *wr = (decode_side_t){.kind = DECODE_EMPTY};
    if (!st->ram_decoded)
        return;
    uint8_t cfg_reg = st->ram_decoded_exp;
    uint32_t a = page << MEM_PAGE_SHIFT;
    uint32_t bank = sonora_simm_bank(st);
    uint8_t *host = NULL, *h;
    if ((cfg_reg & 7u) == 7u) {
        // Sizing: a bank per 16 MB, each repeating through its span.
        if ((h = sonora_bank_at(a, 0, SONORA_RAM_BANK, st->pcb_host, st->pcb_size)))
            host = h;
        if ((h = sonora_bank_at(a, SONORA_RAM_BANK, SONORA_RAM_BANK, st->simm_host, bank)))
            host = h;
        if (bank < st->simm_size &&
            (h = sonora_bank_at(a, 2 * SONORA_RAM_BANK, SONORA_RAM_BANK, st->simm_host + bank, st->simm_size - bank)))
            host = h;
    } else {
        // Stitched: the built-in RAM, then the first socket's SIMM.
        if ((h = sonora_bank_at(a, 0, st->pcb_size, st->pcb_host, st->pcb_size)))
            host = h;
        uint32_t code = cfg_reg & 7u;
        uint32_t decode = code ? (1u << (code - 1)) * MB : 0;
        uint32_t simm = decode < st->simm_size ? decode : st->simm_size;
        if ((h = sonora_bank_at(a, st->pcb_size, simm, st->simm_host, simm)))
            host = h;
    }
    if (host)
        *rd = *wr = (decode_side_t){.kind = DECODE_HOST, .host = host};
}

// Decode the RAM space as the configuration register `cfg_reg` places it.
static void sonora_map_ram_decode(v8_state_t *st, uint8_t cfg_reg) {
    config_t *cfg = st->cfg;
    st->ram_exp = cfg_reg;
    st->ram_decoded_exp = cfg_reg;
    st->ram_decoded = true;
    memory_decode_changed(cfg->memory_map, 0, SONORA_RAM_SPACE);
}

// The overlay's change hook: a drop decodes the RAM space, RAM at zero as
// the register decodes it.
static void sonora_overlay_changed(void *owner, bool armed) {
    v8_state_t *st = owner;
    if (!armed)
        sonora_map_ram_decode(st, st->ram_exp);
}

static int sonora_ram_layout(v8_state_t *st) {
    config_t *cfg = st->cfg;
    const v8_board_t *b = v8_board(cfg);
    uint8_t *ram = ram_native_pointer(cfg->memory_map, 0);
    st->pcb_size = b->pcb_ram;
    st->simm_size = memory_ram_size(cfg->memory_map) > b->pcb_ram ? memory_ram_size(cfg->memory_map) - b->pcb_ram : 0;
    st->pcb_host = ram;
    st->simm_host = ram + st->pcb_size;
    st->sonora.vd_sense = 7; // the sense lines come up tri-stated
    LOG(2, "%s RAM: %u KB soldered + %u KB SIMM", v8_ops(cfg)->desc.chipset, st->pcb_size / 1024, st->simm_size / 1024);
    return 0;
}

// ============================================================
// Memory layout
// ============================================================

static void sonora_memory_layout_init(v8_state_t *st) {
    config_t *cfg = st->cfg;
    const v8_board_t *b = v8_board(cfg);

    board_io_fill_interface(&st->io_interface);
    memory_map_add(cfg->memory_map, V8_ISLAND_BASE, V8_ISLAND_SIZE, "I/O", &st->io_interface, &st->io);
    // The CPU ID register: the shared page, answering only in its last longword
    cpuid_page_install(&st->cpuid, cfg->memory_map, b->cpu_id);

    // The RAM space, decoded by the configuration register
    memory_claim(cfg->memory_map, &(decode_claim_t){.owner = st,
                                                    .base = 0,
                                                    .size = SONORA_RAM_SPACE,
                                                    .level = 1,
                                                    .resolve = sonora_resolve_ram,
                                                    .name = "RAM"});

    // VRAM: the soldered bank at $60B00000; the SIMM bank above it floats.
    if (st->video.vram) {
        memory_claim_host(cfg->memory_map, SONORA_VRAM_BASE, st->video.vram_size, st->video.vram, st->video.vram_size,
                          true, 1, "VRAM");
    }

    // The overlay: ROM at zero until the first access to the ROM space.
    const m68k_board_desc_t *d = &sonora_chip_ops.desc;
    m68k_board_overlay_init(&st->overlay, cfg, st, d->rom_base, d->rom_end, v8_ops(cfg)->desc.chipset);
    st->overlay.on_change = sonora_overlay_changed;
    m68k_board_overlay_claim(&st->overlay);
    m68k_board_overlay_arm(&st->overlay);
}

// ============================================================
// Checkpoint and reset
// ============================================================

static void sonora_checkpoint(v8_state_t *st, checkpoint_t *cp) {
    system_write_checkpoint_data(cp, &st->sonora, sizeof st->sonora);
}

// Load Sonora's registers.  The RAM decode they and the configuration
// register select is the board's block's (ram_decoded, ram_decoded_exp),
// which part_load_v8 marks stale.
static void sonora_restore(v8_state_t *st, checkpoint_t *cp) {
    system_read_checkpoint_data(cp, &st->sonora, sizeof st->sonora);
}

// /RESET: the decoder's registers back to power-on (sense lines tri-stated),
// and the video they drive with them; the RBV half and the RAM decode
// register follow (v8.c).
static void sonora_bus_reset(v8_state_t *st) {
    memset(&st->sonora, 0, sizeof st->sonora);
    st->sonora.vd_sense = 7;
    v8_video_reset(st);
}

// The Sonora and Ardbeg decoders: 32-bit only, ROM through the whole ROM
// space (the overlay's trigger), the island with Sonora's registers.
const v8_chip_ops_t sonora_chip_ops = {
    .desc =
        {
               .chipset = "Sonora",
               .rom_base = V8_ROM_START,
               .rom_end = V8_ROM_END,
               .io_ranges = sonora_io_ranges_tbl,
               .io_mirror_mask = V8_IO_MIRROR,
               .io_unmapped_read = 0xFF,
               .bus_err_lo = 0xFE000000u,
               .bus_err_hi = 0xFEFFFFFFu,
               },
    .ram_layout = sonora_ram_layout,
    .map_ram_decode = sonora_map_ram_decode,
    .memory_layout_init = sonora_memory_layout_init,
    .bus_reset = sonora_bus_reset,
    .checkpoint = sonora_checkpoint,
    .restore = sonora_restore,
    .vram_base = SONORA_VRAM_BASE,
    .video_ctl = true,
    // No 24-bit windows: its MMU tables do the remapping.
    .ram_space = SONORA_RAM_SPACE,
};
