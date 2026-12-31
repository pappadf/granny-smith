// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
//
// CD-ROM transfer-size tests for the SCSI target stack.
//
// A limit only a CD-ROM can reach.  READ(6) carries an 8-bit transfer length
// (0 meaning 256 blocks).  BUF_LIMIT (256 * 512) is exactly the most a READ(6)
// can ask for at a hard disk's 512-byte blocks — but a CD-ROM's blocks are
// 2048 bytes, so the same block count is four times larger, and a READ(6) of
// more than 64 blocks must not be refused.  Booting System 7.5.3 from a
// pressed Apple CD reads `lba=2531 tl=124`, a 248 KB read, and the System
// reports a refused read as "Not enough memory is available".
//
// Every image in gs-test-data is mastered at 512 bytes/block, so no
// integration row can reach this; hence a unit test.  It drives the real
// scsi.c/scsi_cdrom.c stack over a temp file through the external-initiator
// API — the same entry the 53C96 bus master uses.

#include "cpu.h"
#include "image.h"
#include "memory.h"
#include "scsi.h"
#include "scsi_internal.h"
#include "system.h"
#include "test_assert.h"
#include "via.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// A 5380 DMA send that waits out the target's settle charges memory_io_penalty;
// cpi_x256 == 0 makes it a no-op.
sprint_io_t g_sprint_io;

// ============================================================
// Link stubs
// ============================================================
// scsi.c registers an object-model node and carries shell-facing helpers, so
// it references the wider emulator.  None of that is on the path this test
// drives (select -> CDB -> data-in), so the references are satisfied here
// rather than by linking system.c and pulling in the whole machine.

// The active machine, as scsi.c asks for it: none in this suite.
config_t *system_config(void) {
    return NULL;
}

// The machine has not run: a hard disk may be ejected.
const char *system_hd_eject_refusal(void) {
    return NULL;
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
// The bus-explicit forms, which `scsi.attach_hd` / `scsi.attach_cdrom` call
// so a machine with more than one visible SCSI bus (the Apple Network
// Servers' two fast/wide channels) can attach to the one it was asked for.
int system_hd_attach_on(struct scsi *bus, const char *path, int scsi_id) {
    (void)bus, (void)path, (void)scsi_id;
    return -1;
}
bool system_attach_scsi_cdrom(struct config *restrict config, struct scsi *bus, const char *filename, int scsi_id) {
    (void)config, (void)bus, (void)filename, (void)scsi_id;
    return false;
}

#define CD_BLOCK  2048u
#define CD_BLOCKS 4096u // 8 MB of scratch medium
#define TARGET    3

// A scratch disc whose every block is stamped with its own LBA, so a read can
// be checked for landing at the right offset as well as the right length.
static char g_path[] = "/tmp/gs-scsi-cdrom-XXXXXX";

static void make_disc(void) {
    int fd = mkstemp(g_path);
    ASSERT_TRUE(fd >= 0);
    uint8_t *blk = calloc(1, CD_BLOCK);
    ASSERT_TRUE(blk != NULL);
    for (uint32_t lba = 0; lba < CD_BLOCKS; lba++) {
        blk[0] = (uint8_t)(lba >> 24);
        blk[1] = (uint8_t)(lba >> 16);
        blk[2] = (uint8_t)(lba >> 8);
        blk[3] = (uint8_t)lba;
        ASSERT_TRUE(write(fd, blk, CD_BLOCK) == (ssize_t)CD_BLOCK);
    }
    free(blk);
    close(fd);
}

// Issue an n-byte CDB and return the phase the target moved to.  Used for the
// commands whose payload does not matter.
static int issue_cdb(scsi_t *scsi, const uint8_t *cdb, int n) {
    ASSERT_TRUE(scsi_external_select(scsi, TARGET));
    for (int i = 0; i < n; i++)
        scsi_push_data_out_byte(scsi, cdb[i]);
    int phase = scsi_get_bus_phase(scsi);
    if (phase == scsi_status) {
        scsi_external_status_byte(scsi);
        scsi_external_message_byte(scsi);
    }
    scsi_external_release(scsi);
    return phase;
}
static int issue_cdb6(scsi_t *scsi, const uint8_t cdb[6]) {
    return issue_cdb(scsi, cdb, 6);
}

static scsi_t *attach_disc(void) {
    scsi_t *scsi = scsi_init_named(NULL, NULL, "scsi");
    ASSERT_TRUE(scsi != NULL);
    image_t *img = image_open_readonly(g_path);
    ASSERT_TRUE(img != NULL);
    scsi_add_device(scsi, TARGET, "SONY", "CD-ROM CDU-8002", "1.8g", img, scsi_dev_cdrom, CD_BLOCK, true);
    // A freshly loaded medium raises UNIT ATTENTION, so the first command off
    // any initiator comes back CHECK CONDITION.  Burn it with TEST UNIT READY
    // the way a real driver does, so the reads below start from a clean bus.
    const uint8_t tur[6] = {0x00, 0, 0, 0, 0, 0};
    issue_cdb6(scsi, tur);
    issue_cdb6(scsi, tur);
    return scsi;
}

// Issue READ(6) for `tl` blocks at `lba` and drain whatever the target
// delivers.  Returns the byte count; the caller checks it against the request.
// `first` receives the first four bytes so the landing offset is verifiable.
static size_t read6(scsi_t *scsi, uint32_t lba, uint8_t tl, uint8_t first[4]) {
    ASSERT_TRUE(scsi_external_select(scsi, TARGET));
    ASSERT_EQ_INT(scsi_command, scsi_get_bus_phase(scsi));

    // READ(6): opcode, LBA[20:16], LBA[15:8], LBA[7:0], length, control.
    const uint8_t cdb[6] = {0x08, (uint8_t)((lba >> 16) & 0x1F), (uint8_t)(lba >> 8), (uint8_t)lba, tl, 0x00};
    for (int i = 0; i < 6; i++)
        scsi_push_data_out_byte(scsi, cdb[i]);

    // A refused read lands in STATUS with CHECK CONDITION instead of DATA-IN.
    if (scsi_get_bus_phase(scsi) != scsi_data_in) {
        scsi_external_release(scsi);
        return 0;
    }

    size_t n = 0;
    uint8_t b;
    while (scsi_pop_data_in_byte(scsi, &b)) {
        if (n < 4 && first)
            first[n] = b;
        n++;
    }
    scsi_external_data_in_complete(scsi);
    scsi_external_release(scsi);
    return n;
}

// 64 blocks * 2048 = 131072 — exactly BUF_LIMIT.  Pins the boundary from
// below.
// A configuration's CD-ROM drive is built with its bus: the machine's drive
// model, empty, at its target from power-on -- nothing seats it afterwards.
TEST(cd_drive_is_built_with_the_bus) {
    static const scsi_cd_drive_t drive = {
        .vendor = "SONY", .product = "CD-ROM CDU-8002", .revision = "1.8g", .block_size = CD_BLOCK};
    scsi_t *scsi = scsi_init_named(NULL, NULL, "scsi");
    scsi_add_cd_drive(scsi, 3, &drive);
    ASSERT_TRUE(scsi != NULL);
    ASSERT_TRUE(scsi_device_present(scsi, 3));
    ASSERT_TRUE(scsi->devices[3].type == scsi_dev_cdrom);
    ASSERT_TRUE(!scsi_device_medium_present(scsi, 3));
    ASSERT_TRUE(memcmp(scsi->devices[3].vendor_id, "SONY    ", 8) == 0);
    ASSERT_TRUE(!scsi_device_present(scsi, 0));
    scsi_delete(scsi);
}

TEST(read6_at_buf_limit) {
    scsi_t *scsi = attach_disc();
    uint8_t first[4] = {0};
    size_t n = read6(scsi, 100, 64, first);
    ASSERT_EQ_INT(64 * CD_BLOCK, (int)n);
    ASSERT_EQ_INT(100, (int)((first[0] << 24) | (first[1] << 16) | (first[2] << 8) | first[3]));
    scsi_delete(scsi);
}

// 124 blocks * 2048 = 253952, just under 2x BUF_LIMIT.  This is the exact
// request the 7.5.3 CD boot makes.
TEST(read6_over_buf_limit_cdrom) {
    scsi_t *scsi = attach_disc();
    uint8_t first[4] = {0};
    size_t n = read6(scsi, 2531, 124, first);
    ASSERT_EQ_INT(124 * CD_BLOCK, (int)n);
    ASSERT_EQ_INT(2531, (int)((first[0] << 24) | (first[1] << 16) | (first[2] << 8) | first[3]));
    scsi_delete(scsi);
}

// The ceiling: transfer length 0 means 256 blocks, 512 KB at 2048-byte
// blocks — four times BUF_LIMIT and the largest a READ(6) can express.
TEST(read6_max_blocks_cdrom) {
    scsi_t *scsi = attach_disc();
    uint8_t first[4] = {0};
    size_t n = read6(scsi, 1000, 0, first);
    ASSERT_EQ_INT(256 * CD_BLOCK, (int)n);
    ASSERT_EQ_INT(1000, (int)((first[0] << 24) | (first[1] << 16) | (first[2] << 8) | first[3]));
    scsi_delete(scsi);
}

// Out-of-range must still be refused — growing the buffer must not have turned
// the bounds check into a read past the end of the medium.
// INQUIRY: what the target has, and only pages it actually has.
//
// The allocation length is a ceiling — "the target shall terminate the DATA
// IN phase when it has transferred all available data" — so a driver that
// offers 255 bytes gets the 36 this model builds, and the additional-length
// byte has to agree with that.  AIX's `pscsidd` opens with exactly that
// command.
TEST(inquiry_standard_is_36_bytes) {
    scsi_t *scsi = attach_disc();
    ASSERT_TRUE(scsi_external_select(scsi, TARGET));
    const uint8_t cdb[6] = {0x12, 0x00, 0x00, 0x00, 0xFF, 0x00};
    for (int i = 0; i < 6; i++)
        scsi_push_data_out_byte(scsi, cdb[i]);
    ASSERT_EQ_INT(scsi_data_in, scsi_get_bus_phase(scsi));
    uint8_t buf[64] = {0};
    size_t n = 0;
    uint8_t b;
    while (scsi_pop_data_in_byte(scsi, &b)) {
        if (n < sizeof(buf))
            buf[n] = b;
        n++;
    }
    scsi_external_data_in_complete(scsi);
    scsi_external_release(scsi);
    ASSERT_EQ_INT(36, (int)n);
    ASSERT_EQ_INT(0x05, buf[0]); // CD-ROM
    ASSERT_EQ_INT(0x80, buf[1]); // removable
    ASSERT_EQ_INT(0x1F, buf[4]); // additional length: 31 more -> 36 total
}

// EVPD asks for a VITAL PRODUCT DATA page, and answering with the standard
// data is not a harmless approximation: the initiator parses the reply as
// the page it asked for.  A page this model does not have must be refused —
// SCSI-2 §8.2.5.1, ILLEGAL REQUEST / INVALID FIELD IN CDB.  AIX asks for
// page $C7 while configuring the device.
TEST(inquiry_evpd_unsupported_page_is_refused) {
    scsi_t *scsi = attach_disc();
    const uint8_t cdb[6] = {0x12, 0x01, 0xC7, 0x00, 0xFF, 0x00};
    ASSERT_EQ_INT(scsi_status, issue_cdb6(scsi, cdb));
}

// Page $00 is the list of supported pages, and this model supports exactly
// one: page $00.
TEST(inquiry_evpd_page_zero_lists_itself) {
    scsi_t *scsi = attach_disc();
    ASSERT_TRUE(scsi_external_select(scsi, TARGET));
    const uint8_t cdb[6] = {0x12, 0x01, 0x00, 0x00, 0xFF, 0x00};
    for (int i = 0; i < 6; i++)
        scsi_push_data_out_byte(scsi, cdb[i]);
    ASSERT_EQ_INT(scsi_data_in, scsi_get_bus_phase(scsi));
    uint8_t buf[8] = {0};
    size_t n = 0;
    uint8_t b;
    while (scsi_pop_data_in_byte(scsi, &b)) {
        if (n < sizeof(buf))
            buf[n] = b;
        n++;
    }
    scsi_external_data_in_complete(scsi);
    scsi_external_release(scsi);
    ASSERT_EQ_INT(5, (int)n);
    ASSERT_EQ_INT(0x05, buf[0]); // CD-ROM
    ASSERT_EQ_INT(0x00, buf[1]); // page code $00
    ASSERT_EQ_INT(0x01, buf[3]); // one page in the list
    ASSERT_EQ_INT(0x00, buf[4]); // ...page $00
}

TEST(read6_past_end_still_refused) {
    scsi_t *scsi = attach_disc();
    size_t n = read6(scsi, CD_BLOCKS - 4, 200, NULL);
    ASSERT_EQ_INT(0, (int)n);
    scsi_delete(scsi);
}

// ===========================================================================
// UNIT ATTENTION must report the cause that was staged, and removal is not
// one of the causes at all.
// ===========================================================================
//
// AUTHORITY: Sony CDU-541 SCSI manual S4.1.3 -- the drive these tests seat is
// a SONY CD-ROM CDU-8002 (the AppleCD SC Plus), so its sense vocabulary is the
// one that applies, not SCSI-2's.  The unit attention condition arises on power-on, a
// reset, "the insertion of a caddy with the successful recovery of the table
// of contents", or MODE SELECT from another initiator.  Its UNIT ATTENTION
// (6h) table holds exactly three codes: 0x28 caddy inserted, 0x29 power-on or
// reset, 0x2A mode parameters changed.  Removal appears in neither list, and
// 0x3A does not appear anywhere in this drive's sense tables -- an empty bay
// is NOT READY (2h) with vendor code 0xB0, "Caddy not inserted in drive".

// Read one sense block with REQUEST SENSE.  Exempt from the UNIT ATTENTION
// gate, so it reports without being swallowed.
static void request_sense(scsi_t *scsi, uint8_t out[18]) {
    ASSERT_TRUE(scsi_external_select(scsi, TARGET));
    const uint8_t cdb[6] = {0x03, 0, 0, 0, 18, 0};
    for (int i = 0; i < 6; i++)
        scsi_push_data_out_byte(scsi, cdb[i]);
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_data_in);
    size_t n = 0;
    uint8_t b;
    while (scsi_pop_data_in_byte(scsi, &b))
        if (n < 18)
            out[n++] = b;
    scsi_external_data_in_complete(scsi);
    scsi_external_release(scsi);
}

