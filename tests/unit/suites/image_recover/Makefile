# Recovery of damaged disk images (src/core/vfs/image_recover.c, and the
# raw CD sector wrapper image_cdraw.c): each repair against an HFS volume
# built in memory, that a sound image and a foreign disk come back untouched,
# and that no mutation of a header crashes it.  The filesystem readers, the
# format registry and the resource-fork parser are the real code.
#
# Natively it runs under ASan + UBSan: the input is an untrusted file.

TEST_NAME := image_recover
TEST_SRCS := test.c
TEST_HARNESS := isolated
USE_NAMESPACE_LAYER := 1

SANITIZE := $(if $(filter emcc%,$(notdir $(firstword $(CC)))),,-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
EXTRA_CFLAGS := $(SANITIZE)
LDFLAGS += $(SANITIZE)
export ASAN_OPTIONS := max_allocation_size_mb=256:detect_leaks=1

include ../../common.mk
