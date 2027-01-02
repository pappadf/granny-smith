TEST_NAME := ppc_ports
TEST_SRCS := test.c stub_net.c
TEST_HARNESS := isolated
# The PPC session layer's port table (appletalk_ppc.c): what a browse of
# several machines leaves, and which of them an open dials.  NBP and ADSP
# beneath it are stubs the test answers through (stub_net.c).
EXTRA_SRCS := ../../../../src/core/job/seam.c \
              ../../../../src/core/network/appletalk_ppc.c \
              ../../../../src/core/macroman.c \
              ../../../../src/core/object/value.c \
              ../../../../src/core/object/object.c \
              ../../../../src/core/object/parse.c \
              ../../../../src/core/object/meta.c \
              ../../../../src/core/object/value_format.c ../../../../src/core/vbuf.c
include ../../common.mk