// Issue START/STOP UNIT.  flags bit 0 = Start, bit 1 = LoEj, so 0x02 is
// "stop and eject" (CDU-541 manual S5.2.33).
static int start_stop(scsi_t *scsi, uint8_t flags) {
    const uint8_t cdb[6] = {0x1B, 0, 0, 0, flags, 0};
    return issue_cdb6(scsi, cdb);
}

// A freshly inserted disc reports 0x28 "caddy inserted" -- not a hardcoded
// constant, but the cause staged at the point of insertion.
TEST(unit_attention_on_insert_reports_caddy_inserted) {
    scsi_t *scsi = scsi_init_named(NULL, NULL, "scsi");
    ASSERT_TRUE(scsi != NULL);
    image_t *img = image_open_readonly(g_path);
    ASSERT_TRUE(img != NULL);
    scsi_add_device(scsi, TARGET, "SONY", "CD-ROM CDU-8002", "1.8g", img, scsi_dev_cdrom, CD_BLOCK, true);

    uint8_t sense[18] = {0};
    request_sense(scsi, sense);
    ASSERT_EQ_INT(sense[2] & 0x0F, SENSE_UNIT_ATTENTION);
    ASSERT_EQ_INT(sense[12], 0x28); // not ready to ready transition
    ASSERT_EQ_INT(sense[13], 0x00);
    scsi_delete(scsi);
}

// Removal raises no unit attention at all (0x28 would tell a guest that had
// just ejected a disc that one had arrived), and the empty bay is reported
// as the persistent NOT READY condition the drive actually uses.
TEST(eject_reports_not_ready_not_media_arrived) {
    scsi_t *scsi = attach_disc();

    ASSERT_EQ_INT(start_stop(scsi, 0x02), scsi_status); // stop + LoEj = eject
    ASSERT_TRUE(!scsi_device_medium_present(scsi, TARGET));

    const uint8_t tur[6] = {0x00, 0, 0, 0, 0, 0};
    issue_cdb6(scsi, tur);

    uint8_t sense[18] = {0};
    request_sense(scsi, sense);
    ASSERT_EQ_INT(sense[2] & 0x0F, SENSE_NOT_READY);
    ASSERT_EQ_INT(sense[12], ASC_SONY_CADDY_NOT_INSERTED); // 0xB0, not 0x3A
    scsi_delete(scsi);
}

// Apple's driver ejects an AppleCD SC's disc with the vendor EJECT DISC (C0h):
// refused while removal is prevented, done after an ALLOW.
TEST(vendor_eject_disc) {
    scsi_t *scsi = attach_disc();
    const uint8_t prevent[6] = {0x1E, 0, 0, 0, 1, 0};
    const uint8_t allow[6] = {0x1E, 0, 0, 0, 0, 0};
    const uint8_t eject[10] = {0xC0};
    issue_cdb6(scsi, prevent);
    issue_cdb(scsi, eject, 10);
    ASSERT_TRUE(scsi_device_medium_present(scsi, TARGET));
    uint8_t sense[18] = {0};
    request_sense(scsi, sense);
    ASSERT_EQ_INT(sense[2] & 0x0F, SENSE_ILLEGAL_REQUEST);
    ASSERT_EQ_INT(sense[12], ASC_SONY_PREVENT_BIT_SET);
    issue_cdb6(scsi, allow);
    issue_cdb(scsi, eject, 10);
    ASSERT_TRUE(!scsi_device_medium_present(scsi, TARGET));
    scsi_delete(scsi);
}

// UNIT ATTENTION is a one-shot cleared by the first CHECK CONDITION; NOT READY
// is a state.  Modelling an empty bay as the former meant the second command
// after an eject succeeded against a drive with no disc in it.  Every command
// that needs the medium must keep failing for as long as the bay is empty.
TEST(empty_bay_keeps_failing_not_just_once) {
    scsi_t *scsi = attach_disc();
    ASSERT_EQ_INT(start_stop(scsi, 0x02), scsi_status);

    const uint8_t tur[6] = {0x00, 0, 0, 0, 0, 0};
    for (int i = 0; i < 4; i++) {
        issue_cdb6(scsi, tur);
        uint8_t sense[18] = {0};
        request_sense(scsi, sense);
        ASSERT_EQ_INT(sense[2] & 0x0F, SENSE_NOT_READY);
    }
    scsi_delete(scsi);
}

// CDU-541 S4.1.3: "If an STOP UNIT command (with LoEj set) is received from an
// initiator with a pending unit attention condition the controller will
// perform the command and will not clear the unit attention condition."  A
// Sony extension -- ANSI X3.131-1986 S6.1.3 has no such carve-out.  Without it,
// ejecting a disc that was only just inserted fails, swallowed by the insert's
// own still-pending attention.
TEST(eject_is_exempt_from_pending_unit_attention) {
    scsi_t *scsi = scsi_init_named(NULL, NULL, "scsi");
    ASSERT_TRUE(scsi != NULL);
    image_t *img = image_open_readonly(g_path);
    ASSERT_TRUE(img != NULL);
    scsi_add_device(scsi, TARGET, "SONY", "CD-ROM CDU-8002", "1.8g", img, scsi_dev_cdrom, CD_BLOCK, true);
    // UNIT ATTENTION deliberately left pending -- no command burns it first.

    ASSERT_EQ_INT(start_stop(scsi, 0x02), scsi_status);

    // The eject must have actually happened, not been swallowed by the gate.
    ASSERT_TRUE(!scsi_device_medium_present(scsi, TARGET));

    // ...and it must NOT have cleared the attention: S4.1.3 says the controller
    // "will perform the command and will not clear the unit attention
    // condition".  So the insert's 0x28 is still owed to the next command.
    const uint8_t tur[6] = {0x00, 0, 0, 0, 0, 0};
    issue_cdb6(scsi, tur);
    uint8_t sense[18] = {0};
    request_sense(scsi, sense);
    ASSERT_EQ_INT(sense[2] & 0x0F, SENSE_UNIT_ATTENTION);
    ASSERT_EQ_INT(sense[12], 0x28);

    // Only once that is burned does the empty bay show through.
    issue_cdb6(scsi, tur);
    request_sense(scsi, sense);
    ASSERT_EQ_INT(sense[2] & 0x0F, SENSE_NOT_READY);
    ASSERT_EQ_INT(sense[12], ASC_SONY_CADDY_NOT_INSERTED);
    scsi_delete(scsi);
}

