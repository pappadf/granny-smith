// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// gossamer_ata.c
// Heathrow's two ATA cells (core/peripherals/ata.c) on the beige G3: the
// register decode, the interrupt and DMA wiring, the feature-control gates,
// the ATAPI back end, media transit and the ata object (heathrow.ata).
//
// Wiring (the Rev C device tree: ide@20000 and ide@21000, AAPL,interrupts
// `0d 02` and `0e 03`):
//   cell 0 at +$20000: INTRQ on source $0D, DBDMA channel 11 (source 2)
//   cell 1 at +$21000: INTRQ on source $0E, DBDMA channel 12 (source 3)
// Inside a cell the task-file registers sit on 16-byte centres (+$00 data
// .. +$70 status/command), alternate status / device control at +$160, and
// a 32-bit little-endian timing latch at +$200.
//
// Feature-control gates (Linux heathrow.h HRW_*): IDE0_ENABLE bit 5 and
// IDE0_RESET_N bit 6 for cell 0; BAY_IDE_ENABLE bit 3 and IDE1_RESET_N bit
// 23 for cell 1.  A disabled cell floats ($FF); RESET- low holds both its
// devices in reset, and its release posts their signatures.
//
// ATAPI devices are CD-ROMs on the ATA controller's own SCSI back end, its
// child `atapi` (`machine.board.grackle.heathrow.ata.atapi.bus`), SCSI id = cell * 2 + device: a disc
// attached there appears on the ATA channel.

#include "gossamer.h"

#include "ata.h"
#include "checkpoint.h"
#include "chip_classes.h"
#include "dbdma.h"
#include "image.h"
#include "log.h"
#include "machine.h"
#include "machine_build.h"
#include "machine_irq.h"
#include "media.h"
#include "object.h"
#include "object_order.h"
#include "regfile.h"
#include "scheduler.h"
#include "scsi.h"
#include "system.h"
#include "value.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_CLASS(ata, .role = "ata_controller");

#define ATA_CELL_SIZE    0x1000u
#define ATA_ALTSTATUS    0x160u
#define ATA_TIMING       0x200u
#define FCR_IDE0_ENABLE  0x00000020u
#define FCR_IDE0_RESET_N 0x00000040u
#define FCR_IDE1_ENABLE  0x00000008u
#define FCR_IDE1_RESET_N 0x00800000u

static const int ata_irq_source[2] = {GOS_INT_ATA0, GOS_INT_ATA1};
static const int ata_dma_chan[2] = {GOS_DMA_ATA0, GOS_DMA_ATA1};

static void gos_ata_irq(void *ctx, bool level) {
    gos_ata_ctx_t *c = (gos_ata_ctx_t *)ctx;
    gos_set_source(c->ata->hr, ata_irq_source[c->cell], level);
}

// DMA pacing.  The device side of a DMA command is ready the moment the
// command is written, and with nothing to slow it the whole transfer — and
// INTRQ, and the channel's completion interrupt — happened inside the
// guest's command-register store, before the ATA Manager had returned from
// issuing.  Under Mac OS 9.2.1 that ordering leaks the Manager's critical
// section once a session of back-to-back paging reads begins, and the next
// page fault is refused as a fault taken at interrupt time: the bus error
// that stopped every boot from an ATA disk at "Welcome to Mac OS".  The
// port therefore moves a burst per activation and a pump kicks the channel
// on a 10 us cadence while a DMA command is pending (the MESH scheme,
// scsi_mesh.c), so a transfer costs emulated time as it does on the wire.
#define ATA_DMA_BURST   4096
#define ATA_DMA_PUMP_NS 10000.0

static void ata_pump(gos_ata_ctx_t *c) {
    gos_ata_t *a = c->ata;
    if (!ata_dma_pending(&a->ata[c->cell]))
        return; // the transfer is over: the pump stops with it
    if (dbdma_active(a->dbdma, ata_dma_chan[c->cell]))
        dbdma_kick(a->dbdma, ata_dma_chan[c->cell]);
    if (ata_dma_pending(&a->ata[c->cell]))
        scheduler_new_cpu_event(c->ata->cfg->scheduler, c->ev_dma_pump, 0, 0, (uint64_t)ATA_DMA_PUMP_NS);
}

static void ata_pump0(void *source, uint64_t data) {
    (void)data;
    ata_pump((gos_ata_ctx_t *)source);
}

