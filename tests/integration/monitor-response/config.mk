# Integration test: the picture on the monitor is neutral.
#
# Apple's video drivers pre-correct every CLUT write with the gamma table their
# ROM names for the sensed monitor.  For the 16" and 21" RGB the 8•24's (21"
# only), the 8•24 GC's and the Quadra 700/900's ROMs name "Page-White Gamma",
# whose three channels end at 255, 247 and 214: the DAC's white is cream, and
# the monitor's response (display_t.crt_response, crt_response.h) turns it back
# to white.
#
# Each row boots System 7.1 to its startup screen at 256 colours (16 on the
# 8•24 GC's 21") and compares recorder.snapshot -- the picture on the monitor --
# with a golden that must be neutral: white 255,255,255 and gray grays.  Rows whose driver pre-corrects
# also check that the DAC's bytes differ from it, and the Quadra 950's 21",
# whose ROM loads the neutral table for the same monitor, that they do not.  The
# Quadra 700's 15" Portrait is monochrome: its driver loads the blue output only,
# which the monitor shows as gray.

TEST_NAME := Monitor response (neutral white on every monitor)
TEST_DESC := The 16" and 21" monitors on the 8•24, the 8•24 GC and the Quadra 700, and its Portrait, show neutral grays

TEST_ROM := roms/q700-q900-420dbff3.rom
TEST_ARGS := model=q700 ram=8192

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
