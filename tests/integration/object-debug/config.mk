# Integration test: debug.* indexed-child surface
# Boots Plus, exercises the machine.debug.breakpoints / .logpoints tree, and
# verifies legacy `break` commands and the new `machine.debug.breakpoints.add`
# method touch the same entries.

TEST_NAME := Object-model debug consolidation
TEST_DESC := machine.debug.breakpoints/.logpoints indexed children with sparse stable indices

TEST_ROM := roms/plus-v3-4d1f8172.rom

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
