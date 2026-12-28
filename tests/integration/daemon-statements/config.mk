# Integration test: the daemon runs each statement as soon as it is complete.
#
# The daemon does not guess where a request ends (a newline plus a moment of
# silence), so there is no size cap, no fragment dispatched half-read, no
# second send lost and no block silently dropped; and a half-closing client
# (nc -N, Python's shutdown(SHUT_WR)) is not a disconnect, so its
# machine.scheduler.run completes.  These are socket probes for each.

TEST_NAME := Daemon statement streaming
TEST_DESC := pipelined, chunked and half-closing daemon clients; incomplete blocks reported; a long stdin line is one statement

TEST_ROM := roms/plus-v3-4d1f8172.rom

TEST_RUNNER := run.sh

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
