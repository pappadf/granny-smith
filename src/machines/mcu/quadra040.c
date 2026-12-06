// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// quadra040.c
// The device block and board plumbing the MCU and MEMC families share --
// see quadra040.h.

#include "quadra040.h"

#include "machine_build.h"
#include "machine_checkpoint.h"
#include "slot_irq.h"
#include "sound_surface.h"

#include "adb.h"
#include "asc.h"
#include "checkpoint.h"
#include "cpu.h"
#include "dafb.h"
#include "debug.h"
#include "dma_mem.h" // dma_mem_port_physical (SONIC bus-master DMA)
#include "floppy.h"
#include "image.h"
#include "log.h"
#include "memory.h"
#include "mmu.h"
#include "nubus.h"
#include "rtc.h"
#include "scc.h"
#include "scsi.h"
#include "scsi_53c96.h"
#include "sonic.h"
#include "via.h"

#include <string.h>

LOG_USE_CATEGORY_NAME("board");

// ============================================================
// Construction
// ============================================================

// The bridge's block: the YANCC / Kiwi register file and the log-once bitmap
// that guards it (the board re-derives the error request).
static void part_save_yancc(void *obj, checkpoint_t *cp) {
    yancc_t *y = obj;
    CP_ARRAY(system_write_checkpoint_data, cp, y->regs);
    CP_FIELD(system_write_checkpoint_data, cp, y->touched);
}
static void part_load_yancc(void *obj, checkpoint_t *cp) {
    yancc_t *y = obj;
    CP_ARRAY(system_read_checkpoint_data, cp, y->regs);
    CP_FIELD(system_read_checkpoint_data, cp, y->touched);
}
static const object_life_t yancc_life = {.save = part_save_yancc, .load = part_load_yancc};

// Built by the engine (machine_build.h): the register file at reset, named
// for its log lines; the board connects its error request.
static void *yancc_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)cfg;
    yancc_t *y = calloc(1, sizeof *y);
    if (y)
        yancc_init(y, *(const char *const *)params, NULL, NULL);
    return y;
}
static void yancc_build_destroy(void *state, config_t *cfg) {
    (void)cfg;
    free(state);
}
static const object_build_ops_t yancc_build = {.construct = yancc_build_construct, .destroy = yancc_build_destroy};

static const class_desc_t yancc_class = {
    .build = &yancc_build,
    .params_size = sizeof(const char *),
    .name = "yancc",
    .doc = "The NuBus bridge (YANCC, or Kiwi): its register file; decodes slot space",
    .life = &yancc_life,
};

MACHINE_PART_SAVE(dafb_checkpoint, dafb_t)
MACHINE_PART_LOAD_EXTERN(dafb, dafb_load, dafb_t)

// The built-in video's parameters: the board's video and the monitor
// strapped on its sense lines.
typedef struct dafb_params {
    quadra040_video_t video;
    uint8_t sense;
} dafb_params_t;

// Built by the engine (machine_build.h): the video with its VRAM and the
// board's variant; its own nodes (machine.video) are its constructor's.
static void *dafb_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    const dafb_params_t *p = params;
    dafb_t *dafb = dafb_init(p->video.vram_size, p->sense);
    if (!dafb) {
        LOG(0, "Error: out of memory constructing the built-in video");
        return NULL;
    }
    dafb_attach_scheduler(dafb, cfg->scheduler);
    dafb_attach_objects(dafb); // machine.video{,.framebuffer}
    dafb_set_version(dafb, p->video.version); // 3 on the Q950 (DAFB 3)
    dafb_set_ac842a(dafb, p->video.ac842a); // AC842a x555 (Q950; the MEMC's Antelope answers it too)
    dafb_set_antelope(dafb, p->video.antelope); // the Antelope's non-zero mfg/rev
    return dafb;
}
static void dafb_build_destroy(void *state, config_t *cfg) {
    (void)cfg;
    dafb_delete(state);
}
static const object_build_ops_t dafb_build = {.construct = dafb_build_construct, .destroy = dafb_build_destroy};
static const object_life_t dafb_node_life = {.save = dafb_checkpoint_part, .load = part_load_dafb};

