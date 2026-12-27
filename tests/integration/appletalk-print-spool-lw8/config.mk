# Integration test: the spool-only LaserWriter prints from LaserWriter 8
#
# appletalk-print-spool's checks (see there) on the flow of
# appletalk-print-lw8: System 7.5 on a IIci, LaserWriter 8.1.1, Chooser and
# the Finder's "Print Window...", against a binary without the interpreter.
# LaserWriter 8 asks whether it talks to a spooler; told so (the default of
# its query), it ends its query job and sends the document as a job of its
# own.
#
# GATED ON THE INTERPRETER, the other way round from the appletalk-print
# rows: a PLATEN=1 binary answers the queries with the interpreter, which
# those rows cover, so this row reports a skip there (mac.skip_test).

TEST_NAME := LaserWriter 8 print, spool only
TEST_DESC := IIci + System 7.5 + LaserWriter 8.1.1 -> Chooser -> Print Window on a binary without the interpreter: every job answered with EOF, captured, and the document is the last capture.

TEST_ROM := roms/iici-368cadfe.rom

TEST_RUNNER := run.sh

# The spool-only LaserWriter never finished a print with any of the three
# drivers: it answered no job with EOF, and lost a job whose close came
# straight after its last write (NET-027).
TEST_EXPECT_FAIL := the spool-only LaserWriter does not finish a print (NET-027)

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := extended
