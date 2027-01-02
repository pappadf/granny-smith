// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
//
// Grand Central unit test.
//
// Links the real tnt/grand_central.c against recording stubs and pins
// the interrupt-fabric semantics (docs/internals/machines/ppc/macio.md §3.1,
// "The interrupt controller") as directed sequences:
//
//  1. The MkLinux initialisation sequence (mask 0 / clear-all / mask 0)
//     and its events-driven acknowledge — clear MODE 0, where the CPU
//     line follows the edge-latched Events (events & mask) and drops on
//     their W1C even while a level stays up (Rhapsody DR2's dispatcher
//     depends on it).
//  2. The NanoKernel's $80000000 ifMode1Clear acknowledge — clear MODE 1,
//     where the line is an output latch: set by enabled source edges (or
//     unmask-of-pending), cleared by the acknowledge, re-asserted only
//     by the NEXT edge; the acknowledge must clear no device bits.
//  3. The banked two-aperture NVRAM (bank port + $10-centre data window,
//     byte and stwbrx bank selects).
//  4. BoxID longword/byte composition (little-endian register).
//  5. The island's DBDMA routing: little-endian register access through
//     the +$8000 channel windows, and a channel-completion pulse landing
//     in Events as an edge.
//
// All 32-bit island calls carry BUS-domain (big-endian) values, exactly
// what the dispatcher receives from a guest stwbrx/lwbrx — the test
// swaps with TNT_LE32 like a guest would.

#include "checkpoint.h"
#include "chip_classes.h"
#include "consistency.h"
#include "dbdma.h"
#include "floppy.h"
#include "machine_build.h"
#include "nvram8k.h"
#include "object.h"
#include "pci.h"
#include "ppc.h"
#include "scsi.h"
#include "scsi_53c96.h"
#include "scsi_mesh.h"
#include "tnt.h"

#include "audio_in.h"
#include "test_assert.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// ============================================================================
// Recording stubs
// ============================================================================

// --- the one external-interrupt wire into the CPU core ---
static int s_line = -1; // -1 = never driven
static int s_line_edges; // number of 0->1 transitions
bool ppc_ext_irq(const ppc_t *p) {
    (void)p;
    return s_line == 1;
}

void ppc_set_ext_irq(ppc_t *p, bool level) {
    (void)p;
    if (level && s_line != 1)
        s_line_edges++;
    s_line = level ? 1 : 0;
}

// --- the SCSI apertures belong to mesh.c / the shared 53C96 model;
// the island dispatch references them, so stub them the same way ---
// --- The PCI core (core/peripherals/pci/), which this suite does not link:
// grand_central.c reaches it for BoxID's slot-presence bits and for its own
// device-16 config presence.  With no slot table declared, no socket is
// populated, so BoxID's low six bits stay zero — which is what the
// presence-pin assertions below expect. ---
pci_device_t *pci_slot_device(config_t *cfg, int slot) {
    (void)cfg;
    (void)slot;
    return NULL;
}
// The bus's seats as add/remove leave them (test_destroy_unseats_config_presence)
static pci_device_t *s_seated[32]; // pci.c's PCI_MAX_DEVICES
void pci_bus_add_device(pci_bus_t *bus, pci_device_t *dev, int device_num) {
    dev->bus = bus;
    dev->device_num = device_num;
    s_seated[device_num] = dev;
}
void pci_bus_remove_device(pci_bus_t *bus, pci_device_t *dev) {
    ASSERT_TRUE(dev->bus == bus);
    ASSERT_TRUE(s_seated[dev->device_num] == dev);
    s_seated[dev->device_num] = NULL;
    dev->bus = NULL;
}
void pci_device_part(struct config *cfg, checkpoint_t *cp, pci_device_t *dev, const char *name) {
    (void)cfg, (void)cp, (void)dev, (void)name;
}
void pci_cfg_reset(pci_device_t *dev) {
    (void)dev;
}

// MESH is a controller with its own handle now (core/peripherals/scsi_mesh.c);
// this suite drives Grand Central's decode, not the chip behind it.
uint8_t mesh_read(struct mesh *m, uint32_t offset) {
    (void)m;
    (void)offset;
    return 0x4D; // a mark: the board-guard test tells a decoded MESH from open bus
}
uint8_t mesh_peek(struct mesh *m, uint32_t offset) {
    return mesh_read(m, offset); // the stubs have no side effects to avoid
}
void mesh_write(struct mesh *m, uint32_t offset, uint8_t value) {
    (void)m;
    (void)offset;
    (void)value;
}
// The GBUS island and its front-panel LCD, which only a Shiner board has.
// This suite drives a Macintosh Grand Central, whose `has_gbus` is false, so
// these are the branches that are never taken.
uint32_t tnt_gbus_boxid_bits(const tnt_gbus_t *g) {
    (void)g;
    return 0;
}
uint8_t tnt_gbus_read8(tnt_gbus_t *g, uint32_t offset) {
    (void)g;
    (void)offset;
    return 0;
}
uint8_t tnt_gbus_peek8(tnt_gbus_t *g, uint32_t offset) {
    return tnt_gbus_read8(g, offset); // the stubs have no side effects to avoid
}
void tnt_gbus_write8(tnt_gbus_t *g, uint32_t offset, uint8_t value) {
    (void)g;
    (void)offset;
    (void)value;
}
uint32_t tnt_gbus_read32(tnt_gbus_t *g, uint32_t offset) {
    (void)g;
    (void)offset;
    return 0;
}
uint32_t tnt_gbus_peek32(tnt_gbus_t *g, uint32_t offset) {
    return tnt_gbus_read32(g, offset); // the stubs have no side effects to avoid
}
// SWIM3 window: the floppy is not part of this suite's fixture.
// grand_central.c's ESCC DBDMA ports ask the SCC how much it has received;
// this suite never runs a DMA program, so no bytes are ever pending.
unsigned scc_channel_rx_pending(const struct scc *scc, unsigned int ch) {
    (void)scc;
    (void)ch;
    return 0;
}
// The receive-arrival pulse the ports connect to: never fired here.
pulse_t *scc_rx_arrived(scc_t *scc) {
    (void)scc;
    static pulse_t none;
    return &none;
}

