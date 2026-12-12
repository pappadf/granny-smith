# Integration test: a write logpoint on a card register only observes (#469).
#
# The 8•24 GC's command block is a register window inside the card's
# frame-buffer mirror ($F9908C00, over the VRAM mirror at $F9900000).  A
# memory logpoint forces its page onto the slow path, whose logpoint route
# stores through the page's host bytes when it has any.  That route used to
# look the host bytes up in the MMU's host-region list, which held the mirror,
# so with the MMU on a logged doorbell write went into VRAM: the card never
# saw it, served no RPC, and System 7's driver spun waiting for it.  The route
# now reads the physical page's own entry, which for a register window has no
# host side, so the store reaches the card and the logpoint only observes.
#
# Guest code rings the doorbell with the ROM's MMU on, with and without the
# logpoint; the RPC is served both times.  No disk image is needed.

TEST_NAME := IIcx 8•24 GC — a write logpoint on the CB doorbell only observes
TEST_DESC := Guest code rings the 8•24 GC doorbell (MMU on) with and without a write logpoint on it; the RPC is served both times

TEST_ROM := roms/iix-iicx-se30-97221136.rom

TEST_ARGS := model=iicx ram=8192

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
