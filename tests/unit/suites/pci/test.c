// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// Generic PCI core unit tests.
//
// Links the real config_space.c + pci.c against a stub bus environment and
// pins the contract every guest on these machines depends on: absent
// devices read all-ones and swallow writes; the type-0 header assembles
// from the declaration; BAR sizing works by masked read-back for every BAR
// kind; the command register gates the decode; the expansion-ROM BAR's
// enable bit is honoured; the decode is the header's, whatever wrote it; the
// bridge-window dispatcher routes to the right device and faults on
// everything else; and the slot plan seats each socket from the boot
// document's entry for it, else its declared default.
//
// The empty-slot coverage in particular is the gap this suite closes: the
// hand-rolled model it replaces was never unit-tested at all.

#include "card.h"
#include "card_registry.h"
#include "card_slots.h"
#include "config_space.h"
#include "pci.h"
#include "system_internal.h"
#include "test_assert.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// stub_prom.c: whether a card's PROM is offered.
extern bool stub_prom_offered;

// --- Stubs for the environment pci.c reaches into ---------------------------
//
// pci.c's card registry names the one registered driver by extern, exactly
// as nubus.c names its own (the "explicit list, no linker constructors"
// rule).  The real one lives in machines/tnt/control.c, which this suite
// deliberately does not link — so it gets a stand-in with no init.
const pci_card_kind_t tnt_control_kind = {
    .id = "tnt_control", .display_name = "Control / Chaos on-board video", .attach = PCI_ATTACH_BUILTIN};
// ...and the pluggable one, from core/peripherals/pci/cards/mach64gx.c, which
// this suite also does not link (it would drag in the whole prom/object
// stack).  requires_prom is kept true so the socket-fit rows below exercise a
// card with a real ROM requirement; its init is the counting one, so the slot
// plan can be watched choosing it.
static int counting_init(pci_device_t *dev, config_t *cfg, const rom_image_t *rom, const slot_opts_t *opts);
// Two monitor rows, as the real card's carry them (the default first).
static const nubus_monitor_t stub_mach64_monitors[] = {
    {.id = "13in_rgb", .monitor = "13in_rgb", .width = 640, .height = 480, .sense_code = 6},
    {.id = "21in_rgb", .monitor = "21in_rgb", .width = 1152, .height = 870, .sense_code = 0},
    {.id = NULL},
};
const pci_card_kind_t mach64_gx_kind = {.id = "mach64_gx",
                                        .display_name = "Apple Accelerated PCI Graphics Card (ATI Mach64 GX)",
                                        .attach = PCI_ATTACH_PCI,
                                        .requires_prom = true,
                                        .card_class = "display",
                                        .monitors = stub_mach64_monitors,
                                        .init = counting_init};
// ...and the beige G3's on-board Rage Pro, the same file's builtin variant.
const pci_card_kind_t ati_rage_pro_kind = {.id = "ati_rage_pro",
                                           .display_name = "ATI 3D Rage Pro (on-board)",
                                           .attach = PCI_ATTACH_BUILTIN,
                                           .card_class = "display"};
// ...and the Apple Network Server's devices, whose real drivers live in
// cards/cirrus54m30.c and cards/sym53c825.c: the 54M30 (soldered there,
// and a card for any socket), the two soldered 53C825A channels, and the
// 53C825A as a socket card.  They are here because the registry is an
// explicit list and the linker wants every name in it.
const pci_card_kind_t cirrus_54m30_kind = {.id = "cirrus_54m30",
                                           .display_name = "Cirrus Logic 54M30 VGA card",
                                           .attach = PCI_ATTACH_PCI,
                                           .card_class = "display"};
const pci_card_kind_t sym53c825_kind = {
    .id = "sym53c825", .display_name = "Symbios 53C825A SCSI card", .attach = PCI_ATTACH_PCI, .card_class = "scsi"};
const pci_card_kind_t sym53c825_ch0_kind = {.id = "sym53c825_0",
                                            .display_name = "Symbios 53C825A fast/wide SCSI (channel 0)",
                                            .attach = PCI_ATTACH_BUILTIN,
                                            .card_class = "scsi"};
const pci_card_kind_t sym53c825_ch1_kind = {.id = "sym53c825_1",
                                            .display_name = "Symbios 53C825A fast/wide SCSI (channel 1)",
                                            .attach = PCI_ATTACH_BUILTIN,
                                            .card_class = "scsi"};
// ...and the ROM-less Voodoo2 (cards/voodoo2.c) — the first socket card
// with requires_prom FALSE, kept that way here so socket-fit rows cover
// a card with no ROM requirement.  It carries the real card's shape of
// options (an advertised raster=, a hidden memory=, payloads on the
// advertised one) so the generic option check and the variant merge are
// pinned against it.
static const char *const v2_stub_raster_values[] = {"thread", "webgpu", NULL};
static const uint32_t v2_stub_raster_payloads[] = {1, 2};
static const pci_card_option_t v2_stub_options[] = {
    {.key = "raster", .values = v2_stub_raster_values, .payloads = v2_stub_raster_payloads, .default_value = "thread"},
    {.key = NULL},
};
static bool v2_stub_accepts_option(const char *key, const char *value) {
    return strcmp(key, "memory") == 0 && strcmp(value, "8m") == 0;
}
const pci_card_kind_t voodoo2_kind = {.id = "voodoo2",
                                      .display_name = "3dfx Voodoo2",
                                      .attach = PCI_ATTACH_PCI,
                                      .requires_prom = false,
                                      .card_class = "3d",
                                      .init = counting_init,
                                      .options = v2_stub_options,
                                      .accepts_option = v2_stub_accepts_option};
// ...and its WebGPU variant: the same card, registered everywhere (a boot
// document or a checkpoint may name it) and offered only with a device.
static const pci_option_default_t v2_stub_webgpu_defaults[] = {
    {"raster", "webgpu"},
    {NULL,     NULL    }
};
const pci_card_kind_t voodoo2_webgpu_kind = {.id = "voodoo2_webgpu",
                                             .display_name = "3dfx Voodoo2 (WebGPU)",
                                             .attach = PCI_ATTACH_PCI,
                                             .requires_prom = false,
                                             .card_class = "3d",
                                             .variant_of = "voodoo2",
                                             .variant_defaults = v2_stub_webgpu_defaults};

// ...and the ATI Rage 128 GL (cards/rage128.c), a second socket card with a
// real ROM requirement.
const pci_card_kind_t rage128_kind = {.id = "rage128",
                                      .display_name = "ATI Rage 128 GL",
                                      .attach = PCI_ATTACH_PCI,
                                      .requires_prom = true,
                                      .card_class = "display"};
// ...and its WebGPU variant, registered everywhere like the Voodoo2's.
const pci_card_kind_t rage128_webgpu_kind = {.id = "rage128_webgpu",
                                             .display_name = "ATI Rage 128 GL (WebGPU)",
                                             .attach = PCI_ATTACH_PCI,
                                             .requires_prom = true,
                                             .card_class = "display"};
// The QuickDraw 3D Accelerator: a ROM-less co-processor.
const pci_card_kind_t qd3d_kind = {.id = "qd3d",
                                   .display_name = "Apple QuickDraw 3D Accelerator Card",
                                   .attach = PCI_ATTACH_PCI,
                                   .card_class = "other"};

static uint32_t g_bus_error_addr;
static int g_bus_errors;
static int g_slot_irqs;
static int g_last_irq_slot;
static bool g_last_irq_active;

void memory_signal_bus_error(uint32_t addr, bool write) {
    (void)write;
    g_bus_error_addr = addr;
    g_bus_errors++;
}

void memory_map_add(memory_map_t *mem, uint32_t addr, uint32_t size, const char *name, const memory_interface_t *iface,
                    void *device) {
    (void)mem;
    (void)addr;
    (void)size;
    (void)name;
    (void)iface;
    (void)device;
}

// Host memory for the bus-master rows: a small "RAM" behind the backing-store
// fast path, and a slow path that records what reached it.  The slow path
// answers (addr & $FF) ^ $A5 so a byte that took it is told apart from one
// that came out of RAM.
#define DMA_RAM_SIZE 0x1000u
static uint8_t g_dma_ram[DMA_RAM_SIZE];
static int g_slow_reads, g_slow_writes;
static uint32_t g_slow_last_addr;
static uint8_t g_slow_last_value;

uint8_t *ram_native_pointer(memory_map_t *ram, uint32_t addr) {
    (void)ram;
    return g_dma_ram + addr;
}
// The stand-in memory map is the DMA RAM (the test hands it as cfg->memory_map)
uint32_t memory_ram_size(memory_map_t *ram) {
    return ram ? DMA_RAM_SIZE : 0;
}
uint8_t memory_read_uint8_slow(uint32_t addr) {
    g_slow_reads++;
    g_slow_last_addr = addr;
    return (uint8_t)((addr & 0xFFu) ^ 0xA5u);
}
void memory_write_uint8_slow(uint32_t addr, uint8_t value) {
    g_slow_writes++;
    g_slow_last_addr = addr;
    g_slow_last_value = value;
}
void memory_write_bytes_slow(uint32_t addr, const uint8_t *bytes, uint32_t len) {
    for (uint32_t i = 0; i < len; i++)
        memory_write_uint8_slow(addr + i, bytes[i]);
}
// The code-cache invalidation a bus-master write into RAM reports: the last
// range, as an offset into the DMA RAM.
static uint32_t g_written_at, g_written_len;
void memory_host_written(const uint8_t *host, uint32_t len) {
    g_written_at = (uint32_t)(host - g_dma_ram);
    g_written_len = len;
}

