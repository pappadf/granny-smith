# AMIC Ethernet DMA unit test.
# Links the real machines/pdm/amic_enet.c and core/peripherals/mace.c with a
# flat RAM for the DMA window, and drives them the way the PDM MACE driver
# does: the transmit set's count and arm, the receive ring's frame layout
# (data at page + 8, status RFS1 RFS0 RFS3 RFS2 at page + 0, head last),
# the write-1-to-clear flags, the read that clears the transmit flag, the
# ring's wrap and its overrun stall, RST, and the one-deep transmit status.

TEST_NAME    := amic_enet
TEST_SRCS    := test.c
TEST_HARNESS := none
EXTRA_SRCS   := $(wildcard ../../../../src/codec/lib/*.c) \
                ../../../../src/core/peripherals/dma_mem.c \
                ../../../../src/core/peripherals/mace.c \
                ../../../../src/machines/pdm/amic_enet.c
include ../../common.mk