static void ata_pump1(void *source, uint64_t data) {
    (void)data;
    ata_pump((gos_ata_ctx_t *)source);
}

static const event_callback_t ata_pump_fn[2] = {ata_pump0, ata_pump1};

// The device has data (or room) for a DMA command: arm the cell's pump.
static void ata_kick(void *ctx, uint32_t word) {
    (void)word;
    gos_ata_ctx_t *c = (gos_ata_ctx_t *)ctx;
    struct scheduler *sched = c->ata->cfg->scheduler;
    if (!has_event(sched, c->ev_dma_pump))
        scheduler_new_cpu_event(sched, c->ev_dma_pump, 0, 0, (uint64_t)ATA_DMA_PUMP_NS);
}

// The cells follow the feature-control register.
void gos_ata_fcr_changed(gos_ata_t *a, uint32_t old, uint32_t fcr) {
    static const uint32_t en[2] = {FCR_IDE0_ENABLE, FCR_IDE1_ENABLE};
    static const uint32_t rst[2] = {FCR_IDE0_RESET_N, FCR_IDE1_RESET_N};
    for (int c = 0; c < 2; c++) {
        ata_set_enabled(&a->ata[c], (fcr & en[c]) && (fcr & rst[c]));
        if (!(old & rst[c]) && (fcr & rst[c]))
            ata_hard_reset(&a->ata[c]); // RESET- released
    }
}

// ---- register decode ---------------------------------------------------------

static ata_channel_t *cell_of(gos_ata_t *a, uint32_t off, uint32_t *rel) {
    int c = (int)((off - GOS_HR_ATA0) / ATA_CELL_SIZE);
    if (c < 0 || c > 1)
        return NULL;
    *rel = (off - GOS_HR_ATA0) % ATA_CELL_SIZE;
    return &a->ata[c];
}

// A byte read of a cell: the guest's, or an inspection's (`peek`), which goes
// to the channel's ata_peek* and so changes nothing in it.
static uint8_t cell_read8(gos_ata_t *a, uint32_t off, bool peek) {
    uint32_t rel;
    ata_channel_t *ch = cell_of(a, off, &rel);
    if (!ch)
        return 0xFF;
    if (rel < 0x80u && (rel & 0xFu) == 0)
        return peek ? ata_peek(ch, (int)(rel >> 4)) : ata_read(ch, (int)(rel >> 4));
    if (rel == ATA_ALTSTATUS)
        return peek ? ata_peek_altstatus(ch) : ata_read_altstatus(ch);
    if (rel >= ATA_TIMING && rel < ATA_TIMING + 4u)
        return (uint8_t)(ch->timing >> (8u * (rel - ATA_TIMING)));
    if (!peek)
        LOG(1, "cell %d: read of unassigned +$%03X", ch->index, rel);
    return 0xFF;
}

uint8_t gos_ata_read8(gos_ata_t *a, uint32_t off) {
    return cell_read8(a, off, false);
}

uint8_t gos_ata_peek8(gos_ata_t *a, uint32_t off) {
    return cell_read8(a, off, true);
}

void gos_ata_write8(gos_ata_t *a, uint32_t off, uint8_t value) {
    uint32_t rel;
    ata_channel_t *ch = cell_of(a, off, &rel);
    if (!ch)
        return;
    if (rel < 0x80u && (rel & 0xFu) == 0) {
        ata_write(ch, (int)(rel >> 4), value);
        return;
    }
    if (rel == ATA_ALTSTATUS) {
        ata_write_devctl(ch, value);
        return;
    }
    if (rel >= ATA_TIMING && rel < ATA_TIMING + 4u) {
        le_lane8_set(&ch->timing, rel - ATA_TIMING, value);
        return;
    }
    LOG(1, "cell %d: write of unassigned +$%03X = $%02X", ch->index, rel, value);
}

// The data register is the cell's one 16-bit port: the halfword carries the
// first byte of the stream in its high (lower-addressed) byte.
static uint16_t cell_read16(gos_ata_t *a, uint32_t off, bool peek) {
    uint32_t rel;
    ata_channel_t *ch = cell_of(a, off, &rel);
    if (!ch)
        return 0xFFFF;
    if (rel == 0)
        return peek ? ata_peek_data16(ch) : ata_read_data16(ch);
    return (uint16_t)((cell_read8(a, off, peek) << 8) | cell_read8(a, off + 1, peek));
}

uint16_t gos_ata_read16(gos_ata_t *a, uint32_t off) {
    return cell_read16(a, off, false);
}

