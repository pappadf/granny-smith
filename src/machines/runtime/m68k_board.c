// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// m68k_board.c
// The board runtime every 68k II/Quadra family shares — see m68k_board.h.

#include "m68k_board.h"

#include "appletalk.h"
#include "iw_printer.h"
#include "machine_build.h"
#include "memory_class.h"

#include "checkpoint.h"
#include "cpu.h"
#include "debug.h"
#include "gs_assert.h"
#include "log.h"
#include "machine_checkpoint.h"
#include "memory.h"
#include "mmu.h"
#include "rtc.h"
#include "scc.h"
#include "scheduler.h"
#include "via.h"

LOG_USE_CATEGORY_NAME("system");

// Strap the CPU's MMU -- see header.
struct mmu_state *m68k_board_strap_mmu(config_t *cfg, uint32_t ram_reach, uint32_t rom_base, uint32_t tt1) {
    mmu_state_t *mmu = cpu_mmu(cfg->cpu);
    mmu_set_board_strap(mmu, &(mmu_board_strap_t){.tt1 = tt1, .fault_lo = ram_reach, .fault_hi = rom_base});
    return mmu;
}

// The core prefix, as the engine builds it (see the header).
void m68k_board_core_children(struct object_emit *e, const machine_build_params_t *p, const m68k_board_desc_t *desc,
                              unsigned flags) {
    m68k_board_core_children_vias(e, p, desc, flags, NULL);
}

void m68k_board_core_children_vias(struct object_emit *e, const machine_build_params_t *p,
                                   const m68k_board_desc_t *desc, unsigned flags, const m68k_core_vias_t *vias) {
    const hw_profile_t *m = p->profile;
    object_emit_child(e, "memory", &memory_class,
                      &(memory_params_t){
                          .address_bits = m->address_bits,
                          .ram_size = p->opts->ram_kb * 1024u,
                          .rom_size = m->rom_size,
                          .bus_err = {.lo = desc->bus_err_lo, .hi = desc->bus_err_hi},
                          .rom = &p->opts->rom
    });
    // CPI by CPU, both from Apple's "Macintosh Family: MIPS Ratings" (Tech
    // Info Library, Oct 1996) read as MHz / MIPS, which folds in the memory
    // system's wait states as this one constant must.  The 68030 machines sit
    // at 4.0 (IIx/IIcx/SE/30 3.9 MIPS at 15.67 MHz, IIfx 10 MIPS at 40 MHz).
    // The 68040 sits at 1.14 (22 MIPS at 25 MHz, 35 at 40 MHz), and Apple's
    // 68040 description states 1.3 cycles per instruction; 1 is the nearest
    // integer.
    object_emit_child(e, "scheduler", &scheduler_class,
                      &(scheduler_params_t){.frequency = m->freq, .cpi = m->cpu_model == CPU_MODEL_68040 ? 1 : 4});
    // The CPU after the scheduler, which it attaches itself to
    object_emit_child(
        e, "cpu", cpu_class_for(m->cpu_model),
        &(cpu_params_t){.model = m->cpu_model, .fpu = profile_has_fpu(m), .mmu851 = m->mmu_kind == MMU_68851});
    if (!(flags & M68K_CORE_NO_IRQ_ROUTER))
        object_emit_child(e, "interrupt_router", &irq_router_class, NULL);
    object_emit_child(e, "rtc", &rtc_class, &(rtc_params_t){.extended = true, .defaults = m->pram});
    // 7.8336 MHz PCLK (C8M) / 3.6864 MHz RTxC -- the same pair on every 68k Mac
    object_emit_child(e, "serial", &scc_class, &(scc_params_t){.pclk_hz = 7833600, .rtxc_hz = 3686400});
    // The VIA clock is derived from the CPU's, never a literal divisor
    const m68k_core_vias_t none = {0};
    if (!vias)
        vias = &none;
    via_params_t vp = {
        .freq_factor = via_freq_factor_for_clock(m->freq),
        .strap_low = {vias->via1_strap_low[0], vias->via1_strap_low[1]},
        .exact_clock_hz = vias->exact_clock ? m->freq : 0
    };
    object_emit_child(e, "via1", &via_class, &vp);
    if (flags & M68K_CORE_VIA2) {
        vp.strap_low[0] = vias->via2_strap_low[0];
        vp.strap_low[1] = vias->via2_strap_low[1];
        object_emit_child(e, "via2", &via_class, &vp);
    }
    machine_serial_children(e, false);
}

