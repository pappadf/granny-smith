# Integration test: IIcx + 8•24 GC — Marathon v1.2 in-game background MUSIC.
#
# Distinct from the beep/chime tests (short Sound-Manager wavetable bursts):
# this targets the QuickTime™ Musical Instruments MIDI music that plays during
# live gameplay.  Per the game's own behaviour, the level song starts once the
# first-person gameplay screen is up (the "Arrival" cut-scene hands off to the
# HUD view — marathon-game-8bpp-640x480.png).  The test drives the standard
# launch -> Preferences(Background Music ON) -> Begin New Game flow, runs until
# that gameplay screen is on-screen, then captures the ASC output and asserts
# REAL music signal is present (DC-compensated capture.peak well above the
# offset-binary silence floor).
#
# The image's system heap is 1 MB, set in its boot blocks (bbSysHeapSize,
# HFS-partition offset $86, as BootMan did): at song start QuickTime's
# software synth needs ~380 KB of System 6 system heap (128 KB mixer LUT +
# instruments), and with a stock 128 KB boot-block heap floor the instrument
# fetch fails with a silently swallowed memFullErr — the whole song "plays"
# with zero loaded instruments (deterministic silence, noErr everywhere).

TEST_NAME := IIcx 8•24 GC — Marathon in-game background music (QuickTime MIDI)
TEST_DESC := Run through the Marathon gameplay hand-off and assert the QuickTime background music is audible

TEST_ROM := roms/iix-iicx-se30-97221136.rom
TEST_ARGS := model=iicx ram=8192

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := extended
