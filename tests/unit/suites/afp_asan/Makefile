# The afp suite again, under AddressSanitizer.
#
# The AFP server keeps views into arrays that grow by realloc (the desktop
# icon store, the CNID catalog).  Whether a stale view reads freed memory
# that still holds the old bytes depends on the allocator, so a plain run
# can pass by luck where ASan fails every time.  Native
# only: the wasm32 tier runs the plain suite.

TEST_NAME := afp_asan
TEST_SRCS := ../afp/test.c ../afp/stub_atalk.c
TEST_HARNESS := isolated
# rename() goes through stub_atalk.c, which can refuse directories as
# the browser's OPFS backend does.
EXTRA_LDFLAGS := -Wl,--wrap=rename
EXTRA_SRCS := ../../../../src/core/network/appletalk_server.c \
              ../../../../src/core/network/appletalk_nbp_service.c \
              ../../../../src/core/network/afp_volume.c \
              ../../../../src/core/network/afp_params.c \
              ../../../../src/core/network/afp_enum.c \
              ../../../../src/core/network/afp_remote.c \
              $(wildcard ../../../../src/codec/lib/*.c) \
              ../../../../src/core/host_file.c ../../../../src/core/vbuf.c \
              ../../../../src/core/network/afp_applog.c \
              ../../../../src/core/network/afp_catalog.c \
              ../../../../src/core/network/afp_desktop.c \
              ../../../../src/core/network/afp_fork.c \
              ../../../../src/core/network/afp_meta.c \
              ../../../../src/core/storage/macroman.c \
              ../../../../src/peeler/lib/appledouble.c
EXTRA_CFLAGS := -fsanitize=address -fno-omit-frame-pointer -DAFP_MAX_ENUM_ENTRIES=1023u -DAFP_VOL_ID_MAX=16u
LDFLAGS := -fsanitize=address
include ../../common.mk