// The machine's slots are exercised by the integration suites, not here.
card_slot_t *card_slot_find(struct config *cfg, int number) {
    (void)cfg;
    (void)number;
    return NULL;
}

// A slot card drives its slot's interrupt line (card_slots.h): the record
// of what reached it.
void card_slot_drive_irq(struct config *cfg, int number, bool level) {
    (void)cfg;
    g_slot_irqs++;
    g_last_irq_slot = number;
    g_last_irq_active = level;
}
void card_slot_restore_irq(struct config *cfg, int number, bool level) {
    (void)cfg;
    (void)number;
    (void)level;
}

// A restored seat's check (card_slots.c): no restore in this rig.
bool card_slot_seat_valid(slot_opts_t *seat, card_entry_check_fn check, const void *slots, const char *model,
                          const char *bus, bool hex) {
    (void)seat, (void)check, (void)slots, (void)model, (void)bus, (void)hex;
    return true;
}

// A machine just real enough for pci.c: a profile.
static hw_profile_t g_profile;
static config_t g_cfg;

static config_t *test_cfg(void) {
    g_cfg.machine = &g_profile;
    return &g_cfg;
}

// The bridge's lane register, as the bus reads it (pci_bus_set_lane_source).
static bool g_lanes_reversed;
static bool lane_source(void *ctx) {
    (void)ctx;
    return g_lanes_reversed;
}
static void set_lanes(pci_bus_t *bus, bool on) {
    pci_bus_set_lane_source(bus, lane_source, NULL);
    g_lanes_reversed = on;
    pci_bus_lane_changed(bus);
}

// --- A test device: two memory BARs, one I/O BAR, an expansion ROM ---------

#define DEV_REGS_SIZE 0x1000u
#define DEV_VRAM_SIZE 0x100000u
#define DEV_IO_SIZE   0x100u
#define DEV_ROM_SIZE  0x10000u

static const pci_config_decl_t test_decl = {
    .vendor_id = 0x1002u,
    .device_id = 0x4758u,
    .revision = 0x02u,
    .class_code = 0x030000u, // display controller
    .header_type = 0x00u,
    .interrupt_pin = 1,
    .command_writable = PCI_CMD_IO_SPACE | PCI_CMD_MEM_SPACE | PCI_CMD_MASTER,
    .bar =
        {
              [0] = {.size = DEV_REGS_SIZE, .kind = PCI_BAR_MEM},
              [1] = {.size = DEV_VRAM_SIZE, .kind = PCI_BAR_MEM_PREFETCH},
              [2] = {.size = DEV_IO_SIZE, .kind = PCI_BAR_IO},
              },
    .rom_size = DEV_ROM_SIZE,
};

// Region backings: each records the last access so the dispatcher's routing
// is observable.
typedef struct {
    int reads, writes;
    uint32_t last_offset;
    uint32_t last_value;
} region_log_t;

static region_log_t g_regs, g_vram, g_io;

static uint8_t region_read8(void *ctx, uint32_t offset) {
    region_log_t *r = (region_log_t *)ctx;
    r->reads++;
    r->last_offset = offset;
    return (uint8_t)offset;
}
static uint16_t region_read16(void *ctx, uint32_t offset) {
    region_log_t *r = (region_log_t *)ctx;
    r->reads++;
    r->last_offset = offset;
    return 0x1234u;
}
static uint32_t region_read32(void *ctx, uint32_t offset) {
    region_log_t *r = (region_log_t *)ctx;
    r->reads++;
    r->last_offset = offset;
    return 0xDEADBEEFu;
}
static void region_write8(void *ctx, uint32_t offset, uint8_t value) {
    region_log_t *r = (region_log_t *)ctx;
    r->writes++;
    r->last_offset = offset;
    r->last_value = value;
}
static void region_write16(void *ctx, uint32_t offset, uint16_t value) {
    region_log_t *r = (region_log_t *)ctx;
    r->writes++;
    r->last_offset = offset;
    r->last_value = value;
}
static void region_write32(void *ctx, uint32_t offset, uint32_t value) {
    region_log_t *r = (region_log_t *)ctx;
    r->writes++;
    r->last_offset = offset;
    r->last_value = value;
}

static const memory_interface_t region_iface = {
    .read_uint8 = region_read8,
    .read_uint16 = region_read16,
    .read_uint32 = region_read32,
    .write_uint8 = region_write8,
    .write_uint16 = region_write16,
    .write_uint32 = region_write32,
};

static const char *test_name(const pci_device_t *dev) {
    (void)dev;
    return "test device";
}

static const pci_device_ops_t test_ops = {
    .name = test_name,
};

static pci_device_t g_dev;

static void device_reset(void) {
    memset(&g_dev, 0, sizeof(g_dev));
    memset(&g_regs, 0, sizeof(g_regs));
    memset(&g_vram, 0, sizeof(g_vram));
    memset(&g_io, 0, sizeof(g_io));
    g_bus_errors = 0;
    g_dev.ops = &test_ops;
    g_dev.decl = &test_decl;
    pci_cfg_reset(&g_dev);
    pci_bar_backing_iface(&g_dev, 0, &region_iface, &g_regs);
    pci_bar_backing_iface(&g_dev, 1, &region_iface, &g_vram);
    pci_bar_backing_iface(&g_dev, 2, &region_iface, &g_io);
}

// Write a full little-endian dword into a config register, one byte lane at
// a time — exactly how a bridge's data port delivers it.
static void cfg_write_dword(pci_device_t *dev, uint32_t reg, uint32_t value) {
    for (uint32_t b = 0; b < 4; b++)
        pci_cfg_write(dev, reg, b, (uint8_t)(value >> (8 * b)));
}

// === Tests ==================================================================

TEST(test_header_assembly) {
    device_reset();
    ASSERT_TRUE(pci_cfg_read(&g_dev, PCI_CFG_ID) == 0x47581002u);
    ASSERT_TRUE(pci_cfg_read(&g_dev, PCI_CFG_CLASS) == 0x03000002u);
    ASSERT_TRUE(pci_cfg_read(&g_dev, PCI_CFG_COMMAND) == 0u);
    ASSERT_TRUE(pci_cfg_read(&g_dev, PCI_CFG_MISC) == 0u);
    // The interrupt PIN is strapped and read-only; the LINE is a plain byte.
    ASSERT_TRUE(pci_cfg_read(&g_dev, PCI_CFG_INTERRUPT) == 0x0100u);
    pci_cfg_write(&g_dev, PCI_CFG_INTERRUPT, 0, 23);
    ASSERT_TRUE(pci_cfg_read(&g_dev, PCI_CFG_INTERRUPT) == 0x0117u);
    pci_cfg_write(&g_dev, PCI_CFG_INTERRUPT, 1, 0xFF); // the pin ignores writes
    ASSERT_TRUE(pci_cfg_read(&g_dev, PCI_CFG_INTERRUPT) == 0x0117u);
    // Cache line size and latency timer latch; header type does not.
    pci_cfg_write(&g_dev, PCI_CFG_MISC, 0, 8);
    pci_cfg_write(&g_dev, PCI_CFG_MISC, 1, 0x20);
    pci_cfg_write(&g_dev, PCI_CFG_MISC, 2, 0x80);
    ASSERT_TRUE(pci_cfg_read(&g_dev, PCI_CFG_MISC) == 0x00002008u);
    // A register the device does not implement reads ZERO — the device
    // exists; only absent DEVICES read all-ones.
    ASSERT_TRUE(pci_cfg_read(&g_dev, PCI_CFG_SUBSYSTEM) == 0u);
    ASSERT_TRUE(pci_cfg_read(&g_dev, 0x40u) == 0u);
}

TEST(test_command_masking) {
    device_reset();
    // Only declared-writable bits stick.
    cfg_write_dword(&g_dev, PCI_CFG_COMMAND, 0xFFFFu);
    ASSERT_TRUE((pci_cfg_read(&g_dev, PCI_CFG_COMMAND) & 0xFFFFu) ==
                (PCI_CMD_IO_SPACE | PCI_CMD_MEM_SPACE | PCI_CMD_MASTER));
    // The status halfword is write-1-to-clear over bits we never set.
    ASSERT_TRUE((pci_cfg_read(&g_dev, PCI_CFG_COMMAND) >> 16) == 0u);

    // A device with a HARDWIRED command bit keeps it through any write —
    // Control's case, where the Chaos bus swallows config writes so the
    // device must decode unconditionally.
    static const pci_config_decl_t hardwired = {
        .vendor_id = 1, .command_reset = PCI_CMD_MEM_SPACE, .bar = {[0] = {.size = 0x1000u, .kind = PCI_BAR_MEM}}};
    pci_device_t d = {.decl = &hardwired};
    pci_cfg_reset(&d);
    ASSERT_TRUE((pci_cfg_read(&d, PCI_CFG_COMMAND) & PCI_CMD_MEM_SPACE) != 0);
    cfg_write_dword(&d, PCI_CFG_COMMAND, 0);
    ASSERT_TRUE((pci_cfg_read(&d, PCI_CFG_COMMAND) & PCI_CMD_MEM_SPACE) != 0);
}

