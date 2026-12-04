# Integration test: what the machine is survives a checkpoint.
#
# A checkpoint today mixes the description of the machine with its state,
# and some description facts are in neither: a restore rebuilds them from
# defaults.  The IIci's one floppy drive comes back as two (the profile's
# slot count), and a Power Macintosh 7200 restored before its ROM has read
# the monitor sense has no video (the built-in sense strap is a build
# option that a restore does not have).

TEST_NAME := A checkpoint keeps the machine's description
TEST_DESC := IIci with one floppy drive and pm7200 restored before the sense read keep their drive count and monitor

TEST_ROM := roms/iici-368cadfe.rom
TEST_ARGS := model=iici

# The total description is written into the checkpoint and restored from.
TEST_EXPECT_FAIL := description facts are rebuilt from defaults; fixed when a checkpoint carries the machine's whole description

TEST_TIMEOUT := 1800

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
