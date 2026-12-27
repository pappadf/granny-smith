# The Voodoo2 WebGPU translator's per-triangle shortcuts
# (src/core/peripherals/pci/cards/voodoo2_gpu.c): the per-TMU memo of the
# last texture resolve must hand back the same texture without a cache
# scan, and give way to the scan (and a re-upload) after a texture write,
# a palette change, another texture, or the entry's eviction; the last
# uniform block is reused, and matched against the open draw without a
# compare, only while the snapshot and the per-draw inputs are unchanged.
# test.c includes the translator to reach its statics, and fakes the GPU
# worker: the transport stubs drain the op ring and acknowledge every
# request.

TEST_NAME     := voodoo2_gpu_translator
TEST_SRCS     := test.c
TEST_HARNESS  := none
STUBS         := assert breadcrumb
EXTRA_SRCS    := ../../../../src/core/peripherals/pci/cards/voodoo2_raster.c \
                 ../../../../src/core/peripherals/pci/cards/raster_queue.c \
                 ../../../../src/core/peripherals/pci/cards/gpu_link.c \
                 ../../../../src/core/mailbox/mailbox_ring.c
SANITIZE      := $(if $(filter emcc%,$(notdir $(firstword $(CC)))),,-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
EXTRA_LDFLAGS := -lpthread
RUN_ENV       := ASAN_OPTIONS=detect_leaks=1
include ../../common.mk
