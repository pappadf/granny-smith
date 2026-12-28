# Integration test: a write under the armed ROM overlay never lands in the
# ROM image.
#
# On a Plus with the overlay armed, ROM is at $000000 and $400000 and RAM at
# $600000.  The page is split: reads from the ROM, writes to the RAM under
# the overlay ($600100), so a write that reaches the slow path -- a write
# entry not yet installed, or a write logpoint -- never stores into the ROM
# image (where $400100 would read the stored value).

TEST_NAME := A write under the ROM overlay misses the ROM
TEST_DESC := Plus, overlay armed: code at $600000 stores to $100, with and without a write logpoint; ROM keeps its byte

TEST_ROM := roms/plus-v3-4d1f8172.rom
TEST_ARGS := model=plus

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