static const class_desc_t dafb_node_class = {
    .build = &dafb_build,
    .params_size = sizeof(dafb_params_t),
    .name = "dafb",
    .role = "display",
    .doc = "The DAFB built-in video: its registers, CLUT, clock and VRAM",
    .life = &dafb_node_life,
};

// Built by the engine (machine_build.h): the SONIC (a 20 MHz-class part; no
// wire), its bus-master DMA through the shared guest-physical port.
static void *sonic_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    (void)cfg;
    sonic_t *sonic = sonic_init();
    if (sonic)
        sonic_set_memory_port(sonic, &dma_mem_port_physical);
    return sonic;
}
static void sonic_build_destroy(void *state, config_t *cfg) {
    (void)cfg;
    sonic_delete(state);
}
static const object_build_ops_t sonic_build = {.construct = sonic_build_construct, .destroy = sonic_build_destroy};
static const object_life_t sonic_node_life = {.save = part_save_sonic, .load = part_load_sonic};

static const class_desc_t sonic_node_class = {
    .build = &sonic_build,
    .name = "sonic",
    .role = "ethernet",
    .doc = "The SONIC (DP83932) Ethernet controller",
    .life = &sonic_node_life,
};

void quadra040_children(struct object_emit *e, const machine_build_params_t *p, const m68k_board_desc_t *common,
                        const class_desc_t *board_class, const quadra040_spec_t *spec) {
    m68k_board_core_children(e, p, common, M68K_CORE_VIA2);
    object_emit_with(e, "board", board_class, &machine_board_build_ops, 0, NULL);
    // The bus/target model carries the disks and CD; the 53C96 chip model is
    // the protocol front-end driving it through the external-initiator API
    // (there is no NCR 5380 register file on these boards)
    const machine_scsi_params_t scsi = {.ncr53c96_hz = 25000000};
    if (spec->scsi_indexed)
        object_emit_entry_with(e, "scsi", 0, &scsi_class, &machine_scsi_build_ops, sizeof scsi, &scsi);
    else
        object_emit_with(e, "scsi", &scsi_class, &machine_scsi_build_ops, sizeof scsi, &scsi);
    if (spec->sonic)
        object_emit_child(e, "ethernet", &sonic_node_class, NULL);
    // EASC: an ASC-compatible core, the left channel to the speaker
    object_emit_with(e, "sound", sound_class_named("asc"), &machine_asc_build_ops, sizeof(asc_params_t),
                     &(asc_params_t){.mix = ASC_MIX_CH_A});
    int drives = p->opts->n_floppies >= 0 ? p->opts->n_floppies : profile_floppy_count(p->profile);
    object_emit_child(e, "floppy", floppy_class_for(FLOPPY_TYPE_SWIM),
                      &(floppy_params_t){.type = FLOPPY_TYPE_SWIM, .n_drives = drives});
    // The monitor on the built-in port, a parameter of the build: the
    // document's on a boot, the description's on a restore
    object_emit_child_at(e, "board", "display", &dafb_node_class,
                         &(dafb_params_t){.video = spec->video, .sense = p->opts->builtin_sense});
    if (spec->bridge) { // a board with NuBus: the bridge decodes slot space and holds the slots
        object_emit_child_at(e, "board", "nubus_bridge", &yancc_class, &spec->bridge);
        nubus_emit_slots(e, "board.nubus_bridge", p->profile->nubus_slots, p->opts);
    }
}

