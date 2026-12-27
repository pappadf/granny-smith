# Lisa ProFile parallel hard disk unit test.
# Exercises the device handshake/state machine driving the shared base+delta
# image subsystem (real image.c + storage.c; no emulator/ROM/MMU).

TEST_NAME    := lisa_profile
TEST_SRCS    := test.c
TEST_HARNESS := isolated
EXTRA_SRCS   := ../../../../src/machines/lisa/lisa_profile.c
# lisa_profile.h lives under machines/lisa, and machines/runtime holds the
# rest of the family runtime it includes; neither is on common.mk's default
# include path.
EXTRA_CFLAGS  = -I$(EMU_ROOT)/machines/lisa -I$(EMU_ROOT)/machines/runtime

USE_IMAGE_LAYER := 1
include ../../common.mk
