# SCSI checkpoint round-trip.
#
# The save was a plain-data prefix that stopped at `devices` plus a hand-written
# per-field loop, and the loop forgot fields.  sense, prevent_removal and
# default_block_size were all silently dropped, so a checkpoint taken between a
# CHECK CONDITION and the driver's REQUEST SENSE restored as NO SENSE --
# measured happening twice in suite-quadra, once with UNIT ATTENTION / 0x29
# pending.
#
# The fix moves the image pointers out of the device records so the whole
# plain-data region saves in one write, the way via_t, scc_t and rtc_t do.
# This suite exists so the NEXT field added to that region is caught if it
# does not survive: it stages state across the whole struct, round-trips it,
# and compares.

TEST_NAME    := scsi_checkpoint
TEST_SRCS    := test.c
TEST_HARNESS := none
# The test supplies a recording checkpoint stream and its own link stubs;
# from support/ it takes only the assert stub.
STUBS        := assert checkpoint_strings
EXTRA_SRCS   := ../../../../src/core/job/seam.c \
                ../../../../src/core/peripherals/scsi.c \
                ../../../../src/core/peripherals/scsi_bus.c \
                ../../../../src/core/peripherals/scsi_msgsession.c \
                ../../../../src/core/event/event.c \
                ../../../../src/core/peripherals/scsi_cdrom.c \
                ../../../../src/core/peripherals/scsi_53c96.c \
                ../../../../src/core/vbuf.c
EXTRA_SRCS += ../../../../src/core/storage/image_class.c
# The drive-to-image checkpoint reference the media controllers write
USE_IMAGE_LAYER := 1
include ../../common.mk
