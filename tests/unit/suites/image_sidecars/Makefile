# Where a writable mount's delta+journal land when the caller names no delta
# directory (src/core/storage/image.c, image_create): the scratch root --
# GS_STORAGE_CACHE when set, else /tmp/gs-image-scratch -- and never beside the
# base.  Deltas are per-instance, so one beside the base is an orphan the
# moment the process exits, and shared media (tests/data) collected them from
# every ad-hoc debug session.

TEST_NAME    := image_sidecars
TEST_SRCS    := test.c
TEST_HARNESS := isolated
EXTRA_SRCS   := ../../../../src/core/job/seam.c
USE_IMAGE_LAYER := 1
include ../../common.mk