// INQUIRY is exempt in both the ANSI text and Sony's, and must NOT clear the
// condition -- the attention still has to be reported to the next real command.
TEST(inquiry_does_not_clear_unit_attention) {
    scsi_t *scsi = scsi_init_named(NULL, NULL, "scsi");
    ASSERT_TRUE(scsi != NULL);
    image_t *img = image_open_readonly(g_path);
    ASSERT_TRUE(img != NULL);
    scsi_add_device(scsi, TARGET, "SONY", "CD-ROM CDU-8002", "1.8g", img, scsi_dev_cdrom, CD_BLOCK, true);

    const uint8_t inq[6] = {0x12, 0, 0, 0, 36, 0};
    ASSERT_EQ_INT(issue_cdb6(scsi, inq), scsi_data_in); // executes normally

    uint8_t sense[18] = {0};
    request_sense(scsi, sense);
    ASSERT_EQ_INT(sense[2] & 0x0F, SENSE_UNIT_ATTENTION); // still pending
    ASSERT_EQ_INT(sense[12], 0x28);
    scsi_delete(scsi);
}

// ===========================================================================
// A refused eject must say the prevent bit is set, not that the drive is
// empty.
// ===========================================================================
//
// AUTHORITY: CDU-541 SCSI manual S5.2.33 -- "If a PREVENT MEDIUM REMOVAL
// command has been issued, a request to eject the disc will be terminated with
// a CHECK CONDITION status.  The sense key will be set to ILLEGAL REQUEST, and
// the additional sense code set to PREVENT BIT SET", which its ILLEGAL REQUEST
// (5h) table numbers 0x80.  0x3A MEDIUM NOT PRESENT -- "the drive is empty" --
// would be the opposite of the truth and a reason for a driver to stop
// retrying.  SCSI-2's 0x53/0x02 is a different vocabulary and
// appears nowhere in this drive's tables.

// PREVENT/ALLOW MEDIUM REMOVAL: CDB byte 4 bit 0 is the prevent bit.
static int prevent_allow(scsi_t *scsi, bool prevent) {
    const uint8_t cdb[6] = {0x1E, 0, 0, 0, (uint8_t)(prevent ? 1 : 0), 0};
    return issue_cdb6(scsi, cdb);
}

TEST(eject_while_prevented_reports_prevent_bit_set) {
    scsi_t *scsi = attach_disc();

    ASSERT_EQ_INT(prevent_allow(scsi, true), scsi_status);
    ASSERT_EQ_INT(start_stop(scsi, 0x02), scsi_status); // eject: must be refused

    // The disc is still in the drive.
    ASSERT_TRUE(scsi_device_medium_present(scsi, TARGET));

    uint8_t sense[18] = {0};
    request_sense(scsi, sense);
    ASSERT_EQ_INT(sense[2] & 0x0F, SENSE_ILLEGAL_REQUEST);
    ASSERT_EQ_INT(sense[12], ASC_SONY_PREVENT_BIT_SET); // 0x80, not 0x3A or 0x53
    ASSERT_EQ_INT(sense[13], 0x00);
    scsi_delete(scsi);
}

// ALLOW must lift the lock, so the same eject then succeeds.  Without this the
// test above would pass against a drive that simply never ejects.
TEST(allow_then_eject_succeeds) {
    scsi_t *scsi = attach_disc();

    ASSERT_EQ_INT(prevent_allow(scsi, true), scsi_status);
    ASSERT_EQ_INT(start_stop(scsi, 0x02), scsi_status);
    ASSERT_TRUE(scsi_device_medium_present(scsi, TARGET));

    ASSERT_EQ_INT(prevent_allow(scsi, false), scsi_status);
    ASSERT_EQ_INT(start_stop(scsi, 0x02), scsi_status);
    ASSERT_TRUE(!scsi_device_medium_present(scsi, TARGET));
    scsi_delete(scsi);
}

// The host's device[N].eject() -- the model of the front-panel button -- had no
// test at all, and honoured no lock: a guest that had locked the drive still
// lost its medium.  S5.2.14 inhibits removal "by use of a command through the
// interface OR BY USE OF THE EJECT BUTTON", so both routes now ask the same
// function and get the same answer.
TEST(host_eject_honours_the_guest_lock) {
    scsi_t *scsi = attach_disc();

    ASSERT_EQ_INT(prevent_allow(scsi, true), scsi_status);
    ASSERT_EQ_INT(scsi_eject_device(scsi, TARGET), -EBUSY); // refused, not -EINVAL or 1
    ASSERT_TRUE(scsi_device_medium_present(scsi, TARGET));

    // And the refusal is the lock, not a broken host path: ALLOW frees it.
    ASSERT_EQ_INT(prevent_allow(scsi, false), scsi_status);
    ASSERT_EQ_INT(scsi_eject_device(scsi, TARGET), 1);
    ASSERT_TRUE(!scsi_device_medium_present(scsi, TARGET));
    scsi_delete(scsi);
}

// The return codes are a contract the object model reads to tell "refused" from
// "invalid id" from "nothing there"; collapsing any pair would make
// scsi.devices.N.eject() report the wrong thing.
TEST(host_eject_return_codes_are_distinct) {
    scsi_t *scsi = attach_disc();

    ASSERT_EQ_INT(scsi_eject_device(scsi, 7), -EINVAL); // 7 is the initiator
    ASSERT_EQ_INT(scsi_eject_device(scsi, -1), -EINVAL); // out of range
    ASSERT_EQ_INT(scsi_eject_device(NULL, TARGET), -EINVAL);
    ASSERT_EQ_INT(scsi_eject_device(scsi, 1), 0); // a slot with no device

    ASSERT_EQ_INT(scsi_eject_device(scsi, TARGET), 1); // the real thing
    ASSERT_EQ_INT(scsi_eject_device(scsi, TARGET), 0); // already empty
    scsi_delete(scsi);
}

// Removal does not lift the lock (S5.2.14 ends it on ALLOW, BUS DEVICE RESET or
// a reset condition -- never on removal), and the model cannot reach a locked
// empty drive by any other route either.
TEST(eject_leaves_no_locked_empty_drive) {
    scsi_t *scsi = attach_disc();

    ASSERT_EQ_INT(prevent_allow(scsi, false), scsi_status);
    ASSERT_EQ_INT(scsi_eject_device(scsi, TARGET), 1);

    // PREVENT on the now-empty drive is refused, so the only way in is shut.
    ASSERT_EQ_INT(prevent_allow(scsi, true), scsi_status);
    uint8_t sense[18] = {0};
    request_sense(scsi, sense);
    ASSERT_EQ_INT(sense[2] & 0x0F, SENSE_NOT_READY);
    scsi_delete(scsi);
}

// CDU-541 S5.2.14: "If a PREVENT MEDIUM REMOVAL command is issued without the
// drive being in the ready condition [the] command will be terminated with a
// CHECK CONDITION status.  The sense key will be set to NOT READY."  The ready
// condition is a caddy inserted with its TOC recovered (S4.1.4).  Locking an
// empty drive is refused: accepted, it would make the next inserted disc
// unejectable for no reason the guest could see.
TEST(prevent_on_empty_drive_is_refused) {
    scsi_t *scsi = attach_disc();
    ASSERT_EQ_INT(start_stop(scsi, 0x02), scsi_status); // eject first
    ASSERT_TRUE(!scsi_device_medium_present(scsi, TARGET));

    ASSERT_EQ_INT(prevent_allow(scsi, true), scsi_status);

    uint8_t sense[18] = {0};
    request_sense(scsi, sense);
    ASSERT_EQ_INT(sense[2] & 0x0F, SENSE_NOT_READY);
    ASSERT_EQ_INT(sense[12], ASC_SONY_CADDY_NOT_INSERTED);
    scsi_delete(scsi);
}

// ALLOW is deliberately NOT refused on an empty drive: S5.2.14's sentence names
// PREVENT only, and a driver tidying up after an eject has every reason to send
// it.
TEST(allow_on_empty_drive_is_accepted) {
    scsi_t *scsi = attach_disc();
    ASSERT_EQ_INT(start_stop(scsi, 0x02), scsi_status);

    // Drain first.  Sense data persists until REQUEST SENSE reads it, so
    // without this the assertion below would be reading whatever the last
    // CHECK CONDITION left behind rather than this command's outcome.
    uint8_t sense[18] = {0};
    request_sense(scsi, sense);

    ASSERT_EQ_INT(prevent_allow(scsi, false), scsi_status);
    request_sense(scsi, sense);
    ASSERT_EQ_INT(sense[2] & 0x0F, 0x00); // NO SENSE: nothing was raised
    scsi_delete(scsi);
}

// ===========================================================================
// An allocation length of zero means zero.
// ===========================================================================
//
// AUTHORITY: the allocation length is a ceiling, never a request.  The CDU-541
// manual S4.2.6 states it once for every CDB that carries one, in the section
// describing "the common parts of the CDB": "An allocation length of zero
// indicates that no sense data will be transferred.  This condition will not be
// considered as an error."  ANSI X3.131-1986 says the same per command --
// INQUIRY (Table 7-8): "An allocation length of zero indicates that no INQUIRY
// data shall be transferred.  This condition shall not be considered as an
// error."
//
// Zero is not the WHOLE response, nor a default (18 for REQUEST SENSE, 36 for
// INQUIRY).
//
// The consequence would not be a wrong byte count but a stuck bus.  A
// handler that armed DATA IN with bytes the initiator never allocated for
// would leave the bus there: every exit from DATA IN is guarded by
// buf.size == 0, so a phase full
// of undrained bytes does not leave on its own.  These tests therefore assert
// the PHASE, not just the length -- a zero-allocation command must land in
// STATUS with no data phase at all.

// Issue a 6-byte CDB with byte 4 as the allocation length; return the phase the
// target ends up in without draining anything.
static int phase_after_cdb6(scsi_t *scsi, const uint8_t cdb[6]) {
    ASSERT_TRUE(scsi_external_select(scsi, TARGET));
    for (int i = 0; i < 6; i++)
        scsi_push_data_out_byte(scsi, cdb[i]);
    int phase = scsi_get_bus_phase(scsi);
    scsi_external_release(scsi);
    return phase;
}