void quadra040_construct(config_t *cfg, struct object *machine, const m68k_board_desc_t *common) {
    quadra040_t *q = quadra040_st(cfg);
    q->common = common;
    m68k_board_core_construct(cfg, machine, &q->core);
    q->scsi = machine_built_child(cfg, machine, "scsi");
    if (!q->scsi) // machine.scsi[0]
        q->scsi = machine_built_state(cfg, machine_indexed_entry(cfg, machine, "scsi", 0));
    q->scsi96 = scsi_controller(q->scsi);
    q->sonic = machine_built_child(cfg, machine, "ethernet");
    q->asc = machine_built_child(cfg, machine, "sound");
    q->floppy = machine_built_child(cfg, machine, "floppy");
    q->dafb = machine_built_child(cfg, machine, "display");
    q->yancc = machine_built_child(cfg, machine, "nubus_bridge");
    q->adb = machine_built_child(cfg, machine, "adb_transceiver"); // NULL where an IOP or a Cuda has the bus
    // Board chips: machine.board.display and machine.board.nubus_bridge, the
    // latter the parent of the NuBus slots
    struct object *board = machine_built_node(cfg, machine, "board");
    machine_node_move(machine_built_node(cfg, machine, "display"), board, NULL);
    machine_node_move(machine_built_node(cfg, machine, "nubus_bridge"), board, NULL);
    // Exact-rational phi2: the integer divisor rounds, and on these clocks
    // that rounding is not negligible (the Q950 lands 1.04% slow).
    // via_set_exact_clock installs ticks = cycles x 783360/cpu_hz reduced.
    via_set_exact_clock(q->core.via1, cfg->machine->freq);
    via_set_exact_clock(q->core.via2, cfg->machine->freq);
}

// Built-in video interrupt -> VIA2 PA6 (active-low) through the /SLOTIRQ
// aggregate on CA1, alongside the NuBus slot sources.
static void quadra040_dafb_irq(void *context, bool active) {
    quadra040_slot_irq_source((config_t *)context, 6, active);
}

void quadra040_connect(config_t *cfg, void (*scc_irq)(void *, bool), void (*via1_output)(void *, uint8_t, uint8_t),
                       void (*via1_shift_out)(void *, uint8_t), void (*via2_output)(void *, uint8_t, uint8_t),
                       void (*scsi96_irq)(void *, bool)) {
    quadra040_t *q = quadra040_st(cfg);
    m68k_board_core_connect(cfg, &q->core,
                            &(m68k_board_wiring_t){.scc_irq = scc_irq,
                                                   .via1_output = via1_output,
                                                   .via1_shift_out = via1_shift_out,
                                                   .via2_output = via2_output});
    line_connect(scsi_53c96_irq_line(q->scsi96), scsi96_irq, cfg, NULL);
    if (q->sonic)
        sonic_set_irq_callback(q->sonic, quadra040_sonic_irq, cfg);
    asc_set_irq_handler(q->asc, quadra040_asc_irq, cfg);
    dafb_set_irq_callback(q->dafb, quadra040_dafb_irq, cfg);
    if (q->yancc) {
        q->yancc->err_irq = quadra040_yancc_irq;
        q->yancc->irq_ctx = cfg;
    }
}

void quadra040_turbo_scsi(config_t *cfg, struct scsi_53c96 *scsi96_ext) {
    quadra040_t *q = quadra040_st(cfg);
    dafb_set_scsi_drq_query(q->dafb, 0, (dafb_drq_query_fn)scsi_53c96_dreq, q->scsi96);
    if (scsi96_ext)
        dafb_set_scsi_drq_query(q->dafb, 1, (dafb_drq_query_fn)scsi_53c96_dreq, scsi96_ext);
}

void quadra040_build_finish(config_t *cfg) {
    quadra040_t *q = quadra040_st(cfg);
    // NuBus: the bridge maps its slots' cards; their windows layer over the
    // bus-error range, and slot IRQs route through the substrate's
    // nubus_slot_irq into the VIA2 PA aggregate.
    nubus_map_slots(cfg);
    // Project the cards' host regions (VRAM, declaration ROMs) into the page
    // table so CPU accesses resolve with the MMU off; the bus resolver serves
    // the 040 walker when it's on.  No Mode-24 aliases -- these ROMs and
    // Systems are 32-bit clean, and a low alias would shadow RAM at
    // $00s00000 on large-memory configurations.
    mmu_host_regions_fill_pages(q->bus_mmu, page_set_68k_lazy, /*mode24_alias*/ false);
    board_io_validate(&q->io, cfg->machine->id);
    cfg->debugger = debug_init();
}

