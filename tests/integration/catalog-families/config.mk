# Integration test: catalog.families
# The Model menu of the New Machine dialog groups the models by family
# (catalog.families).  Every registered model must be in exactly one named
# family, so a newly registered machine is filed instead of landing in
# "Other".

TEST_NAME := Catalog Families
TEST_DESC := catalog.families lists every registered model once, in a named family

# Any ROM works -- catalog.families is a static registry lookup, no boot.
TEST_ROM := roms/plus-v3-4d1f8172.rom

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
