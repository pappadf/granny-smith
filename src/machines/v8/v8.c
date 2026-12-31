// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// v8.c
// The V8 family -- see v8.h.  One build for the LC and LC II (V8),
// the Classic II (Eagle) and the Color Classic (Spice): the II-family core, VIA1
// with the Egret or Cuda companion on its shift register, the Combo's SCC and 5380,
// the sound block (an ASC subset), SWIM, the RBV-style pseudo-VIA2 at
// $50F26000, the Ariel CLUT and the built-in video, and the V8's RAM decode.
//
// RAM decode.  The decoder places two banks in a 10 MB RAM space (Apple,
// *Macintosh LC Computer* Developer Note (1990) p. 11; *Macintosh Color
// Classic* Developer Note (1993) pp. 6, 22): the SIMM bank first, from 0, its
// size programmed into bits 7-6 of the expansion register ($50F26001; 00 = 0,
// 01 = 2, 10 = 4, 11 = 8 MB), then the soldered RAM, decoded as 4 MB (bit 5 =
// 0) or 2 MB (bit 5 = 1).  The top 2 MB of the space, $800000-$9FFFFF, always
// shows the top 2 MB of the soldered RAM -- which is how the sound buffer at
// $9FF000 and the Classic II's screen at $9F9A80 are in RAM on every
// configuration.  The ROM sizes RAM by programming the bits and probing, so
// every write to the register re-decodes the space.  A bank smaller than its
// decode repeats; a decoded range with nothing behind it floats.
//
// The final decode is host-contiguous by construction: host RAM is laid out
// [SIMM bank][soldered RAM], so the PMMU's plain `phys < ram_size` path
// serves it, and the $800000 image is one host region.  On a full 10 MB
// (8 MB of SIMMs over 4 MB soldered) the soldered RAM's bottom 2 MB has no
// address once sized and lives in a side buffer.

#include "v8.h"
#include "display_class.h" // display_role_ops_t
#include "v8_internal.h"

#include "m68k_board.h"

#include "chip_classes.h"
#include "machine_build.h"
#include "machine_irq.h"
#include "mdu_io.h" // mdu_io_ranges_tbl: the island
#include "slot_tables.h"

#include "asc.h"
#include "checkpoint.h"
#include "cpu.h"
#include "cuda.h"
#include "debug.h"
#include "egret.h"
#include "floppy.h"
#include "image.h"
#include "log.h"
#include "mmu.h"
#include "rbv.h"
#include "rbv_board.h"
#include "rtc.h"
#include "scc.h"
#include "scsi.h"
#include "via.h"

#include <stdlib.h>
#include <string.h>

LOG_CLASS(v8_board, .role = "display");

#define MB (1024u * 1024u)

#define V8_DATAB_MAP32 0x08u // RvDataB bit 3: 1 = the 32-bit map (the LC's map select)

// ============================================================
// I/O island
// ============================================================

// The Ariel as the island's colour-DAC device (the VDAC row), its context the
// board.
static uint8_t v8_ariel_dev_read(void *dev, uint32_t off) {
    return v8_ariel_read((v8_state_t *)dev, off);
}
static uint8_t v8_ariel_dev_peek(void *dev, uint32_t off) {
    return v8_ariel_peek((v8_state_t *)dev, off);
}
static void v8_ariel_dev_write(void *dev, uint32_t off, uint8_t value) {
    v8_ariel_write((v8_state_t *)dev, off, value);
}

static const memory_interface_t v8_ariel_iface = {
    .read_uint8 = v8_ariel_dev_read,
    .write_uint8 = v8_ariel_dev_write,
    .peek_uint8 = v8_ariel_dev_peek,
};

// The $50F00000 island (LC Developer Note p. 11; Color Classic Developer Note
// Figure 2-3) is the MDU's, row for row (mdu_io.c): VIA1, the Combo's SCC
// and 5380 (handshake, registers and pseudo-DMA windows), the sound block,
// SWIM, the Ariel at the VDAC row and the V8 registers at the RBV row.

