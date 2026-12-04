# Integration test: a restore that fails validation leaves the running
# machine's network presence untouched.
#
# A restore used to build the new machine beside the running one: the
# network ImageWriter claimed the process-wide LocalTalk publication from its
# constructor, and when the build then failed its teardown withdrew the
# running machine's NBP name, so the guest could no longer find the printer.
# A restore now validates first, and destroys the running machine only once
# the checkpoint has passed.

TEST_NAME := A failed restore keeps the AppleTalk ImageWriter published
TEST_DESC := Plus: a checkpoint cut short fails to load; Virtual ImageWriter must still be in NBP

TEST_ROM := roms/plus-v3-4d1f8172.rom
TEST_RUNNER := run.sh

# Fixed when nothing is built before validation passes (one machine at a time).

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
