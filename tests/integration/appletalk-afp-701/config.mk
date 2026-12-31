# System 7.0.1's AppleShare client, on a 4 MB Plus.  When a server supplies no
# volume icon this client writes over its own code and the system heap as it
# mounts (afp_volume.c, k_server_icon), and the Finder is out of memory from
# then on.  No other row has a client that does so.

TEST_NAME := AppleTalk AFP from System 7.0.1
TEST_DESC := Plus + System 7.0.1 -> Chooser -> mount the share -> open it: the system heap stays whole.

TEST_ROM := roms/plus-v3-4d1f8172.rom

TEST_SETUP := cp "$(TEST_DATA)/systems/system_7_0_1_10mb_bare_plus.img" "$(TEST_TMPDIR)/hd.img" && rm -rf "$(WORK_DIR)/share" && mkdir -p "$(WORK_DIR)/share/Folder"

TEST_ARGS := model=plus ram=4096 hd=$(TEST_TMPDIR)/hd.img

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := extended
