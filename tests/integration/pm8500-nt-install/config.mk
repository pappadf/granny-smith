# Integration test: Windows NT 4.0 for PowerPC installed on a stock Power
# Macintosh 8500 -- its own MESH SCSI bus and Control video, no cards -- from
# the powermac-nt-hal v1.3 boot floppy.  See test.lua for the rungs.
#
# MEDIA: the boot floppy is in gs-test-data; the NT CD, a blank disk and the
# Product ID are not redistributable and come from
# $GS_EXTRA_MEDIA_DIR/windows-nt-ppc-ans/, the folder ans-nt-install reads
# (the same CD and the same blank disk serve both machines).  The row SKIPS
# where they are absent, so CI stays green.

TEST_NAME := Power Macintosh 8500 Windows NT install
TEST_DESC := Installs Windows NT 4.0 PowerPC on an emulated stock Power Macintosh 8500 (MESH disk and CD-ROM, Control display) from the powermac-nt-hal boot floppy, text-mode and GUI Setup, and boots the result to the logon screen

TEST_ROM := roms/pm7500-pm8500-pm9500-96cd923d.rom
TEST_ARGS := model=pm8500 ram=65536
TEST_SETUP := sh ans-nt-install/nt-pid.sh "$EXTRA_MEDIA/windows-nt-ppc-ans/product-id.txt" $(WORK_DIR)/nt-pid.lua
TEST_TIMEOUT := 7200

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := extended
