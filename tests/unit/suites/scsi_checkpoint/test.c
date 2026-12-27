// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
//
// SCSI checkpoint round-trip.
//
// The save was a plain-data prefix that stopped at `devices`, plus a
// hand-written per-field loop over the eight device records -- and the loop
// forgot fields.  sense, prevent_removal and default_block_size were all
// silently dropped.
//
// That is not theoretical: instrumenting the save path showed suite-quadra
// checkpointing its CD-ROM twice with non-zero sense, once as
// NOT READY / 0xB0 ("caddy not inserted") and once as
// UNIT ATTENTION / 0x29 ("power on, reset or BUS DEVICE RESET occurred").
// unit_attention IS saved and the sense explaining it is not, so after a
// restore the driver asks REQUEST SENSE and is told 0x28 -- "a disc was
// inserted" -- when the truth was "the bus was reset".
//
// The fix moves the image pointers out of the device records into
// device_images[], so the whole plain-data region saves in ONE write, the way
// via_t, scc_t and rtc_t do.  This suite exists so the next field added to
// that region is caught if it does not survive.

#include "checkpoint.h"
#include "scheduler.h"
#include "scsi.h"
#include "scsi_53c96.h"
#include "scsi_internal.h"
#include "test_assert.h"

#include "stub_event_type.h"
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ============================================================
// A recording checkpoint stream
// ============================================================

static uint8_t s_cp_buf[262144];
static size_t s_cp_w, s_cp_r;

static void cp_rewind(void) {
    s_cp_r = 0;
}
static void cp_reset(void) {
    s_cp_w = s_cp_r = 0;
}

void system_write_checkpoint_data_loc(checkpoint_t *cp, const void *data, size_t size, const char *tag,
                                      const char *file, int line) {
    (void)tag;
    (void)cp, (void)file, (void)line;
    ASSERT_TRUE(s_cp_w + size <= sizeof(s_cp_buf));
    memcpy(s_cp_buf + s_cp_w, data, size);
    s_cp_w += size;
}

void system_read_checkpoint_data_loc(checkpoint_t *cp, void *data, size_t size, const char *tag, const char *file,
                                     int line) {
    (void)tag;
    (void)cp, (void)file, (void)line;
    ASSERT_TRUE(s_cp_r + size <= s_cp_w);
    memcpy(data, s_cp_buf + s_cp_r, size);
    s_cp_r += size;
}

// ============================================================
// Link stubs
// ============================================================

// The 53C96's data-out wait charges memory_io_penalty; cpi_x256 == 0 makes
// it a no-op.
sprint_io_t g_sprint_io;

// The active machine, as scsi.c asks for it: none in this suite.
config_t *system_config(void) {
    return NULL;
}

// The machine has not run: a hard disk may be ejected.
const char *system_hd_eject_refusal(void) {
    return NULL;
}
// An eject closes the image its bay held (ejected_release); this suite
// has no machine, and its images are its own.
config_t *system_running(void) {
    return NULL;
}
void ejected_release(config_t *cfg, image_t *image) {
    (void)cfg;
    (void)image;
}

void memory_map_add(memory_map_t *mem, uint32_t addr, uint32_t size, const char *name, const memory_interface_t *iface,
                    void *context) {
    (void)mem, (void)addr, (void)size, (void)name, (void)iface, (void)context;
}
uint32_t cpu_get_pc(cpu_t *restrict cpu) {
    (void)cpu;
    return 0;
}
void via_input_c(via_t *via, int port, int c, bool value) {
    (void)via, (void)port, (void)c, (void)value;
}
// A checkpoint error, counted (none is expected).
static int g_cp_errors;
void checkpoint_set_error(checkpoint_t *checkpoint) {
    (void)checkpoint;
    g_cp_errors++;
}

