# Integration test: the pacing setting is the host's.
#
# The toolbar, ?speed= and --speed= choose how fast the emulator runs.
# `pacing` is the setting itself, there with or without a machine (so a page
# can set it before it boots one): every
# machine booted or restored runs under it, and machine.scheduler.mode is the same
# setting reached through the running machine.

TEST_NAME := Host pacing
TEST_DESC := pacing.* is the host's setting; booted and restored machines run under it; machine.scheduler.mode is the same setting

TEST_ROM := roms/plus-v3-4d1f8172.rom

TEST_ARGS := model=plus

TEST_TIER := unit
