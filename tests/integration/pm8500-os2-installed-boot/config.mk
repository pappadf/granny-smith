# Integration test: cold boot of an installed OS/2 Warp (PowerPC Edition)
# on a stock Power Macintosh 8500
#
# The first boot of a freshly installed disk, from the powermac-os2 boot
# floppy (nothing in NVRAM), over MESH and on Control, to the desktop.
#
# MEDIA-GATED.  The ROM is in the test data; the boot floppy and the
# installed disk come from $GS_EXTRA_MEDIA_DIR/os2-ppc-pm8500/.  The row
# SKIPS cleanly without them; lib/os2.lua lists what goes where.

TEST_NAME := PM8500 OS/2 installed boot
TEST_DESC := Cold-boots an installed OS/2 Warp (PowerPC Edition) on a stock Power Macintosh 8500 from the powermac-os2 floppy to its desktop, with no General Protection Fault

TEST_ROM := roms/pm7500-pm8500-pm9500-96cd923d.rom

TEST_ARGS := model=pm8500

TEST_TIMEOUT := 1800

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := extended