uint16_t gos_ata_peek16(gos_ata_t *a, uint32_t off) {
    return cell_read16(a, off, true);
}

void gos_ata_write16(gos_ata_t *a, uint32_t off, uint16_t value) {
    uint32_t rel;
    ata_channel_t *ch = cell_of(a, off, &rel);
    if (!ch)
        return;
    if (rel == 0) {
        ata_write_data16(ch, value);
        return;
    }
    gos_ata_write8(a, off, (uint8_t)(value >> 8));
    gos_ata_write8(a, off + 1, (uint8_t)value);
}

// Longword cycles: the timing latch is a little-endian register; anything
// else is the byte cell on lane 0 (the data port, two halfwords).
static uint32_t cell_read32(gos_ata_t *a, uint32_t off, bool peek) {
    uint32_t rel;
    ata_channel_t *ch = cell_of(a, off, &rel);
    if (!ch)
        return 0xFFFFFFFFu;
    if (rel == ATA_TIMING)
        return GOS_LE32(ch->timing);
    if (rel == 0) {
        if (peek)
            return ata_peek_data32(ch);
        uint32_t hi = ata_read_data16(ch);
        return (hi << 16) | ata_read_data16(ch);
    }
    return (uint32_t)cell_read8(a, off, peek) << 24;
}

uint32_t gos_ata_read32(gos_ata_t *a, uint32_t off) {
    return cell_read32(a, off, false);
}

uint32_t gos_ata_peek32(gos_ata_t *a, uint32_t off) {
    return cell_read32(a, off, true);
}

void gos_ata_write32(gos_ata_t *a, uint32_t off, uint32_t value) {
    uint32_t rel;
    ata_channel_t *ch = cell_of(a, off, &rel);
    if (!ch)
        return;
    if (rel == ATA_TIMING) {
        ch->timing = GOS_LE32(value);
        return;
    }
    if (rel == 0) {
        ata_write_data16(ch, (uint16_t)(value >> 16));
        ata_write_data16(ch, (uint16_t)value);
        return;
    }
    gos_ata_write8(a, off, (uint8_t)(value >> 24));
}

// ---- construction --------------------------------------------------------------

// The cells follow the current feature-control word.
static void gos_ata_follow_fcr(gos_ata_t *a) {
    uint32_t fcr = *a->fcr;
    for (int c = 0; c < 2; c++) {
        bool en = c == 0 ? (fcr & FCR_IDE0_ENABLE) && (fcr & FCR_IDE0_RESET_N)
                         : (fcr & FCR_IDE1_ENABLE) && (fcr & FCR_IDE1_RESET_N);
        ata_set_enabled(&a->ata[c], en);
    }
}

// The cells on Heathrow's DBDMA channels 11 and 12 and its FCR.
void gos_ata_connect(gos_heathrow_t *hr) {
    gos_ata_t *a = hr->ata;
    a->hr = hr;
    a->dbdma = hr->mio.dbdma;
    a->fcr = &hr->fcr;
    for (int c = 0; c < 2; c++) {
        dbdma_port_t port = {
            .out = ata_dma_out, .in = ata_dma_in, .s_bits = NULL, .ctx = &a->ata[c], .burst = ATA_DMA_BURST};
        *dbdma_chan_port(a->dbdma, ata_dma_chan[c]) = port;
    }
    gos_ata_follow_fcr(a);
}

void gos_ata_reset(gos_ata_t *a) {
    for (int c = 0; c < 2; c++)
        ata_hard_reset(&a->ata[c]);
    gos_ata_fcr_changed(a, 0, *a->fcr);
}

// ---- media: each unit's insert and eject -------------------------------------
//
// Unit u = cell * 2 + device.  A hard disk is the ATA device itself; a CD-ROM
// is the SCSI device at id u on the ATAPI back end.

static bool unit_ok(int unit) {
    return unit >= 0 && unit < 4;
}

// Unit U's bay, by its canonical path (channel[U / 2].device[U % 2]).
static void ata_bay_path(gos_ata_t *a, int unit, char *buf, size_t len) {
    char ch[OBJ_PATH_MAX];
    object_compute_path(a->ata_channel_objects[unit >> 1], ch, sizeof ch);
    snprintf(buf, len, "%s.device[%d]", ch, unit & 1);
}

