# PPC translation tier, one instruction at a time (ppc_jit.c).  Natively:
# every translatable word is emitted as a module of its own and the module
# validated (sections, control structure, label depths, indices), on the
# 601, 604 and 750.  Under emcc + node (`make -C tests/unit run-wasm32`)
# each module also runs, against the interpreter on the same state: the
# per-instruction differential of the translated code, FP emitters
# included.

TEST_NAME := ppc_jit
TEST_SRCS := test.c
TEST_HARNESS := cpu
EXTRA_SRCS := ../../../../src/core/cpu/ppc/ppc.c \
              ../../../../src/core/cpu/ppc/ppc_run.c \
              ../../../../src/core/cpu/ppc/ppc_mmu.c \
              ../../../../src/core/cpu/ppc/ppc_fpu.c \
              ../../../../src/core/cpu/ppc/ppc_softfp.c \
              ../../../../src/core/cpu/ppc/ppc_disasm.c \
              ../../../../src/core/cpu/ppc/ppc_jit.c \
              ../../../../src/core/cpu/ppc/ppc_jit_diag.c
EXTRA_CFLAGS := -I$(abspath ../../../../src/core/cpu/ppc)
STUBS := breadcrumb
# The translated modules are installed in the function table (ppc_jit.c)
ifeq ($(notdir $(CC)),emcc)
EXTRA_LDFLAGS := -sALLOW_TABLE_GROWTH
endif
include ../../common.mk
