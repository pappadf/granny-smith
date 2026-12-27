// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// macio.c
// The mac-io core Grand Central and Heathrow share -- see macio.h.

#include "macio.h"

#include "chip_classes.h"
#include "consistency.h"
#include "dbdma.h"
#include "dma_mem.h"
#include "log.h"
#include "machine_build.h"
#include "memory.h"
#include "object.h"
#include "pci.h"
#include "ppc.h"
#include "regfile.h"
#include "scc.h"
#include "scheduler.h"
#include "scsi_mesh.h"
#include "via.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ============================================================================
// Lifecycle
// ============================================================================

void macio_init(macio_t *m, const char *chip, int banks, struct ppc *cpu, int dbdma_channels,
                int (*dbdma_source)(int chan)) {
    m->chip = chip;
    m->banks = banks;
    m->cpu = cpu;
    m->dbdma_channels = dbdma_channels;
    m->dbdma_source = dbdma_source;
    // The sources a DBDMA completion holds as a level, released by Clear
    memset(m->dbdma_levels, 0, sizeof m->dbdma_levels);
    for (int ch = 0; ch < dbdma_channels; ch++) {
        int src = dbdma_source ? dbdma_source(ch) : ch;
        if (src >= 0 && (src >> 5) < banks)
            m->dbdma_levels[src >> 5] |= 1u << (src & 31);
    }
}

void macio_pic_reset(macio_t *m) {
    // Everything masked, nothing latched, the power-on clear mode: stale
    // latch bits would assert the line the moment firmware writes its first
    // mask, and a surviving mode 1 would boot the ROM out of MkLinux in it.
    memset(m->pic, 0, sizeof m->pic);
}

void macio_pic_save(const macio_t *m, checkpoint_t *cp) {
    CP_FIELD(system_write_checkpoint_data, cp, m->pic);
}

void macio_pic_load(macio_t *m, checkpoint_t *cp) {
    CP_FIELD(system_read_checkpoint_data, cp, m->pic);
}

// ============================================================================
// Interrupt controller
// ============================================================================

uint32_t macio_pic_request(const macio_t *m, int b) {
    const macio_pic_bank_t *k = &m->pic[b];
    return (k->mode1 ? k->latch : k->events) & k->mask;
}

// True when any bank requests the CPU line.
static bool pic_line(const macio_t *m) {
    for (int b = 0; b < m->banks; b++)
        if (macio_pic_request(m, b))
            return true;
    return false;
}

void macio_pic_recompute(macio_t *m) {
    ppc_set_ext_irq(m->cpu, pic_line(m));
}

// The consistency pass's invariant (consistency.h): the CPU's latched
// external-interrupt level is the one the saved banks drive.
static bool pic_consistent(void *ctx, char *why, size_t n) {
    const macio_t *m = ctx;
    bool want = pic_line(m);
    if (ppc_ext_irq(m->cpu) == want)
        return true;
    snprintf(why, n, "%s drives %d, the CPU's input is %d", m->chip, want, !want);
    return false;
}

// An edge of a source: its event latches; an enabled one sets the mode-1 latch.
static void pic_edge(macio_pic_bank_t *k, uint32_t bit) {
    k->events |= bit;
    if (k->mask & bit)
        k->latch |= bit;
}

void macio_set_source(macio_t *m, int n, bool level) {
    if (n < 0 || (n >> 5) >= m->banks)
        return;
    macio_pic_bank_t *k = &m->pic[n >> 5];
    uint32_t bit = 1u << (n & 31);
    bool was = (k->levels & bit) != 0;
    if (level) {
        k->levels |= bit;
        // Events latch EDGES: a held source re-latches only on its next one
        if (!was)
            pic_edge(k, bit);
    } else {
        k->levels &= ~bit;
        // The deassertion of an enabled source latches too (mode 1 is an
        // interrupt-on-change scheme): it is how the NanoKernel learns the
        // source went away and lowers the posted 68k IPL.
        if (was && (k->mask & bit))
            k->latch |= bit;
    }
    if (was != level)
        LOG_WITH(m->log, 3, "%s source %d %s (events=$%08X levels=$%08X mask=$%08X latch=$%08X)", m->chip, n,
                 level ? "asserted" : "cleared", k->events, k->levels, k->mask, k->latch);
    macio_pic_recompute(m);
}