// --- The shared mac-io cells (ppc/macio.c) this suite does not exercise:
// the AWACS cell, the SWIM3 and its DBDMA port, the cells' scheduler.  The
// island dispatch and the cells' build operations reference them. ---
void davbus_register_events(davbus_host_t *h) {
    (void)h;
}
void davbus_init(davbus_host_t *h) {
    (void)h;
}
void davbus_connect(davbus_host_t *h) {
    (void)h;
}
void davbus_reset(davbus_host_t *h) {
    (void)h;
}
void davbus_teardown(davbus_host_t *h) {
    (void)h;
}
uint32_t davbus_read32(davbus_host_t *h, uint32_t offset) {
    (void)h, (void)offset;
    return 0;
}
void davbus_write32(davbus_host_t *h, uint32_t offset, uint32_t value) {
    (void)h, (void)offset, (void)value;
}
const event_decl_t swim3_events[] = {{0}};
void swim3_register_events(swim3_t *sw) {
    (void)sw;
}
void swim3_xfer_register_events(swim3_t *sw) {
    (void)sw;
}
void swim3_checkpoint(const swim3_t *sw, struct checkpoint *cp) {
    (void)sw, (void)cp;
}
void swim3_restore(swim3_t *sw, struct checkpoint *cp) {
    (void)sw, (void)cp;
}
uint8_t swim3_read(swim3_t *sw, unsigned reg) {
    (void)sw, (void)reg;
    return 0;
}
uint8_t swim3_peek(swim3_t *sw, unsigned reg) {
    return swim3_read(sw, reg); // the stubs have no side effects to avoid
}
void swim3_write(swim3_t *sw, unsigned reg, uint8_t value) {
    (void)sw, (void)reg, (void)value;
}
void swim3_dbdma_init(swim3_dbdma_t *p, struct dbdma *dbdma, int chan, void (*set_irq)(void *ctx, bool level),
                      void *irq_ctx) {
    (void)p, (void)dbdma, (void)chan, (void)set_irq, (void)irq_ctx;
}
void swim3_dbdma_bind(swim3_dbdma_t *p, swim3_t *chip, struct floppy *fd, struct scheduler *sched) {
    (void)p, (void)chip, (void)fd, (void)sched;
}
// Control's saved depth (control.c), an attribute of the Grand Central node
// this suite does not read.
value_t tnt_gc_attr_control_depth(struct object *self, const struct member *m) {
    (void)self, (void)m;
    return val_uint(1, 0);
}
value_t tnt_gc_attr_control_depth_set(struct object *self, const struct member *m, value_t in) {
    (void)self, (void)m;
    value_free(&in);
    return val_none();
}
// The family's I/O chip lookup (machine.interrupt_switch's path): this suite
// drives the controller directly.
void *ppc_family_io(struct config *cfg) {
    (void)cfg;
    return NULL;
}
void scheduler_forget_source(struct scheduler *restrict s, void *source) {
    (void)s, (void)source;
}

// --- MACE (machines/tnt/tnt_mace.c); the island dispatch references it ---
void tnt_mace_unplug(void) {}
// The sound cell's audio-in source (macio.c's block): not under test here
const class_desc_t audio_in_class = {.name = "audio_in"};
const uint64_t audio_in_source_saved_size = 0;
void audio_in_source_checkpoint(const struct audio_in_source *src, struct checkpoint *cp) {
    (void)src, (void)cp;
}
void audio_in_source_load(struct audio_in_source *src, struct checkpoint *cp) {
    (void)src, (void)cp;
}
uint8_t tnt_mace_read(tnt_gc_t *gc, uint32_t off) {
    (void)gc;
    (void)off;
    return 0;
}
uint8_t tnt_mace_peek(tnt_gc_t *gc, uint32_t off) {
    return tnt_mace_read(gc, off); // the stubs have no side effects to avoid
}
void tnt_mace_write(tnt_gc_t *gc, uint32_t off, uint8_t value) {
    (void)gc;
    (void)off;
    (void)value;
}

uint8_t tnt_gbus_dev3_read8(tnt_gbus_t *g, uint32_t offset) {
    (void)g;
    (void)offset;
    return 0x1C; // a mark: the board-guard test tells a decoded LCD from open bus
}
void tnt_gbus_dev3_write8(tnt_gbus_t *g, uint32_t offset, uint8_t value) {
    (void)g;
    (void)offset;
    (void)value;
}
uint8_t scsi_53c96_read(struct scsi_53c96 *c, uint32_t reg) {
    (void)c;
    (void)reg;
    return 0;
}
uint8_t scsi_53c96_peek(struct scsi_53c96 *c, uint32_t reg) {
    return scsi_53c96_read(c, reg); // the stubs have no side effects to avoid
}
void scsi_53c96_write(struct scsi_53c96 *c, uint32_t reg, uint8_t value) {
    (void)c;
    (void)reg;
    (void)value;
}
bool scsi_53c96_dreq(struct scsi_53c96 *c) {
    (void)c;
    return false;
}

