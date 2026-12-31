# Integration test: IIci + Display Card 24AC (Apple ROM), depth and resolution
# chosen in Mac OS 7.6's Control Strip.
#
# 16 colours: the driver loads the colour of a 4 bpp pixel n at RAMDAC entry
# n << 4, so the card has to look its pixels up there.  832x624: Apple's ROM
# offers a second size on the card's multiple-scan monitor and programs the
# CRTC for it, so the card has to scan out what the CRTC says.  Then a restart,
# which has to come back at that size and depth.

TEST_NAME := IIci Display Card 24AC — 16 colours and another resolution
TEST_DESC := Control Strip on 7.6: 16 colours, 832x624 and a restart on the 24AC (Apple ROM)

TEST_ROM := roms/iici-368cadfe.rom
TEST_SETUP := cp "$(TEST_DATA)/systems/system_7_6_170mb_24ac.img" "$(TEST_TMPDIR)/hd.img"
TEST_ARGS := model=iici ram=32768 --var HD=$(TEST_TMPDIR)/hd.img

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