void macio_pulse_event(macio_t *m, int n) {
    if (n < 0 || (n >> 5) >= m->banks)
        return;
    pic_edge(&m->pic[n >> 5], 1u << (n & 31));
    macio_pic_recompute(m);
}

uint32_t macio_pic_read(const macio_t *m, int b, uint32_t reg) {
    const macio_pic_bank_t *k = &m->pic[b];
    switch (reg) {
    case MACIO_INT_EVENTS:
        return k->events;
    case MACIO_INT_MASK:
        return k->mask;
    case MACIO_INT_CLEAR:
        return 0; // write-only
    default:
        return k->levels; // live, never latched
    }
}

void macio_pic_write(macio_t *m, int b, uint32_t reg, uint32_t value, bool top_lane) {
    macio_pic_bank_t *k = &m->pic[b];
    switch (reg) {
    case MACIO_INT_EVENTS:
        // No driver clears through Events (all use Clear)
        LOG_WITH(m->log, 2, "%s: write to Events%d ($%08X) ignored", m->chip, b + 1, value);
        break;
    case MACIO_INT_CLEAR: {
        // Write-1-to-clear into Events, bit 31 excepted (the mode acknowledge)
        k->events &= ~(value & ~MACIO_INT_MODE_ACK);
        if (top_lane) {
            k->mode1 = (value & MACIO_INT_MODE_ACK) != 0;
            if (k->mode1)
                k->latch = 0; // the acknowledge drops the line
        }
        LOG_WITH(m->log, 4, "%s: clear%d $%08X -> events $%08X (mode %d)", m->chip, b + 1, value, k->events, k->mode1);
        // DBDMA completions are levels held until acknowledged here; the
        // release is itself the change mode 1 needs to lower the posted IPL
        uint32_t release = value & m->dbdma_levels[b] & k->levels;
        for (int i = 0; release; i++, release >>= 1)
            if (release & 1u)
                macio_set_source(m, b * 32 + i, false);
        break;
    }
    case MACIO_INT_MASK: {
        // Enabling a source whose event or level is pending counts as an
        // edge for the mode-1 latch (the first moment it may assert)
        uint32_t newly = value & ~k->mask;
        k->mask = value;
        k->latch |= (k->events | k->levels) & newly;
        LOG_WITH(m->log, 4, "%s: mask%d = $%08X (pc=$%08X)", m->chip, b + 1, value, ppc_get_pc(m->cpu));
        break;
    }
    default:
        // SCSI Manager 4.3 writes Levels in its clear path; nothing happens
        LOG_WITH(m->log, 4, "%s: write to read-only Levels%d ($%08X) ignored", m->chip, b + 1, value);
        break;
    }
    macio_pic_recompute(m);
}

void macio_interrupt_switch(config_t *cfg, bool down) {
    macio_t *m = ppc_family_io(cfg); // the family's I/O chip is a mac-io chip
    LOG_WITH(m->log, 2, "%s: interrupt switch %s", m->chip, down ? "down" : "up");
    macio_set_source(m, m->src.nmi, down);
}

void macio_via1_irq(void *chip, bool active) {
    macio_t *m = chip;
    macio_set_source(m, m->src.via1, active);
}

// The ESCC's channel lines are separate sources; the ROM's handler reads RR3
// and services both channels whichever called it, a per-channel handler does not.
void macio_scc_irq(void *chip, bool active) {
    macio_t *m = chip;
    unsigned chans = active ? scc_irq_channels(m->core.scc) : 0;
    macio_set_source(m, m->src.scca, (chans & 1) != 0);
    macio_set_source(m, m->src.sccb, (chans & 2) != 0);
}

// --- The object node ---------------------------------------------------------

// The shared part of the chip an object holds (its first member).
static const macio_t *obj_macio(void *ctx) {
    return ctx;
}

uint32_t macio_obj_pending(void *ctx) {
    const macio_t *m = obj_macio(ctx);
    return m->pic[0].events | m->pic[0].levels;
}
uint32_t macio_obj_enabled(void *ctx) {
    return obj_macio(ctx)->pic[0].mask;
}
uint32_t macio_obj_active(void *ctx) {
    return macio_pic_request(obj_macio(ctx), 0); // the sources driving the line, as recompute drives it
}
// A PowerPC has one external-interrupt pin, not an IPL: 1 = asserted.
int macio_obj_ipl(void *ctx) {
    return pic_line(obj_macio(ctx)) ? 1 : 0;
}

