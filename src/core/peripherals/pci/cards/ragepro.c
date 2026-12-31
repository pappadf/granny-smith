// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// ragepro.c
// The 3D Rage Pro personality of the mach64 core: its own block-0
// registers, its integrated DAC lanes, the BAR2 register aperture and BAR1
// block-decoded I/O, and its card kind (the beige G3's on-board video).
// Everything else is the shared core (mach64_priv.h).

#include "ragepro.h"
#include "mach64_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_SHARED(mach64);

// The Rage Pro's own block-0 behaviour
// ============================================================

// The three Apple sense lines as the chip reads them back through GP_IO.
// A line whose direction bit is set is an output and reads what is driven
// on it; an input reads the monitor's strap, with the other lines' drive
// applied exactly as the GX's DAC_MON_ID pins (mach64_mon_id_state) —
// Apple's sense circuit is the same three wires whichever chip reads them.
// The guest's read (`peek` false) also latches the driven-pin set as the
// sense direction; a peek computes the same pin levels without latching it.
static uint32_t gp_gpio_read(mach64_t *m, bool peek) {
    uint32_t v = m->reg[DW_GP_IO];
    uint32_t dir = (v >> GPIO_DIR_SHIFT) & GPIO_SENSE_MASK;
    uint8_t pins_driven = (uint8_t)(((dir & GPIO_SENSE_A) ? 4u : 0u) | ((dir & GPIO_SENSE_B) ? 2u : 0u) |
                                    ((dir & GPIO_SENSE_C) ? 1u : 0u));
    uint8_t state = 7u;
    if (pins_driven == 0 || pins_driven == 1 || pins_driven == 2 || pins_driven == 4) {
        if (!peek)
            m->mon_id_dir = pins_driven;
        state = mach64_mon_id_state_dir(m, pins_driven);
    }
    uint32_t in =
        ((state & 4u) ? GPIO_SENSE_A : 0u) | ((state & 2u) ? GPIO_SENSE_B : 0u) | ((state & 1u) ? GPIO_SENSE_C : 0u);
    uint32_t data = (v & dir) | (in & ~dir & GPIO_SENSE_MASK);
    return (v & ~GPIO_SENSE_MASK) | data;
}

uint32_t ragepro_chip_id(const mach64_t *m) {
    return (uint32_t)m->dev->decl->revision << 24 | RAGEPRO_DEVICE_ID;
}

void ragepro_set_revision(pci_device_t *dev, uint8_t revision) {
    dev->decl = revision == RAGEPRO_REVISION_PRO ? &ragepro_pro_decl : &ragepro_decl;
}

bool gp_reg_read(mach64_t *m, int dw, uint32_t *out, bool peek) {
    switch (dw) {
    case DW_CONFIG_CHIP_ID:
        *out = ragepro_chip_id(m);
        return true;
    case DW_CONFIG_CNTL_GP:
        // The aperture arrangement is fixed on PCI: "always 2x8 MB", its
        // location "fixed by the PCI configuration space" (RRG p. 44).
        *out = RAGEPRO_CONFIG_CNTL;
        return true;
    case DW_DAC_CNTL:
        // No monitor-ID pins here (they moved to GP_IO): a plain latch.
        *out = m->reg[DW_DAC_CNTL];
        return true;
    case DW_GP_IO:
        *out = gp_gpio_read(m, peek);
        return true;
    case DW_GUI_STAT:
        // Engine idle, and FIFO_CNT (bits 25:16) — the number of empty
        // command-FIFO entries, "less than or equal to 32" on the 3D RAGE
        // family (RRG 3D RAGE p. 4-106) — says the whole FIFO is free.
        // ATI's Mac accelerator waits on this count, not on FIFO_STAT:
        // `while (((GUI_STAT >> 16) & $3FF) < n);` hangs on a 0 here.
        *out = GUI_STAT_FIFO_FREE << 16;
        return true;
    case DW_CLOCK_CNTL:
        *out = (m->reg[DW_CLOCK_CNTL] & ~(0xFFu << CLOCK_PLL_DATA_SHIFT)) |
               ((uint32_t)m->pll[CLOCK_PLL_ADDR(m->reg[DW_CLOCK_CNTL])] << CLOCK_PLL_DATA_SHIFT);
        return true;
    default:
        return false;
    }
}

