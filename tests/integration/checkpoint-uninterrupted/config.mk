# Integration test: a restored machine runs on exactly as one never saved
#.
#
# For one model of each of the twelve families, booted with no media:
#
#   uninterrupted  run N, save U1, run M, save U2
#   restored       run N, save R1, load R1, run M, save R2
#   round trip     load R2, save R3, load R3, save R4
#
# U2 and R2 are compared block for block (scripts/cmp-checkpoints.py): a
# difference is state the checkpoint does not carry.  R3 and R4 must be
# identical.  Both runs save at the same points with consolidated saves.
#
# On today's structure several models differ.  expected-differences lists
# them, one "<model> <N>" per line, and "roundtrip <model> <N>" for an
# unstable round trip; the list must shrink to nothing.  A
# model that differs and is not listed fails the test, and so does a listed
# model that no longer differs (delete its line).

TEST_NAME := Restored machines run on as never saved
TEST_DESC := Twelve families: run N, save, load, run M, save; block-compare with an uninterrupted run; round trip identical

TEST_ROM := roms/plus-v3-4d1f8172.rom

TEST_RUNNER := run.sh

TEST_TIMEOUT := 3600

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