TEST(test_bar_sizing) {
    device_reset();
    // The universal probe: write all-ones, read back the size mask with the
    // BAR's type bits in the low nibble.
    cfg_write_dword(&g_dev, PCI_CFG_BAR0, 0xFFFFFFFFu);
    ASSERT_TRUE(pci_cfg_read(&g_dev, PCI_CFG_BAR0) == (0u - DEV_REGS_SIZE));
    cfg_write_dword(&g_dev, PCI_CFG_BAR0 + 4, 0xFFFFFFFFu);
    ASSERT_TRUE(pci_cfg_read(&g_dev, PCI_CFG_BAR0 + 4) == ((0u - DEV_VRAM_SIZE) | 0x8u)); // prefetchable
    cfg_write_dword(&g_dev, PCI_CFG_BAR0 + 8, 0xFFFFFFFFu);
    ASSERT_TRUE(pci_cfg_read(&g_dev, PCI_CFG_BAR0 + 8) == ((0u - DEV_IO_SIZE) | 0x1u)); // I/O
    // An unimplemented BAR reads zero and swallows writes — that is how the
    // guest learns the device has only three.
    cfg_write_dword(&g_dev, PCI_CFG_BAR0 + 12, 0xFFFFFFFFu);
    ASSERT_TRUE(pci_cfg_read(&g_dev, PCI_CFG_BAR0 + 12) == 0u);
    ASSERT_TRUE(pci_cfg_read(&g_dev, PCI_CFG_BAR5) == 0u);

    // Assignment: the low bits are forced by the size mask.
    cfg_write_dword(&g_dev, PCI_CFG_BAR0, 0x80001234u);
    ASSERT_TRUE(pci_cfg_read(&g_dev, PCI_CFG_BAR0) == 0x80001000u);
    ASSERT_EQ_INT((int)pci_cfg_bar_base(&g_dev, 0), (int)0x80001000u);
    ASSERT_EQ_INT((int)pci_cfg_bar_size(&g_dev, 0), (int)DEV_REGS_SIZE);
}

TEST(test_rom_bar) {
    device_reset();
    cfg_write_dword(&g_dev, PCI_CFG_ROM_BAR, 0xFFFFFFFFu);
    // The sizing read-back keeps the enable bit out of the mask.
    ASSERT_TRUE(pci_cfg_read(&g_dev, PCI_CFG_ROM_BAR) == ((0u - DEV_ROM_SIZE) | PCI_ROM_BAR_ENABLE));
    cfg_write_dword(&g_dev, PCI_CFG_ROM_BAR, 0x81000000u); // assigned, disabled
    ASSERT_TRUE(!pci_cfg_bar_enabled(&g_dev, PCI_ROM_BAR_INDEX));
    cfg_write_dword(&g_dev, PCI_CFG_COMMAND, PCI_CMD_MEM_SPACE);
    ASSERT_TRUE(!pci_cfg_bar_enabled(&g_dev, PCI_ROM_BAR_INDEX)); // still no enable bit
    cfg_write_dword(&g_dev, PCI_CFG_ROM_BAR, 0x81000000u | PCI_ROM_BAR_ENABLE);
    ASSERT_TRUE(pci_cfg_bar_enabled(&g_dev, PCI_ROM_BAR_INDEX));
    ASSERT_EQ_INT((int)pci_cfg_bar_base(&g_dev, PCI_ROM_BAR_INDEX), (int)0x81000000u);

    // A device without an expansion ROM reads $30 as zero and ignores it.
    static const pci_config_decl_t no_rom = {.vendor_id = 1};
    pci_device_t d = {.decl = &no_rom};
    pci_cfg_reset(&d);
    cfg_write_dword(&d, PCI_CFG_ROM_BAR, 0xFFFFFFFFu);
    ASSERT_TRUE(pci_cfg_read(&d, PCI_CFG_ROM_BAR) == 0u);
}

// The decode is the header's: a BAR answers where its latch says once the
// command register enables its space, and nothing keeps a copy of either.
TEST(test_decode_follows_the_header) {
    config_t *cfg = test_cfg();
    pci_bus_t *bus = pci_bus_create(cfg, "test", 0);
    device_reset();
    pci_bus_add_device(bus, &g_dev, 13);
    pci_bus_add_window(bus, PCI_SPACE_MEM, 0x80000000u, 0x10000000u, 0x80000000u, 0xFFFFFFFFu, "mem");
    const memory_interface_t *mem_if = pci_bus_window_iface(bus, 0);
    void *mem_ctx = pci_bus_window_ctx(bus, 0);

    // An assigned BAR does not decode until the command register enables
    // its space.
    cfg_write_dword(&g_dev, PCI_CFG_BAR0, 0x80001000u);
    ASSERT_TRUE(!pci_cfg_bar_enabled(&g_dev, 0));
    g_bus_errors = 0;
    mem_if->read_uint8(mem_ctx, 0x1000u);
    ASSERT_EQ_INT(g_bus_errors, 1);

    cfg_write_dword(&g_dev, PCI_CFG_COMMAND, PCI_CMD_MEM_SPACE);
    mem_if->read_uint8(mem_ctx, 0x1004u);
    ASSERT_EQ_INT(g_regs.reads, 1);
    ASSERT_EQ_INT((int)g_regs.last_offset, 4);

    // Moving it moves the decode.  The bridge data port delivers a BAR one
    // byte at a time, so an assignment that changes several lanes decodes at
    // each intermediate base -- exactly as the hardware does.
    cfg_write_dword(&g_dev, PCI_CFG_BAR0, 0x82000000u);
    ASSERT_EQ_INT((int)pci_cfg_bar_base(&g_dev, 0), (int)0x82000000u);
    mem_if->read_uint8(mem_ctx, 0x02000008u);
    ASSERT_EQ_INT(g_regs.reads, 2);
    ASSERT_EQ_INT((int)g_regs.last_offset, 8);
    g_bus_errors = 0;
    mem_if->read_uint8(mem_ctx, 0x1000u);
    ASSERT_EQ_INT(g_bus_errors, 1);

    // A header written behind the decode's back (a checkpoint's) decodes as
    // soon as the bus is told it changed.
    g_dev.cfg.bar[0] = 0x83000000u;
    pci_device_regions_changed(&g_dev);
    mem_if->read_uint8(mem_ctx, 0x0300000Cu);
    ASSERT_EQ_INT(g_regs.reads, 3);
    ASSERT_EQ_INT((int)g_regs.last_offset, 12);

    // Clearing the space-enable gate undecodes it.
    cfg_write_dword(&g_dev, PCI_CFG_COMMAND, 0);
    ASSERT_TRUE(!pci_cfg_bar_enabled(&g_dev, 0));

    // An I/O BAR is gated by the I/O bit, not the memory bit.
    cfg_write_dword(&g_dev, PCI_CFG_BAR0 + 8, 0x00001000u);
    cfg_write_dword(&g_dev, PCI_CFG_COMMAND, PCI_CMD_MEM_SPACE);
    ASSERT_TRUE(!pci_cfg_bar_enabled(&g_dev, 2));
    cfg_write_dword(&g_dev, PCI_CFG_COMMAND, PCI_CMD_MEM_SPACE | PCI_CMD_IO_SPACE);
    ASSERT_TRUE(pci_cfg_bar_enabled(&g_dev, 2));
    pci_bus_delete(bus);
}

TEST(test_absent_devices_read_all_ones) {
    config_t *cfg = test_cfg();
    pci_bus_t *bus = pci_bus_create(cfg, "test", 0);
    device_reset();
    pci_bus_add_device(bus, &g_dev, 13);

    // The seated device answers...
    ASSERT_TRUE(pci_bus_cfg_read(bus, 13, 0, PCI_CFG_ID) == 0x47581002u);
    // ...and every other IDSEL — the entire empty-slot model — is all-ones,
    // for every register, with writes vanishing.
    for (int d = 0; d < 32; d++) {
        if (d == 13)
            continue;
        ASSERT_TRUE(pci_bus_cfg_read(bus, d, 0, PCI_CFG_ID) == 0xFFFFFFFFu);
        ASSERT_TRUE(pci_bus_cfg_read(bus, d, 0, PCI_CFG_BAR0) == 0xFFFFFFFFu);
        pci_bus_cfg_write(bus, d, 0, PCI_CFG_BAR0, 0, 0xFF); // must not crash
    }
    // Functions other than 0 are all-ones until a multi-function device
    // exists.
    ASSERT_TRUE(pci_bus_cfg_read(bus, 13, 1, PCI_CFG_ID) == 0xFFFFFFFFu);
    pci_bus_delete(bus);
}