// --- The shared island engine (board_io.c) charges bus penalties (Grand
// Central's rows charge none; a zero cpi_x256 makes memory_io_penalty a no-op
// besides) and can signal a bus error (Grand Central declares no bus-error
// span, so that is never called) ---
sprint_io_t g_sprint_io;
void memory_signal_bus_error(uint32_t addr, bool write) {
    (void)addr;
    (void)write;
    ASSERT_TRUE(false);
}

// --- VIA/SCC apertures are not exercised here; the island dispatch
// references the accessors, so give them inert interfaces ---
static uint8_t stub_port_read(void *chip, unsigned reg, bool peek) {
    (void)chip;
    (void)reg;
    (void)peek;
    return 0;
}
static void stub_port_write(void *chip, unsigned reg, uint8_t value) {
    (void)chip;
    (void)reg;
    (void)value;
}
const reg_port8_t via_reg_port = {.read = stub_port_read, .write = stub_port_write};

// The SCC side records what reaches the cell, so the ESCC aperture's decode
// (which offsets are channel registers) can be asserted.
static int s_scc_writes; // stores that reached the cell
static int s_scc_reads; // loads that reached the cell
uint8_t scc_reg_read(scc_t *scc, unsigned channel, bool data, bool peek) {
    (void)scc;
    (void)channel;
    (void)data;
    (void)peek;
    s_scc_reads++;
    return 0x5A;
}
void scc_reg_write(scc_t *scc, unsigned channel, bool data, uint8_t value) {
    (void)scc;
    (void)channel;
    (void)data;
    (void)value;
    s_scc_writes++;
}
static uint8_t scc_rec_port_read(void *chip, unsigned reg, bool peek) {
    return scc_reg_read(chip, (reg & 1) ? 0 : 1, (reg & 2) != 0, peek);
}
static void scc_rec_port_write(void *chip, unsigned reg, uint8_t value) {
    scc_reg_write(chip, (reg & 1) ? 0 : 1, (reg & 2) != 0, value);
}
const reg_port8_t scc_reg_port = {.read = scc_rec_port_read, .write = scc_rec_port_write};

// ============================================================================
// Grand Central as an object: its build (children, construct, connect) and
// the wiring of its cells, which a built machine runs and this suite does
// not -- the fixture below makes the state by hand.  Inert stand-ins.
// ============================================================================

const class_desc_t dbdma_class = {0};
const class_desc_t mace_class = {0};
const class_desc_t nvram8k_class = {0};
const class_desc_t scsi_class = {0};
const class_desc_t tnt_fdc_class = {0};
const class_desc_t tnt_gbus_class = {0};
const class_desc_t tnt_lcd_class = {0};
const object_build_ops_t machine_scsi_build_ops = {0};
const object_build_ops_t tnt_awacs_build_ops = {0};
const class_desc_t *floppy_class_for(int type) {
    (void)type;
    return &dbdma_class;
}
int profile_floppy_count(const hw_profile_t *p) {
    (void)p;
    return 0;
}
void object_emit_child_at(struct object_emit *e, const char *place, const char *name, const class_desc_t *cls,
                          const void *params) {
    (void)e, (void)place, (void)name, (void)cls, (void)params;
}
void object_emit_entry_with(struct object_emit *e, const char *collection, int index, const class_desc_t *cls,
                            const object_build_ops_t *ops, size_t params_size, const void *params) {
    (void)e, (void)collection, (void)index, (void)cls, (void)ops, (void)params_size, (void)params;
}
struct object *machine_built_node(config_t *cfg, struct object *parent, const char *name) {
    (void)cfg, (void)parent, (void)name;
    return NULL;
}
struct object *machine_indexed_entry(config_t *cfg, struct object *parent, const char *name, int index) {
    (void)cfg, (void)parent, (void)name, (void)index;
    return NULL;
}
void consistency_add_check(config_t *cfg, consistency_fn fn, void *ctx, const char *name) {
    (void)cfg, (void)fn, (void)ctx, (void)name;
}
void nvram8k_clear(nvram8k_t *nv) {
    (void)nv;
}
mace_t *mace_init(void) {
    return NULL;
}
void mace_delete(mace_t *m) {
    (void)m;
}
void memory_map_add(memory_map_t *mem, uint32_t addr, uint32_t size, const char *name, const memory_interface_t *iface,
                    void *device) {
    (void)mem, (void)addr, (void)size, (void)name, (void)iface, (void)device;
}
// The machine's RAM: no memory map here (nothing reads RAM in this suite)
uint32_t memory_ram_size(memory_map_t *mem) {
    (void)mem;
    return 0;
}
uint8_t *ram_native_pointer(memory_map_t *ram, uint32_t addr) {
    (void)ram, (void)addr;
    return NULL;
}
// The DBDMA port resolves through the page table: no host page here.
page_entry_t *memory_phys_page(uint32_t page) {
    (void)page;
    return NULL;
}
uint8_t *memory_phys_host(uint32_t phys, bool *writable) {
    (void)phys;
    if (writable)
        *writable = false;
    return NULL;
}
// The ESCC's per-channel interrupt lines: both channels while it asserts.
unsigned scc_irq_channels(const scc_t *scc) {
    (void)scc;
    return 3u;
}
void memory_host_written(const uint8_t *host, uint32_t len) {
    (void)host, (void)len;
}
uint8_t memory_read_uint8_slow(uint32_t addr) {
    (void)addr;
    return 0;
}
uint16_t memory_read_uint16_slow(uint32_t addr) {
    (void)addr;
    return 0;
}
uint32_t memory_read_uint32_slow(uint32_t addr) {
    (void)addr;
    return 0;
}
void memory_write_uint8_slow(uint32_t addr, uint8_t value) {
    (void)addr, (void)value;
}
void memory_write_bytes_slow(uint32_t addr, const uint8_t *bytes, uint32_t len) {
    for (uint32_t i = 0; i < len; i++)
        memory_write_uint8_slow(addr + i, bytes[i]);
}
void memory_write_uint16_slow(uint32_t addr, uint16_t value) {
    (void)addr, (void)value;
}
void memory_write_uint32_slow(uint32_t addr, uint32_t value) {
    (void)addr, (void)value;
}
bool pci_bus_lane_reverse(const pci_bus_t *bus) {
    (void)bus;
    return false;
}
void *scsi_controller(const scsi_t *bus) {
    (void)bus;
    return NULL;
}
line_t *scsi_53c96_irq_line(scsi_53c96_t *c) {
    (void)c;
    return NULL;
}
uint8_t scsi_53c96_pdma_read8(scsi_53c96_t *c) {
    (void)c;
    return 0;
}
void scsi_53c96_pdma_write8(scsi_53c96_t *c, uint8_t value) {
    (void)c, (void)value;
}
line_t *mesh_irq_line(mesh_t *m) {
    (void)m;
    return NULL;
}
pulse_t *mesh_dbdma_kick(mesh_t *m) {
    (void)m;
    return NULL;
}
pulse_t *mesh_dbdma_status_kick(mesh_t *m) {
    (void)m;
    return NULL;
}
uint8_t mesh_dbdma_s_bits(void *ctx) {
    (void)ctx;
    return 0;
}
int mesh_port_in(void *ctx, uint8_t *buf, int len) {
    (void)ctx, (void)buf, (void)len;
    return 0;
}
int mesh_port_out(void *ctx, const uint8_t *buf, int len) {
    (void)ctx, (void)buf, (void)len;
    return 0;
}
void tnt_swim3_connect(tnt_gc_t *gc) {
    (void)gc;
}
void tnt_mace_connect(tnt_gc_t *gc) {
    (void)gc;
}
void tnt_awacs_connect(tnt_gc_t *gc) {
    (void)gc;
}

