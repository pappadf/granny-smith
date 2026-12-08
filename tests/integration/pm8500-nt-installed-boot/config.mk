# Integration test: booting an installed Windows NT 4.0 on a stock Power
# Macintosh 8500 (MESH disk, Control display, no cards).
#
# The disk pm8500-nt-install produces (gs-test-data
# systems/winnt_4_0_ppc_pm8500_512mb.img.7z) and the powermac-nt-hal v1.3
# floppy (systems/ans_nt_boot_floppy_cf3aa44.img.7z), cold-booted through
# the floppy's bootdisk.of to the logon screen, then a logon from the ADB
# keyboard.  See test.lua for the rungs.

TEST_NAME := Power Macintosh 8500 Windows NT installed boot
TEST_DESC := Cold-boots an installed Windows NT 4.0 PowerPC disk on a stock Power Macintosh 8500 (MESH, Control) through the powermac-nt-hal floppy's bootdisk.of to the logon screen, and logs on as Administrator from the ADB keyboard

TEST_ROM := roms/pm7500-pm8500-pm9500-96cd923d.rom
TEST_ARGS := model=pm8500 ram=65536
TEST_TIMEOUT := 2400

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := extended