void quadra040_idle_lines(config_t *cfg, uint8_t via1_pa) {
    quadra040_t *q = quadra040_st(cfg);
    // VIA1 port A: the identity straps (PA0, the diagnostic strap, high --
    // see mcu.h).
    for (int bit = 0; bit < 8; bit++)
        via_input(q->core.via1, 0, bit, (via1_pa >> bit) & 1);
    // VIA1 CA1/CB1 idle high (tick + ADB clock reference edges).
    via_input_c(q->core.via1, 0, 0, 1);
    via_input_c(q->core.via1, 1, 0, 1);
    // VIA2 port A: slot/video/Ethernet requests, active low, idle high.
    for (int bit = 0; bit < 8; bit++)
        via_input(q->core.via2, 0, bit, 1);
    via_input_c(q->core.via2, 0, 0, 1); // CA1 /SLOTIRQ idle
    via_input_c(q->core.via2, 1, 0, 1); // CB1 sound idle
}

int quadra040_build_bus_mmu(config_t *cfg) {
    quadra040_t *q = quadra040_st(cfg);
    q->bus_mmu = m68k_board_build_bus_mmu040(cfg, 0x40000000u, q->common->rom_base, q->common->rom_end);
    return q->bus_mmu ? 0 : -1;
}

void quadra040_io_bind(config_t *cfg) {
    quadra040_t *q = quadra040_st(cfg);
    board_io_t *io = &q->io;
    m68k_board_io_install(io, cfg, q->common);
    board_io_bind_port(io, BOARD_DEV_VIA1, q->core.via1, &via_reg_port);
    board_io_bind_port(io, BOARD_DEV_VIA2, q->core.via2, &via_reg_port);
    board_io_bind_port(io, BOARD_DEV_SCC, q->core.scc, &scc_reg_port);
    board_io_bind_port(io, BOARD_DEV_ASC, q->asc, &asc_reg_port);
    board_io_bind_port(io, BOARD_DEV_FLOPPY, q->floppy, &floppy_reg_port);
    board_io_bind_port(io, BOARD_DEV_SCSI96, q->scsi96, &scsi_53c96_reg_port);
}

void quadra040_map_island(config_t *cfg) {
    quadra040_t *q = quadra040_st(cfg);
    // The 256 KiB island at $50000000; the published map repeats it through
    // $53FFFFFF, and the mirror mask folds accesses.
    board_io_fill_interface(&q->io_interface);
    memory_map_add(cfg->memory_map, 0x50000000u, 0x04000000u, "I/O", &q->io_interface, &q->io);
}

void quadra040_map_video(config_t *cfg, const char *regs_name, const memory_interface_t *regs_iface, void *regs_ctx) {
    quadra040_t *q = quadra040_st(cfg);
    if (!regs_iface) {
        regs_iface = dafb_reg_interface(q->dafb);
        regs_ctx = q->dafb;
    }
    memory_map_add(cfg->memory_map, DAFB_REG_BASE, DAFB_REG_APERTURE, regs_name, (memory_interface_t *)regs_iface,
                   regs_ctx);
    // The VRAM decode spans the whole 2 MB aperture whatever is fitted, the
    // installed VRAM repeating through it: the MEMC's PrimaryInit reads
    // the top of every possible VRAM size before it sizes (it must not
    // bus-error), and the repeat is what makes its write-then-compare sizing
    // find the fitted amount.  (The MCU boards fit the whole 2 MB.)
    uint8_t *vram = dafb_vram(q->dafb);
    uint32_t vram_size = dafb_vram_size(q->dafb);
    memory_claim_host(cfg->memory_map, DAFB_VRAM_BASE, DAFB_VRAM_APERTURE, vram, vram_size & ~(uint32_t)MEM_PAGE_MASK,
                      true, 1, "VRAM");
    // ...and the same repeat for the bus resolver, so 040 table walks and
    // translated accesses reaching physical $F9xxxxxx resolve to the buffer.
    for (uint32_t off = 0; off < DAFB_VRAM_APERTURE; off += vram_size)
        memory_map_host_region(cfg->memory_map, "dafb_vram", vram, DAFB_VRAM_BASE + off, vram_size, true);
}

