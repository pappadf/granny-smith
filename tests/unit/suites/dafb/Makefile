# DAFB register-level unit test.
# Links the real dafb.c against the isolated stubs: depth matrix (PCBR0),
# Swatch geometry derivation from the ROM's observed mode-set values,
# AC842 CLUT component phase, DP8531 commit, monitor-sense protocol,
# frame-buffer base/stride decode, the monitor models (the response curve of
# the 16" and 21" RGB, blue as gray on the monochrome ones), and
# interrupt-clear side effects.

TEST_NAME    := dafb
TEST_SRCS    := test.c
TEST_HARNESS := isolated
OMIT_STUBS   := shell memory debugger peripherals
STUBS        := display_class assert
EXTRA_SRCS   := ../../../../src/machines/runtime/dafb.c \
                ../../../../src/core/peripherals/monitor_catalog.c \
                ../../../../src/core/peripherals/nubus/crt_response.c
include ../../common.mk
