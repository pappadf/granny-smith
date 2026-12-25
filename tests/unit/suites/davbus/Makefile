# DAVbus sound cell unit test: the frame-credit pacing of its DBDMA output
# port, against a stub DBDMA engine, scheduler and host audio stream.  See
# test.c.

TEST_NAME    := davbus
TEST_SRCS    := test.c
TEST_HARNESS := none
STUBS        := assert
EXTRA_SRCS   := ../../../../src/core/peripherals/davbus.c \
                ../../../../src/core/peripherals/awacs.c
include ../../common.mk
