# Integration test: the TNT's NVRAM follows the machine, not the process.
#
# The 8 KB store survives exactly the operations that keep the machine --
# machine.reset and machine.restart -- and every new machine (machine.boot)
# starts from a virgin one, so a machine.boot after a run cut short part-way
# through Open Firmware's format of a virgin store does not inherit a torn
# store (Open Firmware would sit at its serial-console prompt behind a black
# screen).

TEST_NAME := TNT NVRAM lifetime (#112)
TEST_DESC := NVRAM survives machine.reset and machine.restart; machine.boot starts blank; a boot after a torn store still boots

TEST_ROM := roms/pm7500-pm8500-pm9500-96cd923d.rom
TEST_ARGS := model=pm7500 ram=32768

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