// ============================================================================
// Fixture: a config with the family state and a board descriptor
// ============================================================================

// BoxID: bit 15 strap, bit 14 MESH, bits 11/13 clear (a fixture value —
// the tests below exercise the register's byte-lane composition, not the
// model decode; the real per-model values live in the board descs).
#define TEST_BOXID (0x8000u | 0x4000u)

static tnt_board_desc_t s_board = {.boxid = TEST_BOXID, .bus_hz = 50000000u, .bandit_count = 1};
static hw_profile_t s_prof;
static tnt_gc_t s_gc; // Grand Central's state (its own object on a built machine)
static uint8_t s_nvram[TNT_NVRAM_SIZE]; // its store (gc.nvram, an nvram8k on a built machine)
static config_t s_cfg;

// DBDMA guest memory for the island-routing test.
static uint8_t s_mem[0x1000];
static void mem_read(void *ctx, uint32_t phys, uint8_t *buf, uint32_t len) {
    (void)ctx;
    ASSERT_TRUE(phys + len <= sizeof(s_mem));
    memcpy(buf, s_mem + phys, len);
}
static void mem_write(void *ctx, uint32_t phys, const uint8_t *buf, uint32_t len) {
    (void)ctx;
    ASSERT_TRUE(phys + len <= sizeof(s_mem));
    memcpy(s_mem + phys, buf, len);
}

// Channel completion -> Grand Central event pulse (the machine's wiring).
static void gc_dbdma_irq(void *ctx, uint32_t chan) {
    macio_pulse_event(&((tnt_gc_t *)ctx)->mio, (int)chan);
}

static void fixture(void) {
    struct dbdma *dbdma = s_gc.mio.dbdma;
    memset(&s_gc, 0, sizeof(s_gc));
    memset(s_nvram, 0, sizeof(s_nvram));
    // The shared mac-io core as the construct wires it: one bank, DBDMA
    // channels 0-10 its sources 0-10, the ESCC's ports on 4-7.
    macio_init(&s_gc.mio, "Grand Central", 1, NULL, DBDMA_CHANNELS_GRAND_CENTRAL, NULL);
    s_gc.mio.chan = (macio_channels_t){.swim3 = 1, .mesh = 10, .scca_tx = 4, .scca_rx = 5};
    s_gc.nvram = s_nvram;
    s_gc.desc = &s_board;
    memset(&s_cfg, 0, sizeof(s_cfg));
    memset(&s_prof, 0, sizeof(s_prof));
    s_prof.board = &s_board;
    s_cfg.machine = &s_prof;
    s_gc.machine = &s_cfg;
    if (dbdma)
        dbdma_delete(dbdma);
    s_gc.mio.dbdma = dbdma_init(DBDMA_CHANNELS_GRAND_CENTRAL);
    static const dma_mem_port_t port = {.read_block = mem_read, .write_block = mem_write};
    *dbdma_mem(s_gc.mio.dbdma) = port;
    pulse_connect(dbdma_irq(s_gc.mio.dbdma), gc_dbdma_irq, &s_gc);
    memset(s_mem, 0, sizeof(s_mem));
    tnt_gc_reset(&s_gc);
    // The island byte decode and its VIA/SCC rows (the machine does this
    // once, in Grand Central's construct and the root's connect).
    tnt_gc_io_install(&s_gc, &s_cfg);
    tnt_gc_take_core(&s_gc, &(ppc_core_t){0}, "tnt_gc test");
    tnt_gc_recompute(&s_gc);
    s_line = -1;
    s_line_edges = 0;
}