// Bind the devices the island routes to.
static void v8_io_bind(v8_state_t *st) {
    config_t *cfg = st->cfg;
    board_io_t *io = &st->io;
    m68k_board_io_install(io, cfg, &v8_ops(cfg)->desc);
    board_io_set_owner(io, st); // Sonora's handler rows' context
    io->window_base = V8_ISLAND_BASE; // the island is mapped here, not at the ROM space's end
    board_io_bind_port(io, BOARD_DEV_VIA1, st->core.via1, &via_reg_port);
    board_io_bind_port(io, BOARD_DEV_SCC, st->core.scc, &scc_reg_port);
    board_io_bind_port(io, BOARD_DEV_SCSI, st->devs.scsi, &ncr5380_reg_port);
    board_io_bind_port(io, BOARD_DEV_ASC, st->devs.asc, &asc_reg_port);
    board_io_bind_port(io, BOARD_DEV_FLOPPY, st->devs.floppy, &floppy_reg_port);
    board_io_bind_port(io, BOARD_DEV_RBV, st->devs.rbv, &rbv_reg_port);
    board_io_bind_dev(io, BOARD_DEV_VDAC, st, &v8_ariel_iface);
}

// ============================================================
// RAM decode
// ============================================================

// The windows that show soldered-RAM offsets [off, off + len) at `base`,
// repeating every pcb_size where the span runs past it (a decode window wider
// than the RAM).  With the full 10 MB the bottom 2 MB is the side buffer and
// the top follows the SIMMs, so a span is split where the two meet.
static int v8_pcb_windows(const v8_state_t *st, ram_window_t *w, uint32_t base, uint32_t len, uint32_t off) {
    if (!st->pcb_hidden) {
        uint32_t size = off + len <= st->pcb_size ? len : st->pcb_size;
        w[0] = (ram_window_t){base, len, st->pcb_host + (off + len <= st->pcb_size ? off : 0), size};
        return 1;
    }
    int n = 0;
    if (off < 2 * MB) {
        uint32_t part = len < 2 * MB - off ? len : 2 * MB - off;
        w[n++] = (ram_window_t){base, part, st->pcb_hidden + off, part};
        base += part, off += part, len -= part;
    }
    if (len)
        w[n++] = (ram_window_t){base, len, st->pcb_host + (off - 2 * MB), len};
    return n;
}

// The 10 MB RAM space as the decoded size bits place it (ram_banks.h): the
// SIMM bank from 0 through bank A's size, the soldered RAM above it through
// its decode window, and the soldered RAM's top 2 MB imaged at the top of the
// space (the last window, so it wins over the soldered window's tail).
static int v8_ram_windows(const v8_state_t *st, ram_window_t *w) {
    static const uint32_t bank_a_sizes[4] = {0, 2 * MB, 4 * MB, 8 * MB};
    uint8_t exp = st->ram_decoded_exp;
    uint32_t bank_a = bank_a_sizes[(exp >> 6) & 3];
    uint32_t pcb_decode = (exp & 0x20) ? 2 * MB : 4 * MB;
    int n = 0;
    if (bank_a && st->simm_size)
        w[n++] = (ram_window_t){0, bank_a, st->simm_host, st->simm_size};
    n += v8_pcb_windows(st, w + n, bank_a, pcb_decode, 0);
    n += v8_pcb_windows(st, w + n, V8_RAM_IMAGE, V8_RAM_SPACE - V8_RAM_IMAGE,
                        st->pcb_size - (V8_RAM_SPACE - V8_RAM_IMAGE));
    return n;
}

void v8_ram_apply(v8_state_t *st) {
    ram_window_t w[RAM_BANKS_WINDOWS];
    int n = st->ram_decoded ? v8_ops(st->cfg)->ram_windows(st, w) : 0;
    ram_banks_decode(&st->ram, w, n);
}

// Decode the 10 MB RAM space as the size bits in `exp` place it (MMU-off view).
static void v8_map_ram_decode(v8_state_t *st, uint8_t exp) {
    st->ram_exp = exp;
    st->ram_decoded_exp = exp;
    st->ram_decoded = true;
    v8_ram_apply(st);
}

