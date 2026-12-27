# A GCR floppy's sector tags are in-band (each sector one [12 tag][512 data]
# block), so they live in the delta and travel with the data: through a
# checkpoint and through reopening the delta.  The suite saves an image into
# an in-memory checkpoint (test.c replaces the checkpoint stubs) and restores
# it through the real mac_checkpoint_restore_one_image.

TEST_NAME    := image_tags
TEST_SRCS    := test.c
TEST_HARNESS := isolated
OMIT_STUBS   := checkpoint
EXTRA_SRCS   := ../../../../src/core/storage/checkpoint_images.c \
                ../../../../src/core/storage/media_ejected.c \
                ../../../../src/core/job/seam.c \
                ../../../../src/core/description.c
EXTRA_CFLAGS  = -I$(EMU_ROOT)/machines/runtime
USE_IMAGE_LAYER := 1
include ../../common.mk