// The overlay's change hook: a drop decodes the RAM (the board's map_ram)
static void quadra040_overlay_changed(config_t *cfg, bool armed) {
    if (!armed)
        quadra040_st(cfg)->overlay.map_ram(cfg);
}

void quadra040_map_overlay(config_t *cfg, void (*map_ram)(config_t *cfg), const char *name) {
    quadra040_t *q = quadra040_st(cfg);
    const m68k_board_desc_t *c = q->common;
    // The overlay over low memory and its ROM-aperture trip-wire, as claims;
    // its drop decodes the RAM through the change hook.
    m68k_board_overlay_init(&q->overlay, cfg, c->rom_base, c->rom_end, map_ram, name);
    q->overlay.on_change = quadra040_overlay_changed;
    m68k_board_overlay_claim(&q->overlay);
    m68k_board_overlay_arm(&q->overlay);
}

// ============================================================
// Lifecycle
// ============================================================

void quadra040_bus_reset(config_t *cfg, bool reset_video) {
    quadra040_t *q = quadra040_st(cfg);
    // The overlay re-arms with /RESET.  The 040's own MMU is reset by
    // cpu_hardware_reset_040 -- it is inside the CPU, not on the net.
    m68k_board_overlay_arm(&q->overlay);
    if (reset_video && q->dafb)
        dafb_reset(q->dafb);
    // The bus MMU is a board part, not the CPU's, so it resets here.
    if (q->bus_mmu) {
        q->bus_mmu->enabled = false;
        mmu_invalidate_tlb(q->bus_mmu);
    }
    // The 53C96 is on /RESET as on PDM and TNT: its configuration and FIFO
    // clear (the bus itself is reset by the shared chain).
    scsi_53c96_reset(q->scsi96);
}

void quadra040_teardown(quadra040_t *q) {
    if (q->bus_mmu) {
        mmu_delete(q->bus_mmu);
        q->bus_mmu = NULL;
    }
}

void quadra040_restore_lines(config_t *cfg) {
    quadra040_t *q = quadra040_st(cfg);
    // The /SLOTIRQ aggregate's mask is what the restored VIA2 port-A pins
    // say (the sources' levels are their own state, put back silently), and
    // the PA lines and CA1 are driven from it.
    q->slot_pa_mask = slot_irq_mask_from_via(q->core.via2);
    slot_irq_redrive(q->core.via2, q->slot_pa_mask);
    // A NuBus-controller error pending at save time keeps requesting level 7.
    if (q->yancc && yancc_err_irq(q->yancc))
        m68k_board_update_ipl(cfg, M68K_BOARD_IRQ_NMI, true);
    mmu_invalidate_tlb(q->bus_mmu);
    via_redrive_outputs(quadra040_st(cfg)->core.via1);
}

void quadra040_trigger_vbl(config_t *cfg) {
    via_pulse_c(quadra040_st(cfg)->core.via1, 0, 0); // VBL: CA1 low then high
    nubus_tick_vbl(cfg);
    image_tick_all(cfg);
}

struct display *quadra040_display(config_t *cfg) {
    quadra040_t *q = quadra040_st(cfg);
    return (q && q->dafb) ? dafb_display(q->dafb) : NULL;
}

// ============================================================
// Interrupt wiring
// ============================================================
// The slot/video/Ethernet request lines land on VIA2 PA0-PA6 (active-low)
// and OR into the active-low /SLOTIRQ on VIA2 CA1.  Every source funnels
// through here so the aggregate stays consistent regardless of origin
// (video = PA6, SONIC = PA0, NuBus slots A-E = PA1-PA5).