#define MACIO_U32_ATTR(NAME, EXPR)                                                                                     \
    value_t macio_attr_##NAME(struct object *self, const member_t *mem) {                                              \
        (void)mem;                                                                                                     \
        const macio_t *m = obj_macio(object_data(self));                                                               \
        value_t v = val_uint(4, (EXPR));                                                                               \
        v.flags |= VFLAG_HEX;                                                                                          \
        return v;                                                                                                      \
    }

MACIO_U32_ATTR(events, m->pic[0].events)
MACIO_U32_ATTR(levels, m->pic[0].levels)
MACIO_U32_ATTR(mask, m->pic[0].mask)
MACIO_U32_ATTR(latch, m->pic[0].latch)
MACIO_U32_ATTR(events2, m->pic[1].events)
MACIO_U32_ATTR(levels2, m->pic[1].levels)
MACIO_U32_ATTR(mask2, m->pic[1].mask)
MACIO_U32_ATTR(latch2, m->pic[1].latch)
MACIO_U32_ATTR(active2, macio_pic_request(m, 1))

value_t macio_attr_clear_mode(struct object *self, const member_t *mem) {
    (void)mem;
    return val_uint(1, obj_macio(object_data(self))->pic[0].mode1 ? 1u : 0u);
}

// ============================================================================
// Island
// ============================================================================

bool macio_lanes_reversed(const macio_t *m) {
    return m->lane_bus && pci_bus_lane_reverse(m->lane_bus);
}

uint8_t macio_dbdma_read8(void *owner, uint32_t win_off, uint32_t addr) {
    macio_t *m = owner;
    (void)addr;
    uint32_t reg = dbdma_reg_read(m->dbdma, (int)(win_off >> 8), win_off & 0xFCu);
    return le_lane8(reg, win_off);
}

uint8_t macio_swim3_read(void *owner, uint32_t reg, uint32_t addr) {
    (void)addr;
    return swim3_read(&((macio_t *)owner)->fdc->chip, reg);
}
uint8_t macio_swim3_peek(void *owner, uint32_t reg, uint32_t addr) {
    (void)addr;
    return swim3_peek(&((macio_t *)owner)->fdc->chip, reg);
}
void macio_swim3_write(void *owner, uint32_t reg, uint32_t addr, uint8_t value) {
    (void)addr;
    swim3_write(&((macio_t *)owner)->fdc->chip, reg, value);
}

uint8_t macio_mesh_read(void *owner, uint32_t win_off, uint32_t addr) {
    (void)addr;
    return mesh_read(((macio_t *)owner)->mesh, win_off);
}
uint8_t macio_mesh_peek(void *owner, uint32_t win_off, uint32_t addr) {
    (void)addr;
    return mesh_peek(((macio_t *)owner)->mesh, win_off);
}
void macio_mesh_write(void *owner, uint32_t win_off, uint32_t addr, uint8_t value) {
    (void)addr;
    mesh_write(((macio_t *)owner)->mesh, win_off, value);
}

// The ESCC aperture: only the four channel registers reach the cell (escc_dbdma.c).
uint8_t macio_escc_read(void *owner, uint32_t win_off, uint32_t addr) {
    (void)addr;
    return escc_aperture_read(((macio_t *)owner)->core.scc, win_off, false);
}
uint8_t macio_escc_peek(void *owner, uint32_t win_off, uint32_t addr) {
    (void)addr;
    return escc_aperture_read(((macio_t *)owner)->core.scc, win_off, true);
}
void macio_escc_write(void *owner, uint32_t win_off, uint32_t addr, uint8_t value) {
    macio_t *m = owner;
    (void)addr;
    if (!escc_aperture_write(&m->escc_dma, win_off, value))
        LOG_WITH(m->log, 1, "%s: ESCC +$%03X = $%02X (not a channel register; ignored)", m->chip, win_off, value);
}