// What the configuration puts in unit U's bay (STORAGE_DEV_*, 0: none).
static unsigned ata_unit_bay_type(gos_ata_t *a, int unit) {
    char path[OBJ_PATH_MAX + 16];
    ata_bay_path(a, unit, path, sizeof path);
    return machine_bay_type(path);
}

static bool ata_unit_present(gos_ata_t *a, int unit) {
    if (!unit_ok(unit))
        return false;
    if (a->ata[unit >> 1].img[unit & 1])
        return true;
    return system_media_present_scsi_bus(a->atapi, unit);
}

static image_t *ata_unit_image(gos_ata_t *a, int unit) {
    if (!unit_ok(unit))
        return NULL;
    if (a->ata[unit >> 1].img[unit & 1])
        return a->ata[unit >> 1].img[unit & 1];
    return system_media_image_scsi_bus(a->atapi, unit);
}

// Take unit U's medium out: 0 ejected, a negative errno nothing there, -2 the guest has
// locked the drive.
static int ata_unit_eject(gos_ata_t *a, int unit) {
    if (!unit_ok(unit))
        return -EINVAL;
    // A hard disk comes off the bus as a SCSI disk does (the host's detach,
    // not the guest's eject); a disc comes out of its ATAPI drive.  Either
    // way the image is closed (media.h).
    image_t *hd = a->ata[unit >> 1].img[unit & 1];
    if (hd) {
        ata_detach(&a->ata[unit >> 1], unit & 1);
        ejected_release(a->cfg, hd);
        return 0;
    }
    return system_media_eject_scsi_bus(a->atapi, unit);
}

// Open `path` and put it in unit U: a disc in its ATAPI drive (`cdrom`),
// else a hard disk on the ATA device.  0, or a negative errno with the reason in `err`.
static int ata_unit_insert(gos_ata_t *a, int unit, bool cdrom, const char *path, char *err, size_t errlen) {
    if (!unit_ok(unit)) {
        snprintf(err, errlen, "unit must be 0..3 (cell * 2 + device)");
        return -EINVAL;
    }
    if (ata_unit_present(a, unit)) {
        snprintf(err, errlen, "unit %d is occupied; eject it first", unit);
        return -EINVAL;
    }
    media_slot_t slot;
    if (!system_media_open(cdrom ? IMAGE_KIND_CD : IMAGE_KIND_HD, path, cdrom, &slot)) {
        snprintf(err, errlen, "cannot open '%s'", path ? path : "");
        return -EINVAL;
    }
    slot.unit = unit;
    bool ok;
    if (cdrom) // a CD-ROM: on the ATAPI back end
        ok = system_media_attach_scsi_bus(a->cfg, a->atapi, &slot) == 0;
    else {
        ok = ata_attach_hd(&a->ata[unit >> 1], unit & 1, slot.img);
        if (ok)
            image_mounted(a->ata_device_objects[unit], slot.img);
        if (ok)
            LOG(2, "ATA cell %d device %d: hard disk %s (%llu sectors)", unit >> 1, unit & 1,
                image_get_filename(slot.img) ? image_get_filename(slot.img) : "(unnamed)",
                (unsigned long long)(disk_size(slot.img) / 512u));
    }
    if (!ok) {
        image_close(slot.img);
        snprintf(err, errlen, "unit %d cannot take '%s'", unit, path);
        return -EINVAL;
    }
    return 0;
}

// ---- heathrow.ata ----------------------------------------------------------

static value_t ata_attach(struct object *self, const value_t *argv, bool cdrom) {
    gos_ata_t *a = object_data(self);
    int64_t unit = argv[1].i;
    if (unit < 0 || unit > 3)
        return val_err("ata.attach_%s: unit %lld is not 0-3", cdrom ? "cdrom" : "hd", (long long)unit);
    char err[160];
    if (ata_unit_insert(a, (int)unit, cdrom, argv[0].s, err, sizeof err) != 0)
        return val_err("ata.attach_%s: %s", cdrom ? "cdrom" : "hd", err);
    // The unit is a bay of the description from now on: it stays, empty,
    // when the medium is ejected, and a checkpoint rebuilds it.
    char path[OBJ_PATH_MAX + 16];
    ata_bay_path(a, (int)unit, path, sizeof path);
    system_storage_add_bay(a->cfg, path, cdrom ? STORAGE_DEV_CD : STORAGE_DEV_HD);
    return val_bool(true);
}

static value_t ata_method_attach_hd(struct object *self, const member_t *m, int argc, const value_t *argv) {
    (void)m;
    (void)argc;
    return ata_attach(self, argv, false);
}

