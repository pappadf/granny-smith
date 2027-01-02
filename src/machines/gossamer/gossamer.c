// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// gossamer.c
// The Gossamer family (the beige Power Macintosh G3).  See
// gossamer.h for the platform.
//
// Memory model (Grackle address map B, MPC106UM Table 3-4; Apple, "Power
// Macintosh G3 Computers" Developer Note, 1998):
//   $00000000-RAM top   SDRAM, decoded by Grackle's bank registers once
//                       the boot program has programmed them from the
//                       DIMMs' SPD bytes (grackle.c); before that the
//                       range reads all-ones
//   $80000000-$FCFFFFFF PCI memory, 1:1 — Heathrow's BAR0 at $F3000000,
//                       the on-board ATI and slot cards wherever Open
//                       Firmware assigns them
//   $FD000000-$FDFFFFFF PCI memory 0-16 MB
//   $FE000000-$FE7FFFFF PCI I/O 0-8 MB
//   $FEC00000/$FEE00000 Grackle CONFIG_ADDR / CONFIG_DATA
//   $FEF00000           PCI interrupt acknowledge (nothing answers)
//   $FF000000-$FF7FFFFF ROM bank 1: the board register at +4
//   $FF800000-$FFFFFFFF ROM bank 0: the 4 MB image, aliased through 8 MB
//                       (the 750 fetches its reset vector at $FFF00100)

#include "gossamer.h"
#include "common.h"
#include "config_seed.h"

#include "cuda.h" // the shared behavioral Cuda model (core/peripherals/)
#include "davbus.h"
#include "dbdma.h"

#include "adb.h"
#include "appletalk.h"
#include "bmac.h"
#include "card_slots.h"
#include "checkpoint.h"
#include "chip_classes.h"
#include "debug.h"
#include "floppy.h"
#include "image.h"
#include "image_apm.h"
#include "log.h"
#include "machine_build.h"
#include "machine_irq.h"
#include "media.h"
#include "memory.h"
#include "of_nvram.h"
#include "pci.h"
#include "ppc.h"
#include "ppc_build.h"
#include "rom.h"
#include "rtc.h"
#include "scc.h"
#include "scheduler.h"
#include "scsi.h"
#include "scsi_mesh.h"
#include "slot_tables.h"
#include "sound_surface.h"
#include "source.h"
#include "swim3.h"
#include "swim3_dbdma.h"
#include "via.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_CLASS(gossamer_board);

// ============================================================
// The board (machine_build.h)
// ============================================================
// machine.board: the board-register page at $FF000000 and the ROM windows,
// with Grackle (and behind it Heathrow and the PCI slots) as its children.

// ROM bank 1: the board-identification latch answers the halfword at +4
// (the boot program reads it with lhz, Darwin as the high half of a word
// at +4, the nvramrc with `4+ w@`); the rest of the 8 MB is an absent ROM
// and reads all-ones.
// The board ID as read: the profile's straps, with bits 13-8 -- the three
// PCI slots' PRSNT2#/PRSNT1# pairs (A1 at 9-8, B1 at 11-10, C1 at 13-12; 1 =
// not pulled) -- taken from the live slot population.  An occupied slot
// pulls its PRSNT1# low (the 25 W pattern; no per-card power class is
// modelled), an empty one leaves both high.
static uint16_t board_id(const gos_board_t *b) {
    uint16_t id = (uint16_t)(b->desc->board_id | 0x3F00u);
    for (int slot = 1; slot <= 3; slot++)
        if (pci_slot_device(b->cfg, slot))
            id &= (uint16_t) ~(1u << (8 + 2 * (slot - 1)));
    return id;
}