// Same for a 10-byte CDB, whose allocation length is bytes 7-8.
static int phase_after_cdb10(scsi_t *scsi, const uint8_t cdb[10]) {
    ASSERT_TRUE(scsi_external_select(scsi, TARGET));
    for (int i = 0; i < 10; i++)
        scsi_push_data_out_byte(scsi, cdb[i]);
    int phase = scsi_get_bus_phase(scsi);
    scsi_external_release(scsi);
    return phase;
}

TEST(zero_allocation_length_transfers_nothing) {
    scsi_t *scsi = attach_disc();

    // opcode, then the CDB with its allocation length field zeroed.
    const uint8_t inquiry[6] = {0x12, 0, 0, 0, 0, 0};
    const uint8_t mode_sense[6] = {0x1A, 0, 0x3F, 0, 0, 0}; // page 0x3F = all
    const uint8_t request_sense[6] = {0x03, 0, 0, 0, 0, 0};
    ASSERT_EQ_INT(phase_after_cdb6(scsi, inquiry), scsi_status);
    ASSERT_EQ_INT(phase_after_cdb6(scsi, mode_sense), scsi_status);
    ASSERT_EQ_INT(phase_after_cdb6(scsi, request_sense), scsi_status);

    // READ TOC (0x43), READ SUB-CHANNEL (0x42), READ HEADER (0x44) and the
    // Sony READ TOC (0xC1) all carry theirs in bytes 7-8.
    const uint8_t read_toc[10] = {0x43, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    const uint8_t read_subch[10] = {0x42, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    const uint8_t read_header[10] = {0x44, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    const uint8_t read_toc_sony[10] = {0xC1, 0, 0, 0, 0, 1, 0, 0, 0, 0};
    ASSERT_EQ_INT(phase_after_cdb10(scsi, read_toc), scsi_status);
    ASSERT_EQ_INT(phase_after_cdb10(scsi, read_subch), scsi_status);
    ASSERT_EQ_INT(phase_after_cdb10(scsi, read_header), scsi_status);
    ASSERT_EQ_INT(phase_after_cdb10(scsi, read_toc_sony), scsi_status);
    scsi_delete(scsi);
}

// The ceiling must still work in both directions: a short allocation truncates,
// and an over-generous one gets the response's own length, not the ceiling.
// Without this, "return 0 always" would pass the test above.
TEST(allocation_length_is_a_ceiling_not_a_request) {
    scsi_t *scsi = attach_disc();

    uint8_t sense[18] = {0};
    request_sense(scsi, sense); // drain, so INQUIRY below is the live command

    // INQUIRY offering 5 bytes gets exactly 5 of the 36 available.
    ASSERT_TRUE(scsi_external_select(scsi, TARGET));
    const uint8_t inq5[6] = {0x12, 0, 0, 0, 5, 0};
    for (int i = 0; i < 6; i++)
        scsi_push_data_out_byte(scsi, inq5[i]);
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_data_in);
    int n = 0;
    uint8_t b;
    while (scsi_pop_data_in_byte(scsi, &b))
        n++;
    scsi_external_data_in_complete(scsi);
    scsi_external_release(scsi);
    ASSERT_EQ_INT(n, 5);

    // Offering 255 gets the 36 the response actually holds, not 255.
    ASSERT_TRUE(scsi_external_select(scsi, TARGET));
    const uint8_t inq255[6] = {0x12, 0, 0, 0, 255, 0};
    for (int i = 0; i < 6; i++)
        scsi_push_data_out_byte(scsi, inq255[i]);
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_data_in);
    n = 0;
    while (scsi_pop_data_in_byte(scsi, &b))
        n++;
    scsi_external_data_in_complete(scsi);
    scsi_external_release(scsi);
    ASSERT_EQ_INT(n, 36);
    scsi_delete(scsi);
}

// The two Apple vendor page $30 strings differ, and that is pinned here so it
// stays a decision rather than a drift.
//
// The emitter is shared; the content is not.  The hard-disk string is verified
// against HD SC Setup, which requests the page four times during a format.
// This one is verified by nothing -- no test in this tree requests it, counted
// at zero calls across se30-cdrom and iici-cdrom-boot -- so pinning the exact
// bytes is the most that can honestly be done: if someone changes it, they are
// changing something no other test covers, and this will say so.
TEST(apple_vendor_page_30_bytes_are_pinned) {
    scsi_t *scsi = attach_disc();

    // MODE SENSE(6), page $30, enough allocation for the whole page.
    ASSERT_TRUE(scsi_external_select(scsi, TARGET));
    const uint8_t cdb[6] = {0x1A, 0x00, 0x30, 0x00, 0xFF, 0x00};
    for (int i = 0; i < 6; i++)
        scsi_push_data_out_byte(scsi, cdb[i]);
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_data_in);

    uint8_t resp[64];
    size_t n = 0;
    uint8_t b;
    while (scsi_pop_data_in_byte(scsi, &b))
        if (n < sizeof resp)
            resp[n++] = b;
    scsi_external_data_in_complete(scsi);
    scsi_external_release(scsi);

    // Find page $30 past the 4-byte mode header and the 8-byte block descriptor.
    size_t p = 4 + (size_t)resp[3];
    ASSERT_TRUE(p + 2 <= n);
    ASSERT_EQ_INT(resp[p], 0x30); // page code
    ASSERT_EQ_INT(resp[p + 1], 30); // page length: 30, not the HD's 20

    // 41 50 50 4C 45 20 43 4F 4D 50 55 54 45 52 2C 20 49 4E 43 20 20 20
    // -- "APPLE COMPUTER, INC" then THREE SPACES, and no trailing period.
    ASSERT_EQ_INT(memcmp(resp + p + 2, "APPLE COMPUTER, INC   ", 22), 0);
    // The string starts at p+2, so its 20th byte -- where the hard disk's
    // form carries a trailing '.' -- is p+21 here, and is a space.
    ASSERT_TRUE(resp[p + 21] == ' ');

    // 22 bytes of string inside a 30-byte page leaves 8 zeros.
    for (size_t i = 24; i < 32; i++)
        ASSERT_EQ_INT(resp[p + i], 0x00);
    scsi_delete(scsi);
}

// Drive a MODE SENSE(6) and return the response bytes.
static size_t mode_sense(scsi_t *scsi, int pc, uint8_t page, uint8_t *out, size_t max, int *phase_out) {
    const uint8_t cdb[6] = {0x1A, 0x00, (uint8_t)((pc << 6) | page), 0x00, 0xF0, 0x00};
    ASSERT_TRUE(scsi_external_select(scsi, TARGET));
    for (int i = 0; i < 6; i++)
        scsi_push_data_out_byte(scsi, cdb[i]);
    *phase_out = scsi_get_bus_phase(scsi);
    size_t n = 0;
    if (*phase_out == scsi_data_in) {
        uint8_t b;
        while (scsi_pop_data_in_byte(scsi, &b))
            if (n < max)
                out[n++] = b;
        scsi_external_data_in_complete(scsi);
    }
    if (scsi_get_bus_phase(scsi) == scsi_status) {
        scsi_external_status_byte(scsi);
        scsi_external_message_byte(scsi);
    }
    scsi_external_release(scsi);
    return n;
}

// CDU-541 manual Table 5-47 lists this drive's MODE SENSE pages as 01h, 02h,
// 07h, 08h, 09h and 3Fh.  07h -- Verify Error Recovery Parameters -- was the
// one we did not build, so asking for it fell through to the unknown-page case
// and the host got GOOD status with no page at all.
TEST(mode_sense_page_07_is_returned) {
    scsi_t *scsi = attach_disc();
    uint8_t r[0xF0];
    int phase = 0;
    size_t n = mode_sense(scsi, 0, 0x07, r, sizeof(r), &phase);

    ASSERT_EQ_INT(phase, scsi_data_in);
    ASSERT_TRUE(n >= 12 + 8); // header + block descriptor + the page
    ASSERT_EQ_INT(r[3], 8); // block descriptor present
    ASSERT_EQ_INT(r[12], 0x07); // page code
    ASSERT_EQ_INT(r[13], 0x06); // page length
    scsi_delete(scsi);
}

// ...and it belongs in the "all pages" answer, in ascending order.  S5.2.3:
// "If the page code is 3Fh, all implemented pages are requested to be returned
// by the controller.  The pages are returned in ascending order."
TEST(mode_sense_all_pages_includes_07_in_order) {
    scsi_t *scsi = attach_disc();
    uint8_t r[0xF0];
    int phase = 0;
    size_t n = mode_sense(scsi, 0, 0x3F, r, sizeof(r), &phase);
    ASSERT_EQ_INT(phase, scsi_data_in);

    uint8_t seen[8];
    int count = 0;
    size_t i = 12; // past header + block descriptor
    size_t end = (size_t)r[0] + 1;
    ASSERT_TRUE(end <= n);
    while (i + 1 < end && count < 8) {
        seen[count++] = r[i];
        i += 2u + r[i + 1];
    }
    // Table 5-47's five, plus Apple's vendor page 30h, which is not Sony's and
    // so is not in that table -- but it IS implemented here, and "all
    // implemented pages" means all of them.  Ascending order puts it last.
    ASSERT_EQ_INT(count, 6);
    ASSERT_EQ_INT(seen[0], 0x01);
    ASSERT_EQ_INT(seen[1], 0x02);
    ASSERT_EQ_INT(seen[2], 0x07); // the one that was missing
    ASSERT_EQ_INT(seen[3], 0x08);
    ASSERT_EQ_INT(seen[4], 0x09);
    ASSERT_EQ_INT(seen[5], 0x30);
    scsi_delete(scsi);
}