// The overlay's change hook: a drop decodes the RAM space, RAM at zero as
// the size bits currently decode (the overlay turns both ROM windows direct
// itself; its alias is the 32-bit ROM space).  An arm leaves it as it was:
// the overlay covers the bottom of it.
static void v8_overlay_changed(void *owner, bool armed) {
    v8_state_t *st = owner;
    if (!armed)
        v8_map_ram_decode(st, rbv_exp(st->devs.rbv));
}

// The RAM-decode register written (the V8's expansion register, Sonora's RAM
// configuration register; both the RBV's register 1): re-decode the RAM space
// (unless the ROM overlay still owns the bottom of it; the drop decodes then).
static void v8_ram_reg_written(void *ctx, uint32_t word) {
    uint8_t value = (uint8_t)word;
    v8_state_t *st = ctx;
    config_t *cfg = st->cfg;
    LOG(2, "%s RAM decode register = $%02X (pc=%08X)", v8_ops(cfg)->desc.chipset, value, cpu_get_pc(cfg->cpu));
    st->ram_exp = value;
    if (!st->overlay.armed)
        v8_ops(cfg)->map_ram_decode(st, value);
}

// The LC's map select (v8_board_t.map_select): RvDataB bit 3 clear decodes
// the 24-bit map, the address bus's top byte ignored; set, all 32 lines.  The
// CPU's decode as the RAM claim's owner declares it (its cpu_decode).
static void v8_cpu_decode(void *owner, uint32_t *addr_mask, memory_bus_err_window_t *win) {
    v8_state_t *st = owner;
    (void)win; // the board's window in either map
    if (v8_board(st->cfg)->map_select && !st->map32)
        *addr_mask = 0x00FFFFFFu;
}

// The map select latched: the CPU reads its decode again.
static void v8_apply_map_select(v8_state_t *st) {
    config_t *cfg = st->cfg;
    if (v8_board(cfg)->map_select)
        memory_cpu_decode_changed(cfg->memory_map);
}

// RvDataB written: the board latches the map select and decodes by it.
static void v8_datab_written(void *ctx, uint32_t word) {
    uint8_t value = (uint8_t)word;
    v8_state_t *st = ctx;
    st->map32 = (value & V8_DATAB_MAP32) != 0;
    v8_apply_map_select(st);
}

// Split the configured total into the SIMM bank and the soldered RAM and lay
// out the host buffer (see the file header).
static int v8_ram_layout(v8_state_t *st) {
    config_t *cfg = st->cfg;
    const v8_board_t *b = v8_board(cfg);
    uint8_t *ram = ram_native_pointer(cfg->memory_map, 0);
    uint32_t total = memory_ram_size(cfg->memory_map);
    st->pcb_size = b->pcb_ram;
    if (total >= V8_RAM_SPACE && b->pcb_ram + 8 * MB > V8_RAM_SPACE) {
        // 8 MB of SIMMs over more soldered RAM than the space has room for.
        st->simm_size = 8 * MB;
        st->pcb_hidden = calloc(1, b->pcb_ram - (V8_RAM_SPACE - 8 * MB));
        if (!st->pcb_hidden)
            return -ENOMEM;
    } else {
        st->simm_size = total > b->pcb_ram ? total - b->pcb_ram : 0;
    }
    st->simm_host = ram;
    st->pcb_host = ram + st->simm_size;
    LOG(2, "%s RAM: %u KB SIMMs + %u KB soldered", v8_ops(cfg)->desc.chipset, st->simm_size / 1024,
        st->pcb_size / 1024);
    return 0;
}

// ============================================================
// Memory layout
// ============================================================

