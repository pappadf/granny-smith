# Integration test: what the machine is survives a checkpoint.
#
# A checkpoint carries the machine's description, and a restore builds from
# it rather than from defaults: the IIci's one floppy drive stays one (not
# the profile's slot count), and a Power Macintosh 7200 restored before its
# ROM has read the monitor sense keeps its video (the built-in sense strap
# is a build option).

TEST_NAME := A checkpoint keeps the machine's description
TEST_DESC := IIci with one floppy drive and pm7200 restored before the sense read keep their drive count and monitor

TEST_ROM := roms/iici-368cadfe.rom
TEST_ARGS := model=iici

TEST_TIMEOUT := 1800

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