void macio_take_core(macio_t *m, const ppc_core_t *core, const reg_port8_t *scc_port, void *scc_chip,
                     const char *model) {
    m->core = *core;
    escc_dbdma_init(&m->escc_dma, core->scc, m->dbdma, m->chan.scca_tx, m->chan.scca_rx);
    board_io_bind_port(&m->io, BOARD_DEV_VIA1, core->via1, &via_reg_port);
    board_io_bind_port(&m->io, BOARD_DEV_SCC, scc_chip, scc_port);
    board_io_validate(&m->io, model);
}

// ============================================================================
// The DBDMA engine's view of memory
// ============================================================================
// Bus-master DMA, one page run at a time, resolved through the page table the
// memory controller programs (never by assuming RAM is host-identity): host
// memory by memcpy, anything else through the bus's slow path, the CPU MMU
// not in the path.  Behind a bridge in little-endian mode the engine's
// traffic crosses the same reversed lanes as the CPU's: PCI byte n of the
// transfer is host byte n^7, which never leaves its aligned doubleword, so a
// run inside a page stays inside it.

// Move `len` bytes between `buf` and guest-physical `phys`.
static void dbdma_mem_move(macio_t *m, uint32_t phys, uint8_t *buf, uint32_t len, bool write) {
    bool rev = macio_lanes_reversed(m);
    const uint32_t pmask = MEM_PAGE_SIZE - 1u;
    for (uint32_t i = 0; i < len;) {
        uint32_t p = phys + i;
        uint32_t off = p & pmask;
        uint32_t run = MEM_PAGE_SIZE - off;
        if (run > len - i)
            run = len - i;
        const page_entry_t *pe = memory_phys_page(p >> MEM_PAGE_SHIFT);
        uint8_t *host = pe ? (write ? pe->host_wr : pe->host_rd) : NULL;
        if (host && !rev) {
            if (write) {
                memory_host_written(host + off, run); // bus-master DMA over cached code
                memcpy(host + off, buf + i, run);
            } else {
                memcpy(buf + i, host + off, run);
            }
        } else if (host) {
            if (write) {
                uint32_t lo = off & ~7u;
                uint32_t hi = (off + run + 7u) & ~7u;
                memory_host_written(host + lo, (hi > MEM_PAGE_SIZE ? MEM_PAGE_SIZE : hi) - lo);
                for (uint32_t j = 0; j < run; j++)
                    host[(off + j) ^ 7u] = buf[i + j];
            } else {
                for (uint32_t j = 0; j < run; j++)
                    buf[i + j] = host[(off + j) ^ 7u];
            }
        } else {
            for (uint32_t j = 0; j < run; j++) {
                uint32_t a = rev ? ((p + j) ^ 7u) : (p + j);
                if (write)
                    memory_write_uint8_slow(a, buf[i + j]);
                else
                    buf[i + j] = memory_read_uint8_slow(a);
            }
        }
        i += run;
    }
}

static void dbdma_mem_read(void *ctx, uint32_t phys, uint8_t *buf, uint32_t len) {
    dbdma_mem_move(ctx, phys, buf, len, false);
}

static void dbdma_mem_write(void *ctx, uint32_t phys, const uint8_t *buf, uint32_t len) {
    dbdma_mem_move(ctx, phys, (uint8_t *)buf, len, true);
}

// Scalar access (STORE_QUAD/LOAD_QUAD): RAM as the block path; a device
// register as ONE access of the command's width through the bus, the way the
// bridge presents it.  Reversed lanes move an aligned 2- or 4-byte unit to
// the mirrored slot of its doubleword with its bytes reversed.
static void dbdma_mem_write1(void *ctx, uint32_t phys, uint32_t value, unsigned width) {
    if (memory_phys_host(phys, NULL) || width == 1 || (phys & (width - 1u))) {
        uint8_t buf[4];
        for (unsigned i = 0; i < width; i++)
            buf[i] = (uint8_t)(value >> ((width - 1 - i) * 8));
        dbdma_mem_write(ctx, phys, buf, width);
        return;
    }
    bool rev = macio_lanes_reversed(ctx);
    if (width == 2)
        memory_write_uint16_slow(rev ? phys ^ 6u : phys, rev ? __builtin_bswap16((uint16_t)value) : (uint16_t)value);
    else
        memory_write_uint32_slow(rev ? phys ^ 4u : phys, rev ? __builtin_bswap32(value) : value);
}

