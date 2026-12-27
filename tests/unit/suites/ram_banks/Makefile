# ram_banks unit test
# The banked-RAM decode every memory controller shares (ram_banks.c) over the
# real memory map: windows, aliasing, later-wins, empty pages, placement, reach.

TEST_NAME    := ram_banks
TEST_SRCS    := test.c
TEST_HARNESS := isolated
# Real memory.c is included; stub_memory.c is excluded to avoid symbol conflicts
OMIT_STUBS   := memory
STUBS        := cpu lisa_mmu
EXTRA_SRCS   := ../../../../src/core/job/seam.c \
              ../../../../src/core/memory/memory.c \
              ../../../../src/machines/runtime/ram_banks.c \
              ../../../../src/core/memory/memory_class.c \
                ../../../../src/core/memory/mmu.c \
                ../../../../src/core/memory/mmu040.c \
                ../../../../src/core/memory/mmu851.c \
                ../../../../src/core/debug/debug_mmu.c \
                ../../../../src/core/object/meta.c \
                ../../../../src/core/object/object.c \
                ../../../../src/core/object/parse.c \
                ../../../../src/core/object/value.c
include ../../common.mk
