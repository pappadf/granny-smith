# Integration test: machine.sound.frames counts sample frames on every engine.
#
# The sound surface documents `frames` as "output frames rendered since
# power-on", in sample frames on every engine -- not half-buffers, nor
# frame-engine ticks counted with the output engine off.  Each check starts a
# capture at power-on, plays the startup sound and asserts that the frame
# count equals the frames the capture sink recorded.

TEST_NAME := Sound frame count units
TEST_DESC := machine.sound.frames == machine.sound.capture.frames after the startup sound (Plus, PDM, AV)

TEST_ROM := roms/plus-v3-4d1f8172.rom
TEST_ARGS := model=plus

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
