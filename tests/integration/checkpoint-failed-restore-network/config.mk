# Integration test: a restore that fails validation leaves the running
# machine's network presence untouched.
#
# Today a restore builds the new machine beside the running one.  The
# network ImageWriter claims the process-wide LocalTalk publication from its
# constructor, and when the build then fails its teardown withdraws the
# running machine's NBP name: the guest can no longer find the printer.

TEST_NAME := A failed restore keeps the AppleTalk ImageWriter published
TEST_DESC := Plus: a truncated checkpoint fails to load; Virtual ImageWriter must still be in NBP

TEST_ROM := roms/plus-v3-4d1f8172.rom
TEST_RUNNER := run.sh

# Fixed when nothing is built before validation passes (one machine at a time).
TEST_EXPECT_FAIL := a restore builds beside the running machine; fixed when a restore validates first, then destroys and builds

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