bool gp_reg_write(mach64_t *m, int dw, uint32_t value) {
    switch (dw) {
    case DW_CONFIG_CHIP_ID:
    case DW_CONFIG_STAT0:
    case DW_CONFIG_CNTL_GP:
        LOG_OBJ(m->dev->object, 1, "Rage Pro: write to read-only register (dword $%02X) = $%08X — ignored", dw, value);
        return true;
    case DW_DAC_CNTL:
        m->reg[DW_DAC_CNTL] = value;
        mach64_clut_changed(m); // DAC_8BIT_EN rescales the palette
        return true;
    case DW_GP_IO: {
        m->reg[DW_GP_IO] = value;
        uint32_t dir = (value >> GPIO_DIR_SHIFT) & GPIO_SENSE_MASK;
        uint8_t driven = (uint8_t)(((dir & GPIO_SENSE_A) ? 4u : 0u) | ((dir & GPIO_SENSE_B) ? 2u : 0u) |
                                   ((dir & GPIO_SENSE_C) ? 1u : 0u));
        if (driven == 0 || driven == 1 || driven == 2 || driven == 4) {
            m->mon_id_dir = driven;
            mach64_sense_step(m);
        }
        return true;
    }
    case DW_CLOCK_CNTL:
        // A write with PLL_WR_EN set stores byte 2 into the PLL register
        // PLL_ADDR names.  Drivers set the address (byte 1) and then the
        // data (byte 2) with two byte stores; the first carries the old
        // data byte, which the second then overwrites.
        m->reg[DW_CLOCK_CNTL] = value;
        if (value & CLOCK_PLL_WR_EN) {
            uint32_t a = CLOCK_PLL_ADDR(value);
            m->pll[a] = (uint8_t)(value >> CLOCK_PLL_DATA_SHIFT);
            LOG_OBJ(m->dev->object, 4, "Rage Pro: PLL[%u] = $%02X", a, m->pll[a]);
        }
        return true;
    case DW_MEM_CNTL:
        if ((value & 0xFu) != mach64_mem_size_code(m))
            LOG_OBJ(m->dev->object, 1, "Rage Pro: MEM_CNTL wrote MEM_SIZE=%u; this chip has %u MB — keeping %u",
                    value & 0xFu, m->vram_size >> 20, mach64_mem_size_code(m));
        m->reg[DW_MEM_CNTL] = (value & ~0xFu) | mach64_mem_size_code(m);
        return true;
    default:
        return false;
    }
}

// The integrated palette DAC (RRG p. 67; PRG p. 30): DAC_REGS' four byte
// lanes are the write index, the data port (R, G, B, then the entry
// auto-advances), the pixel mask and the read index.
uint8_t gp_dac_read_lane(mach64_t *m, uint32_t lane, bool peek) {
    switch (lane & 3u) {
    case 0:
    case 3:
        return ramdac_seq_addr(&m->pal);
    case 1:
        return rgb514_palette_data_read(m, peek);
    default:
        return m->dac_pixel_mask;
    }
}

void gp_dac_write_lane(mach64_t *m, uint32_t lane, uint8_t value) {
    switch (lane & 3u) {
    case 0:
    case 3:
        ramdac_seq_set_waddr(&m->pal, value);
        return;
    case 1:
        rgb514_palette_data_write(m, value);
        return;
    default:
        m->dac_pixel_mask = value;
        return;
    }
}

// ============================================================
// Rage Pro: BAR2 (the register aperture) and BAR1 (block-decoded I/O)
// ============================================================
// BAR2 maps both 1 KB blocks with no framebuffer around them — block 1 at
// +$000, block 0 at +$400 — which is how drivers reach the registers once
// BUS_APER_REG_DIS has taken them out of BAR0.  The BAR is 4 KB and the two
// blocks repeat in its upper half: ATI's Mac OS accelerator streams colour
// host data with stmw to +$E00 (block 0's HOST_DATA through the upper copy)
// with HOST_BIG_ENDIAN_EN set — pixel order comes out right only if that
// copy is the same little-endian face (a byte-swapping copy would swap
// twice), and with the upper half unmapped every alert drew without its
// text.  BAR1 is the classic block-decoded I/O file: dword = offset / 4,
// block 0 dwords $00-$3F.  Both are little-endian register faces, like the
// BAR0 alias.
#define RAGEPRO_BAR2_DECODE 0x7FFu // the 2 KB of blocks, repeated through 4 KB

static uint8_t aux_rd8(void *ctx, uint32_t offset, bool peek) {
    mach64_t *m = (mach64_t *)ctx;
    offset &= RAGEPRO_BAR2_DECODE;
    if (offset < 0x400u)
        return le_lane8(m->reg1[offset >> 2], offset);
    return mach64_reg_read_lane(m, (int)((offset & 0x3FFu) >> 2), offset & 3u, peek);
}