static uint32_t dbdma_mem_read1(void *ctx, uint32_t phys, unsigned width) {
    if (memory_phys_host(phys, NULL) || width == 1 || (phys & (width - 1u))) {
        uint8_t buf[4] = {0, 0, 0, 0};
        dbdma_mem_read(ctx, phys, buf, width);
        uint32_t v = 0;
        for (unsigned i = 0; i < width; i++)
            v = (v << 8) | buf[i];
        return v;
    }
    bool rev = macio_lanes_reversed(ctx);
    if (width == 2) {
        uint16_t v = memory_read_uint16_slow(rev ? phys ^ 6u : phys);
        return rev ? __builtin_bswap16(v) : v;
    }
    uint32_t v = memory_read_uint32_slow(rev ? phys ^ 4u : phys);
    return rev ? __builtin_bswap32(v) : v;
}

// A channel's completion: a LEVEL on its source, held until the guest
// acknowledges it through Clear (macio_pic_write).  The NanoKernel classifies
// from Levels & Mask and never reads Events, so a one-shot event would never
// reach the 68k side; the sound driver acknowledges its channel before it
// starts a program and again in its completion handler.
static void macio_dbdma_done(void *ctx, uint32_t chan) {
    macio_t *m = ctx;
    int src = m->dbdma_source ? m->dbdma_source((int)chan) : (int)chan;
    if (src >= 0)
        macio_set_source(m, src, true);
}

// ============================================================================
// The cells
// ============================================================================

// --- The DBDMA engine --------------------------------------------------------

// The engine with the chip's channel count; the chip attaches its memory
// port and interrupts (macio_connect).  Each datapath registers its device
// port as it lands; until then a channel's data commands stall.
static void *dbdma_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)cfg;
    return dbdma_init(*(const int *)params);
}
static void dbdma_build_destroy(void *state, config_t *cfg) {
    (void)cfg;
    dbdma_delete(state);
}
const object_build_ops_t macio_dbdma_build = {.construct = dbdma_build_construct, .destroy = dbdma_build_destroy};

// --- The SWIM3 cell ----------------------------------------------------------

// The chip's plain-data prefix and its DBDMA byte ring.
#define MACIO_FDC_CP_FIELDS(OP, cp, f)                                                                                 \
    SWIM3_CP(OP, cp, &(f)->chip);                                                                                      \
    CP_FIELD(OP, cp, (f)->port.ring)

static void fdc_life_save(void *self, checkpoint_t *cp) {
    macio_fdc_t *f = self;
    MACIO_FDC_CP_FIELDS(system_write_checkpoint_data, cp, f);
}
static void fdc_life_load(void *self, checkpoint_t *cp) {
    macio_fdc_t *f = self;
    MACIO_FDC_CP_FIELDS(system_read_checkpoint_data, cp, f);
}
static const object_life_t fdc_life = {.save = fdc_life_save, .load = fdc_life_load};

// Its scheduler now, for its events; the drive and the chip's channel once,
// in the chip's connect.
static void *fdc_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    macio_fdc_t *f = calloc(1, sizeof *f);
    if (!f)
        return NULL;
    f->chip.sched = cfg->scheduler;
    swim3_register_events(&f->chip);
    swim3_xfer_register_events(&f->chip);
    return f;
}
static void fdc_build_destroy(void *state, config_t *cfg) {
    scheduler_forget_source(cfg->scheduler, &((macio_fdc_t *)state)->chip);
    free(state);
}
static const object_build_ops_t fdc_build = {.construct = fdc_build_construct, .destroy = fdc_build_destroy};
const class_desc_t macio_fdc_class = {
    .events = swim3_events,
    .build = &fdc_build,
    .life = &fdc_life,
    .name = "macio_swim3",
    .role = "floppy_fdc",
    .doc = "The SWIM3 floppy controller at mac-io +$15000 (sixteen registers on $10 centres), on its DBDMA channel",
};

// The chip's IRQ pin, to its source.
static void fdc_set_irq(void *ctx, bool level) {
    macio_t *m = ctx;
    macio_set_source(m, m->src.swim3, level);
}

// --- The DAVbus sound cell ---------------------------------------------------

