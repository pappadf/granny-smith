# Integration test configuration: IIci A/UX 3.0.1 HD boot at 8 bpp, on the
# built-in RBV video.
#
# RBV-under-A/UX is a video path nothing else exercises.  The IIci rather
# than the IIsi because A/UX requires an FPU and the IIci has a 68882.  The
# row seeds the RBV to 8 bpp through its slot-PRAM record, as suite-iici's
# iici-701-depths does (PRAM $56, BoardID $001F, depth spID $83; see
# test.lua), and expects the graphical login window at 8 bpp.
#
# What it depends on: the RBV's slot-interrupt alias ($1E02) decoded (the
# kernel waits on the video VBL there); the ROM space repeating through
# $40000000, where A/UX reads the ROM header; the 68030 walker keeping the
# low bits of an early-termination page frame, so the ROM's
# logical-0-at-physical-$50000 map is not an identity map and the built-in
# video is the bottom of Bank A -- where A/UX, following the hardware, draws
# the screen; PRAM seeding that leaves the ROM's startup-device init to run,
# so SCSILoad finds the boot driver; and PMMU instruction-fetch faults on
# the retry bus-error path (A/UX demand-pages /etc/init).

TEST_NAME := IIci A/UX 3.0.1 HD Boot at 8 bpp (reaches graphical login)
TEST_DESC := Boot IIci (16 MB, built-in RBV at 8 bpp) from the A/UX 3.0.1 HD image; expect the graphical login window, pixel-exact; then choose Guest with relative mouse motion.

# IIci ROM (checksum 0x368CADFE).  Video is the machine's built-in RBV, not a
# NuBus card, so no declrom is discovered or needed — that is the point of the
# re-host.
TEST_ROM := roms/iici-368cadfe.rom

TEST_ARGS := model=iici ram=16384

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := extended
