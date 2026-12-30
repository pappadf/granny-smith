# A machine's checkpoint blocks (core/checkpoint_blocks.c) against the real
# stream reader: an object's path is checked before its block is read.  See
# test.c.
#
# No harness, for the reason the checkpoint suite gives: the isolated harness
# links support/stub_checkpoint.c, which stubs the reader this suite needs.

TEST_NAME    := checkpoint_blocks
TEST_SRCS    := test.c
TEST_HARNESS := none
STUBS        := machine_object assert
EXTRA_SRCS   := ../../../../src/core/job/seam.c \
                ../../../../src/core/checkpoint.c \
                $(wildcard ../../../../src/codec/lib/*.c) \
                ../../../../src/core/checkpoint_blocks.c \
                ../../../../src/core/io/io_worker.c \
                ../../../../src/core/work_queue.c \
                ../../../../src/core/host_file.c \
                ../../../../src/core/vbuf.c \
                ../../../../src/core/object/object.c \
                ../../../../src/core/object/parse.c \
                ../../../../src/core/object/value.c \
                ../../../../src/core/object/meta.c
include ../../common.mk