static uint8_t board_read8(void *ctx, uint32_t o) {
    uint16_t id = board_id(ctx);
    if (o == 4)
        return (uint8_t)(id >> 8);
    if (o == 5)
        return (uint8_t)id;
    return 0xFF;
}
static void board_write32(void *ctx, uint32_t o, uint32_t v) {
    (void)ctx;
    LOG(1, "write to ROM bank 1 +$%X = $%X dropped (FLASH_WR_EN clear)", o, v);
}
static void board_write8(void *ctx, uint32_t o, uint8_t v) {
    board_write32(ctx, o, v);
}

// Its chip: Grackle, with Heathrow and the slots behind it.
static void gos_board_children(const void *params, struct object_emit *e) {
    object_emit_with(e, "grackle", &gos_grackle_class, gos_grackle_class.build, sizeof(machine_build_params_t), params);
}

// The ROM windows (the 4 MB image in both banks' top halves -- bank 0 the
// boot ROM, the image aliasing through its 8 MB) and the board-register page.
static void *gos_board_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    gos_board_t *b = calloc(1, sizeof *b);
    if (!b)
        return NULL;
    b->desc = gos_board(cfg);
    b->cfg = cfg;
    b->grackle = machine_built_child(cfg, self, "grackle");
    b->hr = machine_built_child(cfg, machine_built_node(cfg, self, "grackle"), "heathrow");
    uint8_t *rom = ram_native_pointer(cfg->memory_map, memory_ram_size(cfg->memory_map));
    uint32_t rom_size = cfg->machine->rom_size;
    memory_claim_host(cfg->memory_map, GOS_ROM_BASE, rom_size, rom, rom_size, false, 1, "ROM");
    memory_claim_host(cfg->memory_map, GOS_ROM_BANK0, rom_size, rom, rom_size, false, 1, "ROM alias");
    b->board_if =
        (memory_interface_t){.read_uint8 = board_read8, .write_uint8 = board_write8, .write_uint32 = board_write32};
    memory_map_add(cfg->memory_map, GOS_BOARD_BASE, GOS_BOARD_SIZE, "board register", &b->board_if, b);
    return b;
}

OBJECT_DESTROY_WITH(gos_board_destroy, void, free)

static const object_build_ops_t gos_board_build = {
    .children = gos_board_children, .construct = gos_board_construct, .destroy = gos_board_destroy};
// The board's share of its /RESET net: the chipset's registers to power-on
// (NVRAM and the DIMM inventory survive) -- Grackle, Heathrow and its cells
// (the sound, the floppy controller, the ATA cells, the BMAC) and PCI RST#
// for Grackle's and Heathrow's own headers -- then Heathrow's interrupt
// output from the reset sources.  The DBDMA engine, the MESH, the SCC and
// the other devices on the net are reset by their own classes.
static void gos_board_reset(void *self) {
    gos_board_t *b = self;
    gos_heathrow_t *hr = b->hr;
    gos_grackle_reset(b->grackle);
    gos_heathrow_reset(hr);
    davbus_reset(&hr->mio.snd->host);
    swim3_reset(&hr->mio.fdc->chip);
    gos_ata_reset(hr->ata);
    bmac_reset(hr->bmac);
    pci_bus_reset(b->grackle->bus);
    gos_recompute_irq(hr);
}

static const object_life_t gos_board_life = {.reset = gos_board_reset};

static const class_desc_t gos_board_class = {
    .life = &gos_board_life,
    .name = "gossamer_board",
    .doc = "The Gossamer board: the $FF000000 board register page",
};

gos_board_t *gos_board_of(config_t *cfg) {
    return machine_built_child(cfg, machine_object(), "board");
}

// ============================================================
// The family
// ============================================================

// CPI 1: the 750 at 1 instruction per clock.
#define GOS_CPI 1

// The ESCC (PCLK 15.6672 MHz, RTxC 3.6864 MHz), the AppleTalk connection on
// its LocalTalk channel, and VIA1; both interrupts are Heathrow sources.
static const ppc_lowspeed_opts_t gos_lowspeed = {
    .scc_irq = macio_scc_irq,
    .scc_rtxc_hz = 3686400,
    .via1_irq = macio_via1_irq,
};

