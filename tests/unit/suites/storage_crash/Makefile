# The storage engine and a quick save's publish under crashes.  See test.c.
#
# storage.c and io_worker.c are compiled inside test.c, which stands in for
# the file calls they make to record them.
TEST_NAME := storage_crash
TEST_SRCS := test.c
TEST_HARNESS := isolated
EXTRA_SRCS := ../../../../src/core/work_queue.c
EXTRA_CFLAGS := -O1

USE_SOURCE_LAYER := 1
include ../../common.mk