TEST(test_window_dispatch_and_faults) {
    config_t *cfg = test_cfg();
    pci_bus_t *bus = pci_bus_create(cfg, "test", 0);
    device_reset();
    pci_bus_add_device(bus, &g_dev, 13);
    pci_bus_add_window(bus, PCI_SPACE_MEM, 0x80000000u, 0x10000000u, 0x80000000u, 0xFFFFFFFFu, "mem");
    pci_bus_add_window(bus, PCI_SPACE_IO, 0xF2000000u, 0x00800000u, 0, 0xFFFFu, "io");

    // Nothing decoded yet: every access in the window faults recoverably.
    const memory_interface_t *mem_if = pci_bus_window_iface(bus, 0);
    void *mem_ctx = pci_bus_window_ctx(bus, 0);
    ASSERT_TRUE(mem_if->read_uint32(mem_ctx, 0x1000u) == 0xFFFFFFFFu);
    ASSERT_EQ_INT(g_bus_errors, 1);
    ASSERT_EQ_INT((int)g_bus_error_addr, (int)0x80001000u);

    // Assign and enable: the register block answers, at the right offset.
    cfg_write_dword(&g_dev, PCI_CFG_BAR0, 0x80001000u);
    cfg_write_dword(&g_dev, PCI_CFG_BAR0 + 4, 0x81000000u);
    cfg_write_dword(&g_dev, PCI_CFG_BAR0 + 8, 0x00002000u);
    cfg_write_dword(&g_dev, PCI_CFG_COMMAND, PCI_CMD_MEM_SPACE | PCI_CMD_IO_SPACE);

    ASSERT_TRUE(mem_if->read_uint32(mem_ctx, 0x1040u) == 0xDEADBEEFu);
    ASSERT_EQ_INT(g_regs.reads, 1);
    ASSERT_EQ_INT((int)g_regs.last_offset, 0x40);

    mem_if->write_uint8(mem_ctx, 0x01000010u, 0x5A); // into the VRAM BAR
    ASSERT_EQ_INT(g_vram.writes, 1);
    ASSERT_EQ_INT((int)g_vram.last_offset, 0x10);
    ASSERT_EQ_INT((int)g_vram.last_value, 0x5A);

    // An I/O window drives only the low 16 bits, so the same physical page
    // reaches PCI I/O address $2000 + offset.
    const memory_interface_t *io_if = pci_bus_window_iface(bus, 1);
    void *io_ctx = pci_bus_window_ctx(bus, 1);
    io_if->write_uint16(io_ctx, 0x2004u, 0x1234);
    ASSERT_EQ_INT(g_io.writes, 1);
    ASSERT_EQ_INT((int)g_io.last_offset, 4);

    // A memory BAR never answers an I/O cycle at the same address.
    g_bus_errors = 0;
    io_if->read_uint8(io_ctx, 0x1000u);
    ASSERT_EQ_INT(g_bus_errors, 1);

    // Space the device does not decode still faults.
    g_bus_errors = 0;
    mem_if->read_uint8(mem_ctx, 0x0F000000u);
    ASSERT_EQ_INT(g_bus_errors, 1);

    // PCI RST# drops the command register, and with it the whole decode.
    pci_bus_reset(bus);
    g_bus_errors = 0;
    mem_if->read_uint32(mem_ctx, 0x1040u);
    ASSERT_EQ_INT(g_bus_errors, 1);
    pci_bus_delete(bus);
}

// Little-endian byte-lane reversal on a bridge window (pci.h): a host
// bridge feeding a little-endian client reverses its eight byte lanes so
// PCI stays byte-address-invariant.  An N-byte access at window offset o
// reaches PCI offset o ^ (8-N) with its bytes reversed; the device model
// underneath never sees anything but plain PCI byte addresses and values.
// (The Apple Network Server's Bandit does exactly this for its NT-capable
// little-endian firmware.)
TEST(test_window_lane_reversal) {
    config_t *cfg = test_cfg();
    pci_bus_t *bus = pci_bus_create(cfg, "test", 0);
    device_reset();
    pci_bus_add_device(bus, &g_dev, 13);
    pci_bus_add_window(bus, PCI_SPACE_MEM, 0x80000000u, 0x10000000u, 0x80000000u, 0xFFFFFFFFu, "mem");

    // BAR0 (the register block) assigned and enabled at $80001000.
    cfg_write_dword(&g_dev, PCI_CFG_BAR0, 0x80001000u);
    cfg_write_dword(&g_dev, PCI_CFG_BAR0 + 4, 0x81000000u);
    cfg_write_dword(&g_dev, PCI_CFG_BAR0 + 8, 0x00002000u);
    cfg_write_dword(&g_dev, PCI_CFG_COMMAND, PCI_CMD_MEM_SPACE | PCI_CMD_IO_SPACE);

    const memory_interface_t *mem_if = pci_bus_window_iface(bus, 0);
    void *mem_ctx = pci_bus_window_ctx(bus, 0);

    // Off by default; the register-region backing returns the sub-offset as
    // an 8-bit read, so the offset the device saw is directly observable.
    ASSERT_TRUE(!pci_bus_lane_reverse(bus));
    mem_if->read_uint8(mem_ctx, 0x1040u);
    ASSERT_EQ_INT((int)g_regs.last_offset, 0x40);

    // Turn the reversal on and read the flag back.
    set_lanes(bus, true);
    ASSERT_TRUE(pci_bus_lane_reverse(bus));

    // A byte read at offset $1040 now reaches device offset $1040^7 = $1047.
    mem_if->read_uint8(mem_ctx, 0x1040u);
    ASSERT_EQ_INT((int)g_regs.last_offset, 0x47);

    // A word read flips by 4 ($1040 -> $1044) and comes back byte-reversed:
    // the region hands out $DEADBEEF, the window returns $EFBEADDE.
    uint32_t v = mem_if->read_uint32(mem_ctx, 0x1040u);
    ASSERT_EQ_INT((int)g_regs.last_offset, 0x44);
    ASSERT_TRUE(v == 0xEFBEADDEu);

    // A byte write flips by 7 and passes the value through unchanged.
    mem_if->write_uint8(mem_ctx, 0x1010u, 0x5A);
    ASSERT_EQ_INT((int)g_regs.last_offset, 0x17);
    ASSERT_EQ_INT((int)g_regs.last_value, 0x5A);

    // A halfword write flips by 6 ($1010 -> $1016) and its two bytes swap.
    mem_if->write_uint16(mem_ctx, 0x1010u, 0x1234);
    ASSERT_EQ_INT((int)g_regs.last_offset, 0x16);
    ASSERT_EQ_INT((int)g_regs.last_value, 0x3412);

    // Back to straight lanes: the transform is gone and the flag clears.
    set_lanes(bus, false);
    ASSERT_TRUE(!pci_bus_lane_reverse(bus));
    mem_if->read_uint8(mem_ctx, 0x1040u);
    ASSERT_EQ_INT((int)g_regs.last_offset, 0x40);

    pci_bus_delete(bus);
}

// A BAR with host pages (pci_bar_backing_host): the window's claim resolves
// a page the BAR decodes whole to the bytes host_page gives, with straight
// lanes only; a page host_page declines, and every page under reversed
// lanes, stays on the window; a mode change resolves the mapped window again.
static decode_claim_t g_claim; // the stubs below record them
static int g_redecodes;
static uint8_t g_host_bytes[0x2000];
static bool g_host_decline;
static uint8_t *test_host_page(void *ctx, uint32_t off) {
    (void)ctx;
    return g_host_decline ? NULL : g_host_bytes + off;
}
TEST(test_host_backed_bar_pages) {
    config_t *cfg = test_cfg();
    pci_bus_t *bus = pci_bus_create(cfg, "test", 0);
    device_reset();
    pci_bus_add_device(bus, &g_dev, 13);
    pci_bus_add_window(bus, PCI_SPACE_MEM, 0x80000000u, 0x10000000u, 0x80000000u, 0xFFFFFFFFu, "mem");
    cfg_write_dword(&g_dev, PCI_CFG_BAR0, 0x80001000u);
    cfg_write_dword(&g_dev, PCI_CFG_COMMAND, PCI_CMD_MEM_SPACE);
    pci_bar_backing_host(&g_dev, 0, test_host_page);
    g_host_decline = false;
    static uint8_t map_token; // the stubs never look inside the map
    cfg->memory_map = (memory_map_t *)(void *)&map_token;

    decode_side_t rd, wr;
    g_claim.resolve(g_claim.owner, 0x80001u, &rd, &wr);
    ASSERT_EQ_INT(rd.kind, DECODE_HOST);
    ASSERT_EQ_INT(wr.kind, DECODE_HOST);
    ASSERT_TRUE(rd.host == g_host_bytes && wr.host == g_host_bytes);
    g_claim.resolve(g_claim.owner, 0x80000u, &rd, &wr); // nothing decodes it
    ASSERT_EQ_INT(rd.kind, DECODE_DEVICE);

    // A mode the answer reads changed: the window that mapped a page is redone.
    int before = g_redecodes;
    pci_bar_host_changed(&g_dev);
    ASSERT_TRUE(g_redecodes > before);
    g_host_decline = true;
    g_claim.resolve(g_claim.owner, 0x80001u, &rd, &wr);
    ASSERT_EQ_INT(rd.kind, DECODE_DEVICE);

    // Reversed lanes: CPU byte a is PCI byte a^7, which no host page shows.
    g_host_decline = false;
    set_lanes(bus, true);
    g_claim.resolve(g_claim.owner, 0x80001u, &rd, &wr);
    ASSERT_EQ_INT(rd.kind, DECODE_DEVICE);
    set_lanes(bus, false);
    g_claim.resolve(g_claim.owner, 0x80001u, &rd, &wr);
    ASSERT_EQ_INT(rd.kind, DECODE_HOST);
    g_dev.backing[0].host_page = NULL;
    cfg->memory_map = NULL;
    pci_bus_delete(bus);
}

