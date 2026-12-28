# Integration test: the TNT boards' MACE over EtherTalk
#
# The Power Macintosh 7500's built-in Ethernet end to end: the MACE behind
# Grand Central, transmit on DBDMA channel 2, receive on channel 3 (the
# FIFO-direct stream: the frame, then its four status bytes, each frame
# ending its INPUT_LAST early), the Ethernet address PROM at +$19000, and the
# AAUI port's cable to the emulated AppleTalk network.  System 7.6's
# AppleTalk control panel switches "Connect via" from Printer Port to
# Ethernet -- which opens the driver, whose loopback self-tests come back
# through the receive channel -- and the Chooser's AppleShare panel finds the
# emulated server by an NBP lookup over Ethernet.

TEST_NAME := TNT AppleShare lookup over EtherTalk
TEST_DESC := pm7500 + System 7.6: AppleTalk -> Ethernet (the MACE's loopback self-tests through Grand Central DBDMA channels 2/3), Chooser -> AppleShare lists Shared Folders over Ethernet.

TEST_ROM := roms/pm7500-pm8500-pm9500-96cd923d.rom

# A private copy of the system (the guest writes to it); an empty share.
TEST_SETUP := cp "$(TEST_DATA)/systems/system_7_6_170mb_24ac.img" "$(WORK_DIR)/hd.img" && rm -rf "$(WORK_DIR)/share" && mkdir -p "$(WORK_DIR)/share"

TEST_ARGS := model=pm7500 ram=32768

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := extended
