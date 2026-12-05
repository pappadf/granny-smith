# Integration test: a beige G3 restore that fails leaves the running G3
# intact.  The checkpoint is damaged in its last part, so the restore is
# refused at validation, before the running machine is touched.  Its ATA
# interrupts, DMA kicks and dma_pump events must still run, so its boot
# continues, reads the ATA disk, and reaches the desktop with no system
# error.

TEST_NAME := Gossamer failed restore keeps the running G3
TEST_DESC := Beige G3: a checkpoint cut short fails to load mid-boot; the running machine keeps booting and doing ATA and SCSI I/O

TEST_ROM := roms/pmg3dt-pmg3mt-78f57389.rom

TEST_SETUP := cp "$(TEST_DATA)/systems/mac_os_9_2_1_516mb_g3.img" "$(TEST_TMPDIR)/hd.img"

TEST_RUNNER := run.sh

TEST_TIMEOUT := 3600

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
