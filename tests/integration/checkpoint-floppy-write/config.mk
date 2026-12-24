# Integration test: a checkpoint saved after a guest wrote a 1.4 MB floppy
# restores (E4-11).
#
# A sector write on an MFM floppy is a read ACTION that finds the sector's
# ID field (the SWIM's sector buffer stops 23 bytes in), then a write
# ACTION and its flush, which emptied the buffer by zeroing its length and
# left the position behind.  The restore check refuses a position past the
# length, so from the guest's first floppy write on, every checkpoint of
# the machine -- the autosave included -- failed to load with "SWIM FIFO 0
# or sector buffer 23/0 is not valid", and a load on a running machine
# destroyed it first.  The Finder's eject writes the volume's MDB: insert a
# 1.4 MB System 7 disk on a IIci, let it mount, Cmd-E, save, load.

TEST_NAME := Checkpoint after a floppy write (IIci, SWIM)
TEST_DESC := IIci + System 6.0.8: mount a 1.4 MB floppy, eject it with Cmd-E (the Finder writes it), checkpoint.save + checkpoint.load

TEST_ROM := roms/iici-368cadfe.rom

# Private copies: both disks are written
TEST_SETUP := cp "$(TEST_DATA)/systems/system_6_0_8_20mb_8_24gc.img" "$(WORK_DIR)/hd.img" && cp "$(TEST_DATA)/systems/System_7_0_1.image" "$(WORK_DIR)/fd.image"

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