static void sound_life_save(void *obj, checkpoint_t *cp) {
    CP_FIELD(system_write_checkpoint_data, cp, ((macio_sound_t *)obj)->regs);
}
static void sound_life_load(void *obj, checkpoint_t *cp) {
    CP_FIELD(system_read_checkpoint_data, cp, ((macio_sound_t *)obj)->regs);
}
static const object_life_t sound_life = {.save = sound_life_save, .load = sound_life_load};

// The cell over its register block, paced exactly against the CPU clock, its
// output and record channels (the record channel runs silence: davbus.c), and
// its sound node; the chip connects it to the DBDMA engine.
static void *sound_build_construct(struct object *self, const void *params, config_t *cfg) {
    const macio_sound_params_t *p = params;
    macio_sound_t *s = calloc(1, sizeof *s);
    if (!s)
        return NULL;
    davbus_host_t *h = &s->host;
    h->node = self; // davbus_init claims it for the sound object
    h->regs = &s->regs;
    h->sched = cfg->scheduler;
    h->out_chan = p->out_chan;
    h->input = true;
    h->in_chan = p->in_chan;
    h->cpu_hz = cfg->machine->freq;
    h->screamer = p->screamer;
    davbus_register_events(h);
    davbus_init(h);
    davbus_reset(h);
    return s;
}
static void sound_build_destroy(void *state, config_t *cfg) {
    macio_sound_t *s = state;
    scheduler_forget_source(cfg->scheduler, &s->host);
    davbus_teardown(&s->host); // the sound node with it
    free(s);
}
const object_build_ops_t macio_sound_build = {
    .construct = sound_build_construct, .destroy = sound_build_destroy, .life = &sound_life};

// --- MESH --------------------------------------------------------------------

static void macio_mesh_irq(void *ctx, bool level) {
    macio_t *m = ctx;
    macio_set_source(m, m->src.mesh, level);
}

// A data phase's pacing kick to MESH's channel.
static void macio_mesh_kick(void *ctx, uint32_t word) {
    (void)word;
    macio_t *m = ctx;
    dbdma_kick(m->dbdma, m->chan.mesh);
}

// MESH's interrupt bits changed, and with them the channel's s-bits: a
// command held by a WAIT on them re-evaluates.  Only a waiting channel is
// kicked -- a data command's own pacing stays with macio_mesh_kick.
static void macio_mesh_status(void *ctx, uint32_t word) {
    (void)word;
    macio_t *m = ctx;
    if (dbdma_waiting(m->dbdma, m->chan.mesh))
        dbdma_kick(m->dbdma, m->chan.mesh);
}

// ============================================================================
// Connect
// ============================================================================

void macio_connect(macio_t *m, config_t *cfg) {
    static const dma_mem_port_t mem_port = {
        .read = dbdma_mem_read1,
        .write = dbdma_mem_write1,
        .read_block = dbdma_mem_read,
        .write_block = dbdma_mem_write,
    };
    dma_mem_port_t port = mem_port;
    port.ctx = m;
    *dbdma_mem(m->dbdma) = port;
    pulse_connect(dbdma_irq(m->dbdma), macio_dbdma_done, m);

    swim3_dbdma_bind(&m->fdc->port, &m->fdc->chip, m->floppy, cfg->scheduler);
    swim3_dbdma_init(&m->fdc->port, m->dbdma, m->chan.swim3, fdc_set_irq, m);

    // The sound cell on the engine (a chip sets its post-gain stage first)
    m->snd->host.dbdma = m->dbdma;
    davbus_connect(&m->snd->host);

    if (m->mesh) {
        line_connect(mesh_irq_line(m->mesh), macio_mesh_irq, m, NULL);
        pulse_connect(mesh_dbdma_kick(m->mesh), macio_mesh_kick, m);
        pulse_connect(mesh_dbdma_status_kick(m->mesh), macio_mesh_status, m);
        dbdma_port_t mesh_port = {
            .out = mesh_port_out,
            .in = mesh_port_in,
            .s_bits = mesh_dbdma_s_bits,
            // MESH pops straight off the SCSI bus, so it never returns short
            // and the channel would run a whole transfer inside one register
            // store; the burst makes it yield and MESH's own pump kicks it
            // back on the bus's cadence.
            .burst = MESH_DMA_BURST,
            .ctx = m->mesh,
        };
        *dbdma_chan_port(m->dbdma, m->chan.mesh) = mesh_port;
    }
    consistency_add_check(cfg, pic_consistent, m, m->chip);
}