// A device that decodes I/O at STRAPPED addresses, with no I/O BAR — the
// mach64 GX's arrangement, and the reason pci_device_add_fixed_region
// exists.  Three things are pinned: a sparse region answers only its own
// congruence class, an address inside the same window that is NOT in that
// class still faults, and the command register's space-enable bit gates
// the whole thing exactly as it gates a BAR.
TEST(test_fixed_region_sparse_decode) {
    config_t *cfg = test_cfg();
    pci_bus_t *bus = pci_bus_create(cfg, "test", 0);
    device_reset();
    pci_bus_add_device(bus, &g_dev, 13);
    pci_bus_add_window(bus, PCI_SPACE_IO, 0xF2000000u, 0x00800000u, 0, 0xFFFFu, "io");

    // ISA-style sparse decoding: compare the low 10 bits against the base,
    // use bits 15:10 as a register select.  64 KB span, base $2EC.
    //
    // The mask is $3FC, not $3FF: each selected register is 32 bits wide,
    // so base+0..base+3 are byte lanes of the SAME register and all four
    // must decode.  (Every strap-selectable base — $2EC / $1CC / $1C8 — is
    // dword-aligned, so masking the low two bits off is exactly right.)
    // The card's own FCode proves the lanes are used: it drives
    // CONFIG_CNTL's upper halfword at $6AEE and reads the monitor-sense
    // byte at DAC_CNTL+3 = $62EF.
    pci_device_add_fixed_region(&g_dev, PCI_SPACE_IO, 0x0u, 0x10000u, 0x3FCu, 0x2ECu, &region_iface, &g_io);
    const memory_interface_t *io_if = pci_bus_window_iface(bus, 0);
    void *io_ctx = pci_bus_window_ctx(bus, 0);

    // The command register has not enabled I/O space yet: nothing decodes,
    // even at an address the match would accept.
    g_bus_errors = 0;
    io_if->read_uint32(io_ctx, 0x72ECu);
    ASSERT_EQ_INT(g_bus_errors, 1);
    ASSERT_EQ_INT(g_io.reads, 0);

    cfg_write_dword(&g_dev, PCI_CFG_COMMAND, PCI_CMD_IO_SPACE);

    // Now the congruence class answers, and the handler is given the raw
    // I/O address so the card can do its own (sel << 10) sub-decode.
    g_bus_errors = 0;
    ASSERT_TRUE(io_if->read_uint32(io_ctx, 0x72ECu) == 0xDEADBEEFu);
    ASSERT_EQ_INT(g_bus_errors, 0);
    ASSERT_EQ_INT(g_io.reads, 1);
    ASSERT_EQ_INT((int)g_io.last_offset, 0x72EC);

    // Byte and halfword accesses at base+2 / base+3 reach it too — the
    // card's own FCode drives CONFIG_CNTL's upper halfword at $6AEE and
    // the monitor-sense byte at DAC_CNTL+3 ($62EF).
    io_if->write_uint16(io_ctx, 0x6AEEu, 0x000F);
    ASSERT_EQ_INT((int)g_io.last_offset, 0x6AEE);
    io_if->write_uint8(io_ctx, 0x62EFu, 0x07);
    ASSERT_EQ_INT((int)g_io.last_offset, 0x62EF);
    ASSERT_EQ_INT(g_io.writes, 2);

    // An address in the same 64 KB window but a DIFFERENT congruence class
    // is not ours: it must still fault.  (A contiguous "claim base..base+
    // size" region would have swallowed all 64 KB here.)  $72E8 is the
    // dword immediately below CONFIG_STAT0 and is NOT decoded.
    g_bus_errors = 0;
    g_io.reads = 0;
    io_if->read_uint32(io_ctx, 0x72E8u);
    ASSERT_EQ_INT(g_bus_errors, 1);
    io_if->read_uint32(io_ctx, 0x7000u);
    ASSERT_EQ_INT(g_bus_errors, 2);
    ASSERT_EQ_INT(g_io.reads, 0);

    // The gate flips decode back off — the card's own firmware clears the
    // I/O-space bit when it is done probing.
    cfg_write_dword(&g_dev, PCI_CFG_COMMAND, 0);
    g_bus_errors = 0;
    io_if->read_uint32(io_ctx, 0x72ECu);
    ASSERT_EQ_INT(g_bus_errors, 1);
    ASSERT_EQ_INT(g_io.reads, 0);

    // A fixed region lives in ONE space: a memory cycle at the same
    // numeric address never reaches an I/O region.
    pci_bus_add_window(bus, PCI_SPACE_MEM, 0x80000000u, 0x10000000u, 0x80000000u, 0xFFFFFFFFu, "mem");
    cfg_write_dword(&g_dev, PCI_CFG_COMMAND, PCI_CMD_IO_SPACE | PCI_CMD_MEM_SPACE);
    const memory_interface_t *mem_if = pci_bus_window_iface(bus, 1);
    void *mem_ctx = pci_bus_window_ctx(bus, 1);
    g_bus_errors = 0;
    mem_if->read_uint32(mem_ctx, 0x72ECu);
    ASSERT_EQ_INT(g_bus_errors, 1);
    ASSERT_EQ_INT(g_io.reads, 0);
    pci_bus_delete(bus);
}

// A mask of zero makes the match vacuous, which is how the same mechanism
// expresses an ordinary contiguous legacy claim.
TEST(test_fixed_region_contiguous) {
    config_t *cfg = test_cfg();
    pci_bus_t *bus = pci_bus_create(cfg, "test", 0);
    device_reset();
    pci_bus_add_device(bus, &g_dev, 13);
    pci_bus_add_window(bus, PCI_SPACE_IO, 0xF2000000u, 0x00800000u, 0, 0xFFFFu, "io");
    pci_device_add_fixed_region(&g_dev, PCI_SPACE_IO, 0x3B0u, 0x30u, 0, 0, &region_iface, &g_io);
    cfg_write_dword(&g_dev, PCI_CFG_COMMAND, PCI_CMD_IO_SPACE);

    const memory_interface_t *io_if = pci_bus_window_iface(bus, 0);
    void *io_ctx = pci_bus_window_ctx(bus, 0);
    // Inside the range, and the handler sees a BASE-RELATIVE offset.
    g_bus_errors = 0;
    io_if->read_uint8(io_ctx, 0x3B4u);
    ASSERT_EQ_INT(g_io.reads, 1);
    ASSERT_EQ_INT((int)g_io.last_offset, 4);
    // Either side of it faults.
    io_if->read_uint8(io_ctx, 0x3AFu);
    io_if->read_uint8(io_ctx, 0x3E0u);
    ASSERT_EQ_INT(g_bus_errors, 2);
    ASSERT_EQ_INT(g_io.reads, 1);
    pci_bus_delete(bus);
}

TEST(test_slot_interrupts) {
    config_t *cfg = test_cfg();
    pci_bus_t *bus = pci_bus_create(cfg, "test", 0);
    device_reset();
    pci_bus_add_device(bus, &g_dev, 13);
    g_dev.slot_index = 2;
    g_slot_irqs = 0;

    pci_assert_irq(&g_dev);
    ASSERT_EQ_INT(g_slot_irqs, 1);
    ASSERT_EQ_INT(g_last_irq_slot, 2);
    ASSERT_TRUE(g_last_irq_active);
    // The deassert edge is load-bearing on a level-sensitive line.
    pci_deassert_irq(&g_dev);
    ASSERT_EQ_INT(g_slot_irqs, 2);
    ASSERT_TRUE(!g_last_irq_active);
    pci_bus_delete(bus);
}

// --- Slot-table resolution ---------------------------------------------------

static int g_init_count;
static int counting_init(pci_device_t *dev, config_t *cfg, const rom_image_t *rom, const slot_opts_t *opts) {
    (void)dev, (void)cfg, (void)rom, (void)opts;
    g_init_count++;
    return 0;
}

// The plan's row for `slot`, or NULL.
static const pci_slot_plan_t *plan_row(const pci_slot_plan_t *plan, int n, int slot) {
    for (int i = 0; i < n; i++)
        if (plan[i].decl->slot == slot)
            return &plan[i];
    return NULL;
}

// Two kinds so the fits-socket predicate has something to reject.
static const pci_card_kind_t g_socket_kind = {
    .id = "test_card", .display_name = "Test Card", .attach = PCI_ATTACH_PCI, .init = counting_init};
static const pci_card_kind_t g_builtin_kind = {
    .id = "test_builtin", .display_name = "Test Builtin", .attach = PCI_ATTACH_BUILTIN, .init = counting_init};

