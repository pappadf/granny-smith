# monitor_catalog.c and crt_response.c: the response of each catalogue monitor
# (the inverse of the gamma table Apple's ROMs load for it), its hand-over to a
# display, and the formats it applies to.  See test.c.

TEST_NAME    := monitor_catalog
TEST_SRCS    := test.c
TEST_HARNESS := none
STUBS        := assert
EXTRA_SRCS   := ../../../../src/core/peripherals/monitor_catalog.c \
                ../../../../src/core/peripherals/crt_response.c
include ../../common.mk
