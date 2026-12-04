# Integration test: a writable disk ejected and inserted again keeps what
# the guest wrote to it.
#
# Today every eject but the Lisa floppy's closes the image, and the
# reinsertion opens a fresh delta: the disk has lost the guest's writes.
# A IIci boots System 7.1 from a writable hard disk (the boot writes to
# it); the disk is exported, ejected, inserted again and exported again,
# and the two exports must be equal: plainly, with a quick checkpoint
# saved and loaded between the eject and the insert, and with a
# consolidated checkpoint loaded in a fresh process.

TEST_NAME := An ejected writable disk keeps its writes
TEST_DESC := IIci hard disk written by the guest, ejected and inserted again (plain, quick checkpoint, consolidated in a fresh process): exports equal

TEST_ROM := roms/iici-368cadfe.rom

TEST_RUNNER := run.sh

# Media under drives, with the description's ejected-media list.
TEST_EXPECT_FAIL := an eject closes the image and a reinsertion opens a fresh delta; fixed when ejected media keep their delta

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
