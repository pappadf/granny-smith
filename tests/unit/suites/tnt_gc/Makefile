# Grand Central unit test.
# Links the real tnt/grand_central.c (+ the real core/peripherals/dbdma.c behind the
# island's channel windows) against recording stubs and pins: the MkLinux
# initialisation sequence and events-driven acknowledge (clear mode 0),
# the NanoKernel's $80000000 ifMode1Clear acknowledge and the mode-1
# output-latch semantics the boot debugging established, the
# banked two-aperture NVRAM, BoxID byte/longword composition, the
# island's little-endian DBDMA register routing, and the board-guarded rows
# of its byte decode (MESH, the GBUS LCD).

TEST_NAME    := tnt_gc
TEST_SRCS    := test.c
TEST_HARNESS := none
STUBS        := machine_object assert checkpoint
EXTRA_SRCS   := ../../../../src/core/job/seam.c \
              ../../../../src/core/peripherals/dma_mem.c \
              ../../../../src/core/peripherals/dma_mem_bus.c \
                ../../../../src/machines/tnt/grand_central.c \
                ../../../../src/machines/runtime/board_io.c \
                ../../../../src/machines/ppc/escc_dbdma.c \
                ../../../../src/machines/ppc/macio.c \
                ../../../../src/machines/ppc/of_nvram.c \
                ../../../../src/machines/runtime/pram_defaults.c \
                ../../../../src/core/peripherals/pram_image.c \
                ../../../../src/core/object/object.c \
                ../../../../src/core/object/parse.c \
                ../../../../src/core/object/value.c \
                ../../../../src/core/object/meta.c \
                ../../../../src/core/object/byte_store.c \
                ../../../../src/core/peripherals/irq_controller.c \
                ../../../../src/core/peripherals/dbdma.c
include ../../common.mk
