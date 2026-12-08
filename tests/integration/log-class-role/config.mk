# Integration test configuration: the class-and-role test
#
# Every model in the catalog is booted briefly and its object tree walked;
# every log gate must name classes some model's tree holds, and carry the
# role those classes carry, so `log.set class=` and `log.set role=` reach
# the objects `find{class=}` and `find{role=}` find.

TEST_NAME := Log class and role
TEST_DESC := every log gate names existing classes with their role, over every model in the catalog

TEST_ROM := roms/plus-v3-4d1f8172.rom

TEST_RUNNER := run.sh

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
