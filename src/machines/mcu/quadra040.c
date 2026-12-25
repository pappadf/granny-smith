// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// quadra040.c
// The board state and plumbing the MCU and MEMC families share -- see
// quadra040.h.

#include "quadra040.h"
#include "description.h"

#include "card_slots.h"
#include "consistency.h"
#include "display_class.h" // display_role_ops_t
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
#include "monitor_catalog.h"
#include "nubus.h"
#include "object.h"
#include "rtc.h"
#include "scc.h"
#include "scsi.h"
#include "scsi_53c96.h"
#include "sonic.h"
#include "via.h"

#include <string.h>

LOG_USE_CLASS(mcu_board);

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
// The bridge is on the NuBus /RESET: its register file clears, and an error
// request pending at reset no longer holds level 7.
static void yancc_life_reset(void *self) {
    yancc_reset((yancc_t *)self);
}
static const object_life_t yancc_life = {.save = part_save_yancc, .load = part_load_yancc, .reset = yancc_life_reset};

// Built by the engine (machine_build.h): the register file at reset, named
// for its log lines, and the bridge's claim of its slots' space; the board
// connects its error request.
static void *yancc_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    yancc_t *y = calloc(1, sizeof *y);
    if (!y)
        return NULL;
    yancc_init(y, *(const char *const *)params);
    y->slots = nubus_decode_claim(cfg);
    return y;
}
static void yancc_build_destroy(void *state, config_t *cfg) {
    (void)cfg;
    yancc_t *y = state;
    nubus_decode_free(y->slots);
    free(y);
}
// The bridge's entry: which chip it is
static const param_field_t yancc_fields[] = {
    {.name = "chip", .kind = PARAM_CSTR, .offset = 0, .size = sizeof(const char *)},
};
static const object_build_ops_t yancc_build = {.fields = yancc_fields,
                                               .n_fields = sizeof yancc_fields / sizeof yancc_fields[0],
                                               .construct = yancc_build_construct,
                                               .destroy = yancc_build_destroy};

static const class_desc_t yancc_class = {
    .build = &yancc_build,
    .params_size = sizeof(const char *),
    .name = "yancc",
    .doc = "The NuBus bridge (YANCC, or Kiwi): its register file; decodes slot space",
    .life = &yancc_life,
};

static void dafb_life_save(void *self, checkpoint_t *cp) {
    dafb_checkpoint((dafb_t *)self, cp);
}
static void dafb_life_load(void *self, checkpoint_t *cp) {
    dafb_load((dafb_t *)self, cp);
}
// Power-on: VRAM lost and the power-on raster (black), the Swatch's frame
// clock running (a power cycle leaves it where it is), and the registers at
// their reset values -- on the MEMC boards too, whose controller is not on
// the 040's /RESET: they go with the power.
static void dafb_life_power_on(void *self) {
    dafb_power_on((dafb_t *)self);
    dafb_start_frames((dafb_t *)self);
    dafb_reset((dafb_t *)self);
}

// The built-in video's parameters: the board's video and the monitor
// strapped on its sense lines.
typedef struct dafb_params {
    quadra040_video_t video;
    uint8_t sense;
} dafb_params_t;

static bool dafb_monitor_grays(uint8_t sense);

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
    dafb_set_mono(dafb, dafb_monitor_grays(p->sense)); // blue gun only on a mono monitor
    dafb_attach_scheduler(dafb, cfg->scheduler);
    dafb_attach_objects(dafb); // machine.video{,.framebuffer}
    dafb_set_version(dafb, p->video.version); // 3 on the Q950 (DAFB 3)
    dafb_set_ac842a(dafb, p->video.ac842a); // AC842a x555 (Q950; the MEMC's Antelope answers it too)
    dafb_set_antelope(dafb, p->video.antelope); // the Antelope's non-zero mfg/rev
    dafb_set_page_white(dafb, p->video.page_white); // the 16" and 21" RGB's response
    return dafb;
}
static void dafb_build_destroy(void *state, config_t *cfg) {
    (void)cfg;
    dafb_delete(state);
}
// DAFB's entry
static const param_field_t dafb_fields[] = {
    PARAM_FIELD(dafb_params_t, video.vram_size, PARAM_UINT, "vram_size"),
    PARAM_FIELD(dafb_params_t, video.version, PARAM_UINT, "version"),
    PARAM_FIELD(dafb_params_t, video.ac842a, PARAM_BOOL, "ac842a"),
    PARAM_FIELD(dafb_params_t, video.antelope, PARAM_BOOL, "antelope"),
    PARAM_FIELD(dafb_params_t, video.page_white, PARAM_BOOL, "page_white"),
    PARAM_FIELD(dafb_params_t, sense, PARAM_UINT, "sense"),
};
static const object_build_ops_t dafb_build = {.fields = dafb_fields,
                                              .n_fields = sizeof dafb_fields / sizeof dafb_fields[0],
                                              .construct = dafb_build_construct,
                                              .destroy = dafb_build_destroy};
