# Lisa ProFile parallel hard disk unit test.
# Exercises the device handshake/state machine driving the shared base+delta
# image subsystem (real image.c + storage.c; no emulator/ROM/MMU).

TEST_NAME    := lisa_profile
TEST_SRCS    := test.c
TEST_HARNESS := isolated
# checkpoint_stubs.c supplies checkpoint_machine_dir (image_delta_dir asks for
# it) without dragging in checkpoint_machine.c — this suite never checkpoints
# (always inits with a NULL checkpoint).
EXTRA_SRCS   := ../../../../src/machines/lisa/lisa_profile.c \
                ../../../../src/core/storage/image.c \
                ../../../../src/core/storage/image_kind.c \
                ../../../../src/core/storage/image_ref.c \
                ../../../../src/core/platform_hooks.c \
                ../../../../src/core/storage/image_wrap_sniff.c \
                ../../../../src/core/storage/image_iso9660.c \
                ../../../../src/core/storage/image_apm.c \
                ../../../../src/core/storage/storage_util.c \
                ../../../../src/core/storage/image_scratch.c \
                ../../../../src/core/storage/storage.c \
                ../../../../src/core/storage/disk_io.c \
                ../../../../src/peeler/lib/appledouble.c \
                ../../../../src/core/storage/image_ndif.c \
                $(wildcard ../../../../src/codec/lib/*.c) \
                ../../../../src/core/storage/image_udif.c \
                ../../../../src/core/storage/resource_fork.c \
                ../../../../src/core/storage/macroman.c \
                checkpoint_stubs.c
# lisa_profile.h lives under machines/lisa; checkpoint_images.h under
# machines/runtime — neither is on common.mk's default include path.
EXTRA_CFLAGS  = -I$(EMU_ROOT)/machines/lisa -I$(EMU_ROOT)/machines/runtime

USE_SOURCE_LAYER := 1
include ../../common.mk