// Whether a restore has flagged the stream
bool checkpoint_has_error(checkpoint_t *checkpoint) {
    (void)checkpoint;
    return g_cp_errors != 0;
}
int system_hd_attach_on(struct scsi *bus, const char *path, int scsi_id) {
    (void)bus, (void)path, (void)scsi_id;
    return -1;
}
bool system_attach_scsi_cdrom(struct config *restrict config, struct scsi *bus, const char *filename, int scsi_id) {
    (void)config, (void)bus, (void)filename, (void)scsi_id;
    return false;
}
// No scheduler here: these tests never let time pass.  A NULL scheduler means
// a DATA OUT settle completes immediately (there is nothing to wait for), which
// is what the bus does when it cannot read a clock.
struct scheduler *system_scheduler(void) {
    return NULL;
}
uint64_t scheduler_cpu_cycles(struct scheduler *restrict s) {
    (void)s;
    return 0;
}
sched_event_t scheduler_new_event_type(struct scheduler *s, void *src, const char *en, event_callback_t cb) {
    (void)s, (void)src, (void)en, (void)cb;
    return stub_event_type(src, en, cb);
}
event_t *scheduler_new_cpu_event_ex(struct scheduler *restrict s, sched_event_t ev_, uint64_t data, uint64_t cycles,
                                    uint64_t ns, bool periodic) {
    event_callback_t cb = stub_ev_callback(ev_);
    (void)cb;
    void *src = stub_ev_source(ev_);
    (void)src;
    (void)periodic;
    (void)s, (void)cb, (void)src, (void)data, (void)cycles, (void)ns;
    return NULL;
}
void remove_event(struct scheduler *restrict s, sched_event_t ev_) {
    event_callback_t cb = stub_ev_callback(ev_);
    (void)cb;
    void *src = stub_ev_source(ev_);
    (void)src;
    (void)s, (void)cb, (void)src;
}
void scheduler_forget_source(struct scheduler *sch, void *source) {
    (void)sch;
    (void)source;
}
// The medium itself is out of scope here: these tests stage the state AROUND a
// device, not its contents, and no checkpoint names an image, so
// no image is ever opened.
size_t disk_read_data(image_t *img, uint64_t off, uint8_t *buf, size_t len) {
    (void)img, (void)off, (void)buf, (void)len;
    return 0;
}
size_t disk_write_data(image_t *img, uint64_t off, uint8_t *buf, size_t len) {
    (void)img, (void)off, (void)buf, (void)len;
    return 0;
}
uint64_t disk_size(image_t *img) {
    (void)img;
    return 0;
}
uint32_t disk_block_size(image_t *img) {
    (void)img;
    return 512;
}
const char *image_get_filename(const image_t *img) {
    (void)img;
    return NULL;
}
const char *image_path(const image_t *img) {
    (void)img;
    return NULL;
}
image_t *image_open_readonly(const char *path) {
    (void)path;
    return NULL;
}
void image_close(image_t *img) {
    (void)img;
}
int image_export_to(image_t *img, const char *path) {
    (void)img, (void)path;
    return -1;
}
int image_export_to_codec(image_t *img, const char *path, const char *codec) {
    (void)img, (void)path, (void)codec;
    return -1;
}
// The image node's export (image_class.c), which this suite never runs.
bool image_path_is_open_writable(const char *path) {
    (void)path;
    return false;
}
image_export_t *image_export_begin(image_t *img, const char *dest, char *err, size_t cap) {
    (void)img, (void)dest, (void)err, (void)cap;
    return NULL;
}
int image_export_set_codec(image_export_t *e, const char *codec, char *err, size_t cap) {
    (void)e, (void)codec, (void)err, (void)cap;
    return -1;
}
int image_export_run(image_export_t *e, char *err, size_t cap) {
    (void)e, (void)err, (void)cap;
    return -1;
}
void image_export_end(image_export_t *e) {
    (void)e;
}
int drive_catalog_count(void) {
    return 0;
}
const struct drive_model *drive_catalog_get(int i) {
    (void)i;
    return NULL;
}
const struct drive_model *drive_catalog_find_closest(size_t bytes) {
    (void)bytes;
    return NULL;
}

