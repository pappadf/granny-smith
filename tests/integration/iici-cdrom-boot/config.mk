# Integration test configuration: IIci CD-ROM boot
#
# Boots a Macintosh IIci from a CD-ROM and nothing else — no hard disk, no
# floppy — proving the whole SCSI CD boot chain: the Start Manager scans the
# bus, reads the Driver Descriptor Map, loads the driver it names, mounts the
# Apple_HFS volume and boots the System Folder on it.
#
# There is NO CD-specific path in the ROM: a bootable Mac CD is laid out like a
# hard disk (partition map, driver partition, blessed System Folder), in the
# drive's 2048-byte blocks.  The disc here is a hard-disk image, whose own
# driver only a hard disk can use; the volume wrapper supplies a CD-ROM one
# (docs/internals/core/storage/bare-volume-wrapper.md).
#
# STATUS: working end to end — the disc boots to the Finder desktop at 8 MB in
# 24-bit addressing, with no PRAM seeding.  Getting there needed one emulator
# fix: READ(6) rejected any transfer over BUF_LIMIT (256 * 512 bytes), which is
# unreachable on a hard disk's 512-byte blocks but caught every CD-ROM READ(6)
# of more than 64 of its 2048-byte blocks.  System 7.5.3 reported the refused
# read as "Not enough memory is available while using “System”".  See the
# cd-desktop row comment.
#
# MEDIA: none new.  The main rows attach
# tests/data/systems/system_7_1_20mb_24ac_cd_32bit.img — 20 MB, already in
# gs-test-data, already booted as a hard disk by suite-iici — through
# scsi.bus.attach_cdrom.

TEST_NAME := IIci CD-ROM boot
TEST_DESC := Boot a Macintosh IIci from a bootable Apple system CD with no other storage attached, all the way to the Finder desktop

TEST_ROM := roms/iici-368cadfe.rom

# The script boots the machine itself so it can attach the CD after
# construction and control the RAM size per arm.
TEST_ARGS := model=iici ram=8192

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := extended