// Guest-eye register access: compose/recover little-endian values the
// way lwbrx/stwbrx would (the dispatcher takes bus-domain words).
static uint32_t reg_read(uint32_t off) {
    return TNT_LE32(tnt_gc_read32(&s_gc, off));
}
static void reg_write(uint32_t off, uint32_t le_value) {
    tnt_gc_write32(&s_gc, off, TNT_LE32(le_value));
}

#define R_EVENTS 0x20u
#define R_MASK   0x24u
#define R_CLEAR  0x28u
#define R_LEVELS 0x2Cu

// ============================================================================
// Tests
// ============================================================================

// The MkLinux bring-up and handler, verbatim: clear mode 0 stays in
// effect (no bit-31 write), the line follows Events, and the handler's
// events-driven acknowledge drops it -- also with the source's level
// still up (Rhapsody DR2 acknowledges the 53C94's select-timeout this
// way and services the chip later from its driver thread; a line that
// followed the level livelocked it).
TEST(test_mklinux_init_and_ack) {
    fixture();
    // gc_ints->mask = 0; clear = 0xffffffff; mask = 0;
    reg_write(R_MASK, 0);
    reg_write(R_CLEAR, 0x7FFFFFFFu); // all source bits (31 would flip modes)
    reg_write(R_MASK, 0);
    ASSERT_EQ_INT((int)reg_read(R_EVENTS), 0);
    ASSERT_EQ_INT(s_line, 0);
    // A masked source edge latches into Events but does not assert.
    tnt_gc_set_source(&s_gc, TNT_INT_SCSI0, true);
    ASSERT_EQ_INT((int)(reg_read(R_EVENTS) >> TNT_INT_SCSI0) & 1, 1);
    ASSERT_EQ_INT((int)(reg_read(R_LEVELS) >> TNT_INT_SCSI0) & 1, 1);
    ASSERT_EQ_INT(s_line, 0);
    // Unmasking the latched event asserts the line.
    reg_write(R_MASK, 1u << TNT_INT_SCSI0);
    ASSERT_EQ_INT(s_line, 1);
    // The MkLinux handler: read events, write them back to clear.
    uint32_t ev = reg_read(R_EVENTS);
    reg_write(R_CLEAR, ev);
    ASSERT_EQ_INT((int)reg_read(R_EVENTS), 0);
    ASSERT_EQ_INT((int)(reg_read(R_LEVELS) >> TNT_INT_SCSI0) & 1, 1); // the level stands...
    ASSERT_EQ_INT(s_line, 0); // ...but the acknowledged line drops (mode 0)
    tnt_gc_set_source(&s_gc, TNT_INT_SCSI0, false);
    ASSERT_EQ_INT(s_line, 0);
    // The source's next assertion is a new edge: it fires again.
    tnt_gc_set_source(&s_gc, TNT_INT_SCSI0, true);
    ASSERT_EQ_INT(s_line, 1);
}

// Mode 0 with a pulse source: the edge latch alone holds the line until
// the explicit W1C.
TEST(test_mode0_pulse_w1c) {
    fixture();
    reg_write(R_MASK, 1u << 8); // DBDMA audio-out channel bit, say
    macio_pulse_event(&s_gc.mio, 8);
    ASSERT_EQ_INT((int)(reg_read(R_EVENTS) >> 8) & 1, 1);
    ASSERT_EQ_INT((int)(reg_read(R_LEVELS) >> 8) & 1, 0); // pulses leave Levels alone
    ASSERT_EQ_INT(s_line, 1);
    reg_write(R_CLEAR, 1u << 8);
    ASSERT_EQ_INT((int)reg_read(R_EVENTS), 0);
    ASSERT_EQ_INT(s_line, 0);
}