TEST(test_card_fits_socket) {
    pci_slot_decl_t socket = {.slot = 1, .kind = PCI_SLOT_SOCKET, .bus = 0, .device = 13};
    pci_slot_decl_t builtin = {.slot = 2, .kind = PCI_SLOT_BUILTIN, .bus = 0, .device = 14};
    ASSERT_TRUE(pci_card_fits_socket(&socket, &g_socket_kind));
    // A soldered-down device is never offered on a socket — the
    // conservative zero default.
    ASSERT_TRUE(!pci_card_fits_socket(&socket, &g_builtin_kind));
    // A builtin slot is not user-configurable at all.
    ASSERT_TRUE(!pci_card_fits_socket(&builtin, &g_socket_kind));
    ASSERT_TRUE(!pci_card_fits_socket(NULL, &g_socket_kind));
    ASSERT_TRUE(!pci_card_fits_socket(&socket, NULL));
}

TEST(test_slot_plan) {
    static const pci_slot_decl_t slots[] = {
        {.slot = 1, .kind = PCI_SLOT_SOCKET, .label = "A1", .bus = 0, .device = 13, .int_line = 23},
        {.slot = 2, .kind = PCI_SLOT_SOCKET, .label = "B1", .bus = 0, .device = 14, .int_line = 24},
        {.slot = 3, .kind = PCI_SLOT_SOCKET, .label = "C1", .bus = 0, .device = 15, .int_line = 25},
        {0},
    };
    machine_slots_t o;
    machine_slots_init(&o);
    pci_slot_plan_t plan[8];

    // A socket ships empty unless the boot document names a card for it, so
    // nothing is seated and the declarations are still visible.
    int n = pci_plan_slots(slots, &o, plan, 8);
    ASSERT_EQ_INT(n, 3);
    for (int i = 0; i < n; i++)
        ASSERT_TRUE(plan[i].kind == NULL);
    ASSERT_TRUE(pci_slot_decl_find(slots, 2)->int_line == 24);
    ASSERT_TRUE(pci_slot_decl_find(slots, 9) == NULL);
}

// The plan seats what the boot document's entries say, slot by slot: a named
// card, an emptied socket, and a socket the document says nothing about (its
// declared default) -- and each card gets its own slot's entry.
TEST(test_slot_plan_seats_the_documents_entries) {
    static const pci_slot_decl_t slots[] = {
        {.slot = 1, .kind = PCI_SLOT_SOCKET, .label = "A1", .bus = 0, .device = 13, .default_card = "mach64_gx"},
        {.slot = 2, .kind = PCI_SLOT_SOCKET, .label = "B1", .bus = 0, .device = 14, .default_card = "mach64_gx"},
        {.slot = 3, .kind = PCI_SLOT_SOCKET, .label = "C1", .bus = 0, .device = 15},
        {0},
    };
    machine_slots_t o;
    machine_slots_init(&o);
    o.n_slots = 2;
    o.slots[0] = (slot_opts_t){.slot = 2, .empty = true};
    o.slots[1] = (slot_opts_t){.slot = 3, .card = "mach64_gx", .n_options = 1, .options = {{"vram", "4m"}}};
    pci_slot_plan_t plan[8];

    stub_prom_offered = true;
    int n = pci_plan_slots(slots, &o, plan, 8);
    stub_prom_offered = false;
    ASSERT_TRUE(plan_row(plan, n, 1)->kind == &mach64_gx_kind); // the default, no options
    ASSERT_TRUE(slot_opts_option(&plan_row(plan, n, 1)->seat, "vram") == NULL);
    ASSERT_TRUE(!plan_row(plan, n, 1)->entry.slot); // the description says nothing of it
    ASSERT_TRUE(plan_row(plan, n, 2)->kind == NULL); // emptied despite its default
    ASSERT_TRUE(plan_row(plan, n, 2)->entry.empty);
    const pci_slot_plan_t *p3 = plan_row(plan, n, 3); // the document's card and option
    ASSERT_TRUE(p3->kind == &mach64_gx_kind);
    ASSERT_TRUE(strcmp(slot_opts_option(&p3->seat, "vram"), "4m") == 0);
    ASSERT_EQ_INT(p3->entry.slot, 3);

    // The plan asks no host: a default card whose PROM nobody offers is
    // still the plan's (the resolver, machine_slots_resolve, empties such a
    // socket in the description before the build).
    n = pci_plan_slots(slots, &o, plan, 8);
    ASSERT_TRUE(plan_row(plan, n, 1)->kind == &mach64_gx_kind);
}

// The monitor reaches a card one way, its slot entry's `monitor`: the shared
// check refuses one the kind's rows do not list, and a valid one -- or the
// kind's first row, for an entry that names none -- is what the card is
// built with, its sense code beside it.
TEST(test_monitor_is_checked_and_drives_the_sense) {
    static const pci_slot_decl_t slots[] = {
        {.slot = 1, .kind = PCI_SLOT_SOCKET, .label = "A1", .bus = 0, .device = 13},
        {.slot = 2, .kind = PCI_SLOT_SOCKET, .label = "B1", .bus = 0, .device = 14},
        {0},
    };
    char why[256] = "";
    slot_opts_t e = {.slot = 1, .card = "mach64_gx", .monitor = "multiscan_17"};
    ASSERT_TRUE(!pci_slot_entry_check(slots, "test", &e, false, why, sizeof why));
    ASSERT_TRUE(strcmp(why, "monitor 'multiscan_17' is not one slot 1's card 'mach64_gx' drives") == 0);
    // A card without monitor rows takes none at all.
    e = (slot_opts_t){.slot = 1, .card = "sym53c825", .monitor = "13in_rgb"};
    ASSERT_TRUE(!pci_slot_entry_check(slots, "test", &e, false, why, sizeof why));
    e = (slot_opts_t){.slot = 1, .card = "mach64_gx", .monitor = "21in_rgb"};
    ASSERT_TRUE(pci_slot_entry_check(slots, "test", &e, false, why, sizeof why));
    e = (slot_opts_t){.slot = 1, .card = "mach64_gx", .monitor = "none"};
    ASSERT_TRUE(pci_slot_entry_check(slots, "test", &e, false, why, sizeof why));

    // Planned: slot 1 with the 21" plugged in (its row's sense, 0), slot 2
    // naming no monitor (the first row, sense 6).
    machine_slots_t o;
    machine_slots_init(&o);
    o.n_slots = 2;
    o.slots[0] = (slot_opts_t){.slot = 1, .card = "mach64_gx"};
    card_entry_set_monitor(&o.slots[0], card_monitor_row(stub_mach64_monitors, "21in_rgb"));
    o.slots[1] = (slot_opts_t){.slot = 2, .card = "mach64_gx"};
    pci_slot_plan_t plan[8];
    stub_prom_offered = true;
    int n = pci_plan_slots(slots, &o, plan, 8);
    stub_prom_offered = false;
    ASSERT_TRUE(strcmp(plan_row(plan, n, 1)->seat.monitor, "21in_rgb") == 0);
    ASSERT_EQ_INT(plan_row(plan, n, 1)->seat.sense, 0);
    ASSERT_TRUE(strcmp(plan_row(plan, n, 2)->seat.monitor, "13in_rgb") == 0);
    ASSERT_EQ_INT(plan_row(plan, n, 2)->seat.sense, 6);
}

// A card that raises its slot interrupt while it is built (a power-on
// pending interrupt, say): through `init` the device is whole -- its slot
// known -- while it is built.
static int g_init_calls;
static size_t g_init_priv_bytes; // how much zeroed priv the hook was handed
static int irq_at_build_init(pci_device_t *dev, config_t *cfg, const rom_image_t *rom, const slot_opts_t *opts) {
    (void)cfg, (void)rom, (void)opts;
    g_init_calls++;
    uint8_t *p = (uint8_t *)dev->priv;
    g_init_priv_bytes = 0;
    while (p && g_init_priv_bytes < 64 && p[g_init_priv_bytes] == 0)
        g_init_priv_bytes++;
    pci_assert_irq(dev);
    return 0;
}
static const pci_card_kind_t g_init_kind = {.id = "init_card",
                                            .attach = PCI_ATTACH_PCI,
                                            .ops = &test_ops,
                                            .decl = &test_decl,
                                            .priv_size = 64,
                                            .init = irq_at_build_init};
static const pci_card_kind_t g_failing_init_kind = {.id = "failing_card", .attach = PCI_ATTACH_PCI};

static int fail_init(pci_device_t *dev, config_t *cfg, const rom_image_t *rom, const slot_opts_t *opts) {
    (void)dev, (void)cfg, (void)rom, (void)opts;
    return -1;
}

TEST(test_init_hook_builds_a_whole_device) {
    config_t *cfg = test_cfg();
    pci_bus_t *bus = pci_bus_create(cfg, "test", 0);
    slot_opts_t opts = {.slot = 3};

    g_slot_irqs = 0;
    g_init_calls = 0;
    pci_device_t *dev = pci_card_construct(&g_init_kind, bus, 3, cfg, NULL, 0, &opts);
    ASSERT_TRUE(dev != NULL);
    ASSERT_EQ_INT(g_init_calls, 1);
    ASSERT_TRUE(dev->ops == &test_ops && dev->decl == &test_decl);
    ASSERT_TRUE(dev->priv_owned && g_init_priv_bytes == 64); // zeroed, sized by the kind
    ASSERT_EQ_INT(g_slot_irqs, 1); // raised while it was built...
    ASSERT_EQ_INT(g_last_irq_slot, 3); // ...for its own slot
    pci_device_free(dev, cfg);

    // A failing hook leaves nothing behind (ASan's leak check is the judge).
    pci_card_kind_t failing = g_failing_init_kind;
    failing.ops = &test_ops;
    failing.decl = &test_decl;
    failing.priv_size = 32;
    failing.init = fail_init;
    // ...and the ROM it was handed goes with it.
    ASSERT_TRUE(pci_card_construct(&failing, bus, 3, cfg, malloc(16), 16, &opts) == NULL);
    pci_bus_delete(bus);
}

