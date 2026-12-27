# Integration test: the spool-only LaserWriter (a PLATEN=0 build) finishes a print
#
# Boots System 6.0.8 on a Plus and walks the Chooser + Finder "Print
# Directory..." of appletalk-print, with LaserWriter 7.0, against a binary
# without the PostScript interpreter.  The printer is then a spooler
# (laserwriter_job.c): it answers the driver's queries from their DSC
# comments -- the PatchPrep query, the font list -- acknowledges the
# PatchPrep upload's exitserver, and keeps each job's PostScript as a
# capture.  test.lua takes a pcapng capture of the network and asserts the
# printer's counters (every job finished and captured, one document, idle);
# check.py rebuilds the PAP conversation from the capture and checks that
# every job the driver ended was answered with EOF, as a LaserWriter ends a
# job's output, and that the last capture is the document.  The
# appletalk-print-spool-71 and -lw8 rows run the same checks on the other
# two drivers, with this row's spool-run.sh and check.py.
#
# GATED ON THE INTERPRETER, the other way round from the appletalk-print
# rows: a PLATEN=1 binary answers the queries with the interpreter, which
# those rows cover, so this row reports a skip there (mac.skip_test).

TEST_NAME := LaserWriter Print, spool only
TEST_DESC := System 6 + LaserWriter 7.0 -> Chooser -> Finder Print Directory on a binary without the interpreter: every job answered with EOF, captured, and the document is the last capture.

TEST_ROM := roms/plus-v3-4d1f8172.rom

TEST_SETUP := cp "$(TEST_DATA)/systems/system_6_0_8_20mb_8_24gc.img" "$(TEST_TMPDIR)/hd.img"

TEST_RUNNER := run.sh

# The spool-only LaserWriter never finished a print with any of the three
# drivers: it answered no job with EOF, and lost a job whose close came
# straight after its last write (NET-027).
TEST_EXPECT_FAIL := the spool-only LaserWriter does not finish a print (NET-027)

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := extended