// The whole "all pages" response must fit the buffer it is assembled in.
//
// The response was once put at "at most 96 bytes" (it was 94 then); adding page
// 07h and counting page 30h's two-byte page header put it at 104.  A uint8_t
// resp[96] -- which is exactly what the hard disk's MODE SENSE next door
// declares, so it is the number a reader would copy -- would have overflowed
// the stack by eight bytes.
//
// So the length is pinned here.  If this fails, CD_MODE_SENSE_MAX in
// scsi_cdrom.c is the thing to change, not this number.
TEST(mode_sense_all_pages_is_exactly_the_buffer_size) {
    scsi_t *scsi = attach_disc();
    uint8_t r[0xF0];
    int phase = 0;
    size_t n = mode_sense(scsi, 0, 0x3F, r, sizeof(r), &phase);
    ASSERT_EQ_INT(phase, scsi_data_in);
    ASSERT_EQ_INT((int)n, 104);
    // Byte 0 is the mode data length, which excludes itself.
    ASSERT_EQ_INT(r[0], 103);
    scsi_delete(scsi);
}

// Two bytes of the mode parameter header are written by nobody -- medium type
// and the device-specific parameter -- and a scratch buffer zeroes them (not
// a side effect of a memset over the transfer buffer); this checks they are
// zero, and that the block
// descriptor length beside them is right.
TEST(mode_sense_header_reserved_bytes_are_zero) {
    scsi_t *scsi = attach_disc();
    uint8_t r[0xF0];
    int phase = 0;
    size_t n = mode_sense(scsi, 0, 0x01, r, sizeof(r), &phase);
    ASSERT_EQ_INT(phase, scsi_data_in);
    ASSERT_TRUE(n >= 12);
    ASSERT_EQ_INT(r[1], 0x00); // medium type
    ASSERT_EQ_INT(r[2], 0x00); // device-specific parameter
    ASSERT_EQ_INT(r[3], 8); // block descriptor length
    scsi_delete(scsi);
}

// A long response followed by a short one must not show any of the long one.
// The response is built in a buffer the transfer also uses, so "what is left
// over from last time" is a real question to ask of it.
TEST(mode_sense_does_not_leak_a_previous_response) {
    scsi_t *scsi = attach_disc();
    uint8_t big[0xF0], small[0xF0];
    int phase = 0;
    size_t nbig = mode_sense(scsi, 0, 0x3F, big, sizeof(big), &phase);
    ASSERT_EQ_INT((int)nbig, 104);

    memset(small, 0xCD, sizeof(small));
    size_t nsmall = mode_sense(scsi, 0, 0x08, small, sizeof(small), &phase);
    ASSERT_EQ_INT(phase, scsi_data_in);
    // Header + block descriptor + page 08h only.
    ASSERT_EQ_INT((int)nsmall, 4 + 8 + 12);
    ASSERT_EQ_INT(small[0], (int)nsmall - 1);
    ASSERT_EQ_INT(small[12], 0x08); // the page, immediately after the descriptor
    ASSERT_EQ_INT(small[13], 0x0A);
    for (size_t i = 14; i < nsmall; i++)
        ASSERT_EQ_INT(small[i], 0x00); // page 08h's body is all zeros
    scsi_delete(scsi);
}

// S5.2.3: "If the page code specified is not implemented the command will be
// terminated with a CHECK CONDITION status.  The sense key will be set to
// ILLEGAL REQUEST and the additional sense code set to ILLEGAL VALUE IN CDB."
//
// GOOD with a header and no page would tell the host everything went well,
// and it would parse whatever its own buffer held.
TEST(mode_sense_unimplemented_page_is_refused) {
    scsi_t *scsi = attach_disc();
    uint8_t r[0xF0];
    int phase = 0;
    (void)mode_sense(scsi, 0, 0x25, r, sizeof(r), &phase); // 0x25: not in Table 5-47

    ASSERT_TRUE(phase != scsi_data_in); // no data phase at all

    uint8_t sense[18] = {0};
    request_sense(scsi, sense);
    ASSERT_EQ_INT(sense[2] & 0x0F, SENSE_ILLEGAL_REQUEST);
    ASSERT_EQ_INT(sense[12], ASC_INVALID_FIELD_IN_CDB);
    scsi_delete(scsi);
}

// S5.3.1.1, in prose because Table 5-33 is a scanned image: "The read retry
// count field specifies the number of times that the controller will attempt
// its read recovery algorithm.  The default value is zero."  We emitted 1, and
// scsi_cdrom.md said 3.
TEST(mode_sense_retry_counts_default_to_zero) {
    scsi_t *scsi = attach_disc();
    uint8_t r[0xF0];
    int phase = 0;

    size_t n = mode_sense(scsi, 0, 0x01, r, sizeof(r), &phase);
    ASSERT_TRUE(n >= 12 + 8);
    ASSERT_EQ_INT(r[12], 0x01);
    ASSERT_EQ_INT(r[15], 0x00); // read retry count

    n = mode_sense(scsi, 0, 0x07, r, sizeof(r), &phase);
    ASSERT_TRUE(n >= 12 + 8);
    ASSERT_EQ_INT(r[12], 0x07);
    ASSERT_EQ_INT(r[15], 0x00); // verify retry count -- "same as for read"
    scsi_delete(scsi);
}

// Drive a 10-byte CDB and collect the DATA IN bytes.
static size_t issue_cdb10(scsi_t *scsi, const uint8_t cdb[10], uint8_t *out, size_t max, int *phase_out) {
    ASSERT_TRUE(scsi_external_select(scsi, TARGET));
    for (int i = 0; i < 10; i++)
        scsi_push_data_out_byte(scsi, cdb[i]);
    *phase_out = scsi_get_bus_phase(scsi);
    size_t n = 0;
    if (*phase_out == scsi_data_in) {
        uint8_t b;
        while (scsi_pop_data_in_byte(scsi, &b))
            if (n < max)
                out[n++] = b;
        scsi_external_data_in_complete(scsi);
    }
    if (scsi_get_bus_phase(scsi) == scsi_status) {
        scsi_external_status_byte(scsi);
        scsi_external_message_byte(scsi);
    }
    scsi_external_release(scsi);
    return n;
}

// READ TOC's MSF bit (byte 1 bit 1).  CDU-541 S5.2.24: "the format of the CD
// Address is determined by the MSF bit in the CDB"; X3.131-1994 Table 237 gives
// the field as reserved / M / S / F, so a driver asking for MSF does not get
// an LBA and read it as minutes, seconds and frames.
//
// LBA 0 is 00:02:00 -- the Red Book two-second lead-in, 150 frames at 75 fps.
TEST(read_toc_honours_the_msf_bit) {
    scsi_t *scsi = attach_disc();
    uint8_t r[32];
    int phase = 0;

    const uint8_t lba_cdb[10] = {0x43, 0x00, 0, 0, 0, 0, 0x01, 0x00, 0x14, 0x00};
    size_t n = issue_cdb10(scsi, lba_cdb, r, sizeof(r), &phase);
    ASSERT_EQ_INT(phase, scsi_data_in);
    ASSERT_TRUE(n >= 20);
    ASSERT_EQ_INT(r[8], 0x00); // track 1 address, LBA 0
    ASSERT_EQ_INT(r[9], 0x00);
    ASSERT_EQ_INT(r[10], 0x00);
    ASSERT_EQ_INT(r[11], 0x00);

    const uint8_t msf_cdb[10] = {0x43, 0x02, 0, 0, 0, 0, 0x01, 0x00, 0x14, 0x00};
    n = issue_cdb10(scsi, msf_cdb, r, sizeof(r), &phase);
    ASSERT_EQ_INT(phase, scsi_data_in);
    ASSERT_TRUE(n >= 20);
    ASSERT_EQ_INT(r[8], 0x00); // reserved
    ASSERT_EQ_INT(r[9], 0x00); // M
    ASSERT_EQ_INT(r[10], 0x02); // S -- the 150-frame lead-in
    ASSERT_EQ_INT(r[11], 0x00); // F
    scsi_delete(scsi);
}

// The AppleCD vendor READ TOC (C1h): the control byte's bits 7-6 pick the
// request and every answer is 4-byte BCD records, as System 7's Apple CD-ROM
// driver reads them (00b, 01b, then 10b with 0x3C bytes).  A zero control
// nibble in a 10b entry is an audio track, which mounted a data disc as
// "Audio CD 1"; the data track must read 0x14.
TEST(apple_read_toc_answers_by_request_type) {
    scsi_t *scsi = attach_disc();
    uint8_t r[64];
    int phase = 0;

    // 00b: first and last track, BCD
    const uint8_t range_cdb[10] = {0xC1, 0, 0, 0, 0, 0, 0, 0x00, 0x04, 0x00};
    size_t n = issue_cdb10(scsi, range_cdb, r, sizeof(r), &phase);
    ASSERT_EQ_INT(phase, scsi_data_in);
    ASSERT_EQ_INT((int)n, 4);
    ASSERT_EQ_INT(r[0], 0x01);
    ASSERT_EQ_INT(r[1], 0x01);
    ASSERT_EQ_INT(r[2], 0x00);
    ASSERT_EQ_INT(r[3], 0x00);

    // 01b: the lead-out at 4096 blocks + 150 = 4246 frames = 00:56:46, BCD
    const uint8_t leadout_cdb[10] = {0xC1, 0, 0, 0, 0, 0, 0, 0x00, 0x04, 0x40};
    n = issue_cdb10(scsi, leadout_cdb, r, sizeof(r), &phase);
    ASSERT_EQ_INT(phase, scsi_data_in);
    ASSERT_EQ_INT((int)n, 4);
    ASSERT_EQ_INT(r[0], 0x00);
    ASSERT_EQ_INT(r[1], 0x56);
    ASSERT_EQ_INT(r[2], 0x46);
    ASSERT_EQ_INT(r[3], 0x00);

    // 10b: 15 entries from track 1, each the data track at 00:02:00
    const uint8_t tracks_cdb[10] = {0xC1, 0, 0, 0, 0, 0x01, 0, 0x00, 0x3C, 0x80};
    n = issue_cdb10(scsi, tracks_cdb, r, sizeof(r), &phase);
    ASSERT_EQ_INT(phase, scsi_data_in);
    ASSERT_EQ_INT((int)n, 0x3C);
    for (int i = 0; i < 0x3C; i += 4) {
        ASSERT_EQ_INT(r[i], 0x14); // ADR 1, control 4: data
        ASSERT_EQ_INT(r[i + 1], 0x00);
        ASSERT_EQ_INT(r[i + 2], 0x02);
        ASSERT_EQ_INT(r[i + 3], 0x00);
    }

    // 11b is reserved
    const uint8_t bad_cdb[10] = {0xC1, 0, 0, 0, 0, 0, 0, 0x00, 0x04, 0xC0};
    issue_cdb10(scsi, bad_cdb, r, sizeof(r), &phase);
    ASSERT_EQ_INT(phase, scsi_status);
    scsi_delete(scsi);
}

