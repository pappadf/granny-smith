# Integration test: a power cycle does not keep showing the old picture.
#
# machine.restart is a power cycle: main RAM is cleared, so video that
# lives in main RAM changes at once.  Video with its own VRAM -- the JMFB
# NuBus card (IIcx/IIx/IIfx default), the DAFB (Quadra 700/900/950), the
# Civic (Quadra 660AV/840AV), the SE/30's built-in video and the 8*24 GC --
# loses it with the power too, and the raster comes up black like a cold
# build's rather than scanning the old VRAM until the ROM reprograms the
# controller.  NuBus and PCI have a bus-level power-cycle default (zero the
# card's VRAM, blank the raster), which the 24AC, Control and the Mach64
# rows also take.

TEST_NAME := Restart blanks VRAM video
TEST_DESC := after machine.restart no VRAM display (JMFB, DAFB, Civic, SE/30, 24AC, 8*24 GC, Control, Mach64) shows the pre-restart frame

TEST_ROM := roms/plus-v3-4d1f8172.rom
TEST_ARGS := model=plus

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