static void aux_write8(void *ctx, uint32_t offset, uint8_t value) {
    mach64_t *m = (mach64_t *)ctx;
    offset &= RAGEPRO_BAR2_DECODE;
    if (offset < 0x400u) {
        le_lane8_set(&m->reg1[offset >> 2], offset, value);
    } else {
        mach64_reg_write_lane(m, (int)((offset & 0x3FFu) >> 2), offset & 3u, value);
    }
}

static uint16_t aux_rd16(void *ctx, uint32_t offset, bool peek) {
    return (uint16_t)((aux_rd8(ctx, offset, peek) << 8) | aux_rd8(ctx, offset + 1, peek));
}

static void aux_write16(void *ctx, uint32_t offset, uint16_t value) {
    aux_write8(ctx, offset, (uint8_t)(value >> 8));
    aux_write8(ctx, offset + 1, (uint8_t)value);
}

static uint32_t aux_rd32(void *ctx, uint32_t offset, bool peek) {
    mach64_t *m = (mach64_t *)ctx;
    offset &= RAGEPRO_BAR2_DECODE;
    if (offset < 0x400u) {
        LOG_OBJ(m->dev->object, 5, "Rage Pro: block-1 dword $%02X read (BAR2)", (unsigned)(offset >> 2));
        return MACH64_LE32(m->reg1[offset >> 2]);
    }
    return MACH64_LE32(mach64_reg_read(m, (int)((offset & 0x3FFu) >> 2), peek));
}
MEMORY_READ_FACE(aux)

static void aux_write32(void *ctx, uint32_t offset, uint32_t value) {
    mach64_t *m = (mach64_t *)ctx;
    offset &= RAGEPRO_BAR2_DECODE;
    if (offset < 0x400u) {
        m->reg1[offset >> 2] = MACH64_LE32(value);
        LOG_OBJ(m->dev->object, 5, "Rage Pro: block-1 dword $%02X = $%08X (BAR2)", (unsigned)(offset >> 2),
                MACH64_LE32(value));
    } else {
        mach64_reg_write(m, (int)((offset & 0x3FFu) >> 2), MACH64_LE32(value));
    }
}

// A cache line through BAR2 (memory.h, write_line): ATI's driver streams
// host data as lines of block 0's HOST_DATA.  Such a line feeds the
// operation in one go, as the eight register writes would; any other line is
// its eight word writes.
static void aux_write_line(void *ctx, uint32_t offset, const uint8_t *bytes) {
    mach64_t *m = (mach64_t *)ctx;
    uint32_t o = offset & RAGEPRO_BAR2_DECODE;
    int dw0 = (int)((o & 0x3FFu) >> 2);
    if (o >= 0x400u && dw0 >= DW_HOST_DATA0 && dw0 + 7 <= DW_HOST_DATA_LAST) {
        uint32_t v[MEM_LINE_SIZE / 4];
        for (uint32_t i = 0; i < MEM_LINE_SIZE / 4; i++) {
            const uint8_t *b = bytes + 4u * i;
            v[i] = RD_LE32(b);
            m->reg[dw0 + (int)i] = v[i];
        }
        mach64_host_feed_n(m, v, MEM_LINE_SIZE / 4);
        return;
    }
    for (uint32_t i = 0; i < MEM_LINE_SIZE; i += 4)
        aux_write32(ctx, offset + i, RD_BE32(&bytes[i]));
}

static uint8_t bio_rd8(void *ctx, uint32_t offset, bool peek) {
    return mach64_reg_read_lane((mach64_t *)ctx, (int)((offset & 0xFFu) >> 2), offset & 3u, peek);
}

static void bio_write8(void *ctx, uint32_t offset, uint8_t value) {
    mach64_reg_write_lane((mach64_t *)ctx, (int)((offset & 0xFFu) >> 2), offset & 3u, value);
}

static uint16_t bio_rd16(void *ctx, uint32_t offset, bool peek) {
    return (uint16_t)((bio_rd8(ctx, offset, peek) << 8) | bio_rd8(ctx, offset + 1, peek));
}

static void bio_write16(void *ctx, uint32_t offset, uint16_t value) {
    bio_write8(ctx, offset, (uint8_t)(value >> 8));
    bio_write8(ctx, offset + 1, (uint8_t)value);
}