struct cpu *system_cpu(void) {
    return NULL;
}
struct object *machine_object(void) {
    return NULL;
}

// ============================================================
// Tests
// ============================================================

// Stage state across the whole plain-data region, round-trip it, compare.
//
// Every field here was chosen because losing it changes what a driver is told:
// sense is what REQUEST SENSE reports, prevent_removal decides whether an
// eject is refused, default_block_size is what a bus reset restores to, and
// loopback is whether the diagnostic card is fitted.
TEST(test_device_state_survives_a_round_trip) {
    scsi_t *a = scsi_init_named(NULL, "scsi");
    ASSERT_TRUE(a != NULL);
    scsi_add_device(a, 3, "SONY", "CD-ROM CDU-8002", "1.8g", NULL, scsi_dev_cdrom, 2048, true);

    // The exact case measured in suite-quadra: a pending attention whose cause
    // is the bus reset, not a media change.
    a->devices[3].unit_attention = true;
    a->devices[3].sense.key = SENSE_UNIT_ATTENTION;
    a->devices[3].sense.asc = ASC_POWER_ON_OR_RESET;
    a->devices[3].sense.ascq = 0x00;
    a->devices[3].prevent_removal = true;
    a->devices[3].block_size = 512; // A/UX switches the CD to 512-byte blocks
    a->loopback = true;
    a->bus.phase = scsi_data_in;
    a->cmd.opcode = 0x28;
    a->cmd.lba = 0x1234;

    cp_reset();
    scsi_checkpoint(a, (checkpoint_t *)1);
    cp_rewind();

    scsi_t *b = scsi_init_named(NULL, "scsi");

    scsi_load(b, (checkpoint_t *)1);
    ASSERT_TRUE(b != NULL);

    ASSERT_EQ_INT(b->devices[3].sense.key, SENSE_UNIT_ATTENTION);
    ASSERT_EQ_INT(b->devices[3].sense.asc, ASC_POWER_ON_OR_RESET);
    ASSERT_EQ_INT(b->devices[3].sense.ascq, 0x00);
    ASSERT_TRUE(b->devices[3].unit_attention);
    ASSERT_TRUE(b->devices[3].prevent_removal);
    ASSERT_EQ_INT(b->devices[3].block_size, 512);
    ASSERT_EQ_INT(b->devices[3].default_block_size, 2048); // what a reset restores to
    ASSERT_TRUE(b->loopback);
    ASSERT_EQ_INT(b->bus.phase, scsi_data_in);
    ASSERT_EQ_INT(b->cmd.opcode, 0x28);
    ASSERT_EQ_INT(b->cmd.lba, 0x1234);

    scsi_delete(b);
    scsi_delete(a);
}

// A DATA OUT that has been commanded but not yet settled.  This used to be
// three fields recording a held "primer" byte and the CPU program counter that
// wrote it; the chip no longer looks at the program counter, and the state that
// matters now belongs to the BUS: the target has taken the command and is
// preparing, with REQ low until it is ready.  A checkpoint taken in that window
// has to come back in it, or the restored machine starts accepting payload the
// target never asked for.
TEST(test_a_pending_data_out_settle_survives_a_round_trip) {
    scsi_t *a = scsi_init_named(NULL, "scsi");
    ASSERT_TRUE(scsi_5380_attach(a) != NULL);
    a->bus.phase = scsi_data_out; // phase lines valid...
    a->bus.data_out_pending = true;
    a->bus.data_out_ready_cy = 0x1234ABCDu;
    a->bus.req = false;

    cp_reset();
    scsi_checkpoint(a, (checkpoint_t *)1);
    cp_rewind();

    scsi_t *b = scsi_init_named(NULL, "scsi");
    ASSERT_TRUE(scsi_5380_attach(b) != NULL);
    scsi_load(b, (checkpoint_t *)1);

    ASSERT_EQ_INT((int)b->bus.phase, (int)scsi_data_out);
    ASSERT_TRUE(b->bus.data_out_pending);
    ASSERT_TRUE(b->bus.data_out_ready_cy == 0x1234ABCDu);
    ASSERT_TRUE(!b->bus.req); // still not asking for data

    scsi_delete(a);
    scsi_delete(b);
}