// The core's straps: the 750's PVR and PLL, the time base at a quarter of
// the bus clock, and the Cuda's firmware.
static void gos_core_opts(const machine_build_params_t *p, ppc_core_opts_t *o) {
    const gossamer_board_desc_t *board = (const gossamer_board_desc_t *)p->profile->board;
    *o = (ppc_core_opts_t){
        .cpi = GOS_CPI,
        .tb_hz = board->bus_hz / 4u,
        .set_identity = true,
        .pvr = board->pvr,
        .hid1 = board->hid1,
        .cuda_fw240 = true,
    };
}
// The board with its chips, and the SCSI bus a card in a socket brings.
static void gos_emit_board(struct object_emit *e, const machine_build_params_t *p) {
    object_emit_with(e, "board", &gos_board_class, &gos_board_build, sizeof(machine_build_params_t), p);
}
// The I2C bus moved under the Cuda whose bus it is.
static void gos_place(config_t *cfg, struct object *machine, struct object *io) {
    ppc_core_t core;
    ppc_core_cells(cfg, machine, &core);
    machine_node_move(machine_built_node(cfg, io, "i2c"), cuda_object(core.cuda), NULL);
}
// The I2C bus on Cuda.
static void gos_connect(config_t *cfg, const ppc_core_t *core, void *io) {
    (void)cfg;
    static const cuda_i2c_ops_t i2c = {.read = gos_i2c_read, .write = gos_i2c_write};
    cuda_connect_i2c(core->cuda, &i2c, ((gos_heathrow_t *)io)->i2c);
}
static void gos_take_core(void *hr, const ppc_core_t *core, const char *model) {
    gos_heathrow_take_core(hr, core, model);
}
// A PCI slot's INTA line: the Heathrow source its slot entry names.
static void gos_set_source_io(void *hr, int n, bool level) {
    gos_set_source(hr, n, level);
}
// The frame tick's Gossamer share: the PCI cards' VBL.
static void gos_tick(config_t *cfg) {
    pci_tick_vbl(cfg);
}

// The family: the beige G3 desktop and minitower build with it (ppc_build.h).
// The core's low-speed cells and Cuda end up under Heathrow.
const ppc_family_t gossamer_family = {
    .ops = PPC_FAMILY_OPS,
    .io_chip = "board.grackle.heathrow",
    .lowspeed = &gos_lowspeed,
    .core_opts = gos_core_opts,
    .emit_board = gos_emit_board,
    .place = gos_place,
    .connect = gos_connect,
    .take_core = gos_take_core,
    .set_source = gos_set_source_io,
    .tick = gos_tick,
};

// The board's storage: the MESH SCSI bus (the internal 50-pin cable and the
// external DB-25 on one bus, with no named bay) and Heathrow's two ATA
// buses.  A stock machine has its hard disk and CD-ROM drive on ATA; the
// default configuration still puts them on SCSI (no ATAPI drive identity is
// declared for the profile yet).  An ATA bus takes hard disks and ATAPI
// CD-ROM drives, and every bus can hold the startup device: the ROM's ATA
// Manager boots an installed ATA disk, and the Mac OS X 10.0 install CD boots
// and installs from the secondary bus's master (Open Firmware's
// ide@21000/@0).  Mac OS X starts from ATA only: Open Firmware's SCSI driver
// cannot read a disk here.
// The two ATA buses' paths, for the storage table and the bus lookup.
#define GOS_ATA0_PATH "machine.board.grackle.heathrow.ata.channel[0]"
#define GOS_ATA1_PATH "machine.board.grackle.heathrow.ata.channel[1]"