static value_t ata_method_attach_cdrom(struct object *self, const member_t *m, int argc, const value_t *argv) {
    (void)m;
    (void)argc;
    return ata_attach(self, argv, true);
}

// ---- heathrow.ata.channel[C].device[U] -------------------------------------
//
// One entry per unit (U = cell * 2 + device), whatever it holds: its `type`,
// `present`, `eject()` and, while loaded, the `image` node (image_class.h).
// A disc in an ATAPI drive is the same image the ATAPI back end's
// `atapi.bus.device[U].image` shows.

static image_t *ata_node_image(void *dev, unsigned slot) {
    return ata_unit_image(dev, (int)slot);
}
static int ata_node_eject(void *dev, unsigned slot) {
    if (!ata_unit_present(dev, (int)slot))
        return IMAGE_EJECT_EMPTY;
    int rc = ata_unit_eject(dev, (int)slot);
    return rc == 0 ? IMAGE_EJECT_OK : rc == -EBUSY ? IMAGE_EJECT_LOCKED : IMAGE_EJECT_EMPTY;
}
// What the unit holds itself: a hard disk (a disc is its ATAPI drive's, and
// saved there).
static image_t *ata_node_held(void *dev, unsigned slot) {
    gos_ata_t *a = dev;
    return unit_ok((int)slot) ? a->ata[slot >> 1].img[slot & 1] : NULL;
}
// A restore's hard disk for the unit (image_node_ops_t.hold): the cell's
// block holds the rest.
static void ata_node_hold(void *dev, unsigned slot, image_t *img) {
    gos_ata_t *a = dev;
    if (unit_ok((int)slot))
        a->ata[slot >> 1].img[slot & 1] = img;
}
static const image_node_ops_t ata_image_ops = {.hold = ata_node_hold};

static const image_node_t *ata_dev_node(struct object *self) {
    return (const image_node_t *)object_data(self);
}

static const char *const ATA_DEV_TYPE_NAMES[3] = {"none", "hd", "cd"};

// What the bay takes, as the description configures it: "hd" (an ATA disk)
// or "cd" (an ATAPI CD-ROM drive); present says whether a medium is in.
static DEF_GETTER(ata_dev_attr_type) {
    const image_node_t *n = ata_dev_node(self);
    unsigned bay = ata_unit_bay_type(n->dev, (int)n->slot);
    return val_enum(bay == STORAGE_DEV_HD ? 1 : bay == STORAGE_DEV_CD ? 2 : 0, ATA_DEV_TYPE_NAMES, 3);
}

static DEF_GETTER(ata_dev_attr_present) {
    const image_node_t *n = ata_dev_node(self);
    return val_bool(ata_unit_present(n->dev, (int)n->slot));
}

// The unit on its channel: 0 master, 1 slave.
static DEF_GETTER(ata_dev_attr_unit) {
    const image_node_t *n = ata_dev_node(self);
    return val_int((int)(n->slot & 1));
}

// The bay's name, and with its channel's, as the configuration has them
// (the storage buses ata0 and ata1 are the two cells).
static void ata_dev_names(const image_node_t *n, char *label, size_t llen, char *position, size_t plen) {
    char path[OBJ_PATH_MAX + 16];
    ata_bay_path(n->dev, (int)n->slot, path, sizeof path);
    machine_bay_label(path, label, llen, position, plen);
}
static DEF_GETTER(ata_dev_attr_label) {
    char label[64], position[112];
    ata_dev_names(ata_dev_node(self), label, sizeof label, position, sizeof position);
    return val_str(label);
}
static DEF_GETTER(ata_dev_attr_position) {
    char label[64], position[112];
    ata_dev_names(ata_dev_node(self), label, sizeof label, position, sizeof position);
    return val_str(position);
}

// `insert(path)` — an image into this unit: a disc in an ATAPI drive, else
// a hard disk's image.
static DEF_METHOD(ata_dev_method_insert) {
    const image_node_t *n = ata_dev_node(self);
    gos_ata_t *a = n->dev;
    ata_channel_t *ch = &a->ata[n->slot >> 1];
    ata_refresh_devices(ch);
    ata_dev_kind_t k = ata_device_kind(ch, n->slot & 1);
    bool cd = k == ATA_DEV_ATAPI || (k == ATA_DEV_NONE && ata_unit_bay_type(a, (int)n->slot) == STORAGE_DEV_CD);
    char err[256];
    if (ata_unit_insert(a, (int)n->slot, cd, argv[0].s, err, sizeof err) != 0)
        return val_err("ata.device[%u].insert: %s", n->slot, err);
    return val_bool(true);
}