// The 5380's own block: pin levels and the pseudo-DMA gates.  Losing these
// restores a chip that says it is driving no interrupt and has no transfer in
// flight, whatever it was actually doing.
TEST(test_5380_state_survives_a_round_trip) {
    scsi_t *a = scsi_init_named(NULL, "scsi");
    ASSERT_TRUE(scsi_5380_attach(a) != NULL);
    a->chip5380->reg.mr = MR_DMA;
    a->chip5380->reg.icr = ICR_ACK;
    a->chip5380->end_of_dma = true;
    a->chip5380->dma_write_armed = true;
    a->chip5380->cdr_idx = 2;
    a->chip5380->irq_active = true; // the IRQ pin as the chip drives it

    cp_reset();
    scsi_checkpoint(a, (checkpoint_t *)1);
    cp_rewind();

    scsi_t *b = scsi_init_named(NULL, "scsi");
    ASSERT_TRUE(scsi_5380_attach(b) != NULL);
    scsi_load(b, (checkpoint_t *)1);

    ASSERT_EQ_INT(b->chip5380->reg.mr, MR_DMA);
    ASSERT_EQ_INT(b->chip5380->reg.icr, ICR_ACK);
    ASSERT_TRUE(b->chip5380->end_of_dma);
    ASSERT_TRUE(b->chip5380->dma_write_armed);
    ASSERT_EQ_INT(b->chip5380->cdr_idx, 2);
    // The pin levels are the chip's saved state, restored exactly (the IRQ
    // and DRQ lines are computed from them); the load recomputes nothing and
    // calls no receiver (N5)
    ASSERT_TRUE(b->chip5380->irq_active);
    ASSERT_TRUE(line_get(ncr5380_irq_line(b)));
    ASSERT_TRUE(!line_get(ncr5380_drq_line(b)));

    scsi_delete(b);
    scsi_delete(a);
}

// buf.max/size/pos are file content.  The staging writes index data[size++]
// while size < max, so a restored max beyond the allocation was an OOB heap
// write: the buffer must cover max, and an inconsistent triple must fail.
TEST(test_restored_transfer_buffer_covers_its_max) {
    scsi_t *a = scsi_init_named(NULL, "scsi");
    a->bus.phase = scsi_data_out;
    a->buf.max = a->buf.cap * 4; // as if a large WRITE(10) were mid-DATA-OUT
    a->buf.size = 0;
    a->buf.pos = 0;

    cp_reset();
    scsi_checkpoint(a, (checkpoint_t *)1);
    cp_rewind();
    g_cp_errors = 0;
    scsi_t *b = scsi_init_named(NULL, "scsi");
    scsi_load(b, (checkpoint_t *)1);
    ASSERT_EQ_INT(g_cp_errors, 0);
    ASSERT_TRUE(b->buf.cap >= b->buf.max);
    scsi_delete(b);

    a->buf.max = 8;
    a->buf.size = 16; // more staged than the phase asked for
    cp_reset();
    scsi_checkpoint(a, (checkpoint_t *)1);
    cp_rewind();
    b = scsi_init_named(NULL, "scsi");
    scsi_load(b, (checkpoint_t *)1);
    ASSERT_EQ_INT(g_cp_errors, 1);
    ASSERT_TRUE(b->buf.size == 0 && b->buf.cap >= b->buf.max);
    g_cp_errors = 0;

    scsi_delete(b);
    a->buf.max = a->buf.size = 0;
    scsi_delete(a);
}

