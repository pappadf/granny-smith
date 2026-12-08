# Integration test: installing OS/2 Warp (PowerPC Edition) on a stock
# Power Macintosh 8500
#
# The whole installation, from a cold machine to "Installation Complete",
# the way a person does it: two lines at `0 >` off the powermac-os2 boot
# floppy (nothing in NVRAM), the disk and the CD on the internal MESH bus,
# the installer on the on-board Control video, three Enters.
#
# MEDIA-GATED.  The ROM is in the test data; the patched OS/2 CD and the
# boot floppy are IBM-derived or built with it and come from
# $GS_EXTRA_MEDIA_DIR/os2-ppc-pm8500/.  The row SKIPS cleanly without them;
# lib/os2.lua lists what goes where.

TEST_NAME := PM8500 OS/2 install
TEST_DESC := Installs OS/2 Warp (PowerPC Edition) on a stock Power Macintosh 8500 from the powermac-os2 floppy, over MESH and on Control, to Installation Complete

TEST_ROM := roms/pm7500-pm8500-pm9500-96cd923d.rom

TEST_ARGS := model=pm8500

# A blank 1 GB disk, sparse; the installer partitions it.
TEST_SETUP := python3 -c "open('$(WORK_DIR)/os2-hd.img', 'wb').truncate(1 << 30)"

TEST_TIMEOUT := 3600

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := extended