void quadra040_slot_irq_source(config_t *cfg, int pa_bit, bool active) {
    slot_irq_source(quadra040_st(cfg)->core.via2, &quadra040_st(cfg)->slot_pa_mask, pa_bit, active);
}

void quadra040_nubus_slot_irq(config_t *cfg, int slot, bool active) {
    // Slot 9 is the built-in video and never arrives here: it drives PA6
    // directly through the aggregate.
    int pa_bit = slot - 0x9;
    if (pa_bit < 1 || pa_bit > 5)
        return;
    quadra040_slot_irq_source(cfg, pa_bit, active);
}

void quadra040_via1_output(void *context, uint8_t port, uint8_t output) {
    quadra040_t *q = quadra040_st((config_t *)context);
    if (port == 0) {
        if (q->floppy)
            floppy_set_sel_signal(q->floppy, (output & 0x20) != 0);
        // No overlay bit here: the overlay is access-triggered.
    } else {
        // Bits 4-5: ADB state lines (ST0/ST1) -> the ADB controller; the
        // ST-transition filter and its port-B shadow live in adb.c.
        if (q->adb)
            adb_port_b_output(q->adb, output);
        rtc_via1_pb_output(q->core.rtc, output);
    }
}

void quadra040_via2_output(void *context, uint8_t port, uint8_t output) {
    (void)context;
    (void)port;
    (void)output;
}

void quadra040_asc_irq(void *context, bool active) {
    config_t *cfg = (config_t *)context;
    // CB1 is active-low on the board; the 6522 PCR polarity handles edges.
    via_input_c(quadra040_st(cfg)->core.via2, 1, 0, active ? 0 : 1);
}

void quadra040_scsi96_irq(void *context, bool active) {
    config_t *cfg = (config_t *)context;
    via_input_c(quadra040_st(cfg)->core.via2, 1, 1, active ? 0 : 1);
}

void quadra040_sonic_irq(void *context, bool active) {
    quadra040_slot_irq_source((config_t *)context, 0, active);
}

void quadra040_yancc_irq(void *context, bool active) {
    m68k_board_update_ipl((config_t *)context, M68K_BOARD_IRQ_NMI, active);
}

// ============================================================
// I/O island handler rows
// ============================================================

// --- Ethernet MAC-address PROM ($08000) ---
// The Apple presentation the SONIC driver consumes (SonicEnet.a @GetAddr):
// bytes 0-5 hold the station address with each byte BIT-REVERSED (the
// driver's NormAddr undoes it), and the XOR of all eight bytes must equal
// $FF (checksum probed before the address is trusted).  The eight bytes
// repeat across the PROM's $2000 window (mcu.md): MacTest Pro reads sixteen
// bytes and checks each half's XOR.  Each family supplies its bytes
// (quadra040_t.mac_prom).

uint8_t quadra040_prom_read(config_t *cfg, uint32_t win_off, uint32_t addr) {
    (void)addr;
    return quadra040_st(cfg)->mac_prom[win_off & 7u];
}

void quadra040_prom_write(config_t *cfg, uint32_t win_off, uint32_t addr, uint8_t value) {
    (void)cfg;
    (void)addr;
    LOG(2, "MAC PROM write $%X = $%02X ignored (read-only)", win_off & 7u, value);
}

// --- SONIC ($0A000; 16-bit registers on 4-byte spacing) ---
// The register value rides the LOW half of the 32-bit slot (current MAME
// maps it the same way); the engine byte-decomposes wider accesses, so reads
// serve bytes 2-3 of each slot and a write COMMITS when byte 3 lands (the
// Quadra driver/tests use 32-bit accesses throughout -- SonicEqu.a SONIC32).
// Bytes 0-1 read as zero and their writes are ignored.

