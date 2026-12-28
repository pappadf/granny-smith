# Integration suite: Macintosh SE/30
#
# One daemon run; rows re-instantiate via machine.boot and share the
# harness in ../lib/mac.lua. Absorbs se30-boot (no-media icon),
# se30-boot-chime, se30-floppy-hd (re-media'd to real 7.1 Disk Tools),
# se30-gsvrom, and the SE/30 6.0.8 row (which is the direct-SWIM
# transport row); adds an SE/30 x 7.5 HD row that also carries the
# SCSI-HD-boot coverage.  The 800K GCR transport coverage is the 6.0.8
# row (System_7_1_0.dsk, despite its name, boots a 6.0.7-class system).
#
#   make test-suite-se30
#   make test-suite-se30 TEST_VARS="ROW=se30-chime"    one row only
#   make test-suite-se30 TEST_VARS="REGEN=1"           recapture goldens

TEST_NAME := SE/30 suite
TEST_DESC := No-media icon, chime WAV, 6.0.8/7.1 floppy transports, substitute vROM, 7.5 HD, checkpoint

TEST_ROM := roms/iix-iicx-se30-97221136.rom
TEST_ARGS := model=se30 ram=8192

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