void m68k_board_core_construct(config_t *cfg, struct object *machine, m68k_core_t *core) {
    *core = (m68k_core_t){.via1 = machine_built_child(cfg, machine, "via1"),
                          .via2 = machine_built_child(cfg, machine, "via2"),
                          .scc = machine_built_child(cfg, machine, "serial"),
                          .rtc = machine_built_child(cfg, machine, "rtc")};
    g_uncached_read_cycles = 0; // a board that prices uncached reads sets it after this
}

// Connect one VIA's ports, shift register and interrupt as the wiring says:
// the board's receivers with `ctx`, the family default interrupt (`irq`
// NULL) with the config
static void connect_via(config_t *cfg, void *ctx, via_t *via, void (*pa)(void *, uint8_t, uint8_t),
                        void (*pb)(void *, uint8_t, uint8_t), void (*sr)(void *, uint32_t), void (*irq)(void *, bool),
                        void (*irq_default)(void *, bool)) {
    if (pa)
        port8_connect(via_port(via, 0), pa, ctx, via_port(via, 0)->pull);
    if (pb)
        port8_connect(via_port(via, 1), pb, ctx, via_port(via, 1)->pull);
    if (sr)
        pulse_connect(via_sr_out(via), sr, ctx);
    if (irq)
        line_connect(via_irq(via), irq, ctx, NULL);
    else
        line_connect(via_irq(via), irq_default, cfg, NULL);
}

void m68k_board_core_connect(config_t *cfg, const m68k_core_t *core, const m68k_board_wiring_t *w) {
    void *ctx = w->board ? w->board : cfg;
    if (w->scc_irq)
        line_connect(scc_irq(core->scc), w->scc_irq, ctx, NULL);
    else
        line_connect(scc_irq(core->scc), m68k_board_scc_irq, cfg, NULL);
    connect_via(cfg, ctx, core->via1, w->via1_pa, w->via1_pb, w->via1_sr, w->via1_irq, m68k_board_via1_irq);
    if (core->via2)
        connect_via(cfg, ctx, core->via2, w->via2_pa, w->via2_pb, w->via2_sr, w->via2_irq, m68k_board_via2_irq);
    machine_serial_connect(cfg, machine_object(), core->scc, false);
}

void m68k_board_sr_ignored(void *context, uint32_t byte) {
    (void)context;
    (void)byte;
}

// The claim's resolve: the last window of the last decode that covers the
// page, its page offset into the bank wrapped to the bank's whole pages
static void board_ram_resolve(void *owner, uint32_t page, decode_side_t *rd, decode_side_t *wr) {
    m68k_board_ram_t *r = owner;
    *rd = *wr = (decode_side_t){.kind = DECODE_EMPTY};
    if (!r->decoded)
        return;
    uint8_t *ram = ram_native_pointer(r->cfg->memory_map, 0);
    uint32_t a = page << MEM_PAGE_SHIFT;
    uint8_t *host = NULL;
    for (int i = 0; i < r->n; i++) {
        const m68k_board_ram_window_t *w = &r->w[i];
        uint32_t size_pages = w->size >> MEM_PAGE_SHIFT;
        if (!size_pages || a < w->base || ((a - w->base) >> MEM_PAGE_SHIFT) >= (w->len >> MEM_PAGE_SHIFT))
            continue;
        host = ram + w->image_off + ((((a - w->base) >> MEM_PAGE_SHIFT) % size_pages) << MEM_PAGE_SHIFT);
    }
    if (host)
        *rd = *wr = (decode_side_t){.kind = DECODE_HOST, .host = host};
}

