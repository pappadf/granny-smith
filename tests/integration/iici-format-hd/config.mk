# The NCR 5380 pseudo-DMA guard, on the IIci, where that controller sits
# behind the MDU/RBV board rather than GLUE. It also takes the IIci x 6.0.8
# cell, which nothing else covers.
#
# Every step waits on a condition, not a fixed instruction budget: a budget
# that lands on "Welcome to Macintosh" instead of the desktop would have
# every click act on the splash and every golden capture it, passing while
# verifying nothing.
#
# Integration test configuration: IIci + built-in RBV video — format a blank HD
# under System 6.0.8.
#
# Boots a Macintosh IIci from the SSW 6.0.8 800K boot floppy (Disk2of4, volume
# "Utilities"), launches Apple HD SC Setup v2.0.3 off that floppy, and formats a
# freshly-created blank HD20SC SCSI disk at ID 0 — all driven by mouse clicks,
# matched pixel-exact at each milestone.
#
# It guards the NCR 5380's handling of Mac OS's DRQ pseudo-DMA writes: a
# dropped leading $00 of every zero-filled block would make HD SC Setup's HFS
# volume-init write only the MDB and one bitmap block, then abort ("unable to
# mount volume"). Mac OS's DRQ writes land intact and the format completes.

TEST_NAME := IIci Format Blank HD (built-in RBV, System 6.0.8)
TEST_DESC := Boot IIci from SSW 6.0.8 floppy, run Apple HD SC Setup, format a blank HD20SC over the MDU's 5380; the blank disk is a .dmg and the delta stays small

# IIci ROM (checksum 0x368CADFE). Video is the machine's built-in RBV, so no
# NuBus declrom is discovered or needed.
TEST_ROM := roms/iici-368cadfe.rom

# 8 MB: a IIci does not complete POST below that, so this is the floor rather
# than a choice.
TEST_ARGS := model=iici ram=8192

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := extended
