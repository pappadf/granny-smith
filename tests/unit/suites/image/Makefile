# The image layer's byte reads (src/core/storage/image.c, image_read_bytes
# and image_source) over the real layer, its medium in memory
# (support/fake_disk.h).  See test.c.

TEST_NAME    := image
TEST_SRCS    := test.c
TEST_HARNESS := isolated
STUBS        := fake_disk
USE_IMAGE_LAYER := 1
include ../../common.mk