void m68k_board_ram_claim(config_t *cfg, m68k_board_ram_t *ram, uint32_t reach, const char *name) {
    *ram = (m68k_board_ram_t){.cfg = cfg, .reach = reach};
    memory_claim(cfg->memory_map,
                 &(decode_claim_t){
                     .owner = ram, .base = 0, .size = reach, .level = 1, .resolve = board_ram_resolve, .name = name});
}

void m68k_board_ram_decode(m68k_board_ram_t *ram, const m68k_board_ram_window_t *w, int n, struct mmu_state *mmu) {
    GS_ASSERT(n <= M68K_BOARD_RAM_WINDOWS);
    ram->n = n;
    memcpy(ram->w, w, (size_t)n * sizeof *w);
    ram->decoded = true;
    memory_decode_changed(ram->cfg->memory_map, 0, ram->reach);
    if (mmu)
        mmu_invalidate_tlb(mmu);
}

void m68k_board_map_banks(config_t *cfg, const m68k_board_bank_t *banks, int count, uint32_t window, uint32_t span,
                          m68k_board_ram_t *ram, struct mmu_state *mmu) {
    (void)cfg;
    m68k_board_ram_window_t w[M68K_BOARD_RAM_WINDOWS];
    int n = 0;
    for (int b = 0; b < count && n < M68K_BOARD_RAM_WINDOWS; b++) {
        uint32_t size = banks[b].size;
        if (!size)
            continue;
        uint32_t start = banks[b].start;
        // The span this bank owns ends at the next populated bank above it.
        uint32_t end = start + window;
        for (int o = 0; o < count; o++) {
            if (o != b && banks[o].size && banks[o].start > start && banks[o].start < end)
                end = banks[o].start;
        }
        if (span && end > span)
            end = span; // the controller decodes nothing beyond its reach
        if (start >= end)
            continue;
        w[n++] = (m68k_board_ram_window_t){start, end - start, banks[b].image_off, size};
    }
    m68k_board_ram_decode(ram, w, n, mmu);
}

// Hardware RESET: ROM overlay back on, shared devices reset.
// The GLUE/MDU half of the board's /RESET net: VIA1 goes back to power-on and
// pulls Overlay high, so the memory controller uses the ROM overlay map
// again (Guide p.256), plus the devices every board shares.
//
// The 68030 PMMU used to be cleared here.  It is INSIDE THE CPU and not on
// the net, so an external chip reset must not touch it; that moved to
// cpu_hardware_reset.  The `mmu` parameter is gone
// with it.
void m68k_board_bus_reset(config_t *cfg, m68k_board_overlay_t *overlay) {
    m68k_board_overlay_arm(overlay); // unconditionally: the pages may have changed since
    system_reset_common_devices(cfg);
}

// Shared IRQ callbacks — route a device's interrupt line to the CPU IPL.
void m68k_board_scc_irq(void *context, bool active) {
    m68k_board_update_ipl((config_t *)context, M68K_BOARD_IRQ_SCC, active);
}
void m68k_board_via1_irq(void *context, bool active) {
    m68k_board_update_ipl((config_t *)context, M68K_BOARD_IRQ_VIA1, active);
}
void m68k_board_via2_irq(void *context, bool active) {
    m68k_board_update_ipl((config_t *)context, M68K_BOARD_IRQ_VIA2, active);
}

// Set/clear an IRQ source bit and re-derive the CPU IPL.  The routing itself
// is the data-driven board_irq_routes table (m68k_board_io.c) run by the
// shared engine (machine_irq.h).
void m68k_board_update_ipl(config_t *cfg, int source, bool active) {
    uint32_t old_irq = cfg->irq_router->irq;
    int new_ipl = machine_irq_update(cfg, m68k_board_irq_routes(), source, active);
    LOG(2, "m68k_board_update_ipl: source=%d active=%d irq:%u->%u ipl->%d", source, active ? 1 : 0, old_irq,
        cfg->irq_router->irq, new_ipl);
}
