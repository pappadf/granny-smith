# Generic PCI core unit test.
# Links the real core/peripherals/pci/{pci,config_space}.c against a stub
# bus environment and pins the config-cycle contract: absent devices read
# all-ones, the type-0 header assembles from the declaration, BAR sizing
# works by masked read-back, the command register gates the decode, the
# expansion-ROM enable bit is honoured, bridge windows dispatch to the
# right device and fault on everything else, and an empty socket seats
# nothing.

TEST_NAME    := pci
TEST_SRCS    := test.c
TEST_HARNESS := none
STUBS        := assert checkpoint prom machine_object
EXTRA_SRCS   := ../../../../src/core/peripherals/pci/pci.c \
                ../../../../src/core/peripherals/card_registry.c \
                ../../../../src/core/object/value.c \
                ../../../../src/core/peripherals/pci/config_space.c \
                ../../../../src/core/peripherals/dma_mem_bus.c
include ../../common.mk