static void v8_memory_layout_init(v8_state_t *st) {
    config_t *cfg = st->cfg;
    const v8_board_t *b = v8_board(cfg);

    // The I/O island, once.  It does NOT repeat at $50F40000: the VRAM window
    // is there (empty on the Eagle), and the ROM tells a VISA-lineage decoder
    // from the MDU by exactly that -- VIA1's IER must not reappear $40000 up.
    board_io_fill_interface(&st->io_interface);
    memory_map_add(cfg->memory_map, V8_ISLAND_BASE, V8_ISLAND_SIZE, "I/O", &st->io_interface, &st->io);

    // The RAM space, decoded by the size bits
    ram_banks_claim_cpu(cfg->memory_map, &st->ram, 0, V8_RAM_SPACE, "RAM", v8_cpu_decode, st);

    // VRAM pages direct over the island's window, repeating through the
    // 512 KB decode (the ROM sizes the VRAM by that wrap).
    if (b->fb_source == V8_FB_VRAM && st->video.vram) {
        memory_claim_host(cfg->memory_map, V8_VRAM_BASE, V8_VRAM_WINDOW, st->video.vram, st->video.vram_size, true, 1,
                          "VRAM");
    }

    // The low 16 MB repeats the 24-bit map in either addressing mode (Classic
    // II Developer Note p. 7: "the same address can be used in either 24-bit
    // or 32-bit modes"): ROM at $A00000-$DFFFFF, the I/O space at $F00000.
    memory_map_add(cfg->memory_map, V8_LOW_IO_BASE, V8_ISLAND_SIZE, "I/O (24-bit)", &st->io_interface, &st->io);
    if (b->fb_source == V8_FB_VRAM && st->video.vram)
        memory_claim_host(cfg->memory_map, V8_LOW_IO_BASE + (V8_VRAM_BASE & 0xFFFFFu), V8_VRAM_WINDOW, st->video.vram,
                          st->video.vram_size, true, 1, "VRAM (24-bit)");

    // The overlay: ROM at zero until the first access to the ROM space, in
    // either map.  Its trigger aperture is the 24-bit ROM window; the 32-bit
    // ROM space is its alias, routed through the same trigger on every arm
    // (the ROM's restart path runs on there after its RESET) until the drop.
    m68k_board_overlay_init(&st->overlay, cfg, st, V8_LOW_ROM_START, V8_LOW_ROM_END, v8_ops(cfg)->desc.chipset);
    m68k_board_overlay_set_alias(&st->overlay, V8_ROM_START, V8_ROM_END);
    st->overlay.on_change = v8_overlay_changed;
    m68k_board_overlay_claim(&st->overlay);
    m68k_board_overlay_arm(&st->overlay);
}

// The V8, Eagle and Spice decoders: the ROM space at $40000000 with the
// 24-bit windows below, the I/O island the MDU's, the PDS slot's space empty.
const v8_chip_ops_t v8_chip_ops = {
    .desc =
        {
               .chipset = "V8",
               .rom_base = V8_ROM_START,
               .rom_end = V8_ROM_END,
               .io_ranges = mdu_io_ranges_tbl,
               .io_mirror_mask = V8_IO_MIRROR,
               .io_unmapped_read = 0xFF,
               .bus_err_lo = 0xFE000000u,
               .bus_err_hi = 0xFEFFFFFFu,
               },
    .ram_layout = v8_ram_layout,
    .map_ram_decode = v8_map_ram_decode,
    .ram_windows = v8_ram_windows,
    .memory_layout_init = v8_memory_layout_init,
    .vram_base = V8_VRAM_BASE,
    // The decoder answers the whole low 16 MB (RAM, the 24-bit ROM and I/O
    // windows): nothing there times out.  A write the ROM's tables send to
    // the ROM through $A00000 completes and is dropped, as on the hardware.
    .ram_size_max = V8_LOW_IO_BASE + V8_LOW_IO_SIZE,
    .ram_space = V8_RAM_SPACE,
};

// ============================================================
// VIA1 / RBV / Egret wiring
// ============================================================

// VIA1 port A: PA5 is the floppy head select.  (Port B carries the Egret or
// Cuda handshake and the shift register its bytes: the companion's.)
// Context: the board.
static void v8_via1_pa(void *context, uint8_t output, uint8_t changed) {
    (void)changed;
    v8_state_t *st = context;
    m68k_board_via1_head_sel(st->devs.floppy, output);
}

// MonP depth field -> the built-in video.
static void v8_rbv_mode(void *context, uint32_t depth_code) {
    v8_video_set_depth((v8_state_t *)context, (int)depth_code);
}

// MonP RvVIDOff -> the built-in video switched off or on.
static void v8_rbv_blank(void *context, bool video_off) {
    v8_video_set_blank((v8_state_t *)context, video_off);
}

