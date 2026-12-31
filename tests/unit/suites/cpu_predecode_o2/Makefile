# The cpu_predecode suite again, with the 68000 core optimized as in the
# product: what the compiler makes of the handlers' slow-path flag shows only
# there (the suites build with -O0).  The other cores share the template and
# take a minute each at -O2, so they keep the default.
TEST_NAME := cpu_predecode_o2
TEST_SRCS := ../cpu_predecode/test.c
TEST_HARNESS := cpu
include ../../common.mk

$(OBJ_DIR)/src/core/cpu/cpu_68000.o: EXTRA_CFLAGS += -O2