const storage_bus_decl_t gossamer_storage[] = {
    {.path = "machine.board.grackle.heathrow.scsi.bus",
     .label = "SCSI",
     .detail = "MESH",
     .kind = STORAGE_KIND_SCSI,
     .units = MAC_SCSI_UNITS,
     .reserved = MAC_SCSI_RESERVED,
     .external_connector = true,
     .accepts = STORAGE_DEV_HD | STORAGE_DEV_CD,
     .startup_ok = true},
    {.path = GOS_ATA0_PATH,
     .label = "Primary ATA bus",
     .kind = STORAGE_KIND_ATA,
     .units = 0x3u,
     .accepts = STORAGE_DEV_HD | STORAGE_DEV_CD,
     .startup_ok = true,
     .mac_os_x_ok = true},
    {.path = GOS_ATA1_PATH,
     .label = "Secondary ATA bus",
     .kind = STORAGE_KIND_ATA,
     .units = 0x3u,
     .accepts = STORAGE_DEV_HD | STORAGE_DEV_CD,
     .startup_ok = true,
     .mac_os_x_ok = true},
    {0},
};

// The SCSI path the install CD boots through: a hard disk at ID 0 and the
// CD-ROM drive at the era's ID 3.
const storage_device_decl_t gossamer_default_storage[] = {
    {.bus = 0, .unit = 0, .type = STORAGE_DEV_HD},
    {.bus = 0, .unit = 3, .type = STORAGE_DEV_CD},
    {0},
};

// The ATI Rage Pro on the board, the machine's built-in video.  Its monitors
// are the card kind's rows (mach64gx.c, the GX's): the 13" (Apple's 14" RGB
// sense), the 15", 17" and 20" multiple-scan displays and the 21".  The sense
// code decides the modes the ATI driver offers: Mac OS X 10.0 runs the 17" at
// 640 x 480 through 1024 x 768.  Or nothing at all ("none"): the FCode then
// reports nothing attached and Mac OS puts its desktop on a PCI display card.
const builtin_video_desc_t gossamer_builtin_video = {
    .detail = "ATI Rage Pro",
    .default_monitor = "13in_rgb",
    .slot_monitors = true,
};

// The DIMM totals both G3 profiles offer.
const uint32_t gossamer_ram_options_kb[] = {32768,  65536,  98304,  131072, 163840, 196608, 229376,
                                            262144, 294912, 327680, 360448, 393216, 425984, 458752,
                                            524288, 557056, 589824, 655360, 786432, 0};

// The Whisper card's ID EEPROM (I2C $53): a length/marker byte, the
// AA 55 AA signature, the NUL-terminated name, the version the tree
// surfaces as `version 00000002` (read back from a real Rev C machine with
// `8c 0 0a6 read-iic` at an Open Firmware prompt).
const uint8_t gossamer_whisper_eeprom[16] = {0x0F, 0xAA, 0x55, 0xAA, 'W',  'h',  'i',  's',
                                             'p',  'e',  'r',  0x00, 0x00, 0x00, 0x00, 0x02};

// The PCI topology: the three expansion sockets at devices $0D/$0E/$0F
// (the Grackle node's `slot-names 0000e000 "A1" "B1" "C1"`) with their
// strapped lines $17/$18/$19 (the ROM's device -> source pairs).  Grackle
// and Heathrow are the family's own devices, attached by grackle.c /
// heathrow.c, not slot entries.
const char *const gossamer_pci_bus_places[] = {[GOS_PCI_BUS] = "board.grackle"};