// The board's block: overlay state, the decoded size bits and the video.
static void part_save_v8(void *obj, checkpoint_t *cp) {
    v8_state_t *st = obj;
    config_t *cfg = st->cfg;
    uint8_t armed = st->overlay.armed ? 1 : 0;
    system_write_checkpoint_data(cp, &armed, 1);
    system_write_checkpoint_data(cp, &st->ram_exp, 1);
    uint8_t map32 = st->map32 ? 1 : 0;
    system_write_checkpoint_data(cp, &map32, 1);
    // The RAM decode in force (the size bits it was decoded from): what the
    // board decodes by, which the overlay's drop set
    uint8_t decoded[2] = {st->ram_decoded ? 1 : 0, st->ram_decoded_exp};
    system_write_checkpoint_data(cp, decoded, sizeof decoded);
    if (st->pcb_hidden)
        system_write_checkpoint_data(cp, st->pcb_hidden, st->pcb_size - (V8_RAM_SPACE - 8 * MB));
    if (v8_ops(cfg)->checkpoint)
        v8_ops(cfg)->checkpoint(st, cp);
    v8_video_checkpoint(st, cp);
}

// Load the board's block over the board as built.
static void part_load_v8(void *obj, checkpoint_t *cp) {
    v8_state_t *st = obj;
    config_t *cfg = st->cfg;
    uint8_t armed = 1;
    system_read_checkpoint_data(cp, &armed, 1);
    system_read_checkpoint_data(cp, &st->ram_exp, 1);
    uint8_t map32 = 0;
    system_read_checkpoint_data(cp, &map32, 1);
    st->map32 = map32 != 0;
    uint8_t decoded[2] = {0, 0};
    system_read_checkpoint_data(cp, decoded, sizeof decoded);
    st->ram_decoded = decoded[0] != 0;
    st->ram_decoded_exp = decoded[1];
    if (st->pcb_hidden)
        system_read_checkpoint_data(cp, st->pcb_hidden, st->pcb_size - (V8_RAM_SPACE - 8 * MB));
    if (v8_ops(cfg)->restore)
        v8_ops(cfg)->restore(st, cp);
    v8_video_restore(st, cp);
    // The board's own decode follows what was just read: the overlay's pages
    // and the RAM space are stale, and the CPU decode follows the map latch
    m68k_board_overlay_loaded(&st->overlay, armed != 0);
    v8_ram_apply(st);
    v8_apply_map_select(st);
}

// ============================================================
// Init / teardown
// ============================================================

// The board's share of its /RESET net: the overlay re-arms, the decoder's
// own half, the pseudo-VIA2 (whose RAM-decode register clears, so the RAM
// decode follows) and the map RvDataB's reset value selects; the other
// devices on the net are reset by their own classes.
static void v8_board_reset(void *self) {
    v8_state_t *st = self;
    m68k_board_overlay_arm(&st->overlay); // unconditionally: the pages may have changed
    if (v8_ops(st->cfg)->bus_reset)
        v8_ops(st->cfg)->bus_reset(st);
    rbv_reset(st->devs.rbv);
    st->ram_exp = 0;
    v8_apply_map_select(st); // RvDataB's reset value selects the map
}

// The board's parameters: the model's board, for its block's check.
typedef struct v8_board_params {
    const v8_board_t *board;
} v8_board_params_t;

// The block part_save_v8 writes on this board: the four latches, the
// soldered RAM's hidden half where the RAM fitted hides one (a size this
// board alone gives), Sonora's own registers, then the video's records.
static bool v8_board_check(const void *params, checkpoint_t *cp, const char *path, check_facts_t *facts) {
    (void)facts;
    const v8_board_t *b = ((const v8_board_params_t *)params)->board;
    const uint64_t latches[] = {1, 1, 1, 2};
    if (!checkpoint_check_record_sizes(cp, path, latches, 4))
        return false;
    uint64_t size = 0;
    uint64_t hidden = b->pcb_ram + 8 * MB > V8_RAM_SPACE ? b->pcb_ram - (V8_RAM_SPACE - 8 * MB) : 0;
    if (hidden && checkpoint_peek_record_size(cp, &size) && size == hidden &&
        !checkpoint_check_record_sizes(cp, path, &hidden, 1))
        return false;
    const v8_chip_ops_t *ops = b->kind == V8_KIND_SONORA ? &sonora_chip_ops : &v8_chip_ops;
    const uint64_t any = 0;
    if (ops->checkpoint && !checkpoint_check_record_sizes(cp, path, &any, 1))
        return false;
    return v8_video_check(b, cp, path);
}