// The generic option check: an advertised value needs no card code, a key or
// value the kind does not advertise is the card's accepts_option to answer,
// and a variant answers with its base card's options.
TEST(test_option_check_is_data_driven) {
    ASSERT_TRUE(pci_card_accepts_option(&voodoo2_kind, "raster", "webgpu")); // advertised
    ASSERT_TRUE(pci_card_accepts_option(&voodoo2_kind, "memory", "8m")); // accepts_option
    ASSERT_TRUE(!pci_card_accepts_option(&voodoo2_kind, "raster", "bogus"));
    ASSERT_TRUE(!pci_card_accepts_option(&voodoo2_kind, "vram", "4m"));
    ASSERT_TRUE(pci_card_accepts_option(&voodoo2_webgpu_kind, "raster", "thread")); // the base's
    ASSERT_TRUE(pci_card_accepts_option(&voodoo2_webgpu_kind, "memory", "8m"));
    ASSERT_TRUE(!pci_card_accepts_option(NULL, "raster", "thread"));
    ASSERT_TRUE(pci_card_base(&voodoo2_webgpu_kind) == &voodoo2_kind);
    ASSERT_TRUE(pci_card_base(&voodoo2_kind) == &voodoo2_kind);

    // The payload of the named value, else the default's; the fallback only
    // for a key with no payload row.
    slot_opts_t e = {.slot = 1, .n_options = 1, .options = {{"raster", "webgpu"}}};
    slot_opts_t none = {.slot = 1};
    ASSERT_EQ_INT(pci_card_option_payload(v2_stub_options, &e, "raster", 99), 2);
    ASSERT_EQ_INT(pci_card_option_payload(v2_stub_options, &none, "raster", 99), 1);
    ASSERT_EQ_INT(pci_card_option_payload(v2_stub_options, &e, "memory", 99), 99);
}

// A variant kind is built by its base card with its defaults merged in --
// unless the slot's entry names the option itself -- and the slot keeps the
// variant's identity.
TEST(test_variant_builds_the_base_with_its_defaults) {
    static const pci_slot_decl_t slots[] = {
        {.slot = 1, .kind = PCI_SLOT_SOCKET, .label = "A1", .bus = 0, .device = 13},
        {.slot = 2, .kind = PCI_SLOT_SOCKET, .label = "B1", .bus = 0, .device = 14},
        {.slot = 3, .kind = PCI_SLOT_SOCKET, .label = "C1", .bus = 0, .device = 15},
        {0},
    };
    machine_slots_t o;
    machine_slots_init(&o);
    o.n_slots = 3;
    o.slots[0] = (slot_opts_t){.slot = 1, .card = "voodoo2_webgpu"};
    o.slots[1] = (slot_opts_t){.slot = 2, .card = "voodoo2_webgpu", .n_options = 1, .options = {{"raster", "thread"}}};
    o.slots[2] = (slot_opts_t){.slot = 3, .card = "voodoo2"};
    pci_slot_plan_t plan[8];
    int n = pci_plan_slots(slots, &o, plan, 8);
    const char *r1 = slot_opts_option(&plan_row(plan, n, 1)->seat, "raster");
    const char *r2 = slot_opts_option(&plan_row(plan, n, 2)->seat, "raster");
    ASSERT_TRUE(r1 && strcmp(r1, "webgpu") == 0); // the variant's default
    ASSERT_TRUE(r2 && strcmp(r2, "thread") == 0); // the document's choice stands
    ASSERT_TRUE(slot_opts_option(&plan_row(plan, n, 3)->seat, "raster") == NULL); // the base card: nothing merged
    ASSERT_TRUE(plan_row(plan, n, 1)->kind == &voodoo2_webgpu_kind);
    ASSERT_TRUE(plan_row(plan, n, 3)->kind == &voodoo2_kind);
    ASSERT_EQ_INT(plan_row(plan, n, 1)->entry.n_options, 0); // the description is the document's entry
    ASSERT_EQ_INT(o.slots[0].n_options, 0); // and the document is not rewritten
}

// pci_bus_is_populated is the whole question behind "which bridge decodes
// $90000000 on a 9500" (tnt_bandit_claim_memory): the two claimants never
// coexist on real hardware, so the model breaks the tie on whether the bus
// that would otherwise want it actually seated anything.
TEST(test_bus_population) {
    config_t *cfg = test_cfg();
    pci_bus_t *empty = pci_bus_create(cfg, "empty", 0);
    pci_bus_t *seated = pci_bus_create(cfg, "seated", 1);
    device_reset();

    ASSERT_TRUE(!pci_bus_is_populated(empty));
    ASSERT_TRUE(!pci_bus_is_populated(seated));
    pci_bus_add_device(seated, &g_dev, 13);
    ASSERT_TRUE(pci_bus_is_populated(seated));
    // A device on one bus must not make its sibling look populated — the
    // decision is per-bus, and getting that wrong would hand the window to
    // both bridges at once.
    ASSERT_TRUE(!pci_bus_is_populated(empty));
    // A NULL bus is "not populated" rather than a crash: a family asks this
    // about a bus its board may not have created at all.
    ASSERT_TRUE(!pci_bus_is_populated(NULL));
    pci_bus_delete(empty);
    pci_bus_delete(seated);
}

// The capabilities pointer ($34) answers from the declaration; a device with
// none reads zero there.  The ATI Rage 128 is the first card to declare one:
// its FCode reads the pointer with config-b@ before anything else, and its
// status register powers up with CAP_LIST set ($02B0).
TEST(test_capability_pointer) {
    device_reset();
    ASSERT_TRUE(pci_cfg_read(&g_dev, PCI_CFG_CAP_POINTER) == 0u);

    static const pci_config_decl_t with_caps = {
        .vendor_id = 0x1002u,
        .device_id = 0x5245u,
        .class_code = 0x030000u,
        .status_reset = 0x02B0u, // CAP_LIST | 66 MHz | fast back-to-back | DEVSEL medium
        .cap_ptr = 0x50u,
        .bar = {[0] = {.size = 0x1000u, .kind = PCI_BAR_MEM}},
    };
    pci_device_t d = {.decl = &with_caps};
    pci_cfg_reset(&d);
    ASSERT_TRUE(pci_cfg_read(&d, PCI_CFG_CAP_POINTER) == 0x50u);
    ASSERT_TRUE((pci_cfg_read(&d, PCI_CFG_COMMAND) >> 16) & PCI_STATUS_CAP_LIST);
    // Read-only: a write to $34 changes nothing.
    cfg_write_dword(&d, PCI_CFG_CAP_POINTER, 0xFFFFFFFFu);
    ASSERT_TRUE(pci_cfg_read(&d, PCI_CFG_CAP_POINTER) == 0x50u);
}

