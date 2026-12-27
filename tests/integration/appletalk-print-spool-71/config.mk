# Integration test: the spool-only LaserWriter prints from System 7.1
#
# appletalk-print-spool's checks (see there) on the flow of
# appletalk-print-71: System 7.1 on a IIcx, LaserWriter 7.1.2, Chooser and
# the Finder's "Print Window...", against a binary without the interpreter.
#
# GATED ON THE INTERPRETER, the other way round from the appletalk-print
# rows: a PLATEN=1 binary answers the queries with the interpreter, which
# those rows cover, so this row reports a skip there (mac.skip_test).

TEST_NAME := LaserWriter Print from System 7.1, spool only
TEST_DESC := IIcx + System 7.1 + LaserWriter 7.1.2 -> Chooser -> Print Window on a binary without the interpreter: every job answered with EOF, captured, and the document is the last capture.

TEST_ROM := roms/iix-iicx-se30-97221136.rom

TEST_RUNNER := run.sh

# The spool-only LaserWriter never finished a print with any of the three
# drivers: it answered no job with EOF, and lost a job whose close came
# straight after its last write (NET-027).
TEST_EXPECT_FAIL := the spool-only LaserWriter does not finish a print (NET-027)

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := extended
