# Integration test: a writable disk ejected and inserted again keeps what
# the guest wrote to it.
#
# An eject closes a written disk cleanly and lists it on the machine
# (machine.ejected); inserting the same file again continues its delta.
# A IIci boots System 7.1 from a writable hard disk (the boot writes to
# it); the disk is exported, ejected, inserted again and exported again,
# and the two exports must be equal: plainly, with a quick checkpoint
# saved and loaded between the eject and the insert, with a
# consolidated checkpoint loaded in a fresh process, and with one loaded
# while the base file was away (the disk rebuilt from the checkpoint alone
# keeps its source, so the base, back, continues it).

TEST_NAME := An ejected writable disk keeps its writes
TEST_DESC := IIci hard disk written by the guest, ejected and inserted again (plain, quick checkpoint, consolidated in a fresh process, restored without its base): exports equal

TEST_ROM := roms/iici-368cadfe.rom

TEST_RUNNER := run.sh

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
