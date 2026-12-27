# The ATA channel (core/peripherals/ata.c): the task file, the PIO and DMA
# data paths of an ATA hard disk over an in-memory medium, and an ATAPI
# CD-ROM whose PACKET commands run on the real SCSI CD-ROM model.
TEST_NAME    := ata
TEST_SRCS    := test.c
# The media are the real image layer over memory (support/fake_disk.h); the
# test supplies the checkpoint stream and the few emulator hooks the SCSI
# bus model reaches for.
TEST_HARNESS := none
STUBS        := assert checkpoint_strings fake_disk
EXTRA_SRCS   := ../../../../src/core/job/seam.c \
                ../../../../src/core/peripherals/ata.c \
                ../../../../src/core/peripherals/scsi.c \
                ../../../../src/core/peripherals/scsi_bus.c \
                ../../../../src/core/event/event.c \
                ../../../../src/core/peripherals/scsi_cdrom.c \
                ../../../../src/core/peripherals/scsi_msgsession.c \
                ../../../../src/core/vbuf.c
EXTRA_SRCS += ../../../../src/core/storage/image_class.c
# The drive-to-image checkpoint reference the media controllers write
USE_IMAGE_LAYER := 1
include ../../common.mk