// AAh asks for the lead-out alone, so the descriptor list is one entry shorter
// -- and the TOC data length follows the REQUEST.  It does not follow the
// allocation length: X3.131-1994 Table 261 calls it the length "available to be
// transferred", which is how an initiator learns there is more to ask for.
TEST(read_toc_lead_out_only_and_the_length_is_what_is_available) {
    scsi_t *scsi = attach_disc();
    uint8_t r[32];
    int phase = 0;

    const uint8_t all_cdb[10] = {0x43, 0x00, 0, 0, 0, 0, 0x01, 0x00, 0x14, 0x00};
    size_t n = issue_cdb10(scsi, all_cdb, r, sizeof(r), &phase);
    ASSERT_TRUE(n >= 4);
    ASSERT_EQ_INT(r[1], 18); // header(2 past the length) + two 8-byte descriptors

    const uint8_t leadout_cdb[10] = {0x43, 0x00, 0, 0, 0, 0, 0xAA, 0x00, 0x14, 0x00};
    n = issue_cdb10(scsi, leadout_cdb, r, sizeof(r), &phase);
    ASSERT_EQ_INT(phase, scsi_data_in);
    ASSERT_EQ_INT((int)n, 12); // header + ONE descriptor
    ASSERT_EQ_INT(r[1], 10);
    ASSERT_EQ_INT(r[6], 0xAA); // and it is the lead-out

    // Truncating the transfer must NOT shrink the reported length.
    const uint8_t short_cdb[10] = {0x43, 0x00, 0, 0, 0, 0, 0x01, 0x00, 0x04, 0x00};
    n = issue_cdb10(scsi, short_cdb, r, sizeof(r), &phase);
    ASSERT_EQ_INT((int)n, 4);
    ASSERT_EQ_INT(r[1], 18); // still says 18 are available
    scsi_delete(scsi);
}

// A track this disc does not have is refused.  CDU-541 S5.2.24 and X3.131-1994
// S14.2.11 agree; they differ only on zero, which is taken as "from the first
// track" so that 43h and the Sony C1h handler answer alike.
TEST(read_toc_rejects_a_track_the_disc_does_not_have) {
    scsi_t *scsi = attach_disc();
    uint8_t r[32];
    int phase = 0;

    const uint8_t bad[10] = {0x43, 0x00, 0, 0, 0, 0, 0x09, 0x00, 0x14, 0x00};
    (void)issue_cdb10(scsi, bad, r, sizeof(r), &phase);
    ASSERT_TRUE(phase != scsi_data_in);
    uint8_t sense[18] = {0};
    request_sense(scsi, sense);
    ASSERT_EQ_INT(sense[2] & 0x0F, SENSE_ILLEGAL_REQUEST);
    ASSERT_EQ_INT(sense[12], ASC_INVALID_FIELD_IN_CDB);

    // Zero is accepted, and means track 1.
    const uint8_t zero[10] = {0x43, 0x00, 0, 0, 0, 0, 0x00, 0x00, 0x14, 0x00};
    size_t n = issue_cdb10(scsi, zero, r, sizeof(r), &phase);
    ASSERT_EQ_INT(phase, scsi_data_in);
    ASSERT_TRUE(n >= 20);
    ASSERT_EQ_INT(r[6], 0x01);
    scsi_delete(scsi);
}

// The ATAPI TOC formats (SFF-8020i r2.6 §10.8.19, Tables 125, 127, 128):
// the format sits in byte 2 bits 3-0, or -- when that is zero -- in byte 9
// bits 7-6, which is where Mac OS X's CD driver puts it.  01b is the session
// summary; 10b the full TOC: points A0h, A1h, A2h and track 1 as 11-byte
// descriptors in MSF, the A2h lead-out matching format 00b's AAh entry.
TEST(read_toc_answers_the_session_and_full_formats) {
    scsi_t *scsi = attach_disc();
    uint8_t r[64];
    int phase = 0;

    // Format 00b, MSF, for the lead-out to compare against.
    const uint8_t plain[10] = {0x43, 0x02, 0, 0, 0, 0, 0x01, 0x00, 0x14, 0x00};
    size_t n = issue_cdb10(scsi, plain, r, sizeof(r), &phase);
    ASSERT_TRUE(n >= 20);
    uint8_t leadout[3] = {r[17], r[18], r[19]};

    // 10b in byte 9, as 10.0's driver asks: 43 02 .. 14 80 (header first).
    const uint8_t full[10] = {0x43, 0x02, 0, 0, 0, 0, 0x00, 0x00, 0x30, 0x80};
    n = issue_cdb10(scsi, full, r, sizeof(r), &phase);
    ASSERT_EQ_INT(phase, scsi_data_in);
    ASSERT_EQ_INT((int)n, 4 + 4 * 11);
    ASSERT_EQ_INT(r[1], 2 + 4 * 11);
    ASSERT_EQ_INT(r[2], 1); // first and last session
    ASSERT_EQ_INT(r[3], 1);
    const uint8_t *d = r + 4;
    ASSERT_EQ_INT(d[0], 1); // session
    ASSERT_EQ_INT(d[1], 0x14); // ADR 1, data track
    ASSERT_EQ_INT(d[3], 0xA0);
    ASSERT_EQ_INT(d[8], 1); // first track
    ASSERT_EQ_INT(d[9], 0x00); // disc type: CD-ROM
    ASSERT_EQ_INT(d[11 + 3], 0xA1);
    ASSERT_EQ_INT(d[11 + 8], 1); // last track
    ASSERT_EQ_INT(d[22 + 3], 0xA2);
    ASSERT_EQ_INT(d[22 + 8], leadout[0]);
    ASSERT_EQ_INT(d[22 + 9], leadout[1]);
    ASSERT_EQ_INT(d[22 + 10], leadout[2]);
    ASSERT_EQ_INT(d[33 + 3], 0x01); // track 1 at 00:02:00
    ASSERT_EQ_INT(d[33 + 8], 0);
    ASSERT_EQ_INT(d[33 + 9], 2);
    ASSERT_EQ_INT(d[33 + 10], 0);

    // The same format named in byte 2 (MMC).
    const uint8_t full_mmc[10] = {0x43, 0x02, 0x02, 0, 0, 0, 0x00, 0x00, 0x30, 0x00};
    n = issue_cdb10(scsi, full_mmc, r, sizeof(r), &phase);
    ASSERT_EQ_INT((int)n, 4 + 4 * 11);

    // 01b: the session summary, session 1's first track at LBA 0.
    const uint8_t session[10] = {0x43, 0x00, 0, 0, 0, 0, 0x00, 0x00, 0x0C, 0x40};
    n = issue_cdb10(scsi, session, r, sizeof(r), &phase);
    ASSERT_EQ_INT((int)n, 12);
    ASSERT_EQ_INT(r[1], 10);
    ASSERT_EQ_INT(r[6], 1);
    ASSERT_EQ_INT(r[8] | r[9] | r[10] | r[11], 0);

    // A reserved format is refused.
    const uint8_t reserved[10] = {0x43, 0x00, 0x05, 0, 0, 0, 0x00, 0x00, 0x0C, 0x00};
    (void)issue_cdb10(scsi, reserved, r, sizeof(r), &phase);
    ASSERT_TRUE(phase != scsi_data_in);
    uint8_t sense[18] = {0};
    request_sense(scsi, sense);
    ASSERT_EQ_INT(sense[2] & 0x0F, SENSE_ILLEGAL_REQUEST);
    scsi_delete(scsi);
}

// READ HEADER carries the same bit -- X3.131-1994 S14.1.5: "The READ HEADER,
// READ SUB-CHANNEL and READ TABLE OF CONTENTS commands have this feature."
TEST(read_header_honours_the_msf_bit) {
    scsi_t *scsi = attach_disc();
    uint8_t r[16];
    int phase = 0;

    // LBA 75 -> 00:03:00 once the 150-frame lead-in is added.
    const uint8_t msf_cdb[10] = {0x44, 0x02, 0, 0, 0, 75, 0, 0x00, 0x08, 0x00};
    size_t n = issue_cdb10(scsi, msf_cdb, r, sizeof(r), &phase);
    ASSERT_EQ_INT(phase, scsi_data_in);
    ASSERT_TRUE(n >= 8);
    ASSERT_EQ_INT(r[4], 0x00); // reserved
    ASSERT_EQ_INT(r[5], 0x00); // M
    ASSERT_EQ_INT(r[6], 0x03); // S
    ASSERT_EQ_INT(r[7], 0x00); // F

    const uint8_t lba_cdb[10] = {0x44, 0x00, 0, 0, 0, 75, 0, 0x00, 0x08, 0x00};
    n = issue_cdb10(scsi, lba_cdb, r, sizeof(r), &phase);
    ASSERT_TRUE(n >= 8);
    ASSERT_EQ_INT(r[7], 75); // plain LBA
    scsi_delete(scsi);
}

// ============================================================
// MODE SELECT block descriptor
// ============================================================
// The CDU-541 manual S5.2.2 Table 5-4 lists six block lengths this drive
// accepts -- 256, 512, 1024, 2048, 2336, 2340 -- and says of anything else:
// "Any other value will be considered an error.  The command will be terminated
// with a CHECK CONDITION status.  The sense key is set to ILLEGAL REQUEST and
// the additional sense code is set to INVALID FIELD IN PARAMETER LIST."
//
// Two of the six are modelled.  The rest fault at the HOST (SCSI_UNIMPLEMENTED)
// rather than being answered, so they cannot be exercised from here -- an
// emulator limitation is not something to assert a SCSI reply for.  What is
// testable is the pair that works and the rejection that the manual requires.

