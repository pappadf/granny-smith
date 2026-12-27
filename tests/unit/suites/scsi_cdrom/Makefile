# CD-ROM transfer-size unit test.
#
# Drives the REAL target stack (scsi.c + scsi_cdrom.c over a temp image)
# through the external-initiator API — scsi_external_select, then CDB bytes via
# scsi_push_data_out_byte — which is the same entry the 53C96 bus master uses.
# No emulator, no ROM, no media from gs-test-data.

TEST_NAME    := scsi_cdrom
TEST_SRCS    := test.c
TEST_HARNESS := isolated
EXTRA_SRCS   := ../../../../src/core/job/seam.c \
                ../../../../src/core/peripherals/scsi.c \
                ../../../../src/core/peripherals/scsi_bus.c \
                ../../../../src/core/peripherals/scsi_msgsession.c \
                ../../../../src/core/event/event.c \
                ../../../../src/core/peripherals/scsi_cdrom.c
# The image_t accessors (image.h)
EXTRA_SRCS += ../../../../src/core/storage/image_class.c
# The drive-to-image checkpoint reference the media controllers write
USE_IMAGE_LAYER := 1
include ../../common.mk