const pci_slot_decl_t gossamer_pci_slots[] = {
    {.slot = 1,
     .kind = PCI_SLOT_SOCKET,
     .label = "PCI slot A1",
     .detail = "A1",
     .fill_order = 1,
     .bus = GOS_PCI_BUS,
     .device = GOS_DEV_SLOT_A1,
     .int_line = GOS_INT_SLOT_A1},
    {.slot = 2,
     .kind = PCI_SLOT_SOCKET,
     .label = "PCI slot B1",
     .detail = "B1",
     .fill_order = 2,
     .bus = GOS_PCI_BUS,
     .device = GOS_DEV_SLOT_B1,
     .int_line = GOS_INT_SLOT_B1},
    {.slot = 3,
     .kind = PCI_SLOT_SOCKET,
     .label = "PCI slot C1",
     .detail = "C1",
     .fill_order = 3,
     .bus = GOS_PCI_BUS,
     .device = GOS_DEV_SLOT_C1,
     .int_line = GOS_INT_SLOT_C1},
    // The on-board ATI Rage Pro, "slot" F1 in the firmware's slot names: a
    // function soldered to Grackle, `grackle.display`.  Its display is the
    // screen when the configuration connects the monitor to it (the built-in
    // video's slot entry).
    {.slot = GOS_SLOT_ATI,
     .kind = PCI_SLOT_BUILTIN,
     .label = "Built-in video",
     .detail = "F1",
     .bus = GOS_PCI_BUS,
     .device = GOS_DEV_ATI,
     .int_line = GOS_INT_ATI,
     .builtin_card_id = "ati_rage_pro",
     .function = "display",
     .function_index = -1},
    {0},
};

// Apple's Mac OS X patch for this board's Open Firmware 2.4 (the Rev C
// ROM): the Gossamer script of Mac OS X's `bless` data (hdbootdata, version
// 1.2.1, 1-30-2001), which the stub System of a Mac OS X disk's HFS wrapper
// writes on the first start.  Unpatched, the firmware cannot load BootX:
// `mac-io` has no decode-unit (no path with a unit address resolves), the
// partition loader claims the low memory the firmware holds, and there is
// no `bootr` to pass the kernel its arguments.  The script's last line is
// the factory nvramrc's own fix, kept.  g3.md section 2.8 walks through it.
// With `boot-device /AAPL,ROM` its `bootr` hands straight to the ROM's
// Mac OS boot, and a boot-device Open Firmware cannot boot from falls back
// to it, so Mac OS 8 and 9 start as on a factory store.
static const char gos_osx_nvramrc[] =
    "hex\n"
    ": $D find-device ;\n"
    ": $E device-end ;\n"
    ": $L BLpatch ; : $R BRpatch ;\n"
    ": $X execute ;\n"
    ": $p 0 to my-self property ;\n"
    ": $a \" /chosen\" $D $p $E ;\n"
    ": helpb ['] install-interrupt-vectors ['] noop $R\n"
    "0 4000 release-mem 8000 2000 release-mem ;\n"
    "10 buffer: km\n"
    "dev kbd\n"
    "get-key-map km swap move\n"
    "$E\n"
    ": ck 0 do swap dup 3 >> km + c@ 1 rot 7 and << and or loop ;\n"
    ": bootr 0d word count encode-string \" machargs\" $a\n"
    "0 0 1 ck if 0 and else dup 1 = if 3d 0 1 else f 3d 0 2 then ck if 40 or then then\n"
    "40 and if bye else helpb 1e 0 do ['] boot catch drop 1f4 ms loop then bye ;\n"
    ": myboot boot-command eval ;\n"
    "dev /packages/mac-parts\n"
    ": $M 7F00 - 4 ;\n"
    "' my-init-program 34 + ' $M $L\n"
    "' load-partition dup\n"
    "80 + ' 2drop $L\n"
    "104 + ' 0 $L\n"
    "' load 15C + ' 0 $L\n"
    "$E\n"
    "dev /packages/obp-tftp\n"
    ": $M dup 24 - HIS-ENET-HA 6 move 14 + ;\n"
    "' open 66C - ' $M $L\n"
    "$E\n"
    "dev mac-io\n"
    ": decode-unit parse-1hex ;\n"
    "$E\n"
    "ff000000 dup dup 400 28 do-map 4+ w@ 10 and 0=\n"
    "if 90b7 f3000032 w! then\n"
    "unselect-dev";

static const char *const gos_osx_patch[][2] = {
    {"use-nvramrc?", "true"         },
    {"load-base",    "600000"       },
    {"nvramrc",      gos_osx_nvramrc},
    {"boot-command", "0 bootr"      },
};

