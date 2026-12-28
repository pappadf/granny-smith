# Integration test: what the ImageWriters call their documents, and when
# they say they are printing.
#
# The machine's serial ImageWriter II and the AppleTalk ImageWriter are two
# printers that count their jobs separately, so they name their documents
# apart (the AppleTalk ImageWriter's are
# appletalk-imagewriter-<job>-<title>.pdf), and one download does not
# overwrite the other.  And a job that has put nothing on paper yet -- the
# Macintosh driver's lone status query `ESC ?`, which ends with no document
# -- reads idle, not printing.  No guest code runs.

TEST_NAME := ImageWriter document names and status
TEST_DESC := the serial and AppleTalk ImageWriters name their documents apart; a status query is not shown as printing.

TEST_ROM := roms/plus-v3-4d1f8172.rom
TEST_ARGS := --print-dir=$(TEST_RESULTS_DIR)/print --var PRINT_DIR=$(TEST_RESULTS_DIR)/print

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