// A DBDMA channel completion is a LEVEL held until acknowledged through
// the clear register (the tnt.c wiring: tnt_dbdma_irq -> set_source).
// In mode 1 that is the only way the NanoKernel's ExtIntHandlerTNT —
// which classifies from Levels & Mask and never reads Events — can see a
// completion at all; the acknowledge deasserts it, and that deassert is
// the change that lets the kernel lower the posted IPL again.
TEST(test_mode1_dbdma_level_ack) {
    fixture();
    reg_write(R_MASK, 1u << 8); // DBDMA audio out
    reg_write(R_CLEAR, 0x80000000u); // mode 1
    ASSERT_EQ_INT(s_line, 0);
    tnt_gc_set_source(&s_gc, 8, true); // channel 8 completes an interrupt command
    ASSERT_EQ_INT(s_line, 1);
    reg_write(R_CLEAR, 0x80000000u); // the kernel's acknowledge drops the latch...
    ASSERT_EQ_INT(s_line, 0);
    ASSERT_EQ_INT((int)(reg_read(R_LEVELS) >> 8) & 1, 1); // ...but the level stands: Levels & Mask classifies it
    ASSERT_EQ_INT((int)(reg_read(R_EVENTS) >> 8) & 1, 1);
    // The driver's acknowledge of the channel (a plain W1C, bit 31
    // clear, so it also selects mode 0) deasserts the level: Levels and
    // Events both drop, and the combinational line reads the quiet
    // controller.  (On the live machine other sources stand in Events,
    // so this same write re-asserts the line at once and the kernel's
    // next acknowledge re-reads quiet Levels — how the posted IPL falls.)
    reg_write(R_CLEAR, 1u << 8);
    ASSERT_EQ_INT((int)(reg_read(R_LEVELS) >> 8) & 1, 0);
    ASSERT_EQ_INT((int)(reg_read(R_EVENTS) >> 8) & 1, 0);
    ASSERT_EQ_INT(s_line, 0);
    // Back in mode 1: an acknowledge of a channel that is not asserted
    // changes nothing, and a fresh completion asserts again.
    reg_write(R_CLEAR, 0x80000000u);
    reg_write(R_CLEAR, 1u << 8);
    ASSERT_EQ_INT(s_line, 0);
    reg_write(R_CLEAR, 0x80000000u);
    tnt_gc_set_source(&s_gc, 8, true);
    ASSERT_EQ_INT(s_line, 1);
}

// The NanoKernel acknowledge: $80000000 selects mode 1, clears no device
// bits, and drops the latch; a standing level does NOT re-fire until its
// next CHANGE.  Mode 1 is an interrupt-on-change scheme (the AMIC
// INTMODE=1 law, amic.c): DEASSERTION of an enabled source latches too —
// that interrupt is how ExtIntHandlerTNT re-reads quiet Levels and lowers
// the 68k emulator's posted IPL (nothing else in the kernel/emulator
// contract does; without it the emulator redelivers the stale level
// forever and the 68k base context starves — a boot wall this model hit).
TEST(test_mode1_latch) {
    fixture();
    reg_write(R_MASK, 1u << TNT_INT_VIA1);
    // First tick: edge asserts the line.
    tnt_gc_set_source(&s_gc, TNT_INT_VIA1, true);
    ASSERT_EQ_INT(s_line, 1);
    ASSERT_EQ_INT(s_line_edges, 1);
    // The kernel's acknowledge.
    reg_write(R_CLEAR, 0x80000000u);
    ASSERT_EQ_INT(s_line, 0); // latch dropped...
    ASSERT_EQ_INT((int)(reg_read(R_EVENTS) >> TNT_INT_VIA1) & 1, 1); // ...events untouched
    ASSERT_EQ_INT((int)(reg_read(R_LEVELS) >> TNT_INT_VIA1) & 1, 1); // level still up
    // No re-fire while the level merely stands (a combinational model
    // storms here — an earlier boot failure mode).
    tnt_gc_recompute(&s_gc);
    ASSERT_EQ_INT(s_line, 0);
    // The 68k handler serviced the VIA: the DEASSERTION is itself a
    // change interrupt — the kernel's chance to classify IPL 0.
    tnt_gc_set_source(&s_gc, TNT_INT_VIA1, false);
    ASSERT_EQ_INT(s_line, 1);
    ASSERT_EQ_INT(s_line_edges, 2);
    reg_write(R_CLEAR, 0x80000000u); // kernel acks, reads Levels quiet
    ASSERT_EQ_INT(s_line, 0);
    // A masked source's change never latches.
    tnt_gc_set_source(&s_gc, TNT_INT_MESH, true);
    tnt_gc_set_source(&s_gc, TNT_INT_MESH, false);
    ASSERT_EQ_INT(s_line, 0);
    // The next tick edges again.
    tnt_gc_set_source(&s_gc, TNT_INT_VIA1, true);
    ASSERT_EQ_INT(s_line, 1);
    ASSERT_EQ_INT(s_line_edges, 3);
}

// Mode 1: enabling a source whose event/level is already pending counts
// as the latch-setting edge (the unmask-of-pending rule).
TEST(test_mode1_unmask_pending) {
    fixture();
    reg_write(R_CLEAR, 0x80000000u); // select mode 1
    ASSERT_EQ_INT(s_line, 0);
    tnt_gc_set_source(&s_gc, TNT_INT_MESH, true); // masked: no latch
    reg_write(R_CLEAR, 0x80000000u); // ack anything stale
    ASSERT_EQ_INT(s_line, 0);
    reg_write(R_MASK, 1u << TNT_INT_MESH); // unmask-of-pending = edge
    ASSERT_EQ_INT(s_line, 1);
    reg_write(R_CLEAR, 0x80000000u);
    ASSERT_EQ_INT(s_line, 0);
}