// Drive a MODE SELECT(6) carrying a 4-byte header and one 8-byte block
// descriptor asking for `block_len`.  Returns the status byte, or 0xFF if the
// target never reached STATUS.
static uint8_t mode_select_block_len(scsi_t *scsi, uint32_t block_len) {
    const uint8_t cdb[6] = {0x15, 0x00, 0x00, 0x00, 12, 0x00}; // 4 + 8
    ASSERT_TRUE(scsi_external_select(scsi, TARGET));
    for (int i = 0; i < 6; i++)
        scsi_push_data_out_byte(scsi, cdb[i]);
    ASSERT_EQ_INT(scsi_get_bus_phase(scsi), scsi_data_out);

    const uint8_t params[12] = {
        0x00,
        0x00,
        0x00,
        0x08, // header: mode data len, medium type, dev spec, bd len
        0x00,
        0x00,
        0x00,
        0x00, // descriptor: density, number of blocks
        0x00,
        (uint8_t)(block_len >> 16),
        (uint8_t)(block_len >> 8),
        (uint8_t)block_len,
    };
    for (int i = 0; i < 12; i++)
        scsi_push_data_out_byte(scsi, params[i]);

    uint8_t status = 0xFF;
    if (scsi_get_bus_phase(scsi) == scsi_status) {
        status = (uint8_t)scsi_external_status_byte(scsi);
        scsi_external_message_byte(scsi);
    }
    scsi_external_release(scsi);
    return status;
}

// 2048 is the Mode 1 sector the drive serves by default; 512 is what A/UX
// switches its install disc to, and the switch has to stick.
TEST(mode_select_switches_between_the_two_modelled_block_lengths) {
    scsi_t *scsi = attach_disc();
    ASSERT_EQ_INT(scsi_device_block_size(scsi, TARGET), 2048);

    ASSERT_EQ_INT(mode_select_block_len(scsi, 512), STATUS_GOOD);
    ASSERT_EQ_INT(scsi_device_block_size(scsi, TARGET), 512);

    ASSERT_EQ_INT(mode_select_block_len(scsi, 2048), STATUS_GOOD);
    ASSERT_EQ_INT(scsi_device_block_size(scsi, TARGET), 2048);
    scsi_delete(scsi);
}

// An MSF address counts 2048-byte frames whatever logical block size is set:
// with the drive switched to 512-byte blocks the lead-out's MSF stays where
// the disc ends, while its LBA form counts the smaller blocks.
TEST(read_toc_msf_counts_frames_not_logical_blocks) {
    scsi_t *scsi = attach_disc();
    uint8_t r[32];
    int phase = 0;
    const uint8_t msf_cdb[10] = {0x43, 0x02, 0, 0, 0, 0, 0xAA, 0x00, 0x14, 0x00};
    size_t n = issue_cdb10(scsi, msf_cdb, r, sizeof(r), &phase);
    ASSERT_TRUE(n >= 12);
    uint8_t m = r[9], sec = r[10], f = r[11];

    ASSERT_EQ_INT(mode_select_block_len(scsi, 512), STATUS_GOOD);
    n = issue_cdb10(scsi, msf_cdb, r, sizeof(r), &phase);
    ASSERT_TRUE(n >= 12);
    ASSERT_EQ_INT(r[9], m); // the same lead-out
    ASSERT_EQ_INT(r[10], sec);
    ASSERT_EQ_INT(r[11], f);
    uint32_t frames = CD_BLOCKS + 150u; // 2048-byte frames plus the lead-in
    ASSERT_EQ_INT(m, (int)(frames / 4500u));
    ASSERT_EQ_INT(sec, (int)((frames / 75u) % 60u));
    ASSERT_EQ_INT(f, (int)(frames % 75u));

    const uint8_t lba_cdb[10] = {0x43, 0x00, 0, 0, 0, 0, 0xAA, 0x00, 0x14, 0x00};
    n = issue_cdb10(scsi, lba_cdb, r, sizeof(r), &phase);
    ASSERT_TRUE(n >= 12);
    ASSERT_EQ_INT(((uint32_t)r[10] << 8) | r[11], CD_BLOCKS * 4u); // LBA in 512-byte blocks
    scsi_delete(scsi);
}

// A length the drive has never offered is refused: GOOD status with the
// block size unchanged would tell the guest the switch happened and then
// serve it sectors of the old size.
TEST(mode_select_refuses_a_block_length_the_drive_does_not_have) {
    scsi_t *scsi = attach_disc();
    ASSERT_EQ_INT(mode_select_block_len(scsi, 777), STATUS_CHECK_CONDITION);
    ASSERT_EQ_INT(scsi_device_block_size(scsi, TARGET), 2048); // and nothing changed

    uint8_t sense[18];
    request_sense(scsi, sense);
    ASSERT_EQ_INT(sense[2] & 0x0F, SENSE_ILLEGAL_REQUEST);
    ASSERT_EQ_INT(sense[12], ASC_INVALID_FIELD_IN_PARAM_LIST);
    scsi_delete(scsi);
}

// A zero-filled descriptor is how a driver says "I came here for the pages",
// and it must not be mistaken for an unsupported block length.  Strictly the
// CDU-541's "any other value" covers zero -- it is not in Table 5-4, and
// X3.131-1994 S8.3.3 gives a zero block length a meaning only for SEQUENTIAL-
// access devices -- but refusing a legal MODE SELECT over a blank field is the
// worse error.  The hard disk path reads it the same way.
TEST(mode_select_with_no_block_length_leaves_the_size_alone) {
    scsi_t *scsi = attach_disc();
    ASSERT_EQ_INT(mode_select_block_len(scsi, 0), STATUS_GOOD);
    ASSERT_EQ_INT(scsi_device_block_size(scsi, TARGET), 2048);
    scsi_delete(scsi);
}

// ===========================================================================
// Drive models: one command implementation, answers per firmware family.
// ===========================================================================
//
// AUTHORITY: the INQUIRY header bytes are read from each drive's Apple
// firmware ROM.  The SCSI-2 tray drives' empty-bay and removal-prevented codes
// are X3.131-1994 tables 74 and 71; the SONY drives' are the CDU-541 manual's.

// Seat `drive` empty at TARGET, the way a machine builds its bus, then insert
// the scratch disc the way an attach does: by the identity the drive has.
static scsi_t *seat_model(const scsi_cd_drive_t *drive, bool with_disc) {
    scsi_t *scsi = scsi_init_named(NULL, NULL, "scsi");
    ASSERT_TRUE(scsi != NULL);
    scsi_add_cd_drive(scsi, TARGET, drive);
    if (with_disc) {
        image_t *img = image_open_readonly(g_path);
        ASSERT_TRUE(img != NULL);
        scsi_add_device(scsi, TARGET, drive->vendor, drive->product, drive->revision, img, scsi_dev_cdrom,
                        drive->block_size, true);
    }
    return scsi;
}

// The standard INQUIRY response, all 36 bytes.
static void inquiry36(scsi_t *scsi, uint8_t out[36]) {
    ASSERT_TRUE(scsi_external_select(scsi, TARGET));
    const uint8_t cdb[6] = {0x12, 0x00, 0x00, 0x00, 36, 0x00};
    for (int i = 0; i < 6; i++)
        scsi_push_data_out_byte(scsi, cdb[i]);
    ASSERT_EQ_INT(scsi_data_in, scsi_get_bus_phase(scsi));
    size_t n = 0;
    uint8_t b;
    while (scsi_pop_data_in_byte(scsi, &b))
        if (n < 36)
            out[n++] = b;
    scsi_external_data_in_complete(scsi);
    scsi_external_release(scsi);
    ASSERT_EQ_INT(36, (int)n);
}

// Issue `cdb` and return the sense it left: key, ASC, ASCQ.
static void sense_after(scsi_t *scsi, const uint8_t cdb[6], uint8_t out[3]) {
    ASSERT_EQ_INT(scsi_status, issue_cdb6(scsi, cdb));
    uint8_t sense[18] = {0};
    request_sense(scsi, sense);
    out[0] = sense[2] & 0x0F;
    out[1] = sense[12];
    out[2] = sense[13];
}

// The catalogue is well formed: unique ids, a family each, strings that fit
// their INQUIRY fields, and every drive found again by its own identity.
TEST(every_drive_model_is_found_by_id_and_identity) {
    int n = 0;
    for (int i = 0; scsi_cd_drives[i]; i++, n++) {
        const scsi_cd_drive_t *d = scsi_cd_drives[i];
        ASSERT_TRUE(d->family != NULL);
        ASSERT_TRUE(strlen(d->vendor) <= 8);
        ASSERT_TRUE(strlen(d->product) <= 16);
        ASSERT_TRUE(strlen(d->revision) <= 4);
        ASSERT_EQ_INT(2048, d->block_size);
        ASSERT_TRUE(scsi_cd_drive_find(d->id) == d);
        ASSERT_TRUE(scsi_cd_drive_by_identity(d->vendor, d->product, d->revision) == d);
        for (int j = 0; j < i; j++)
            ASSERT_TRUE(strcmp(scsi_cd_drives[j]->id, d->id) != 0);
    }
    ASSERT_EQ_INT(8, n);
    ASSERT_TRUE(scsi_cd_drive_find("no-such-drive") == NULL);
    // A device record holds the fields space-padded; they still match.
    ASSERT_TRUE(scsi_cd_drive_by_identity("MATSHITA", "CD-ROM CR-8005A ", "4.0i") == &scsi_cd_drive_applecd_600i);
}

// The AppleCD SC Plus answers with a SCSI-1 CCS header with byte 7 clear.
TEST(sc_plus_inquiry_is_unchanged_scsi1) {
    scsi_t *scsi = seat_model(&scsi_cd_drive_applecd_sc_plus, true);
    uint8_t q[36] = {0};
    inquiry36(scsi, q);
    static const uint8_t hdr[8] = {0x05, 0x80, 0x01, 0x01, 0x1F, 0x00, 0x00, 0x00};
    ASSERT_TRUE(memcmp(q, hdr, 8) == 0);
    ASSERT_TRUE(memcmp(q + 8, "SONY    CD-ROM CDU-8002 1.8g", 28) == 0);
    scsi_delete(scsi);
}

// The AppleCD 600i's firmware ROM reads 05 80 02 02 1F 00 00 18 and then
// MATSHITA / CD-ROM CR-8005A / 4.0i.
TEST(applecd_600i_inquiry_matches_its_firmware) {
    scsi_t *scsi = seat_model(&scsi_cd_drive_applecd_600i, false);
    uint8_t q[36] = {0};
    inquiry36(scsi, q);
    static const uint8_t hdr[8] = {0x05, 0x80, 0x02, 0x02, 0x1F, 0x00, 0x00, 0x18};
    ASSERT_TRUE(memcmp(q, hdr, 8) == 0);
    ASSERT_TRUE(memcmp(q + 8, "MATSHITACD-ROM CR-8005A 4.0i", 28) == 0);
    scsi_delete(scsi);
}

