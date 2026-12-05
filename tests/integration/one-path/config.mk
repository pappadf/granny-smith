# Integration test: every object has exactly one path.
#
# For one model of each family (and the two-bridge and Network Server TNT
# boards), booted with no media, walk the machine's tree through every child
# member, collection entry and attached child, and assert that each object is
# reached once, by its own path (meta.path): no link, no forwarding name, no
# second route.  A reference member (machine.screen.source) names an object
# that sits elsewhere and is not followed.

TEST_NAME := Every object has exactly one path
TEST_DESC := Each family's tree: every object reached once, by its canonical path; no aliases or forwards

TEST_ROM := roms/plus-v3-4d1f8172.rom

TEST_RUNNER := run.sh

TEST_TIMEOUT := 900

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
