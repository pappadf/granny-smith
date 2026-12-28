# SCSI checkpoint round-trip.
#
# The image pointers live outside the device records, so the whole
# plain-data region saves in one write, the way via_t, scc_t and rtc_t do;
# a lost `sense` would restore a checkpoint taken between a CHECK CONDITION
# and the driver's REQUEST SENSE as NO SENSE.  This suite catches a field of
# that region that does not survive: it stages state across the whole
# struct, round-trips it, and compares.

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
EXTRA_SRCS += ../../../../src/core/storage/image_class.c ../../../../src/core/description.c
USE_IMAGE_LAYER := 1
include ../../common.mk