uint8_t quadra040_sonic_read(config_t *cfg, uint32_t win_off, uint32_t addr) {
    (void)addr;
    quadra040_t *q = quadra040_st(cfg);
    uint32_t off = win_off & 0xFFFu;
    uint32_t byte = off & 3u;
    if (byte < 2)
        return 0;
    uint16_t v = sonic_reg_read(q->sonic, off >> 2);
    return (byte == 2) ? (uint8_t)(v >> 8) : (uint8_t)v;
}

void quadra040_sonic_write(config_t *cfg, uint32_t win_off, uint32_t addr, uint8_t value) {
    (void)addr;
    quadra040_t *q = quadra040_st(cfg);
    uint32_t off = win_off & 0xFFFu;
    uint32_t byte = off & 3u;
    if (byte == 2)
        q->sonic_byte2 = value;
    else if (byte == 3)
        sonic_reg_write(q->sonic, off >> 2, (uint16_t)((q->sonic_byte2 << 8) | value));
}

// --- YANCC / Kiwi ($28000; yancc.h) ---

uint8_t quadra040_yancc_read(config_t *cfg, uint32_t win_off, uint32_t addr) {
    (void)addr;
    return yancc_read(quadra040_st(cfg)->yancc, win_off, false, cpu_get_pc(cfg->cpu));
}

uint8_t quadra040_yancc_peek(config_t *cfg, uint32_t win_off, uint32_t addr) {
    (void)addr;
    return yancc_read(quadra040_st(cfg)->yancc, win_off, true, 0); // no first-touch log
}

void quadra040_yancc_write(config_t *cfg, uint32_t win_off, uint32_t addr, uint8_t value) {
    (void)addr;
    yancc_write(quadra040_st(cfg)->yancc, win_off, value, cpu_get_pc(cfg->cpu));
}

// ============================================================
// Built-in video as a display device
// ============================================================
// The DAFB's monitor straps, in Apple's indexed numbering (dafb.h): the
// passive 3-bit codes plus the GoldFish 16" on the extended probe, each
// measured through a Q700/Q900 ROM boot ("dafb.c": only GoldFish produced a
// new raster among the extended codes).  Code 7 with no extended answer is
// an unplugged port.  The MEMC's WombatDAFB drives the same set.

// One monitor the DAFB drives: its catalogue id and its strap.
typedef struct dafb_monitor {
    const char *monitor; // catalogue id (doubles as the strap's token)
    uint8_t sense;
} dafb_monitor_t;

static const dafb_monitor_t k_dafb_monitors[] = {
    {"13in_rgb",            0x6u                 },
    {"12in_rgb",            0x2u                 },
    {"15in_portrait",       0x1u                 },
    {"15in_portrait_color", 0x5u                 },
    {"16in_rgb",            DAFB_SENSE_INDEXED_GF},
    {"21in_rgb",            0x0u                 },
    {"21in_mono",           0x3u                 },
    {"none",                0x7u                 },
    {NULL,                  0                    },
};

// The table's rows a ROM can show: all of them, or the passive codes only.
static bool dafb_monitor_at(bool passive_only, size_t i, const char **id, const char **monitor) {
    size_t n = 0;
    for (const dafb_monitor_t *m = k_dafb_monitors; m->monitor; m++) {
        if (passive_only && m->sense > 7)
            continue;
        if (n++ == i) {
            *id = *monitor = m->monitor;
            return true;
        }
    }
    return false;
}

bool quadra040_monitor_at(size_t i, const char **id, const char **monitor) {
    return dafb_monitor_at(false, i, id, monitor);
}

bool quadra040_monitor_passive_at(size_t i, const char **id, const char **monitor) {
    return dafb_monitor_at(true, i, id, monitor);
}

bool quadra040_monitor_sense(const char *id, uint8_t *out) {
    for (const dafb_monitor_t *m = k_dafb_monitors; m->monitor; m++) {
        if (strcmp(m->monitor, id) == 0) {
            *out = m->sense;
            return true;
        }
    }
    return false;
}
