TEST_NAME := ndif
TEST_SRCS := test.c
TEST_HARNESS := isolated
EXTRA_SRCS := $(wildcard ../../../../src/codec/lib/*.c) \
              ../../../../src/core/storage/image_ndif.c \
              ../../../../src/core/storage/resource_fork.c \
              ../../../../src/core/host_file.c \
              ../../../../src/core/storage/macroman.c
USE_SOURCE_LAYER := 1
include ../../common.mk
