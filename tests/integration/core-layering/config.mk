# Integration test: core layering check
# Asserts the platform-agnostic core never includes a machine-implementation
# header — only the public core/machine_profile.h.  Pure static check; the
# ROM is required by the harness but unused.
TEST_NAME := Core Layering Check
TEST_DESC := src/core/ must not #include any src/machines/ implementation header, and its directory edges must be allowed
TEST_ROM := roms/plus-v3-4d1f8172.rom
TEST_RUNNER := run.sh

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