static const object_life_t dafb_node_life = {
    .save = dafb_life_save, .load = dafb_life_load, .power_on = dafb_life_power_on};

// The built-in video's scanout as the machine's display (display_role_ops_t).
static display_t *dafb_role_display(void *self) {
    return dafb_display(self);
}
static const display_role_ops_t dafb_display_role = {.display = dafb_role_display};

// The frame clock (saved)
static const event_decl_t dafb_events[] = {
    {"swatch_frame", true },
    {NULL,           false}
};

static const class_desc_t dafb_node_class = {
    .events = dafb_events,
    .build = &dafb_build,
    .params_size = sizeof(dafb_params_t),
    .name = "dafb",
    .role = "display",
    .role_ops = &dafb_display_role,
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
static void sonic_life_save(void *self, checkpoint_t *cp) {
    sonic_checkpoint((sonic_t *)self, cp);
}
static void sonic_life_load(void *self, checkpoint_t *cp) {
    sonic_load((sonic_t *)self, cp);
}
static const object_life_t sonic_node_life = {.save = sonic_life_save, .load = sonic_life_load};

static const class_desc_t sonic_node_class = {
    .build = &sonic_build,
    .name = "sonic",
    .role = "ethernet",
    .doc = "The SONIC (DP83932) Ethernet controller",
    .life = &sonic_node_life,
};

void quadra040_children(struct object_emit *e, const machine_build_params_t *p, const m68k_board_desc_t *common,
                        const class_desc_t *board_class, const quadra040_spec_t *spec) {
    // Both VIAs on exact-rational phi2: the integer divisor rounds, and on
    // these clocks that rounding is not negligible (the Q950 lands 1.04%
    // slow); via_set_exact_clock installs ticks = cycles x 783360/cpu_hz
    // reduced.  The board's straps are their parameters.
    const m68k_core_vias_t vias = {
        .via1_strap_low = {spec->via1_strap_low[0], spec->via1_strap_low[1]},
        .via2_strap_low = {spec->via2_strap_low[0], spec->via2_strap_low[1]},
        .exact_clock = true,
    };
    m68k_board_core_children_vias(e, p, common, M68K_CORE_VIA2, &vias);
    object_emit_child(e, "board", board_class, NULL);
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
    int drives = p->floppies;
    object_emit_child(e, "floppy", floppy_class_for(FLOPPY_TYPE_SWIM),
                      &(floppy_params_t){.type = FLOPPY_TYPE_SWIM, .n_drives = drives});
    // The monitor on the built-in port, a parameter of the build: the
    // document's on a boot, the description's on a restore
    object_emit_child_at(e, "board", "display", &dafb_node_class,
                         &(dafb_params_t){.video = spec->video, .sense = p->slots->builtin_sense});
    if (spec->bridge) { // a board with NuBus: the bridge decodes slot space and holds the slots
        object_emit_child_at(e, "board", "nubus_bridge", &yancc_class, &spec->bridge);
        nubus_emit_slots(e, "board.nubus_bridge", p->profile->nubus_slots, p->slots);
    }
}

// The overlay's change hook: a drop decodes the RAM, through the family's map.
static void quadra040_overlay_changed(void *owner, bool armed) {
    if (!armed) {
        quadra040_t *q = owner;
        q->map_ram(q);
    }
}

// The board's port for each of its own rows (board_io.h register ports).
static const reg_port8_t quadra040_prom_port, quadra040_sonic_port, quadra040_bridge_port;

void quadra040_board_init(quadra040_t *q, config_t *cfg, const m68k_board_desc_t *common, const uint8_t *mac_prom,
                          void (*map_ram)(quadra040_t *q), const char *name) {
    q->cfg = cfg;
    q->common = common;
    q->mac_prom = mac_prom;
    q->map_ram = map_ram;
    for (int i = 0; i < 7; i++)
        q->slot_pin[i] = (line_t){.level = true, .idle = true};
    q->slot_irq = (line_t){.level = true, .idle = true};
    // The island's table; the devices on it are bound when the family
    // connects them.  The 256 KiB island at $50000000: the published map
    // repeats it through $53FFFFFF, and the mirror mask folds accesses.
    m68k_board_io_install(&q->io, cfg, common);
    board_io_bind_port(&q->io, QUADRA040_DEV_PROM, q, &quadra040_prom_port);
    board_io_bind_port(&q->io, QUADRA040_DEV_SONIC, q, &quadra040_sonic_port);
    board_io_bind_port(&q->io, QUADRA040_DEV_BRIDGE, q, &quadra040_bridge_port);
    board_io_fill_interface(&q->io_interface);
    memory_map_add(cfg->memory_map, 0x50000000u, 0x04000000u, "I/O", &q->io_interface, &q->io);
    // The overlay over low memory and its ROM-aperture trip-wire, as claims;
    // its drop decodes the RAM through the change hook.
    m68k_board_overlay_init(&q->overlay, cfg, q, common->rom_base, common->rom_end, name);
    q->overlay.on_change = quadra040_overlay_changed;
    m68k_board_overlay_claim(&q->overlay);
    m68k_board_overlay_arm(&q->overlay);
}

void quadra040_board_loaded(quadra040_t *q, bool armed) {
    m68k_board_overlay_loaded(&q->overlay, armed);
    if (!armed)
        q->map_ram(q);
    for (int i = 0; i < 7; i++)
        line_restore(&q->slot_pin[i], !(q->slot_pa_mask & (1u << i)));
    line_restore(&q->slot_irq, q->slot_pa_mask == 0);
}

// Built-in video interrupt -> VIA2 PA6 (active-low) through the /SLOTIRQ
// aggregate on CA1, alongside the NuBus slot sources.
static void quadra040_dafb_irq(void *board, bool active) {
    quadra040_slot_irq_source(board, 6, active);
}

// EASC interrupt -> VIA2 CB1 (active low).
static void quadra040_asc_irq(void *board, bool active) {
    // CB1 is active-low on the board; the 6522 PCR polarity handles edges.
    via_input_c(((quadra040_t *)board)->core.via2, 1, 0, active ? 0 : 1);
}

// SONIC INT -> VIA2 PA0 through the /SLOTIRQ aggregate.
static void quadra040_sonic_irq(void *board, bool active) {
    quadra040_slot_irq_source(board, 0, active);
}

// The NuBus controller's error request -> the level-7 (NMI) source.
static void quadra040_yancc_irq(void *board, bool active) {
    m68k_board_update_ipl(((quadra040_t *)board)->cfg, M68K_BOARD_IRQ_NMI, active);
}

void quadra040_connect(quadra040_t *q, struct object *machine, const m68k_board_wiring_t *w,
                       void (*scsi96_irq)(void *, bool)) {
    config_t *cfg = q->cfg;
    // The board's peers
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
    // The CPU's 68040 MMU, strapped by the board: RAM decodes through the
    // full 1 GiB aperture, and a translated access with nothing behind it
    // between there and the ROM window times out.
    m68k_board_strap_mmu(cfg, 0x40000000u, q->common->rom_base, 0);
    // The device set every board's island decodes
    board_io_t *io = &q->io;
    board_io_bind_port(io, BOARD_DEV_VIA1, q->core.via1, &via_reg_port);
    board_io_bind_port(io, BOARD_DEV_VIA2, q->core.via2, &via_reg_port);
    board_io_bind_port(io, BOARD_DEV_SCC, q->core.scc, &scc_reg_port);
    board_io_bind_port(io, BOARD_DEV_ASC, q->asc, &asc_reg_port);
    board_io_bind_port(io, BOARD_DEV_FLOPPY, q->floppy, &floppy_reg_port);
    board_io_bind_port(io, BOARD_DEV_SCSI96, q->scsi96, &scsi_53c96_reg_port);
    // The interrupts
    m68k_board_core_connect(cfg, &q->core, w);
    line_connect(scsi_53c96_irq_line(q->scsi96), scsi96_irq, q, NULL);
    if (q->sonic)
        line_connect(sonic_irq(q->sonic), quadra040_sonic_irq, q, NULL);
    line_connect(asc_irq(q->asc), quadra040_asc_irq, q, NULL);
    line_connect(dafb_irq(q->dafb), quadra040_dafb_irq, q, NULL);
    if (q->yancc)
        line_connect(&q->yancc->err, quadra040_yancc_irq, q, NULL);
    for (int i = 0; i < 7; i++)
        via_connect_pin(&q->slot_pin[i], q->core.via2, 0, i);
    via_connect_ctl(&q->slot_irq, q->core.via2, 0, 0);
    q->slot_check = (slot_irq_check_t){.via2 = &q->core.via2, .mask = &q->slot_pa_mask};
    consistency_add_check(cfg, slot_irq_consistent, &q->slot_check, "/SLOTIRQ mask vs VIA2 port A");
}

void quadra040_turbo_scsi(quadra040_t *q, struct scsi_53c96 *scsi96_ext) {
    *dafb_scsi_drq(q->dafb, 0) = scsi_53c96_dreq_line(q->scsi96);
    if (scsi96_ext)
        *dafb_scsi_drq(q->dafb, 1) = scsi_53c96_dreq_line(scsi96_ext);
}

static void quadra040_nubus_slot_irq(void *board, int slot, bool active);
static void quadra040_vbl(void *rx, uint32_t word);

void quadra040_connect_finish(quadra040_t *q) {
    // NuBus: the bridge decodes its slots' space (its claim, in its
    // construct), and the slots' /NMRQ lines join the VIA2 PA aggregate.
    // No Mode-24 slot window -- these ROMs and
    // Systems are 32-bit clean, and a low window would shadow RAM at
    // $00s00000 on large-memory configurations.
    card_slots_connect_irq(q->cfg, quadra040_nubus_slot_irq, q);
    pulse_connect(scheduler_frame(q->cfg->scheduler), quadra040_vbl, q); // the frame tick
    board_io_validate(&q->io, q->cfg->machine->id);
    q->cfg->debugger = debug_init();
}

void quadra040_map_video(quadra040_t *q, const char *regs_name, const memory_interface_t *regs_iface, void *regs_ctx) {
    config_t *cfg = q->cfg;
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
    // find the fitted amount.  (The MCU boards fit the whole 2 MB.)  The 040
    // walker and translated accesses reaching physical $F9xxxxxx resolve to
    // the buffer through the same claim.
    uint8_t *vram = dafb_vram(q->dafb);
    uint32_t vram_size = dafb_vram_size(q->dafb);
    memory_claim_host(cfg->memory_map, DAFB_VRAM_BASE, DAFB_VRAM_APERTURE, vram, vram_size & ~(uint32_t)MEM_PAGE_MASK,
                      true, 1, "VRAM");
}

// ============================================================
// Lifecycle
// ============================================================

void quadra040_board_reset(quadra040_t *q, bool reset_video) {
    // The overlay re-arms with /RESET.  The 040's own MMU is reset by
    // cpu_hardware_reset_040 -- it is inside the CPU, not on the net.
    m68k_board_overlay_arm(&q->overlay);
    if (reset_video)
        dafb_reset(q->dafb);
}

// The frame tick (scheduler_frame): VIA1 CA1 (the 60.15 Hz chain) and the
// NuBus cards' VBL.  The video interrupt is the DAFB's own timing.
static void quadra040_vbl(void *rx, uint32_t word) {
    (void)word;
    quadra040_t *q = rx;
    via_pulse_c(q->core.via1, 0, 0); // VBL: CA1 low then high
    nubus_tick_vbl(q->cfg);
}

// ============================================================
// Interrupt wiring
// ============================================================
// The slot/video/Ethernet request lines land on VIA2 PA0-PA6 (active-low)
// and OR into the active-low /SLOTIRQ on VIA2 CA1.  Every source funnels
// through here so the aggregate stays consistent regardless of origin
// (video = PA6, SONIC = PA0, NuBus slots A-E = PA1-PA5).

void quadra040_slot_irq_source(quadra040_t *q, int pa_bit, bool active) {
    if (pa_bit < 0 || pa_bit > 6)
        return;
    uint8_t bit = (uint8_t)(1u << pa_bit);
    q->slot_pa_mask = active ? (q->slot_pa_mask | bit) : (q->slot_pa_mask & (uint8_t)~bit);
    line_set(&q->slot_pin[pa_bit], !active); // active-low line
    line_set(&q->slot_irq, q->slot_pa_mask == 0); // /SLOTIRQ = OR of sources
}

// The receiver of the NuBus slots' /NMRQ lines (card_slots_connect_irq): a
// card's request lands on VIA2 PA(slot - 9) (slot $A -> PA1 .. $E -> PA5).
static void quadra040_nubus_slot_irq(void *board, int slot, bool active) {
    // Slot 9 is the built-in video and never arrives here: it drives PA6
    // directly through the aggregate.
    int pa_bit = slot - 0x9;
    if (pa_bit < 1 || pa_bit > 5)
        return;
    quadra040_slot_irq_source(board, pa_bit, active);
}

void quadra040_via1_pa(void *board, uint8_t output, uint8_t changed) {
    (void)changed;
    quadra040_t *q = board;
    floppy_set_sel_signal(q->floppy, (output & 0x20) != 0);
    // No overlay bit here: the overlay is access-triggered.
}

void quadra040_via1_pb(void *board, uint8_t output, uint8_t changed) {
    (void)changed;
    quadra040_t *q = board;
    // Bits 4-5: ADB state lines (ST0/ST1) -> the ADB controller; the
    // ST-transition filter and its port-B shadow live in adb.c.
    adb_port_b_output(q->adb, output);
    rtc_via1_pb_output(q->core.rtc, output);
}

void quadra040_scsi96_irq(void *board, bool active) {
    via_input_c(((quadra040_t *)board)->core.via2, 1, 1, active ? 0 : 1);
}

// ============================================================
// I/O island rows
// ============================================================

// --- Ethernet MAC-address PROM ($08000) ---
// The Apple presentation the SONIC driver consumes (SonicEnet.a @GetAddr):
// bytes 0-5 hold the station address with each byte BIT-REVERSED (the
// driver's NormAddr undoes it), and the XOR of all eight bytes must equal
// $FF (checksum probed before the address is trusted).  The eight bytes
// repeat across the PROM's $2000 window (mcu.md): MacTest Pro reads sixteen
// bytes and checks each half's XOR.  Each family supplies its bytes
// (quadra040_t.mac_prom).

static uint8_t quadra040_prom_read(void *board, unsigned reg, bool peek) {
    (void)peek;
    return ((quadra040_t *)board)->mac_prom[reg & 7u];
}

static void quadra040_prom_write(void *board, unsigned reg, uint8_t value) {
    (void)board;
    LOG(1, "MAC PROM write $%X = $%02X ignored (read-only)", reg & 7u, value);
}

static const reg_port8_t quadra040_prom_port = {.read = quadra040_prom_read, .write = quadra040_prom_write};

// --- SONIC ($0A000; 16-bit registers on 4-byte spacing) ---
// The register value rides the LOW half of the 32-bit slot (current MAME
// maps it the same way); the engine byte-decomposes wider accesses, so reads
// serve bytes 2-3 of each slot and a write COMMITS when byte 3 lands (the
// Quadra driver/tests use 32-bit accesses throughout -- SonicEqu.a SONIC32).
// Bytes 0-1 read as zero and their writes are ignored.

static uint8_t quadra040_sonic_read(void *board, unsigned reg, bool peek) {
    (void)peek;
    quadra040_t *q = board;
    uint32_t off = reg & 0xFFFu;
    uint32_t byte = off & 3u;
    if (byte < 2)
        return 0;
    uint16_t v = sonic_reg_read(q->sonic, off >> 2);
    return (byte == 2) ? (uint8_t)(v >> 8) : (uint8_t)v;
}

static void quadra040_sonic_write(void *board, unsigned reg, uint8_t value) {
    quadra040_t *q = board;
    uint32_t off = reg & 0xFFFu;
    uint32_t byte = off & 3u;
    if (byte == 2)
        q->sonic_byte2 = value;
    else if (byte == 3)
        sonic_reg_write(q->sonic, off >> 2, (uint16_t)((q->sonic_byte2 << 8) | value));
}

static const reg_port8_t quadra040_sonic_port = {.read = quadra040_sonic_read, .write = quadra040_sonic_write};

// --- YANCC / Kiwi ($28000; yancc.h) ---
// Latch-and-readback under a log (the PC of the access in its lines); an
// inspection logs no first touch.

static uint8_t quadra040_bridge_read(void *board, unsigned reg, bool peek) {
    quadra040_t *q = board;
    return yancc_read(q->yancc, reg, peek, peek ? 0 : cpu_get_pc(q->cfg->cpu));
}

static void quadra040_bridge_write(void *board, unsigned reg, uint8_t value) {
    quadra040_t *q = board;
    yancc_write(q->yancc, reg, value, cpu_get_pc(q->cfg->cpu));
}

static const reg_port8_t quadra040_bridge_port = {.read = quadra040_bridge_read, .write = quadra040_bridge_write};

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

// Whether the monitor strapped as `sense` is monochrome (the catalog's
// `grays`)
static bool dafb_monitor_grays(uint8_t sense) {
    for (const dafb_monitor_t *m = k_dafb_monitors; m->monitor; m++) {
        if (m->sense == sense) {
            const monitor_catalog_entry_t *c = monitor_catalog_find(m->monitor);
            return c && c->grays;
        }
    }
    return false;
}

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
