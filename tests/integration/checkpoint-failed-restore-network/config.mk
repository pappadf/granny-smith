# Integration test: a restore that fails validation leaves the running
# machine's network presence untouched.
#
# A restore validates first, and destroys the running machine only once the
# checkpoint has passed: a new machine built beside the running one would
# claim the process-wide LocalTalk publication (the network ImageWriter's
# constructor), and a failed build's teardown would withdraw the running
# machine's NBP name, so the guest could no longer find the printer.

TEST_NAME := A failed restore keeps the AppleTalk ImageWriter published
TEST_DESC := Plus: a checkpoint cut short fails to load; Virtual ImageWriter must still be in NBP

TEST_ROM := roms/plus-v3-4d1f8172.rom
TEST_RUNNER := run.sh

# Fixed when nothing is built before validation passes (one machine at a time).

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
