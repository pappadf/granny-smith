# SCRIPTS instruction-engine unit test.
#
# Links the real cards/scripts53c8xx.c against a flat guest-memory array
# and a MOCK SCSI target, with no PCI, no machine and no shared bus model
# underneath it.  That is the whole reason the engine is its own
# translation unit: five instruction classes and their failure modes are
# only affordable to cover if they can be driven directly.
#
# Pinned here: every instruction class and a negative case for each, the
# phase-mismatch law (the instruction does not execute and DSP is rewound
# to point AT it), the read-to-clear status discipline, the fatal /
# non-fatal split, masking that gates the pin but not the halt, and the
# runaway-program watchdog.

TEST_NAME    := scripts53c8xx
TEST_SRCS    := test.c
# The test supplies the mock bus, the mock guest memory and a recording
# checkpoint stream itself, so no stub modules are linked in.
TEST_HARNESS := none
# The assert stub: the engine's save asserts no SCRIPT is running.
STUBS        := assert
# sym53c825.c comes along for the register file.  The engine addresses
# registers by 7-bit number and now goes through the same accessors the host
# BAR windows use, so the read-to-clear and side-effect semantics are exercised
# rather than stubbed.  Its PCI surface stays out
# of the way behind the pci_* stubs the test already supplies.
# scsi_msgsession.c is the real IDENTIFY/SDTR/WDTR parser, shared with MESH.
# It is pure logic with no emulator dependencies, so the suite links the actual
# code rather than a stub -- a mocked message parser would not be the thing the
# engine depends on.
EXTRA_SRCS   := ../../../../src/core/peripherals/pci/cards/scripts53c8xx.c \
                ../../../../src/core/peripherals/pci/cards/sym53c825.c \
                ../../../../src/core/peripherals/scsi_msgsession.c \
                ../../../../src/core/peripherals/dma_mem_bus.c \
                ../../../../src/core/object/check_facts.c
include ../../common.mk
