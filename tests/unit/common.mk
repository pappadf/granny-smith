## Shared build logic for unit test sub-makefiles
#
# Usage inside a test directory Makefile (under suites/<name>/):
#   TEST_NAME     := mytest           # (required) test binary name
#   TEST_SRCS     := test.c           # (required) test sources (relative to test dir)
#   TEST_HARNESS  := isolated         # isolated (default), cpu, or none
#   EXTRA_SRCS    := ../../../src/... # (optional) additional source files
#   EXTRA_CFLAGS  := -DFOO            # (optional) additional compiler flags
#   EXTRA_LDFLAGS := -lz              # (optional) additional link flags
#   STUBS         := assert           # (optional) support/stub_<name>.c to add
#   OMIT_STUBS    := memory           # (optional) harness stubs to leave out
#   SANITIZE      := -fsanitize=...   # (optional) sanitizer flags, compile + link
#   INCLUDE_FLAGS := -I...            # (optional) replaces the default list
#   RUN_ENV       := VAR=value        # (optional) environment for the run
#   include ../../common.mk
#
# Harness modes:
#   isolated  Pure unit tests, no emulator subsystems (only stubs)
#   cpu       CPU tests with real memory and CPU
#   none      No harness and no default stubs: the test supplies main() and
#             its own mocks, and names any support stubs it wants in STUBS
#
# Dependency tracking: automatic via -MMD -MP.
# Header changes trigger correct recompilations.

ifndef TEST_NAME
$(error TEST_NAME not set before including common.mk)
endif

# Default to isolated mode
TEST_HARNESS ?= isolated

# -- Root directories --

UNIT_ROOT      := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
WORKSPACE_ROOT := $(abspath $(UNIT_ROOT)/../..)
EMU_ROOT       := $(WORKSPACE_ROOT)/src

# -- Build directories --
# Objects go under BUILD_DIR/obj/<test>/ to avoid collision with binary.

BUILD_DIR  ?= $(UNIT_ROOT)/build
OBJ_DIR    := $(BUILD_DIR)/obj/$(TEST_NAME)
# TARGET_EXT names the wasm32 run's output (.js) apart from the native one.
TARGET_EXT ?=
TARGET     := $(BUILD_DIR)/$(TEST_NAME)$(TARGET_EXT)

# -- Compiler and flags --

# make's built-in CC=cc outranks `CC ?=`; replace only that default.
ifeq ($(origin CC),default)
CC := gcc
endif

# The product builds' dialect and warnings, with the feature macros headless
# uses (src/build-flags.mk): without them the unit build sees different
# declarations than the product.  WERROR=1 (set in CI) makes every warning
# an error.
include $(WORKSPACE_ROOT)/src/build-flags.mk
BASE_CFLAGS := -O0 -g $(WARN_CFLAGS) $(FEATURE_CFLAGS)

# The core and machine header directories are the ones both product builds
# use (src/sources.mk); the unit build puts its support shims first and
# builds against the wasm platform headers.  A suite that deliberately
# compiles against a narrower set sets INCLUDE_FLAGS itself.
CORE_DIR     := $(EMU_ROOT)/core
MACHINES_DIR := $(EMU_ROOT)/machines
PEELER_DIR   := $(EMU_ROOT)/peeler
CODEC_DIR    := $(EMU_ROOT)/codec
include $(WORKSPACE_ROOT)/src/sources.mk

# The byte-source layer (src/core/storage/source.h) that storage.c and
# image.c read through -- sources, the chunk cache, the format registry and
# the NDIF/UDIF/QCOW2/MOOF adapters -- and the peeler and codec libraries
# it is built on.  A suite linking storage.c or image.c sets
# USE_SOURCE_LAYER := 1 before including this file.
SOURCE_LAYER_SRCS := $(addprefix $(CORE_DIR)/storage/,source.c source_cache.c format_registry.c \
                       image_cdraw.c image_chunkmap.c image_ndif.c image_qcow2.c image_udif.c image_moof.c image_dc42.c \
                       udif_writer.c image_volume.c image_apm.c gcr.c resource_fork.c) \
                     $(CORE_DIR)/macroman.c \
                     $(CORE_DIR)/host_file.c \
                     $(CORE_DIR)/vbuf.c \
                     $(PEELER_SRC) $(CODEC_SRC)

