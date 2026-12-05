# Integration test: a floppy survives checkpoints on TNT and Gossamer
#.
#
# Both families registered the floppy's checkpoint part before the image
# list it refers to.  Parts are saved in registration order, so the first
# save wrote the drive as empty (its image had no index yet) and every
# later save wrote an index that the restore could not resolve, because
# the image list was read after the floppy.  The PDM family (image list
# first) is the control.

TEST_NAME := Floppy survives checkpoints (TNT, Gossamer)
TEST_DESC := Insert a floppy, save, load, save twice, load: the disk stays inserted on pm9500, pmg3dt and pm7100

TEST_ROM := roms/pm7500-pm8500-pm9500-96cd923d.rom


# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
