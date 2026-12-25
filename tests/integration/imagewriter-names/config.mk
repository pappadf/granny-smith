# Integration test: what the ImageWriters call their documents, and when
# they say they are printing (E5-02, E5-03).
#
# The machine's serial ImageWriter II and the AppleTalk ImageWriter are two
# printers that count their jobs separately; both used to name their first
# document imagewriter2-00001-<title>.pdf ("ImageWriter II" both), so the
# second download overwrote the first.  The AppleTalk ImageWriter's
# documents are now appletalk-imagewriter-<job>-<title>.pdf.  And a job that
# has put nothing on paper yet -- the Macintosh driver's lone status query
# `ESC ?`, which ends with no document -- reads idle, not printing: the
# status bar showed "Printing" for it, then the previous document again,
# then "Printing" for the real job.  No guest code runs.

TEST_NAME := ImageWriter document names and status
TEST_DESC := the serial and AppleTalk ImageWriters name their documents apart; a status query is not shown as printing.

TEST_ROM := roms/plus-v3-4d1f8172.rom
TEST_ARGS := --print-dir=$(TEST_RESULTS_DIR)/print --var PRINT_DIR=$(TEST_RESULTS_DIR)/print

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
