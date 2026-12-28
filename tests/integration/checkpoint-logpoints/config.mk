# Integration test: memory logpoints fire after checkpoint.load.
#
# checkpoint.load builds the new machine before destroying the old one, so
# the process-global memory-logpoint hook is released only by the debug
# object that installed it: the old object's teardown must not clear the
# hook the new one has just installed (PC logpoints, which do not use the
# hook, would keep working and hide it).

TEST_NAME := Checkpoint keeps memory logpoints working
TEST_DESC := a memory logpoint added after checkpoint.load fires; the load itself drops the previous machine's probes

TEST_ROM := roms/plus-v3-4d1f8172.rom

TEST_ARGS := model=plus

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