# The image layer (src/core/storage/image.h) over the source layer: the
# delta engine, the image and its kinds, and the value code an image's
# parameters are written with.  A suite linking image.c sets
# USE_IMAGE_LAYER := 1 (which brings the source layer too).
IMAGE_LAYER_SRCS := $(addprefix $(CORE_DIR)/storage/,storage.c image.c image_kind.c) \
                    $(CORE_DIR)/platform_hooks.c \
                    $(addprefix $(CORE_DIR)/object/,object.c parse.c meta.c api.c value.c value_format.c json_value.c)

# The media layer over the image layer: the image node and its bays, and a
# machine's media record (src/core/storage/media.h) with the description it
# lives in.  A suite linking image_class.c or media.c sets
# USE_MEDIA_LAYER := 1 (which brings the image and source layers too); the
# drives and bays media.c reaches beyond it have weak fallbacks
# (support/stub_media.c).
MEDIA_LAYER_SRCS := $(addprefix $(CORE_DIR)/storage/,image_class.c media.c) \
                    $(UNIT_ROOT)/support/stub_media.c \
                    $(CORE_DIR)/description.c

# The VFS namespaces over the source layer (src/core/vfs/namespace.h): the
# disk namespace and its filesystem readers (fs_*.c), and the archive
# namespace.  A suite linking any of them sets USE_NAMESPACE_LAYER := 1
# (which brings the source layer too).
NAMESPACE_LAYER_SRCS := $(addprefix $(CORE_DIR)/vfs/,namespace.c image_recover.c ns_disk.c ns_archive.c \
                          fs_hfs.c fs_mfs.c fs_ufs.c fs_iso9660.c)

INCLUDE_FLAGS ?= -I$(UNIT_ROOT)/support \
                 $(CORE_INCLUDES) \
                 -I$(EMU_ROOT)/platform/wasm \
                 $(PEELER_INCLUDES) \
                 -DUNIT_TEST_PLATFORM_OVERRIDE \
                 -include $(UNIT_ROOT)/support/platform.h \
                 -include $(UNIT_ROOT)/support/log.h

# The predecoded cores include generated T1 headers (scripts/gen-pd-cases.py);
# they are produced once into $(WORKSPACE_ROOT)/build/gen for every suite.
GS_ROOT := $(WORKSPACE_ROOT)/
include $(WORKSPACE_ROOT)/src/core/cpu/pdgen.mk
INCLUDE_FLAGS += -I$(PDGEN_OUT)

SANITIZE ?=

CFLAGS  := $(BASE_CFLAGS) $(SANITIZE) $(INCLUDE_FLAGS)
LDFLAGS ?=
LDFLAGS += -rdynamic -lm $(SANITIZE)
EXTRA_LDFLAGS ?=

# -- Harness and stub configuration --

EMU_SRCS ?=
STUBS ?=
OMIT_STUBS ?=

ifeq ($(TEST_HARNESS),none)
  HARNESS_SRCS :=
  STUB_SRCS :=
  COMMON_SRCS :=

else ifeq ($(TEST_HARNESS),isolated)
  # Isolated mode: stub-only harness, no real emulator subsystems
  HARNESS_SRCS := $(UNIT_ROOT)/support/harness_common.c \
                  $(UNIT_ROOT)/support/harness_isolated.c
  STUB_SRCS := $(UNIT_ROOT)/support/stub_platform.c \
               $(UNIT_ROOT)/support/stub_shell.c \
               $(UNIT_ROOT)/support/stub_checkpoint.c \
               $(UNIT_ROOT)/support/stub_checkpoint_strings.c \
               $(UNIT_ROOT)/support/stub_system.c \
               $(UNIT_ROOT)/support/stub_memory.c \
               $(UNIT_ROOT)/support/stub_debugger.c \
               $(UNIT_ROOT)/support/stub_peripherals.c \
               $(UNIT_ROOT)/support/stub_assert.c
  COMMON_SRCS := $(HARNESS_SRCS) $(STUB_SRCS)