static const object_life_t v8_board_life = {
    .save = part_save_v8, .load = part_load_v8, .reset = v8_board_reset, .check = v8_board_check};

// The built-in video as the machine's display (display_role_ops_t): the
// decoder's video is no slot device.
static display_t *v8_board_display(void *self) {
    return v8_video_display(self);
}
static const display_role_ops_t v8_display_role = {.display = v8_board_display};

// The board's own state, built empty: the family root's connect lays out its
// decode once the devices it decodes exist (v8_setup).
static void *v8_board_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    v8_state_t *st = calloc(1, sizeof(*st));
    if (!st) {
        LOG_OBJ(self, 0, "Error: out of memory allocating the board state for %s", cfg->machine->name);
        return NULL;
    }
    st->cfg = cfg;
    return st;
}

// What the board holds that the engine does not build: the video's buffers
// and its node, the soldered RAM's hidden half.
static void v8_board_destroy(void *state, config_t *cfg) {
    (void)cfg;
    v8_state_t *st = state;
    v8_video_teardown(st);
    free(st->pcb_hidden);
    free(st);
}

static const object_build_ops_t v8_board_build = {.construct = v8_board_construct, .destroy = v8_board_destroy};

static const class_desc_t v8_board_class = {
    .build = &v8_board_build,
    .params_size = sizeof(v8_board_params_t),
    .name = "v8_board",
    .role = "display",
    .role_ops = &v8_display_role,
    .doc = "The V8 / Sonora decoder: the RAM decode and map select, the ROM overlay, the I/O island and the video",
    .life = &v8_board_life,
};

// The machine's objects, in the order they are built (machine_build.h): the
// 68k core with VIA1 alone -- the decoder's pseudo-VIA2 stands for VIA2 --
// and the board.
static void v8_children(const void *params, struct object_emit *e) {
    const machine_build_params_t *p = params;
    const v8_board_t *b = (const v8_board_t *)p->profile->board;
    const v8_chip_ops_t *ops = b->kind == V8_KIND_SONORA ? &sonora_chip_ops : &v8_chip_ops;
    // The machine-ID strap on VIA1 PA6/PA4/PA2/PA1 (a pin the strap holds
    // low is tied low; the others idle high), and VIA1's timers from the CPU
    // clock exactly
    m68k_board_core_children_vias(e, p, &ops->desc, 0,
                                  &(m68k_core_vias_t){
                                      .via1_strap_low = {(uint8_t)(~b->id_strap & 0x56u), 0},
                                        .exact_clock = true
    });
    object_emit_child(e, "board", &v8_board_class, &(v8_board_params_t){.board = b});
    // ADB, the Combo's 5380, the sound block (an ASC subset), SWIM and the
    // Egret or Cuda companion, as the IIsi builds them; the pseudo-VIA2, its
    // MonP sense lines strapped with the monitor (a built-in CRT's own strap)
    const rbv_board_spec_t spec = {
        .companion = b->cuda ? RBV_BOARD_CUDA : RBV_BOARD_EGRET,
        .asc_version = b->asc_version,
        .asc_fifo_only = true,
        .asc_mono = !b->asc_stereo,
    };
    int drives = p->floppies;
    uint8_t sense = b->crt_width ? b->crt_sense : (uint8_t)(p->slots->builtin_sense & 7u);
    rbv_board_children(e, &spec, RBV_VARIANT_V8, sense, drives);
}