// A bus with no 5380 -- a Quadra, a PowerMac -- writes no chip block, and the
// restore must not go looking for one.
TEST(test_busless_round_trip_is_symmetric) {
    scsi_t *a = scsi_init_named(NULL, "scsi");
    scsi_add_device(a, 0, "GS", "SCRATCH", "1.0", NULL, scsi_dev_hd, 512, false);
    a->devices[0].sense.key = SENSE_NOT_READY;
    a->devices[0].sense.asc = ASC_SONY_CADDY_NOT_INSERTED;

    cp_reset();
    scsi_checkpoint(a, (checkpoint_t *)1);
    size_t written = s_cp_w;
    cp_rewind();

    scsi_t *b = scsi_init_named(NULL, "scsi");

    scsi_load(b, (checkpoint_t *)1);
    ASSERT_EQ_INT(b->devices[0].sense.key, SENSE_NOT_READY);
    ASSERT_EQ_INT(b->devices[0].sense.asc, ASC_SONY_CADDY_NOT_INSERTED);
    ASSERT_TRUE(b->chip5380 == NULL);
    // The whole stream was consumed: no chip block was written, and none read.
    ASSERT_TRUE(s_cp_r == written);

    scsi_delete(b);
    scsi_delete(a);
}

// ============================================================================
// No host pointers in the stream
// ============================================================================
//
// scsi_53c96_checkpoint wrote sizeof(*c) -- the whole struct, pointers and all.
// The restore overwrote them coming back in, so it was never unsafe, but it put
// ASLR-dependent host addresses in the file: measured at 32 of 88 bytes on a
// Quadra.  The same machine saved twice produced different files, so "save,
// save again, diff" could not verify anything.
//
// The struct was already ordered plain-data-first; only the bound was wrong.

// Does the recorded stream contain this pointer's bytes anywhere?
static bool stream_contains_pointer(const void *p) {
    uintptr_t v = (uintptr_t)p;
    if (!v)
        return false; // a NULL is not a leak
    for (size_t i = 0; i + sizeof(v) <= s_cp_w; i++)
        if (memcmp(s_cp_buf + i, &v, sizeof(v)) == 0)
            return true;
    return false;
}

static void dummy_irq(void *ctx, bool level) {
    (void)ctx, (void)level;
}

TEST(test_53c96_writes_no_host_pointers) {
    scsi_t *bus = scsi_init_named(NULL, "scsi");
    scsi_53c96_t *c = scsi_53c96_init(NULL, 25000000);
    ASSERT_TRUE(c != NULL);
    scsi_53c96_attach_bus(c, bus);
    line_connect(scsi_53c96_irq_line(c), dummy_irq, bus, NULL);

    cp_reset();
    scsi_53c96_checkpoint(c, (checkpoint_t *)1);

    // Every pointer the chip is holding, and the chip's own address.
    ASSERT_TRUE(!stream_contains_pointer(bus));
    ASSERT_TRUE(!stream_contains_pointer((void *)(uintptr_t)dummy_irq));
    ASSERT_TRUE(!stream_contains_pointer(c));

    scsi_53c96_delete(c);
    scsi_delete(bus);
}

// ...and the programmer-visible state still survives, so the narrower bound did
// not cost anything.  Driven through the register file, because struct
// scsi_53c96 is private to its translation unit -- which is the right way to
// test it anyway: these are the bytes a driver can actually observe.
TEST(test_53c96_state_survives_a_round_trip) {
    scsi_53c96_t *a = scsi_53c96_init(NULL, 25000000);
    ASSERT_TRUE(a != NULL);
    scsi_53c96_write(a, 0x8, 0x47); // Config 1: bus ID + parity enables
    scsi_53c96_write(a, 0xB, 0x08); // Config 2: SCSI-2 features
    scsi_53c96_write(a, 0xC, 0x04); // Config 3
    scsi_53c96_write(a, 0x0, 0x34); // transfer count low
    scsi_53c96_write(a, 0x1, 0x12); // transfer count high

    cp_reset();
    scsi_53c96_checkpoint(a, (checkpoint_t *)1);
    cp_rewind();

    scsi_53c96_t *b = scsi_53c96_init(NULL, 25000000);
    scsi_53c96_load(b, (checkpoint_t *)1);
    ASSERT_TRUE(b != NULL);
    ASSERT_EQ_INT(scsi_53c96_read(b, 0x8), 0x47);
    ASSERT_EQ_INT(scsi_53c96_read(b, 0xB), 0x08);
    ASSERT_EQ_INT(scsi_53c96_read(b, 0xC), 0x04);

    scsi_53c96_delete(b);
    scsi_53c96_delete(a);
}

