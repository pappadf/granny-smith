# Integration suite: the 68020 Macintosh II (Macintosh II, Macintosh II with
# the MC68851, Macintosh II FDHD)
#
# One run; rows re-instantiate via machine.boot.  Every row boots to the
# Finder on the Macintosh II Video Card, opens the first Apple-menu item
# ("About the Finder" under System 6, "About This Macintosh" under 7, which
# names the model) and asserts the machine id, the ROM id and the box flag
# ($0CB3).  Per model an older and a newer System, one from floppy and one
# from the SCSI disk:
#
#   macii-608-fd       Macintosh II (v2 ROM), 6.0.8 off the 800K disk (IWM)
#   macii-v1-608-fd    Macintosh II (v1 ROM), the same disk: the v1 ROM scans
#                      the slots through their 24-bit windows
#   macii-71-hd        Macintosh II (v2 ROM), 7.1 off SCSI
#   macii-generic-71-hd     the same on the card's generic declaration ROM
#                           (what a link boot without the .vrom runs)
#   macii-v1-generic-608-fd the v1 ROM's 6.0.8 floppy boot on the generic ROM
#   maciipmmu-71-hd    the MC68851 in place of the AMU, 7.1 off SCSI
#   maciifdhd-71-fd    Macintosh II FDHD, 7.1 off the 1.4 MB Disk Tools (SWIM)
#   maciifdhd-608-hd   Macintosh II FDHD, 6.0.8 off SCSI
#   macii-restart, maciipmmu-restart  Special > Restart from 7.1 comes back
#   macii-checkpoint   a checkpoint round trip in the AMU's 24-bit mode
#
#   make integration-test-suite-macii
#   make integration-test-suite-macii TEST_VARS="ROW=macii-71-hd"   one row only
#   make integration-test-suite-macii TEST_VARS="REGEN=1"          recapture goldens

TEST_NAME := Macintosh II suite
TEST_DESC := Macintosh II (AMU and 68851) and II FDHD: 6.0.8 / 7.1 floppy and SCSI boots to the Finder and the About box

# Each row names its own ROM; this one starts the daemon.
TEST_ROM := roms/macii-v2-9779d2c4.rom
TEST_ARGS := model=macii ram=8192

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