else ifeq ($(TEST_HARNESS),cpu)
  # CPU mode: harness with real CPU and memory
  HARNESS_SRCS := $(UNIT_ROOT)/support/harness_common.c \
                  $(UNIT_ROOT)/support/harness_cpu.c
  STUB_SRCS := $(UNIT_ROOT)/support/stub_platform.c \
               $(UNIT_ROOT)/support/stub_shell.c \
               $(UNIT_ROOT)/support/stub_checkpoint.c \
               $(UNIT_ROOT)/support/stub_checkpoint_strings.c \
               $(UNIT_ROOT)/support/stub_system.c \
               $(UNIT_ROOT)/support/stub_debugger.c \
               $(UNIT_ROOT)/support/stub_peripherals.c \
               $(UNIT_ROOT)/support/stub_lisa_mmu.c \
               $(UNIT_ROOT)/support/stub_assert.c
  EMU_SRCS += $(EMU_ROOT)/core/cpu/cpu.c \
              $(EMU_ROOT)/core/cpu/cpu_68000.c \
              $(EMU_ROOT)/core/cpu/cpu_68020.c \
              $(EMU_ROOT)/core/cpu/cpu_68030.c \
              $(EMU_ROOT)/core/cpu/cpu_68040.c \
              $(EMU_ROOT)/core/cpu/predecode.c \
              $(EMU_ROOT)/core/cpu/cpu_disasm.c \
              $(EMU_ROOT)/core/cpu/fpu.c \
              $(EMU_ROOT)/core/cpu/fpu_transc.c \
              $(EMU_ROOT)/core/cpu/fpu_format.c \
              $(EMU_ROOT)/core/cpu/fpu_packed.c \
              $(EMU_ROOT)/core/memory/memory.c \
              $(EMU_ROOT)/core/memory/memory_class.c \
              $(EMU_ROOT)/core/memory/mmu.c \
              $(EMU_ROOT)/core/memory/mmu040.c \
              $(EMU_ROOT)/core/memory/mmu851.c \
              $(EMU_ROOT)/core/debug/debug_mmu.c \
              $(EMU_ROOT)/core/object/alias.c \
              $(EMU_ROOT)/core/object/meta.c \
              $(EMU_ROOT)/core/object/object.c \
              $(EMU_ROOT)/core/job/seam.c \
              $(EMU_ROOT)/core/object/parse.c \
              $(EMU_ROOT)/core/object/value.c
  COMMON_SRCS := $(HARNESS_SRCS) $(STUB_SRCS)

else
  $(error Invalid TEST_HARNESS '$(TEST_HARNESS)'. Use: isolated, cpu or none)
endif

# Weak fallbacks for the build engine's symbols, in every suite (stub_engine.c)
COMMON_SRCS += $(UNIT_ROOT)/support/stub_engine.c

# Harness stubs a suite replaces with the real module (e.g. memory), and
# support stubs it adds by name.  The checkpoint stub brings the bounded
# count/string readers built over it (stub_checkpoint_strings.c).
STUBS := $(STUBS) $(if $(filter checkpoint,$(STUBS)),$(if $(filter checkpoint_strings,$(STUBS)),,checkpoint_strings))
COMMON_SRCS := $(filter-out $(foreach s,$(OMIT_STUBS),$(UNIT_ROOT)/support/stub_$(s).c),$(COMMON_SRCS)) \
               $(foreach s,$(STUBS),$(UNIT_ROOT)/support/stub_$(s).c)
# The GS_ASSERT handlers come with the assert stub: they are the tools'
# too, so they live outside the unit tree (src/platform/gs_assert_abort.c).
COMMON_SRCS += $(if $(filter $(UNIT_ROOT)/support/stub_assert.c,$(COMMON_SRCS)),$(EMU_ROOT)/platform/gs_assert_abort.c)

# -- Source and object file collection --
# All source paths are converted to absolute, then mapped to object
# files under OBJ_DIR mirroring the workspace-relative directory
# structure.  This avoids name collisions across directories.

