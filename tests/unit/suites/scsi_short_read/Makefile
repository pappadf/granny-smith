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
                ../../../../src/core/peripherals/scsi_cdrom.c \
                ../../../../src/core/storage/image.c \
                ../../../../src/core/storage/image_wrap_sniff.c \
                ../../../../src/core/storage/image_apm.c \
                ../../../../src/core/storage/storage_util.c \
                ../../../../src/core/storage/image_scratch.c \
                ../../../../src/core/storage/storage.c \
                ../../../../src/core/storage/disk_io.c \
                ../../../../src/peeler/lib/appledouble.c \
                ../../../../src/core/storage/image_ndif.c \
                $(wildcard ../../../../src/codec/lib/*.c) \
                ../../../../src/core/storage/image_udif.c \
                ../../../../src/core/storage/resource_fork.c \
                ../../../../src/core/storage/macroman.c \
                ../../../../src/core/object/object.c \
        ../../../../src/core/object/parse.c \
                ../../../../src/core/object/value.c \
                ../../../../src/core/object/meta.c \
                ../../../../src/core/object/api.c \
                ../../../../src/core/object/json_value.c \
        ../../../../src/core/object/value_format.c ../../../../src/core/vbuf.c \
                ../../../../src/core/storage/drive_catalog.c
EXTRA_SRCS += ../../../../src/core/storage/image_part.c
USE_SOURCE_LAYER := 1
EXTRA_SRCS += ../../../../src/core/storage/image_iso9660.c
# The image_t accessors (image.h)
EXTRA_SRCS += ../../../../src/core/storage/image_access.c
EXTRA_SRCS += ../../../../src/core/storage/image_class.c
# The drive-to-image checkpoint reference the media controllers write
EXTRA_SRCS += ../../../../src/core/storage/image_ref.c
include ../../common.mk
