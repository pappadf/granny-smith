# Integration test configuration: AppleTalk structured-log events
#
# The AppleShare mount of appletalk-afp (Chooser -> AppleShare -> Guest ->
# the volume list), run with every class under `appletalk` at level 3 into a
# JSON-lines file and the cable captured to pcapng.  check.py then reads the
# file: each layer logs its own events, the events of one frame share `pkt`,
# requests are spans their replies end, and each layer's span sits inside the
# one below it (an AFP call in its ASP command, that in its ATP transaction).

TEST_NAME := AppleTalk log events
TEST_DESC := AppleShare mount with appletalk logging at level 3: frames, DDP, ATP, ASP and AFP events, spans and the pcapng capture.

TEST_ROM := roms/plus-v3-4d1f8172.rom

TEST_SETUP := cp "$(TEST_DATA)/systems/system_6_0_8_20mb_8_24gc.img" "$(TEST_TMPDIR)/hd.img" && rm -rf "$(WORK_DIR)/share" "$(WORK_DIR)/atalk.jsonl" "$(WORK_DIR)/atalk.pcapng" && mkdir -p "$(WORK_DIR)/share" && printf 'Shared over AFP.\n' > "$(WORK_DIR)/share/README"


TEST_RUNNER := run.sh

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := extended
