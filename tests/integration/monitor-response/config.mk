# Integration test: a monitor has one response, whatever drives it.
#
# Apple's video drivers pre-correct every CLUT write with the gamma table their
# ROM names for the sensed monitor, and the monitor's own response
# (monitor_catalog.c, crt_response.h) applies to what they send.  The ROMs
# disagree about the 16" and 21" RGB: the 8•24's, the 8•24 GC's and the Quadra
# 700/900's load "Page-White Gamma", whose three channels end at 255, 247 and
# 214, and those monitors turn that cream into a neutral white.  The later
# Quadras' and the 24AC's load "Mac Std Gamma", and the same monitors, with the
# same response, show bluish grays.
#
# Each row boots System 7.1 or 7.5.3 at 256 colours (16 on the 8•24 GC's 21")
# and compares recorder.snapshot -- the picture on the monitor -- with a golden.
# A Page-White driver's grays come out neutral, a Mac Std driver's bluish.  Two
# devices that load the same table share one golden per monitor: the 24AC with
# the Quadra 800 on the 16", and with the Quadra 950 on the 21".  The Color
# Classic's built-in screen, whose default is "Mac RGB Gamma", is neutral; the
# Quadra 700's 15" Portrait is monochrome, its driver loads the blue output
# only, and the monitor shows that as gray.

TEST_NAME := Monitor response (one per monitor, on every machine and card)
TEST_DESC := The 16" and 21" monitors on the 8•24, 8•24 GC, 24AC, Quadra 700, 800 and 950 have one response; the Color Classic's screen and the Portrait show neutral grays

TEST_ROM := roms/q700-q900-420dbff3.rom
TEST_ARGS := model=q700 ram=8192

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