// The AppleCD 300i is SCSI-2 with the CCS response format: 02 01, and 18h.
TEST(applecd_300i_inquiry_matches_its_firmware) {
    scsi_t *scsi = seat_model(&scsi_cd_drive_applecd_300i, false);
    uint8_t q[36] = {0};
    inquiry36(scsi, q);
    static const uint8_t hdr[8] = {0x05, 0x80, 0x02, 0x01, 0x1F, 0x00, 0x00, 0x18};
    ASSERT_TRUE(memcmp(q, hdr, 8) == 0);
    ASSERT_TRUE(memcmp(q + 8, "SONY    CD-ROM CDU-8003A1.9a", 28) == 0);
    scsi_delete(scsi);
}

// An empty SCSI-2 tray drive answers every medium command with NOT READY,
// 3Ah MEDIUM NOT PRESENT -- TEST UNIT READY, READ CAPACITY, START UNIT and
// PREVENT alike, through the one shared code path.
TEST(empty_tray_drive_reports_medium_not_present) {
    scsi_t *scsi = seat_model(&scsi_cd_drive_applecd_600i, false);
    static const uint8_t cdbs[][6] = {
        {0x00, 0, 0, 0, 0, 0}, // TEST UNIT READY
        {0x1B, 0, 0, 0, 1, 0}, // START UNIT
        {0x1E, 0, 0, 0, 1, 0}, // PREVENT MEDIUM REMOVAL
    };
    for (size_t i = 0; i < sizeof cdbs / sizeof cdbs[0]; i++) {
        uint8_t k[3];
        sense_after(scsi, cdbs[i], k);
        ASSERT_EQ_INT(SENSE_NOT_READY, k[0]);
        ASSERT_EQ_INT(ASC_MEDIUM_NOT_PRESENT, k[1]);
        ASSERT_EQ_INT(0x00, k[2]);
    }
    // READ CAPACITY is a ten-byte command.
    ASSERT_TRUE(scsi_external_select(scsi, TARGET));
    const uint8_t rc[10] = {0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    for (int i = 0; i < 10; i++)
        scsi_push_data_out_byte(scsi, rc[i]);
    ASSERT_EQ_INT(scsi_status, scsi_get_bus_phase(scsi));
    scsi_external_status_byte(scsi);
    scsi_external_message_byte(scsi);
    scsi_external_release(scsi);
    uint8_t sense[18] = {0};
    request_sense(scsi, sense);
    ASSERT_EQ_INT(SENSE_NOT_READY, sense[2] & 0x0F);
    ASSERT_EQ_INT(ASC_MEDIUM_NOT_PRESENT, sense[12]);
    scsi_delete(scsi);
}

// ...while the SONY caddy drives keep the vendor code, B0h.
TEST(empty_caddy_drives_report_caddy_not_inserted) {
    const scsi_cd_drive_t *caddies[] = {&scsi_cd_drive_applecd_sc_plus, &scsi_cd_drive_applecd_300i};
    for (size_t i = 0; i < 2; i++) {
        scsi_t *scsi = seat_model(caddies[i], false);
        const uint8_t tur[6] = {0x00, 0, 0, 0, 0, 0};
        uint8_t k[3];
        sense_after(scsi, tur, k);
        ASSERT_EQ_INT(SENSE_NOT_READY, k[0]);
        ASSERT_EQ_INT(ASC_SONY_CADDY_NOT_INSERTED, k[1]);
        scsi_delete(scsi);
    }
}

// A disc arriving in a tray drive raises the same UNIT ATTENTION as a caddy:
// 28h/00h is SCSI-2's NOT READY TO READY TRANSITION too.
TEST(tray_drive_insert_raises_not_ready_to_ready) {
    scsi_t *scsi = seat_model(&scsi_cd_drive_applecd_600i, true);
    uint8_t sense[18] = {0};
    request_sense(scsi, sense);
    ASSERT_EQ_INT(SENSE_UNIT_ATTENTION, sense[2] & 0x0F);
    ASSERT_EQ_INT(0x28, sense[12]);
    ASSERT_EQ_INT(0x00, sense[13]);
    scsi_delete(scsi);
}

// A tray drive refuses a prevented eject with SCSI-2's 53h/02h MEDIUM REMOVAL
// PREVENTED, not the Sony 80h.
TEST(tray_drive_prevented_eject_reports_removal_prevented) {
    scsi_t *scsi = seat_model(&scsi_cd_drive_applecd_600i, true);
    const uint8_t tur[6] = {0x00, 0, 0, 0, 0, 0};
    issue_cdb6(scsi, tur); // burn the insert's UNIT ATTENTION
    ASSERT_EQ_INT(prevent_allow(scsi, true), scsi_status);
    ASSERT_EQ_INT(start_stop(scsi, 0x02), scsi_status);
    ASSERT_TRUE(scsi_device_medium_present(scsi, TARGET));
    uint8_t sense[18] = {0};
    request_sense(scsi, sense);
    ASSERT_EQ_INT(SENSE_ILLEGAL_REQUEST, sense[2] & 0x0F);
    ASSERT_EQ_INT(ASC_MEDIUM_LOAD_EJECT_FAILED, sense[12]);
    ASSERT_EQ_INT(ASCQ_MEDIUM_REMOVAL_PREVENTED, sense[13]);
    scsi_delete(scsi);
}

// The model belongs to the drive, not the disc: eject and insert again, and
// the 600i still answers as itself.
TEST(drive_model_survives_eject_and_reinsert) {
    scsi_t *scsi = seat_model(&scsi_cd_drive_applecd_600i, true);
    ASSERT_TRUE(scsi_cd_drive_at(scsi, TARGET) == &scsi_cd_drive_applecd_600i);
    ASSERT_EQ_INT(1, scsi_eject_device(scsi, TARGET));
    ASSERT_TRUE(scsi_cd_drive_at(scsi, TARGET) == &scsi_cd_drive_applecd_600i);
    image_t *img = image_open_readonly(g_path);
    ASSERT_TRUE(img != NULL);
    scsi_add_device(scsi, TARGET, "MATSHITA", "CD-ROM CR-8005A", "4.0i", img, scsi_dev_cdrom, CD_BLOCK, true);
    ASSERT_TRUE(scsi_cd_drive_at(scsi, TARGET) == &scsi_cd_drive_applecd_600i);
    scsi_delete(scsi);
}

// A hard disk is not a CD-ROM drive and has no model; its empty answer is the
// standard 3Ah whatever drives share the bus.
TEST(a_hard_disk_has_no_drive_model) {
    scsi_t *scsi = scsi_init_named(NULL, NULL, "scsi");
    ASSERT_TRUE(scsi != NULL);
    scsi_add_device(scsi, 0, "QUANTUM", "P80S 980-80-94xx", "A.2", NULL, scsi_dev_hd, 512, false);
    ASSERT_TRUE(scsi_cd_drive_at(scsi, 0) == NULL);
    scsi_delete(scsi);
}

int main(void) {
    make_disc();
    RUN(cd_drive_is_built_with_the_bus);
    RUN(read6_at_buf_limit);
    RUN(read6_over_buf_limit_cdrom);
    RUN(read6_max_blocks_cdrom);
    RUN(read6_past_end_still_refused);
    RUN(unit_attention_on_insert_reports_caddy_inserted);
    RUN(eject_reports_not_ready_not_media_arrived);
    RUN(vendor_eject_disc);
    RUN(empty_bay_keeps_failing_not_just_once);
    RUN(eject_is_exempt_from_pending_unit_attention);
    RUN(inquiry_does_not_clear_unit_attention);
    RUN(eject_while_prevented_reports_prevent_bit_set);
    RUN(allow_then_eject_succeeds);
    RUN(prevent_on_empty_drive_is_refused);
    RUN(allow_on_empty_drive_is_accepted);
    RUN(host_eject_honours_the_guest_lock);
    RUN(host_eject_return_codes_are_distinct);
    RUN(eject_leaves_no_locked_empty_drive);
    RUN(read_toc_honours_the_msf_bit);
    RUN(read_toc_msf_counts_frames_not_logical_blocks);
    RUN(apple_read_toc_answers_by_request_type);
    RUN(read_toc_lead_out_only_and_the_length_is_what_is_available);
    RUN(read_toc_rejects_a_track_the_disc_does_not_have);
    RUN(read_toc_answers_the_session_and_full_formats);
    RUN(read_header_honours_the_msf_bit);
    RUN(mode_sense_page_07_is_returned);
    RUN(mode_sense_all_pages_includes_07_in_order);
    RUN(mode_sense_all_pages_is_exactly_the_buffer_size);
    RUN(mode_sense_header_reserved_bytes_are_zero);
    RUN(mode_sense_does_not_leak_a_previous_response);
    RUN(mode_select_switches_between_the_two_modelled_block_lengths);
    RUN(mode_select_refuses_a_block_length_the_drive_does_not_have);
    RUN(mode_select_with_no_block_length_leaves_the_size_alone);
    RUN(mode_sense_unimplemented_page_is_refused);
    RUN(mode_sense_retry_counts_default_to_zero);
    RUN(apple_vendor_page_30_bytes_are_pinned);
    RUN(zero_allocation_length_transfers_nothing);
    RUN(allocation_length_is_a_ceiling_not_a_request);
    RUN(inquiry_standard_is_36_bytes);
    RUN(inquiry_evpd_unsupported_page_is_refused);
    RUN(inquiry_evpd_page_zero_lists_itself);
    RUN(every_drive_model_is_found_by_id_and_identity);
    RUN(sc_plus_inquiry_is_unchanged_scsi1);
    RUN(applecd_600i_inquiry_matches_its_firmware);
    RUN(applecd_300i_inquiry_matches_its_firmware);
    RUN(empty_tray_drive_reports_medium_not_present);
    RUN(empty_caddy_drives_report_caddy_not_inserted);
    RUN(tray_drive_insert_raises_not_ready_to_ready);
    RUN(tray_drive_prevented_eject_reports_removal_prevented);
    RUN(drive_model_survives_eject_and_reinsert);
    RUN(a_hard_disk_has_no_drive_model);
    unlink(g_path);
    printf("[scsi_cdrom] all tests passed\n");
    return 0;
    return true;
}