// The decoder's own work once the core exists: the board's typed pointers to
// the core and the devices it shares with the IIsi, the RAM layout, the video,
// the PMMU's strap and the memory map; the first step of the root's connect
// (false: a resource is missing).  The family keeps no state of its own.
static bool v8_setup(struct object *self, config_t *cfg) {
    const v8_chip_ops_t *ops = v8_ops(cfg);
    v8_state_t *st = machine_built_child(cfg, self, "board");
    m68k_board_core_construct(cfg, self, &st->core);
    rbv_board_construct(cfg, self, &st->devs);

    if (ops->ram_layout(st) != 0)
        return false;

    // The pseudo-VIA2's video, its MonP sense lines strapped with the monitor
    if (v8_video_init(st, (uint8_t)desc_int(desc_root(cfg->desc), "builtin_sense", MACHINE_SENSE_NONE)) != 0) {
        LOG(0, "Error: out of memory constructing the %s video", v8_ops(cfg)->desc.chipset);
        return false;
    }

    // The CPU's MMU (none on the LC's 68020), strapped by the board: how far
    // the decoder answers the PMMU's physical space (v8_chip_ops_t), and the
    // ROMs' MMU-enable sequence runs on from the instruction cache across
    // PMOVE to TC (mmu.h, icache_hold_*)
    mmu_set_board_strap(cpu_mmu(cfg->cpu),
                        &(mmu_board_strap_t){.fault_lo = ops->ram_size_max ? ops->ram_size_max : cfg->machine->ram_max,
                                             .fault_hi = ops->desc.rom_base,
                                             .icache_hold = true});

    ops->memory_layout_init(st);
    cfg->debugger = debug_init();
    return true;
}

static void v8_vbl(void *rx, uint32_t word);

// The island's chips, the 68k core's wiring with the decoder's VIA1 port A,
// the devices the RBV boards share, the pseudo-VIA2's outputs and the map it
// selects; the cold-boot IRQ/IPL state.
static void v8_connect(struct object *self, config_t *cfg) {
    // The board's setup first (the family root keeps no state of its own)
    if (!v8_setup(self, cfg)) {
        machine_build_fail("the board could not be set up");
        return;
    }
    const v8_chip_ops_t *ops = v8_ops(cfg);
    const v8_board_t *b = v8_board(cfg);
    v8_state_t *st = machine_built_child(cfg, self, "board");
    v8_io_bind(st);
    board_io_validate(&st->io, cfg->machine->id);
    m68k_board_core_connect(cfg, &st->core, &(m68k_board_wiring_t){.board = st, .via1_pa = v8_via1_pa});
    rbv_board_connect(cfg, &st->devs, st->core.via1, st->core.rtc);
    // The V8's video follows MonP; Sonora's has its own depth and mode
    // registers at $50F28000 (sonora.c), so a MonP write must not reach it.
    // RvVIDOff switches off the VRAM video (the LC II's and the Color
    // Classic's); the Classic II's screen is scanned from DRAM by other logic,
    // and its ROM leaves the bit set.
    if (!ops->video_ctl) {
        pulse_connect(rbv_mode(st->devs.rbv), v8_rbv_mode, st);
        if (b->fb_source == V8_FB_VRAM)
            line_connect(rbv_blank(st->devs.rbv), v8_rbv_blank, st, NULL);
    }
    pulse_connect(rbv_exp_written(st->devs.rbv), v8_ram_reg_written, st);
    if (b->map_select)
        pulse_connect(rbv_datab_written(st->devs.rbv), v8_datab_written, st);
    // The map RvDataB selects at its reset value (a load replaces the latch)
    st->map32 = (rbv_datab(st->devs.rbv) & V8_DATAB_MAP32) != 0;
    v8_apply_map_select(st);
    pulse_connect(scheduler_frame(cfg->scheduler), v8_vbl, st); // the frame tick
    machine_irq_cold_reset(cfg);
}

// The family: every V8 and Sonora model builds with it.
const object_build_ops_t v8_family = {.children = v8_children, .connect = v8_connect};

// VBL: the 60.15 Hz tick on VIA1 CA1 and the built-in video's frame
// interrupt (slot 0, bit 6 of the slot-interrupt register).
static void v8_vbl(void *rx, uint32_t word) {
    (void)word;
    v8_state_t *st = rx;
    via_pulse_c(st->core.via1, 0, 0);
    if (v8_video_display(st))
        rbv_assert_slot_irq(st->devs.rbv, 0);
}
