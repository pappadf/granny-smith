# RBV built-in video's VDAC (Bt450) unit test.
# Links the real builtin_rbv_video.c against local bus stubs and drives the
# VDAC ports as the machine's register window does: run-write, run-read,
# and the peek that reports a read without taking it.

TEST_NAME    := rbv_vdac
TEST_SRCS    := test.c
TEST_HARNESS := isolated
OMIT_STUBS   := shell memory debugger peripherals
STUBS        := code_marks
EXTRA_SRCS   := ../../../../src/machines/mdu/builtin_rbv_video.c
# The display head checkpoint block the card saves
EXTRA_SRCS += ../../../../src/core/peripherals/display.c
# The monitor catalog: a monochrome monitor's grays, and its response (card_init)
EXTRA_SRCS += ../../../../src/core/peripherals/monitor_catalog.c \
              ../../../../src/core/peripherals/crt_response.c
include ../../common.mk
