# Integration test: the Power Macintosh 8500's Open Firmware on its own
# screen and keyboard.
#
# Open Firmware 1.0.5 on the 8500 has no `screen` alias, so the factory
# `output-device screen` cannot be opened and the console falls back to
# ttya.  The Control display package is there, though, at /chaos/control,
# and naming it in output-device puts the console on the 8500's own
# display.  See test.lua.

TEST_NAME := Power Macintosh 8500 Open Firmware on Control
TEST_DESC := Boots a stock Power Macintosh 8500 with Open Firmware's console on /chaos/control and the ADB keyboard; the banner and a typed command draw on the built-in Control display at the right horizontal position

TEST_ROM := roms/pm7500-pm8500-pm9500-96cd923d.rom
TEST_ARGS := model=pm8500

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
