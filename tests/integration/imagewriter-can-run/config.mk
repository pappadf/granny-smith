# Integration test: the ImageWriter's CAN-run job splitter
#
# A run of 16 CANs (0x18) on a job that has printed starts a new job: the
# Lisa Office System opens every job that way.  A CAN counts only when the
# printer takes it as a command.  Graphics data that happens to be 0x18 (a
# ruled line on wires 4 and 5 of a band) is data and must not cut the
# document in two, however the bytes are grouped into feeds.  No guest code
# runs: the bytes go straight to machine.printer.feed.

TEST_NAME := ImageWriter CAN-run job split
TEST_DESC := 16 CANs as commands start a new job; 0x18 bytes inside ESC G graphics data do not.

TEST_ROM := roms/plus-v3-4d1f8172.rom

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
