# Integration test: a write under the armed ROM overlay never lands in the
# ROM image.
#
# On a Plus with the overlay armed, ROM is at $000000 and $400000 and RAM at
# $600000.  The overlay plants the ROM pointer in the page table with
# `writable = true`, so a write that reaches the slow path -- a write entry
# not yet installed, or a write logpoint -- stores into the ROM image:
# $400100 then reads the stored value.  The write belongs to the RAM under
# the overlay ($600100).

TEST_NAME := A write under the ROM overlay misses the ROM
TEST_DESC := Plus, overlay armed: code at $600000 stores to $100, with and without a write logpoint; ROM keeps its byte

TEST_ROM := roms/plus-v3-4d1f8172.rom
TEST_ARGS := model=plus

# Address decode splits the overlay page into a ROM read side and a RAM
# write side.
TEST_EXPECT_FAIL := the overlay page is one writable host page; fixed when the page table resolves read and write sides separately

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