// The selection time-out is one event of the bus, which calls its parent
// controller's class operation when it fires (scsi_set_controller).  Across a
// checkpoint the pending event in the scheduler's block is the armed state:
// the bus writes nothing for it -- no callback, no context -- and nothing on
// a load forgets it (N4).  With no scheduler (this suite) the controller is
// told at once.
static int s_timed_out;
static void *s_timed_out_chip;
static void controller_timed_out(void *chip) {
    s_timed_out++;
    s_timed_out_chip = chip;
}
static const scsi_controller_ops_t test_controller = {.select_timed_out = controller_timed_out};

TEST(test_select_timeout_is_the_bus_event_and_saves_nothing) {
    scsi_t *a = scsi_init_named(NULL, "scsi");
    ASSERT_TRUE(a != NULL);
    static int chip;
    scsi_set_controller(a, &chip, &test_controller);
    s_timed_out = 0;
    scsi_bus_arm_select_timeout(a, 250000000ull);
    ASSERT_EQ_INT(s_timed_out, 1);
    ASSERT_TRUE(s_timed_out_chip == &chip);

    cp_reset();
    scsi_checkpoint(a, (checkpoint_t *)1);
    // Neither the controller nor its operations reached the stream.
    ASSERT_TRUE(!stream_contains_pointer(&chip));
    ASSERT_TRUE(!stream_contains_pointer(&test_controller));
    ASSERT_TRUE(!stream_contains_pointer((void *)(uintptr_t)controller_timed_out));

    cp_rewind();
    scsi_t *b = scsi_init_named(NULL, "scsi");
    scsi_set_controller(b, &chip, &test_controller); // static wiring: the build's
    scsi_load(b, (checkpoint_t *)1);
    ASSERT_TRUE(scsi_controller(b) == &chip); // the load leaves the wiring alone
    scsi_bus_arm_select_timeout(b, 0);
    ASSERT_EQ_INT(s_timed_out, 2);

    scsi_delete(b);
    scsi_delete(a);
}

// A restore brings the bus's CD-ROM drives back from the bus's own block:
// nothing re-seats them, and a bus saved without one restores without one.
TEST(test_a_restore_brings_the_cd_drives_back) {
    static const scsi_cd_drive_t drive = {
        .vendor = "SONY", .product = "CD-ROM CDU-8002", .revision = "1.8g", .block_size = 2048};
    scsi_t *a = scsi_init_named(NULL, "scsi");
    ASSERT_TRUE(a != NULL);
    scsi_add_cd_drive(a, 3, &drive);
    cp_reset();
    scsi_checkpoint(a, (checkpoint_t *)1);
    cp_rewind();
    g_cp_errors = 0;
    scsi_t *b = scsi_init_named(NULL, "scsi");
    scsi_load(b, (checkpoint_t *)1);
    ASSERT_TRUE(b != NULL);
    ASSERT_EQ_INT(g_cp_errors, 0);
    ASSERT_TRUE(b->devices[3].type == scsi_dev_cdrom);
    scsi_delete(b);
    scsi_delete(a);

    scsi_t *c = scsi_init_named(NULL, "scsi"); // a bus with no CD drive
    ASSERT_TRUE(c != NULL);
    cp_reset();
    scsi_checkpoint(c, (checkpoint_t *)1);
    cp_rewind();
    scsi_t *d = scsi_init_named(NULL, "scsi");
    scsi_load(d, (checkpoint_t *)1);
    ASSERT_TRUE(d != NULL);
    ASSERT_EQ_INT(g_cp_errors, 0);
    ASSERT_TRUE(d->devices[3].type != scsi_dev_cdrom);
    scsi_delete(d);
    scsi_delete(c);
}