# Each file once, in first-listed order: a suite's own list and a shared
# one (SOURCE_LAYER_SRCS) may both name a file.
uniq = $(if $1,$(firstword $1) $(call uniq,$(filter-out $(firstword $1),$1)))
ifeq ($(USE_MEDIA_LAYER),1)
EXTRA_SRCS += $(MEDIA_LAYER_SRCS)
USE_IMAGE_LAYER := 1
endif
ifeq ($(USE_IMAGE_LAYER),1)
EXTRA_SRCS += $(IMAGE_LAYER_SRCS)
USE_SOURCE_LAYER := 1
endif
ifeq ($(USE_NAMESPACE_LAYER),1)
EXTRA_SRCS += $(NAMESPACE_LAYER_SRCS)
USE_SOURCE_LAYER := 1
endif
ifeq ($(USE_SOURCE_LAYER),1)
EXTRA_SRCS += $(SOURCE_LAYER_SRCS)
endif
ALL_SRCS := $(call uniq,$(abspath $(addprefix $(CURDIR)/,$(TEST_SRCS))) \
            $(abspath $(COMMON_SRCS)) \
            $(abspath $(EMU_SRCS)) \
            $(abspath $(EXTRA_SRCS)))

# /workspaces/granny-smith/some/path/foo.c -> $(OBJ_DIR)/some/path/foo.o
OBJ := $(foreach s,$(ALL_SRCS),$(OBJ_DIR)/$(patsubst $(WORKSPACE_ROOT)/%,%,$(patsubst %.c,%.o,$(s))))
DEP := $(OBJ:.o=.d)

# -- Build rules --

.PHONY: all run clean

all: $(TARGET)

# Objects depend on the flags they were compiled with: a stamp named after a
# hash of the compile flags, so changing EXTRA_CFLAGS, SANITIZE or CC
# rebuilds the suite instead of linking objects compiled the old way.
FLAGS_HASH  := $(shell printf '%s' '$(subst ','\'',$(CC) $(CFLAGS) $(EXTRA_CFLAGS))' | md5sum | cut -c1-12)
FLAGS_STAMP := $(OBJ_DIR)/flags-$(FLAGS_HASH).stamp
$(FLAGS_STAMP):
	@mkdir -p $(dir $@)
	@rm -f $(OBJ_DIR)/flags-*.stamp
	@touch $@
$(OBJ): $(FLAGS_STAMP)

# Compile: workspace source -> object under OBJ_DIR
$(OBJ_DIR)/%.o: $(WORKSPACE_ROOT)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -MMD -MP -c $< -o $@

# Link: objects -> test binary
$(TARGET): $(OBJ)
	@mkdir -p $(dir $@)
	@echo "[LD ] $@"
	$(CC) $(OBJ) -o $@ $(LDFLAGS) $(EXTRA_LDFLAGS)

# Include auto-generated header dependency files
-include $(DEP)

# Generated T1 headers (pdgen.mk): every core object depends on its
# architecture's set.
$(call pdgen_cpu_objs,$(OBJ_DIR)/src/core): $(PDGEN_CPU_HEADERS)
$(call pdgen_ppc_objs,$(OBJ_DIR)/src/core): $(PDGEN_PPC_HEADERS)

# Run the test binary.  EXEC_WRAPPER lets the same suite run on wasm32 -- `make run
# CC=emcc EXEC_WRAPPER=node` -- where size_t and long are 32 bits.  It is
# resolved through the shell because, with emsdk on PATH,
# /opt/emsdk/node is a directory that precedes /usr/bin and make's own exec
# stops at it with "Permission denied".
EXEC_WRAPPER ?=
EXEC_WRAPPER_BIN := $(if $(EXEC_WRAPPER),$(shell command -v $(EXEC_WRAPPER)))
RUN_ENV ?=
run: $(TARGET)
	$(RUN_ENV) $(EXEC_WRAPPER_BIN) $(TARGET)

# Clean this test's artifacts
clean:
	rm -f $(TARGET)
	rm -rf $(OBJ_DIR)