static const arg_decl_t ata_dev_insert_args[] = {
    {.name = "path",
     .kind = VK_STRING,
     .presentation_flags = VFLAG_PATH,
     .validation_flags = OBJ_ARG_NONEMPTY,
     .doc = "Host path or storage URI of the image"},
};

// eject(force): `force` pulls a hard disk the guest may be using, as pulling
// its cable would (scripts that test exactly that); the UI never passes it.
static const arg_decl_t ata_dev_eject_args[] = {
    {.name = "force",
     .kind = VK_BOOL,
     .validation_flags = OBJ_ARG_OPTIONAL,
     .doc = "Eject a hard disk even though the machine has started (the guest may crash)",
     .default_doc = "false: a hard disk is not ejected once the machine has started"},
};

static DEF_METHOD(ata_dev_method_eject) {
    const image_node_t *n = ata_dev_node(self);
    const char *busy = !(argc >= 1 && argv[0].kind == VK_BOOL && argv[0].b) && ata_node_held(n->dev, n->slot)
                           ? system_hd_eject_refusal()
                           : NULL;
    if (busy)
        return val_err("ata.device[%u].eject: %s", n->slot, busy);
    switch (ata_node_eject(n->dev, n->slot)) {
    case IMAGE_EJECT_OK:
        return val_bool(true);
    case IMAGE_EJECT_LOCKED:
        return val_err("ata.device[%u].eject: the guest has locked the drive (PREVENT MEDIUM REMOVAL)", n->slot);
    default:
        return val_bool(false);
    }
}

static struct object *ata_dev_image_lookup(struct object *self, const char *name) {
    (void)name;
    const image_node_t *n = ata_dev_node(self);
    gos_ata_t *a = n->dev;
    if (n->slot >= 4 || !ata_node_image(a, n->slot))
        return NULL;
    // A hard disk is the unit's own medium; a disc is its ATAPI drive's
    if (ata_node_held(a, n->slot))
        return image_object_in(self);
    struct object *drive =
        system_media_image_scsi_bus(a->atapi, (int)n->slot) ? scsi_device_object(a->atapi, n->slot) : NULL;
    return image_object_in(drive);
}

