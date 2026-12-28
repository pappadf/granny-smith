# Integration test: AppleShare from a Power Macintosh 6100 over EtherTalk
#
# The PDM boards' built-in Ethernet end to end: the MACE in Curio, the
# AMIC's Ethernet DMA (the 192-page receive ring and the transmit sets) and
# the AAUI port's cable to the emulated AppleTalk network.  Mac OS 8.1's
# AppleTalk control panel switches "Connect via" from Printer Port to
# Ethernet; Open Transport brings EtherTalk Phase 2 up with no router, the
# Chooser's AppleShare panel finds the emulated server by an NBP lookup over
# Ethernet, the row logs in as Guest, mounts "Shared" and copies a 410 KB
# file off it: every byte over AFP/ASP/ATP in ELAP frames through the
# receive ring, which wraps many times over.
#
# MEDIA-GATED: the 8.1 guest image is gs-test-data extended media
# (apps/quake_8_1_voodoo2.img.7z, the image pdm-afp-copy-motion boots); the
# row skips cleanly when it is not fetched.

TEST_NAME := PDM AppleShare over EtherTalk
TEST_DESC := pm6100 + Mac OS 8.1: AppleTalk -> Ethernet, Chooser -> AppleShare lists Shared Folders over Ethernet, Guest login, mount, and a 410 KB copy through the AMIC Ethernet receive ring.

TEST_ROM := roms/pm6100-pm7100-pm8100-9feb69b3.rom

# A private copy of the system (the guest writes to it), made only when the
# fetched image exists; a fresh share holding a payload big enough for many
# multi-packet ATP responses (the 410 KB MacTest floppy image, content
# irrelevant).
TEST_SETUP := (test ! -f "$(TEST_DATA)/apps/quake_8_1_voodoo2.img" || cp "$(TEST_DATA)/apps/quake_8_1_voodoo2.img" "$(WORK_DIR)/macos81.img") && rm -rf "$(WORK_DIR)/share" && mkdir -p "$(WORK_DIR)/share" && cp "$(TEST_DATA)/apps/MacTest-Plus.image" "$(WORK_DIR)/share/payload.image"

TEST_ARGS := model=pm6100 ram=24576

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := extended