// A drive's model is a construction parameter (the description's): the build
// seats it (scsi_add_cd_drive) and the load keeps it, re-deriving nothing
// from the saved INQUIRY identity (N2).  A bus built without that drive gets
// no model back from a block that names one.
TEST(test_a_restore_keeps_the_cd_drive_model) {
    scsi_t *a = scsi_init_named(NULL, "scsi");
    ASSERT_TRUE(a != NULL);
    scsi_add_cd_drive(a, 3, &scsi_cd_drive_applecd_600i);
    cp_reset();
    scsi_checkpoint(a, (checkpoint_t *)1);
    cp_rewind();
    g_cp_errors = 0;
    scsi_t *b = scsi_init_named(NULL, "scsi");
    scsi_add_cd_drive(b, 3, &scsi_cd_drive_applecd_600i); // as the build seats it
    scsi_load(b, (checkpoint_t *)1);
    ASSERT_TRUE(b != NULL);
    ASSERT_EQ_INT(g_cp_errors, 0);
    ASSERT_TRUE(scsi_cd_drive_at(b, 3) == &scsi_cd_drive_applecd_600i);
    ASSERT_TRUE(scsi_cd_drive_at(b, 0) == NULL); // not a CD-ROM drive
    scsi_delete(b);

    cp_rewind();
    scsi_t *c = scsi_init_named(NULL, "scsi"); // built without it
    scsi_load(c, (checkpoint_t *)1);
    ASSERT_TRUE(scsi_cd_drive_at(c, 3) == NULL);
    scsi_delete(c);
    scsi_delete(a);
}

// Nothing is back-filled: a device record with a zero block size and no
// type comes back exactly so (the "backward compat" defaults, N1, are gone).
TEST(test_a_load_backfills_nothing) {
    scsi_t *a = scsi_init_named(NULL, "scsi");
    memcpy(a->devices[2].vendor_id, "GS      ", 8);
    a->devices[2].type = scsi_dev_none;
    a->devices[2].block_size = 0;
    a->devices[2].default_block_size = 0;
    cp_reset();
    scsi_checkpoint(a, (checkpoint_t *)1);
    cp_rewind();
    scsi_t *b = scsi_init_named(NULL, "scsi");
    scsi_load(b, (checkpoint_t *)1);
    ASSERT_TRUE(b->devices[2].type == scsi_dev_none);
    ASSERT_EQ_INT(b->devices[2].block_size, 0);
    ASSERT_EQ_INT(b->devices[2].default_block_size, 0);
    ASSERT_TRUE(!scsi_device_medium_present(b, 2)); // derived: no image
    scsi_delete(b);
    scsi_delete(a);
}

int main(void) {
    RUN(test_device_state_survives_a_round_trip);
    RUN(test_a_restore_brings_the_cd_drives_back);
    RUN(test_a_restore_keeps_the_cd_drive_model);
    RUN(test_a_load_backfills_nothing);
    RUN(test_a_pending_data_out_settle_survives_a_round_trip);
    RUN(test_5380_state_survives_a_round_trip);
    RUN(test_restored_transfer_buffer_covers_its_max);
    RUN(test_busless_round_trip_is_symmetric);
    RUN(test_53c96_writes_no_host_pointers);
    RUN(test_53c96_state_survives_a_round_trip);
    RUN(test_select_timeout_is_the_bus_event_and_saves_nothing);
    printf("All scsi_checkpoint tests passed\n");
    return 0;
}