// The ATI Rage 128 GL's geometry, the largest BAR the core has sized: a 64 MB
// prefetchable BAR0 (two 32 MB linear apertures), a 256-byte I/O BAR1 the
// FCode never publishes, a 16 KB BAR2 (two 8 KB register apertures) and a
// 128 KB expansion ROM.  The sizing probe, the forced alignment of an
// assignment, and the decode at the far end of the 64 MB are what is new.
TEST(test_large_prefetchable_bar) {
    static const pci_config_decl_t rage128_geometry = {
        .vendor_id = 0x1002u,
        .device_id = 0x5245u,
        .class_code = 0x030000u,
        .interrupt_pin = 1,
        .command_writable = PCI_CMD_IO_SPACE | PCI_CMD_MEM_SPACE | PCI_CMD_MASTER,
        .bar =
            {
                  [0] = {.size = 0x4000000u, .kind = PCI_BAR_MEM_PREFETCH},
                  [1] = {.size = 0x100u, .kind = PCI_BAR_IO},
                  [2] = {.size = 0x4000u, .kind = PCI_BAR_MEM},
                  },
        .rom_size = 0x20000u,
    };
    config_t *cfg = test_cfg();
    pci_bus_t *bus = pci_bus_create(cfg, "test", 0);
    device_reset();
    g_dev.decl = &rage128_geometry;
    pci_cfg_reset(&g_dev);
    pci_bus_add_device(bus, &g_dev, 13);
    // Bandit 1's memory window: 256 MB at $80000000.
    pci_bus_add_window(bus, PCI_SPACE_MEM, 0x80000000u, 0x10000000u, 0x80000000u, 0xFFFFFFFFu, "mem");

    // The probe Open Firmware runs: all-ones in, the size mask out.
    cfg_write_dword(&g_dev, PCI_CFG_BAR0, 0xFFFFFFFFu);
    ASSERT_TRUE(pci_cfg_read(&g_dev, PCI_CFG_BAR0) == 0xFC000008u);
    cfg_write_dword(&g_dev, PCI_CFG_BAR0 + 4, 0xFFFFFFFFu);
    ASSERT_TRUE(pci_cfg_read(&g_dev, PCI_CFG_BAR0 + 4) == 0xFFFFFF01u);
    cfg_write_dword(&g_dev, PCI_CFG_BAR0 + 8, 0xFFFFFFFFu);
    ASSERT_TRUE(pci_cfg_read(&g_dev, PCI_CFG_BAR0 + 8) == 0xFFFFC000u);
    cfg_write_dword(&g_dev, PCI_CFG_ROM_BAR, 0xFFFFFFFFu);
    ASSERT_TRUE(pci_cfg_read(&g_dev, PCI_CFG_ROM_BAR) == (0xFFFE0000u | PCI_ROM_BAR_ENABLE));

    // An assignment is forced onto a 64 MB boundary; the prefetchable bit
    // stays in the read-back.
    cfg_write_dword(&g_dev, PCI_CFG_BAR0, 0x86000000u);
    ASSERT_TRUE(pci_cfg_read(&g_dev, PCI_CFG_BAR0) == 0x84000008u);
    ASSERT_EQ_INT((int)pci_cfg_bar_base(&g_dev, 0), (int)0x84000000u);

    // Place it where OF would (64 MB-aligned, clear of BAR2 and the ROM),
    // enable memory decode, and reach both ends of the aperture.
    cfg_write_dword(&g_dev, PCI_CFG_BAR0, 0x84000000u);
    cfg_write_dword(&g_dev, PCI_CFG_BAR0 + 8, 0x80800000u);
    cfg_write_dword(&g_dev, PCI_CFG_COMMAND, PCI_CMD_MEM_SPACE);
    const memory_interface_t *mem_if = pci_bus_window_iface(bus, 0);
    void *mem_ctx = pci_bus_window_ctx(bus, 0);
    mem_if->read_uint32(mem_ctx, 0x04000000u);
    ASSERT_EQ_INT((int)g_regs.last_offset, 0);
    mem_if->read_uint32(mem_ctx, 0x07FFFFFCu);
    ASSERT_EQ_INT((int)g_regs.last_offset, 0x3FFFFFC);
    // One past the end is nobody's.
    g_bus_errors = 0;
    mem_if->read_uint32(mem_ctx, 0x08000000u);
    ASSERT_EQ_INT(g_bus_errors, 1);
    // BAR2 decodes independently, into its own backing.
    mem_if->read_uint32(mem_ctx, 0x00803FFCu);
    ASSERT_EQ_INT((int)g_io.last_offset, 0x3FFC);

    pci_bus_delete(bus);
}

// Bus mastering (pci_dma_read/write): the gate, the RAM fast path, the slow
// path for everything else, and the bridge's lane reversal on the way to
// host memory.
TEST(test_bus_master_dma) {
    config_t *cfg = test_cfg();
    cfg->memory_map = (memory_map_t *)g_dma_ram; // only ever handed back to the stub
    pci_bus_t *bus = pci_bus_create(cfg, "test", 0);
    device_reset();
    for (uint32_t i = 0; i < DMA_RAM_SIZE; i++)
        g_dma_ram[i] = (uint8_t)i;
    g_slow_reads = g_slow_writes = 0;
    uint8_t buf[16];

    // Not seated: nothing moves, and the read floats to all-ones.
    memset(buf, 0, sizeof(buf));
    ASSERT_EQ_INT((int)pci_dma_read(&g_dev, 0x100u, buf, 4), 0);
    ASSERT_TRUE(buf[0] == 0xFFu && buf[3] == 0xFFu);

    // Seated, but BUS_MASTER_EN clear: still refused, in both directions.
    pci_bus_add_device(bus, &g_dev, 13);
    memset(buf, 0, sizeof(buf));
    ASSERT_EQ_INT((int)pci_dma_read(&g_dev, 0x100u, buf, 4), 0);
    ASSERT_TRUE(buf[0] == 0xFFu);
    buf[0] = 0x5A;
    ASSERT_EQ_INT((int)pci_dma_write(&g_dev, 0x100u, buf, 1), 0);
    ASSERT_TRUE(g_dma_ram[0x100] == 0x00u);
    ASSERT_EQ_INT(g_slow_reads + g_slow_writes, 0);

    // Enabled: RAM moves through the backing store, untouched by the slow path.
    cfg_write_dword(&g_dev, PCI_CFG_COMMAND, PCI_CMD_MASTER);
    ASSERT_EQ_INT((int)pci_dma_read(&g_dev, 0x123u, buf, 5), 5);
    ASSERT_TRUE(buf[0] == 0x23u && buf[4] == 0x27u);
    const uint8_t pattern[4] = {0xDE, 0xAD, 0xBE, 0xEF};
    ASSERT_EQ_INT((int)pci_dma_write(&g_dev, 0x200u, pattern, 4), 4);
    ASSERT_TRUE(g_dma_ram[0x200] == 0xDEu && g_dma_ram[0x203] == 0xEFu);
    ASSERT_EQ_INT(g_slow_reads + g_slow_writes, 0);
    // ...and reports the write, so code cached from those bytes is dropped.
    ASSERT_EQ_INT((int)g_written_at, 0x200);
    ASSERT_EQ_INT((int)g_written_len, 4);

    // Outside RAM (a device, unmapped space): the slow path, byte by byte.
    ASSERT_EQ_INT((int)pci_dma_read(&g_dev, 0xF3000010u, buf, 4), 4);
    ASSERT_EQ_INT(g_slow_reads, 4);
    ASSERT_TRUE(buf[0] == (0x10u ^ 0xA5u) && buf[3] == (0x13u ^ 0xA5u));
    ASSERT_EQ_INT((int)pci_dma_write(&g_dev, 0xF3000020u, pattern, 2), 2);
    ASSERT_EQ_INT(g_slow_writes, 2);
    ASSERT_TRUE(g_slow_last_addr == 0xF3000021u && g_slow_last_value == 0xADu);

    // A range that straddles the end of RAM is not RAM: the slow path takes
    // all of it rather than splitting.
    g_slow_reads = 0;
    ASSERT_EQ_INT((int)pci_dma_read(&g_dev, DMA_RAM_SIZE - 2u, buf, 4), 4);
    ASSERT_EQ_INT(g_slow_reads, 4);

    // Lane reversal: PCI byte n of the transfer is host byte n^7.
    set_lanes(bus, true);
    ASSERT_EQ_INT((int)pci_dma_read(&g_dev, 0x300u, buf, 8), 8);
    ASSERT_TRUE(buf[0] == 0x07u && buf[7] == 0x00u);
    ASSERT_EQ_INT((int)pci_dma_write(&g_dev, 0x400u, pattern, 4), 4);
    ASSERT_TRUE(g_dma_ram[0x407] == 0xDEu && g_dma_ram[0x404] == 0xEFu);
    ASSERT_EQ_INT((int)g_written_at, 0x400); // the whole doubleword the bytes land in
    ASSERT_EQ_INT((int)g_written_len, 8);
    g_slow_writes = 0;
    ASSERT_EQ_INT((int)pci_dma_write(&g_dev, 0xF3000000u, pattern, 1), 1);
    ASSERT_TRUE(g_slow_last_addr == 0xF3000007u);
    set_lanes(bus, false);

    // Clearing BUS_MASTER_EN again stops it.
    cfg_write_dword(&g_dev, PCI_CFG_COMMAND, 0);
    ASSERT_EQ_INT((int)pci_dma_read(&g_dev, 0x123u, buf, 1), 0);

    cfg->memory_map = NULL;
    pci_bus_delete(bus);
}

int main(void) {
    RUN(test_header_assembly);
    RUN(test_command_masking);
    RUN(test_bar_sizing);
    RUN(test_rom_bar);
    RUN(test_decode_follows_the_header);
    RUN(test_absent_devices_read_all_ones);
    RUN(test_window_dispatch_and_faults);
    RUN(test_window_lane_reversal);
    RUN(test_host_backed_bar_pages);
    RUN(test_fixed_region_sparse_decode);
    RUN(test_fixed_region_contiguous);
    RUN(test_slot_interrupts);
    RUN(test_card_fits_socket);
    RUN(test_slot_plan);
    RUN(test_slot_plan_seats_the_documents_entries);
    RUN(test_bus_population);
    RUN(test_capability_pointer);
    RUN(test_large_prefetchable_bar);
    RUN(test_bus_master_dma);
    RUN(test_option_check_is_data_driven);
    RUN(test_init_hook_builds_a_whole_device);
    RUN(test_variant_builds_the_base_with_its_defaults);
    RUN(test_monitor_is_checked_and_drives_the_sense);
    fprintf(stderr, "pci: all tests passed\n");
    return 0;
}

// pci.c claims its windows and flushes resolved device pages (memory.h,
// mem_dev_desc_t); this suite links pci.c without memory.c.
static decode_claim_t g_claim; // the last window claim registered
void memory_claim(memory_map_t *mem, const decode_claim_t *claim) {
    (void)mem;
    g_claim = *claim;
}
void memory_dev_entries_flush(void) {}
uint64_t scheduler_cpu_cycles(struct scheduler *s) {
    (void)s;
    return 0;
}
static int g_redecodes; // memory_decode_changed calls
void memory_decode_changed(memory_map_t *mem, uint32_t base, uint32_t size) {
    (void)mem;
    (void)base;
    (void)size;
    g_redecodes++;
}
