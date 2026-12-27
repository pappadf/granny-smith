# A READ the backing store fails, in the build that ships.
#
# run_cmd's only check on disk_read_data's count was assert(), which -DNDEBUG
# removes from the release profile, so there a failed in-range read returned
# STATUS GOOD over whatever the data buffer last held.  In every other build
# image.c's GS_ASSERTF aborts first, so this suite is built as the release
# profile is (-DGS_FAST -DNDEBUG): both checks gone, and only the SCSI layer's
# own handling between the failure and the guest.

TEST_NAME    := scsi_short_read
TEST_SRCS    := test.c
TEST_HARNESS := isolated
EXTRA_CFLAGS := -DGS_FAST -DNDEBUG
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