static const member_t ata_device_members[] = {
    {.kind = MK_ATTR,
     .name = "unit",
     .doc = "The unit on its channel: 0 master, 1 slave",
     .attr = {.type = VK_INT, .get = ata_dev_attr_unit, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "label",
     .doc = "The bay's name on its channel, as the configuration has it (\"Master\")",
     .attr = {.type = VK_STRING, .get = ata_dev_attr_label, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "position",
     .doc = "The bay's name with its channel's (\"Primary ATA bus · Master\")",
     .attr = {.type = VK_STRING, .get = ata_dev_attr_position, .set = NULL}},
    {.kind = MK_METHOD,
     .name = "insert",
     .doc = "Put an image in this unit: a hard disk's, or a disc in an ATAPI drive",
     .method = {.args = ata_dev_insert_args, .nargs = 1, .result = VK_BOOL, .fn = ata_dev_method_insert}},
    {.kind = MK_ATTR,
     .name = "type",
     .doc = "What the bay takes: hd (an ATA disk) or cd (an ATAPI CD-ROM drive)",
     .attr = {.type = VK_ENUM, .get = ata_dev_attr_type, .set = NULL}},
    {.kind = MK_ATTR,
     .name = "present",
     .doc = "True when an image is loaded",
     .attr = {.type = VK_BOOL, .get = ata_dev_attr_present, .set = NULL}},
    {.kind = MK_METHOD,
     .name = "eject",
     .doc = "Eject the image (a hard disk comes off the bus; an ATAPI drive stays, empty)",
     .method = {.args = ata_dev_eject_args, .nargs = 1, .result = VK_BOOL, .fn = ata_dev_method_eject}},
    {.kind = MK_CHILD,
     .name = "image",
     .doc = "The image in this unit (present only when loaded)",
     .label = "Image",
     .child = {.cls = &image_class, .lookup = ata_dev_image_lookup}},
};

static const class_desc_t ata_device_class = {
    .name = "ata_device",
    .role = "ata_device",
    .members = ata_device_members,
    .n_members = sizeof(ata_device_members) / sizeof(ata_device_members[0]),
};

// Device d of one channel: unit U = cell * 2 + d -- a bay the description
// configures, else nothing.
static struct object *ata_channel_devices_get(struct object *self, int index) {
    const gos_ata_ctx_t *c = object_data(self);
    if (!c || index < 0 || index > 1)
        return NULL;
    if (!ata_unit_bay_type(c->ata, c->cell * 2 + index))
        return NULL;
    return c->ata->ata_device_objects[c->cell * 2 + index];
}

static const collection_desc_t ata_channel_devices_entries = {
    .entry = &ata_device_class, .by_index = {.get = ata_channel_devices_get, .slots = 2}
};

static const member_t ata_channel_devices_members[] = {
    OBJ_ENTRIES(&ata_channel_devices_entries, NULL),
};

static const class_desc_t ata_channel_devices_class = {
    .name = "ata_channel_devices",
    .doc = "A channel's two units: device 0 (master) and device 1 (slave)",
    .members = ata_channel_devices_members,
    .n_members = 1,
};

// The channel's DMA pump (saved)
static const event_decl_t ata_channel_events[] = {
    {"dma_pump", true },
    {NULL,       false}
};

static const class_desc_t ata_channel_class = {
    .events = ata_channel_events,
    .name = "ata_channel",
    .doc = "One ATA cell: a channel with two units",
};

static struct object *ata_channels_get(struct object *self, int index) {
    gos_ata_t *a = object_data(self);
    if (!a || index < 0 || index > 1)
        return NULL;
    return a->ata_channel_objects[index];
}

static const collection_desc_t ata_channels_entries = {
    .entry = &ata_channel_class, .by_index = {.get = ata_channels_get, .slots = 2}
};

static const member_t ata_channels_members[] = {
    OBJ_ENTRIES(&ata_channels_entries, NULL),
};

static const class_desc_t ata_channels_class = {
    .name = "ata_channels",
    .doc = "The ATA cells, by channel",
    .members = ata_channels_members,
    .n_members = 1,
};

static const arg_decl_t ata_attach_args[] = {
    {.name = "path", .kind = VK_STRING, .doc = "image path"              },
    {.name = "unit", .kind = VK_INT,    .doc = "cell * 2 + device (0..3)"},
};

static const member_t ata_members[] = {
    {.kind = MK_METHOD,
     .name = "attach_hd",
     .doc = "Attach a hard-disk image as an ATA disk at a unit",
     .method = {.args = ata_attach_args, .nargs = 2, .result = VK_BOOL, .fn = ata_method_attach_hd}   },
    {.kind = MK_METHOD,
     .name = "attach_cdrom",
     .doc = "Attach a CD-ROM image as an ATAPI drive at a unit",
     .method = {.args = ata_attach_args, .nargs = 2, .result = VK_BOOL, .fn = ata_method_attach_cdrom}},
};

// ---- built by the engine (machine_build.h) -------------------------------------

// Its block: both cells.  The ATAPI back end (its child `atapi`) is an
// object with a block of its own.
static void ata_life_save(void *self, checkpoint_t *cp) {
    gos_ata_t *a = self;
    for (int c = 0; c < 2; c++)
        ata_checkpoint_save(&a->ata[c], cp);
}

// Load both cells over the ones built: each cell's enable (its saved
// `enabled`) already follows the feature-control word.  The ATAPI back end
// (`atapi`) loads its own block.
static void ata_life_load(void *self, checkpoint_t *cp) {
    gos_ata_t *a = self;
    for (int c = 0; c < 2; c++)
        ata_checkpoint_restore(&a->ata[c], cp);
}
static const object_life_t ata_life = {.save = ata_life_save, .load = ata_life_load};

// The cells, their ATAPI back end (the child `atapi`) and the unit nodes:
// ata.channel[c].device[d], unit U = c * 2 + d.  Heathrow's DMA and FCR are
// the board's to wire (gos_ata_connect).
static void *ata_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    gos_ata_t *a = calloc(1, sizeof *a);
    if (!a)
        return NULL;
    a->cfg = cfg;
    // The back end is the controller's: under it, not under the machine
    a->atapi = scsi_init_named(NULL, cfg->scheduler, "atapi");
    if (!a->atapi) {
        free(a);
        return NULL;
    }
    machine_node_move(scsi_object(a->atapi), self, NULL);
    for (int c = 0; c < 2; c++) {
        ata_channel_t *ch = &a->ata[c];
        if (!ata_channel_init(ch, c)) {
            // Out of memory: undo what this construct made so far
            for (int k = 0; k < c; k++)
                scheduler_forget_source(cfg->scheduler, &a->ata_ctx[k]);
            for (int k = 0; k <= c; k++)
                ata_channel_free(&a->ata[k]);
            if (a->atapi)
                scsi_delete(a->atapi);
            free(a);
            return NULL;
        }
        gos_ata_ctx_t *ctx = &a->ata_ctx[c];
        *ctx = (gos_ata_ctx_t){.ata = a, .cell = c};
        // The channel is this cell's own part: its outputs are joined here
        line_connect(ata_irq(ch), gos_ata_irq, ctx, NULL);
        pulse_connect(ata_dma_kick(ch), ata_kick, ctx);
        ctx->ev_dma_pump = scheduler_new_event_type(cfg->scheduler, ctx, "dma_pump", ata_pump_fn[c]);
        ata_set_atapi_bus(ch, a->atapi);
    }

    object_set_label(self, "ATA");
    object_set_order(self, OBJ_ORDER_ATA);
    a->ata_channels_object = object_new(&ata_channels_class, a, "channel");
    if (a->ata_channels_object) {
        object_set_label(a->ata_channels_object, "Channels");
        object_attach(self, a->ata_channels_object);
    }
    for (int c = 0; c < 2; c++) {
        a->ata_channel_objects[c] = object_new(&ata_channel_class, &a->ata_ctx[c], NULL);
        if (a->ata_channel_objects[c])
            object_set_logical_parent(a->ata_channel_objects[c], a->ata_channels_object, NULL, c, NULL);
        a->ata_channel_devices_objects[c] = object_new(&ata_channel_devices_class, &a->ata_ctx[c], "device");
        if (a->ata_channel_objects[c] && a->ata_channel_devices_objects[c]) {
            object_set_label(a->ata_channel_devices_objects[c], "Devices");
            object_attach(a->ata_channel_objects[c], a->ata_channel_devices_objects[c]);
        }
    }
    for (int u = 0; u < 4; u++) {
        a->ata_nodes[u] = (image_node_t){.ops = &ata_image_ops, .dev = a, .slot = (unsigned)u};
        a->ata_device_objects[u] = object_new(&ata_device_class, &a->ata_nodes[u], NULL);
        if (!a->ata_device_objects[u])
            continue;
        object_set_logical_parent(a->ata_device_objects[u], a->ata_channel_devices_objects[u / 2], NULL, u % 2, NULL);
        image_bay_register(a->ata_device_objects[u], &a->ata_nodes[u]);
    }
    return a;
}

// The unit nodes, the cells' events, the cells and their back end.
static void ata_build_destroy(void *state, config_t *cfg) {
    gos_ata_t *a = state;
    for (int u = 0; u < 4; u++) {
        image_bay_unregister(a->ata_device_objects[u]);
        object_delete(a->ata_device_objects[u]);
    }
    for (int c = 0; c < 2; c++) {
        object_destroy(&a->ata_channel_devices_objects[c]);
        object_destroy(&a->ata_channel_objects[c]);
    }
    object_destroy(&a->ata_channels_object);
    for (int c = 0; c < 2; c++) {
        scheduler_forget_source(cfg->scheduler, &a->ata_ctx[c]);
        ata_channel_free(&a->ata[c]);
    }
    if (a->atapi)
        scsi_delete(a->atapi);
    free(a);
}
// What the controller's construct makes: the ATAPI back end (a SCSI bus of
// its own, `atapi`) and each channel's unit bays
static void ata_build_made(const void *params, struct object_emit *e) {
    (void)params;
    machine_scsi_made(e, "atapi", false);
    for (int c = 0; c < 2; c++) {
        object_emit_entry(e, "channel", c, &ata_channel_class, NULL);
        char name[32];
        snprintf(name, sizeof name, "channel[%d].device", c);
        for (int d = 0; d < 2; d++)
            object_emit_entry(e, name, d, &ata_device_class, NULL);
    }
}
static const object_build_ops_t ata_build = {
    .construct = ata_build_construct, .destroy = ata_build_destroy, .made = ata_build_made};

const class_desc_t gos_ata_class = {
    .build = &ata_build,
    .life = &ata_life,
    .name = "ata",
    .role = "ata_controller",
    .members = ata_members,
    .n_members = sizeof(ata_members) / sizeof(ata_members[0]),
};