// Mode 1: MASKING a source quiets it, latched change and all.  The latch
// is held per source and the mask gates the OUTPUT, not just the latching.
//
// This is the shape of a guest that services a device by POLLING and wants
// its external turned off — AIX does exactly that with the Network
// Servers' fast/wide SCSI controllers.  With a single sticky flag the line
// stayed up for a source the guest had deliberately masked, the guest's
// handler found nothing of its own pending, returned, and was re-entered
// immediately: the machine took nothing but external interrupts from then
// on.
TEST(test_mode1_mask_quiets_a_latched_source) {
    fixture();
    reg_write(R_MASK, (1u << TNT_INT_VIA1) | (1u << TNT_INT_MESH));
    reg_write(R_CLEAR, 0x80000000u); // select mode 1
    // Both change while enabled, so both are latched.
    tnt_gc_set_source(&s_gc, TNT_INT_MESH, true);
    tnt_gc_set_source(&s_gc, TNT_INT_VIA1, true);
    ASSERT_EQ_INT(s_line, 1);
    // The guest turns MESH off but keeps VIA1: still asserted, for VIA1.
    reg_write(R_MASK, 1u << TNT_INT_VIA1);
    ASSERT_EQ_INT(s_line, 1);
    // Now it turns VIA1 off too.  Nothing enabled is latched, so the line
    // must drop even though MESH's level is still standing.
    reg_write(R_MASK, 0);
    ASSERT_EQ_INT(s_line, 0);
    ASSERT_EQ_INT((int)(reg_read(R_LEVELS) >> TNT_INT_MESH) & 1, 1);
    // Re-enabling MESH re-asserts: its level is pending, which is the
    // unmask-of-pending edge.
    reg_write(R_MASK, 1u << TNT_INT_MESH);
    ASSERT_EQ_INT(s_line, 1);
}

// Banked NVRAM through both apertures, byte and stwbrx bank selects.
TEST(test_nvram_banking) {
    fixture();
    // Bank 3, byte j at data-window offset j*$10.
    tnt_gc_write8(&s_gc, 0x1D000, 3);
    ASSERT_EQ_INT(tnt_gc_read8(&s_gc, 0x1D000), 3);
    tnt_gc_write8(&s_gc, 0x1F000 + 0 * 0x10, 0xAB);
    tnt_gc_write8(&s_gc, 0x1F000 + 31 * 0x10, 0xCD);
    // Different bank: different bytes.
    tnt_gc_write8(&s_gc, 0x1D000, 4);
    ASSERT_EQ_INT(tnt_gc_read8(&s_gc, 0x1F000), 0);
    tnt_gc_write8(&s_gc, 0x1F000, 0x11);
    // Back to bank 3 — the POST logging helper selects with stwbrx.
    reg_write(0x1D000, 3);
    ASSERT_EQ_INT(tnt_gc_read8(&s_gc, 0x1F000), 0xAB);
    ASSERT_EQ_INT(tnt_gc_read8(&s_gc, 0x1F000 + 31 * 0x10), 0xCD);
    // Off-centre data-window bytes are not NVRAM.
    ASSERT_EQ_INT(tnt_gc_read8(&s_gc, 0x1F008), 0xFF);
}

// BoxID: the lwbrx longword and the byte lanes compose the same
// little-endian register.
TEST(test_boxid) {
    fixture();
    ASSERT_EQ_INT((int)reg_read(0x1A000), (int)TEST_BOXID);
    ASSERT_EQ_INT(tnt_gc_read8(&s_gc, 0x1A000), (int)(TEST_BOXID & 0xFF));
    ASSERT_EQ_INT(tnt_gc_read8(&s_gc, 0x1A001), (int)((TEST_BOXID >> 8) & 0xFF));
    ASSERT_EQ_INT(tnt_gc_read8(&s_gc, 0x1A002), 0);
    ASSERT_EQ_INT(tnt_gc_read8(&s_gc, 0x1A003), 0);
}

// The island routes the +$8000 channel windows to the engine with the
// little-endian conversion, and a completion pulse lands in Events.
TEST(test_dbdma_island_routing) {
    fixture();
    reg_write(R_MASK, 0); // observe through Events only
    // Build OUTPUT(0 bytes)+intr-always then STOP at guest $100; channel
    // 8 (audio out) through its island window at +$8800.
    // Descriptor 0 @ $100: NOP with INTR_ALWAYS; descriptor 1: STOP.
    uint32_t op_nop = (6u << 28) | (3u << 20);
    s_mem[0x100] = (uint8_t)op_nop; // LE bytes of the operation word
    s_mem[0x101] = (uint8_t)(op_nop >> 8);
    s_mem[0x102] = (uint8_t)(op_nop >> 16);
    s_mem[0x103] = (uint8_t)(op_nop >> 24);
    s_mem[0x113] = 0x70; // STOP: cmd nibble 7 in the top byte
    reg_write(0x8800 + DBDMA_REG_CMDPTRLO, 0x100);
    ASSERT_EQ_INT((int)reg_read(0x8800 + DBDMA_REG_CMDPTRLO), 0x100);
    reg_write(0x8800 + DBDMA_REG_CONTROL, (DBDMA_RUN << 16) | DBDMA_RUN);
    // The program ran: parked on the STOP, RUN up / ACTIVE down.
    uint32_t stat = reg_read(0x8800 + DBDMA_REG_STATUS);
    ASSERT_TRUE(stat & DBDMA_RUN);
    ASSERT_EQ_INT((int)(stat & DBDMA_ACTIVE), 0);
    ASSERT_EQ_INT((int)reg_read(0x8800 + DBDMA_REG_CMDPTRLO), 0x110);
    // Byte reads see the little-endian register a byte at a time (the
    // SCSI Manager reads channel 0's s-bits as the low status byte).
    for (uint32_t j = 0; j < 4; j++)
        ASSERT_EQ_INT(tnt_gc_read8(&s_gc, 0x8800 + DBDMA_REG_STATUS + j), (int)((stat >> (8 * j)) & 0xFFu));
    // The NOP's interrupt pulsed Grand Central event bit 8 (channel ==
    // interrupt number).
    ASSERT_EQ_INT((int)(reg_read(R_EVENTS) >> 8) & 1, 1);
    // The canonical reset through the island: RUN drops synchronously.
    reg_write(0x8800 + DBDMA_REG_CONTROL, 0xFC000000u);
    ASSERT_EQ_INT((int)(reg_read(0x8800 + DBDMA_REG_STATUS) & DBDMA_RUN), 0);
}

