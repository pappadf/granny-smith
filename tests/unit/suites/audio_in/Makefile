# Audio input (audio_in.c), natively: the host microphone's DSP
# (conditioning and resampling) and the guest-side source (tone, gain,
# dither, meter, capture) through its node, against the real object model
# and stub platform hooks.  See test.c.

TEST_NAME    := audio_in
TEST_SRCS    := test.c
TEST_HARNESS := none
STUBS        := machine_object assert checkpoint
EXTRA_SRCS   := ../../../../src/core/peripherals/audio_in.c \
                ../../../../src/core/object/object.c \
                ../../../../src/core/object/parse.c \
                ../../../../src/core/object/value.c \
                ../../../../src/core/object/meta.c \
                ../../../../src/core/object/byte_store.c
include ../../common.mk
