TEST_NAME     := voodoo2_stages
TEST_SRCS     := test.c
TEST_HARNESS  := none
STUBS         := checkpoint assert breadcrumb
EXTRA_SRCS    := ../../../../src/core/peripherals/pci/cards/raster_queue.c \
                 ../../../../src/core/peripherals/pci/cards/voodoo2_gpu.c \
                 ../../../../src/core/peripherals/pci/cards/gpu_link.c \
                 ../../../../src/core/mailbox/mailbox_ring.c \
                 ../../../../src/core/object/value.c
EXTRA_LDFLAGS := -lpthread
EXTRA_CFLAGS  := -DVECTORS_PATH=\"$(CURDIR)/vectors.txt\"
include ../../common.mk

# The WGSL half: the same vectors through app/web2's shader stages on
# headless Chromium's WebGPU (wgsl_check.cjs; needs Playwright's Chromium).
.PHONY: wgsl
wgsl:
	NODE_PATH="$(CURDIR)/../../../e2e/node_modules:$$(npm root -g)" node $(CURDIR)/wgsl_check.cjs
