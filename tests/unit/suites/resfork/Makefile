TEST_NAME := resfork
TEST_SRCS := test.c
TEST_HARNESS := isolated
EXTRA_SRCS := ../../../../src/core/storage/resource_fork.c \
              ../../../../src/core/storage/macroman.c \
              $(wildcard ../../../../src/codec/lib/*.c) \
              ../../../../src/core/host_file.c ../../../../src/core/vbuf.c
include ../../common.mk
