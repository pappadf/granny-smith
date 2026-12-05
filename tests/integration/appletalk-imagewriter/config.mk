# Integration test: the AppleTalk ImageWriter (the LocalTalk Option card)
#
# Boots System 6.0.8 on a Plus with the virtual ImageWriter II connected to
# LocalTalk -- the AppleTalk ImageWriter, `machine.appletalk.printer`, on
# the network on every machine with AppleTalk, with no setup: the card
# publishes "Virtual ImageWriter:ImageWriter@*", the Chooser's AppleTalk
# ImageWriter lists it, and the Finder's Print Directory goes over PAP --
# the same ImageWriter byte stream a serial cable carries, in SendData
# transactions, ended by the workstation's EOF.  The document is the same
# PDF the serial port gives (mac-imagewriter's Faster golden).
#
# A second print with the printer out of paper: the card's statusBits word
# in its OpenConnReply says so (Technical Note NW20), the driver shows its
# out-of-paper alert instead of sending, and after paper is added and
# Continue clicked the job prints.  Deselected, the word's bit 11 brings the
# driver's "select light is off" alert; selected again and Continue clicked,
# even minutes later, the job prints.
#
# What it guards: the card's PAP server (appletalk_imagewriter.c), its NBP
# type, the statusBits layout the driver reads, its Tickles and unending
# SendData retries, and the job end on EOF.

TEST_NAME := AppleTalk ImageWriter (LocalTalk Option card)
TEST_DESC := Chooser AppleTalk ImageWriter -> Virtual ImageWriter; Print Directory over PAP to a PDF; paper-out and deselect alerts and recovery; a cancelled job leaves the next at top of form.

TEST_ROM := roms/plus-v3-4d1f8172.rom

TEST_SETUP := cp "$(TEST_DATA)/systems/system_6_0_8_20mb_8_24gc.img" "$(TEST_TMPDIR)/hd.img"

# AppleTalk starts inactive, so the Chooser's "AppleTalk ImageWriter
# requires AppleTalk" step this test walks through appears.
TEST_ARGS := config=appletalk-inactive.json hd=$(TEST_TMPDIR)/hd.img --print-dir=$(TEST_RESULTS_DIR)

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := extended