// The ESCC aperture (+$13000) carries the four channel registers at
// +$00..+$3F and nothing else reaches the cell: Open Transport's LocalTalk
// driver stores $00, $01 to +$A0, which decoded as channel A control once
// left the WR pointer at 1 (the Heathrow guard, now shared).
#define OFF_ESCC_TEST 0x13000u
TEST(test_escc_aperture_decodes_channel_regs_only) {
    fixture();
    s_scc_writes = 0;
    s_scc_reads = 0;
    tnt_gc_write8(&s_gc, OFF_ESCC_TEST + 0xA0u, 0x00);
    tnt_gc_write8(&s_gc, OFF_ESCC_TEST + 0xA0u, 0x01);
    ASSERT_EQ_INT(s_scc_writes, 0);
    ASSERT_EQ_INT(tnt_gc_read8(&s_gc, OFF_ESCC_TEST + 0xA0u), 0);
    ASSERT_EQ_INT(s_scc_reads, 0);
    // The channel registers themselves still reach the cell
    tnt_gc_write8(&s_gc, OFF_ESCC_TEST + 0x20u, 0x09); // A control
    ASSERT_EQ_INT(s_scc_writes, 1);
    ASSERT_EQ_INT(tnt_gc_read8(&s_gc, OFF_ESCC_TEST + 0x30u), 0x5A); // A data
    ASSERT_EQ_INT(s_scc_reads, 1);
}

// The board deltas are row guards on the island table: the MESH aperture
// decodes only where the board has MESH, the GBUS LCD only on a Network
// Server, and an absent block reads the island's open-bus 0.  Asked per
// access, so flipping the board flags takes effect at once.
TEST(test_board_guards) {
    fixture();
    s_board.has_mesh = true;
    s_board.has_gbus = false;
    ASSERT_EQ_INT(tnt_gc_read8(&s_gc, 0x18000u), 0x4D); // MESH decoded
    ASSERT_EQ_INT(tnt_gc_peek8(&s_gc, 0x18010u), 0x4D);
    ASSERT_EQ_INT(tnt_gc_read8(&s_gc, 0x1C000u), 0); // no GBUS: the LCD block floats
    s_board.has_mesh = false;
    s_board.has_gbus = true;
    ASSERT_EQ_INT(tnt_gc_read8(&s_gc, 0x18000u), 0); // no MESH on a Network Server
    ASSERT_EQ_INT(tnt_gc_read8(&s_gc, 0x1C000u), 0x1C); // the LCD answers
    s_board.has_mesh = false;
    s_board.has_gbus = false;
}

// Board Register 2 on the boards with TV-out jacks reports both of them
// empty: the halfword Apple's Control driver masks with $C000 reads $C000.
// Without the jacks the offset is an unwired hole.
TEST(test_tv_out_jacks_read_empty) {
    fixture();
    ASSERT_EQ_INT(tnt_gc_read8(&s_gc, 0x1E000u), 0);
    s_board.has_tv_out = true;
    ASSERT_EQ_INT(tnt_gc_read8(&s_gc, 0x1E000u), 0xC0);
    ASSERT_EQ_INT(tnt_gc_read8(&s_gc, 0x1E001u), 0);
    ASSERT_EQ_INT((int)reg_read(0x1E000u), 0xC0);
    s_board.has_tv_out = false;
}

// Grand Central's destroy takes its device-16 config presence off Bandit
// 1's bus before freeing the block that holds it.  The bridge is its parent
// and is destroyed after it; a bus still naming the freed device had
// pci_bus_delete write into freed memory on every TNT reboot and quit,
// which corrupted the heap ("corrupted size vs. prev_size").
TEST(test_destroy_unseats_config_presence) {
    static uint8_t bus_storage[64]; // stands for Bandit 1's bus (opaque here)
    pci_bus_t *bus = (pci_bus_t *)bus_storage;
    tnt_gc_t *gc = calloc(1, sizeof(*gc));
    ASSERT_TRUE(gc != NULL);
    tnt_gc_pci_attach(gc, bus);
    ASSERT_TRUE(s_seated[16] == &gc->dev);
    tnt_gc_class.build->destroy(gc, &s_cfg);
    ASSERT_TRUE(s_seated[16] == NULL);
}

int main(void) {
    RUN(test_mklinux_init_and_ack);
    RUN(test_mode0_pulse_w1c);
    RUN(test_mode1_latch);
    RUN(test_mode1_dbdma_level_ack);
    RUN(test_mode1_unmask_pending);
    RUN(test_mode1_mask_quiets_a_latched_source);
    RUN(test_nvram_banking);
    RUN(test_boxid);
    RUN(test_dbdma_island_routing);
    RUN(test_escc_aperture_decodes_channel_regs_only);
    RUN(test_board_guards);
    RUN(test_tv_out_jacks_read_empty);
    RUN(test_destroy_unseats_config_presence);
    return 0;
}