// The boot-device of a store that boots Mac OS from the ROM (the factory's)
#define GOS_ROM_BOOT_DEVICE "/AAPL,ROM"

// The Open Firmware node of each ATA bus's controller, by the bus's path.
static const char *gos_ata_of_node(const char *bus) {
    if (strcmp(bus, GOS_ATA0_PATH) == 0)
        return "/pci@80000000/mac-io@10/ide@20000";
    if (strcmp(bus, GOS_ATA1_PATH) == 0)
        return "/pci@80000000/mac-io@10/ide@21000";
    return NULL;
}

bool gos_rom_is_rev_c(const rom_image_t *rom) {
    if (!rom->data)
        return false;
    rom_identity_t id;
    rom_identity_compute(rom->data, rom->size, &id);
    return strncmp(id.id, "78f57389", 8) == 0;
}

// The configuration's records in Heathrow's NVRAM (its construct writes
// them): Mac OS keeps its PRAM in the NVRAM's XPRAM partition; Open
// Firmware's partition gets the Mac OS X patch and, for a startup partition
// on ATA, the boot-device that names it -- what Startup Disk writes on a G3
// that has run Mac OS X.
void gos_nvram_seed(uint8_t *nv, const machine_build_params_t *p) {
    mac_seed_of_nvram(nv, p->profile, p->desc, &of_nvram_defaults_g3);
    if (gos_rom_is_rev_c(&p->rom)) {
        for (size_t i = 0; i < GS_ARRAY_LEN(gos_osx_patch); i++) {
            const char *err = of_nvram_setenv(nv, gos_osx_patch[i][0], gos_osx_patch[i][1]);
            if (err)
                LOG(0, "Mac OS X NVRAM patch %s: %s", gos_osx_patch[i][0], err);
        }
        // An ATA startup partition: Open Firmware boots its BootX.  One
        // without, a Mac OS 8 or 9 volume, takes the record back when the
        // disk goes in (gos_startup_medium).  SCSI stays /AAPL,ROM -- the ROM's Mac OS boot
        // reads XPRAM's startup device -- as does a disk with no partition.
        machine_startup_t s;
        int unit = 0;
        const storage_bus_decl_t *bus = machine_desc_startup(p->desc, &s) && s.partition > 0
                                            ? mac_seed_startup_bus(p->profile, p->desc, &unit)
                                            : NULL;
        const char *node = bus ? gos_ata_of_node(bus->path) : NULL;
        if (node) {
            char dev[96];
            snprintf(dev, sizeof dev, "%s/@%d:%d", node, unit, s.partition);
            const char *err = of_nvram_setenv(nv, "boot-device", dev);
            if (err)
                LOG(0, "boot-device %s: %s", dev, err);
        }
    }
    mac_seed_of_config_vars(nv, p->desc); // last: its boot-device wins
}

// With a boot-device it cannot boot, Open Firmware tries again and again, and
// the disk never starts: a Mac OS 8 or 9 volume is started by the ROM.
void gos_startup_medium(config_t *cfg, image_t *img, int partition) {
    gos_board_t *b = gos_board_of(cfg);
    if (!b || !b->hr || !b->hr->nvram || !cfg->desc || partition <= 0)
        return;
    source_t *src = image_source(img);
    apm_table_t *table = image_apm_parse_source(src, NULL);
    bool booter = false;
    for (uint32_t i = 0; table && i < table->n_partitions; i++)
        if (table->partitions[i].index == (uint32_t)partition)
            booter = apm_partition_boots_powerpc(&table->partitions[i]);
    image_apm_free(table);
    source_release(src);
    if (booter)
        return;
    const char *err = of_nvram_setenv(b->hr->nvram, "boot-device", GOS_ROM_BOOT_DEVICE);
    if (err)
        LOG(0, "boot-device %s: %s", GOS_ROM_BOOT_DEVICE, err);
    mac_seed_of_config_vars(b->hr->nvram, cfg->desc); // the configuration's own boot-device wins
}