static uint32_t bio_rd32(void *ctx, uint32_t offset, bool peek) {
    return MACH64_LE32(mach64_reg_read((mach64_t *)ctx, (int)((offset & 0xFFu) >> 2), peek));
}
MEMORY_READ_FACE(bio)

static void bio_write32(void *ctx, uint32_t offset, uint32_t value) {
    mach64_reg_write((mach64_t *)ctx, (int)((offset & 0xFFu) >> 2), MACH64_LE32(value));
}

// ============================================================
// The Rage Pro — the beige Power Macintosh G3's on-board video
// ============================================================
//
// The same mach64 register file, CRTC, palette path and draw engine as the
// GX above, with the CT-generation differences switched on by `gp`: the
// integrated DAC and PLL, GP_IO monitor sense, register block 1, the BAR2
// register aperture and the big-endian framebuffer view.  It is soldered
// to the logic board (a builtin, not a card), carries no expansion ROM —
// Open Firmware runs the ATI FCode stored in the Mac ROM for device $4750
// and Mac OS loads the ROM's `ATY,RAGEIII` ndrv — and has 2 MB of SGRAM,
// the shipping configuration.
//
// The monitor is the one the configuration plugs into the machine's built-in
// video port: one of the GX's own monitor rows (the 14" RGB by default, a
// 640 x 480 display whose code every Mac driver knows, or one of the
// multiple-scan displays or the 21"), or "none" -- every sense line floats
// high, which the chip's FCode reads as "nothing attached" -- how a G3 runs
// with its display on a PCI card instead.

// The bus has allocated `dev` and its mach64_t and reset the header.
// The Rage Pro's own faces: BAR1, block-decoded I/O (dword = offset / 4),
// and BAR2, block 1 at +0 and block 0 at +$400, which takes castouts whole.
MEMORY_IFACE(bio);
static const memory_interface_t aux_iface = {MEMORY_IFACE_FIELDS(aux), .write_line = aux_write_line};

static int ragepro_init(pci_device_t *dev, config_t *cfg, const rom_image_t *rom, const slot_opts_t *opts) {
    (void)rom;
    mach64_t *m = (mach64_t *)dev->priv;
    m->dev = dev;
    m->cfg = cfg;
    m->gp = true;
    // The board's 2 MB of SGRAM plus Apple's 4 MB SO-DIMM -- the largest
    // configuration sold, and a superset of every other: the only modes it
    // adds are deeper ones (millions at 1024 x 768 and 1152 x 870, 32-bit
    // at 1280 x 1024; developer note Table 3-2), and nothing in a guest
    // depends on having less.
    m->vram_size = RAGEPRO_VRAM;
    m->vram = (uint8_t *)calloc(1, m->vram_size);
    m->display.cpu_mem = m->vram; // CPU stores into it are tracked (display.h)
    m->display.cpu_mem_size = m->vram_size;
    m->blank_size = m->vram_size < MACH64_BLANK_MAX ? m->vram_size : MACH64_BLANK_MAX;
    m->blank = (uint8_t *)calloc(1, m->blank_size);
    m->compose = (uint8_t *)calloc(1, m->vram_size);
    if (!m->vram || !m->blank || !m->compose) {
        free(m->vram);
        free(m->blank);
        free(m->compose);
        return -EINVAL;
    }
    mach64_strap_monitor(m, opts);
    mach64_reset(dev, cfg);

    pci_bar_backing_iface(dev, MACH64_BAR_APER, &mach64_aper_iface, m);
    pci_bar_backing_host(dev, MACH64_BAR_APER, mach64_aper_host_page);
    pci_bar_backing_iface(dev, RAGEPRO_BAR_IO, &bio_iface, m);
    pci_bar_backing_iface(dev, RAGEPRO_BAR_AUX, &aux_iface, m);

    LOG_OBJ(dev->object, 2, "Rage Pro: seated at slot %d: %u MB SGRAM, monitor '%s' (primary sense %u)",
            dev->slot_index, m->vram_size >> 20, m->mon ? m->mon->id : MONITOR_NONE, m->mon_primary);
    return 0;
}

const pci_card_kind_t ati_rage_pro_kind = {
    .id = "ati_rage_pro",
    .display_name = "Built-in video",
    .attach = PCI_ATTACH_BUILTIN,
    .card_class = "display",
    .monitors = mach64_monitors,
    .ops = &ragepro_ops,
    .decl = &ragepro_decl,
    .priv_size = sizeof(mach64_t),
    .init = ragepro_init,
    .views = ragepro_views,
};
