# The per-machine checkpoint manifest (src/core/storage/checkpoint_machine.c),
# written against a stub emulator config.

TEST_NAME := checkpoint_manifest
TEST_SRCS := test.c stub_quick.c
TEST_HARNESS := isolated
EXTRA_SRCS := ../../../../src/core/storage/checkpoint_machine.c \
              ../../../../src/core/storage/storage_util.c \
              ../../../../src/core/vbuf.c
include ../../common.mk
