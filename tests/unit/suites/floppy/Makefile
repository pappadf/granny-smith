# Floppy GCR codec, zone geometry and register-index decode.
#
# The subsystem's most testable parts are pure functions and had no coverage at
# all: the GCR encode/decode round trip, the rotate-add-xor checksum chain, the
# Sony zone geometry, and the address->register decode each board applies.
# Each of these once existed twice, which is cheap to make safe with a
# round-trip test and dangerous without one, and several past correctness bugs
# (a zone mask wider than its table, a lookup that aliased illegal bytes) are
# exactly what a table test catches.
#
# floppy_gcr.c is #included rather than linked so the test can reach its static
# encode_sector / decode_sector; the codec under them (storage/gcr.c) is linked.
# gcr_stubs.c supplies the image and log symbols that belong to subsystems
# this isolated suite does not link.

TEST_NAME    := floppy
TEST_SRCS    := test.c
TEST_HARNESS := isolated
EXTRA_SRCS   := gcr_stubs.c
EXTRA_CFLAGS  = -I$(EMU_ROOT)/core/peripherals -I$(EMU_ROOT)/core/storage

# The IWM and the SWIM, for the ISM write capture and the drive enables: driven
# through the register interface
EXTRA_SRCS += ../../../../src/core/peripherals/iwm.c
# Its CRC and the MFM layout's: codec_crc16_xmodem
STUBS        := fake_disk
USE_IMAGE_LAYER := 1
include ../../common.mk
