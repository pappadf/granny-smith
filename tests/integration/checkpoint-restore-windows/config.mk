# Integration test: exact restore of the storage controllers, landing a save
# inside the windows a restore used to normalise (one-machine-model §6.4,
# §13.2's negative controls).
#
# For each row: boot, find the window by predicate (a probe pass in small
# slices), save P at the first instant it holds, run M more and save U; then
# load P, run the same M and save R.  U and R are compared block for block
# (scripts/cmp-checkpoints.py): a restore that drops or tidies state the
# window holds makes R diverge from U.
#
#   n4-q700-select     Quadra 700, no disk: a selection time-out pending on
#                      the bus (the event restored into a NULL callback and
#                      fired as a no-op, N4)
#   n6-q700-midread    Quadra 700 booting from a hard disk: the 53C96 in a
#                      CPU-driven DATA IN (xfer_mode was reset to idle, N6)
#   n9-ans500-select   Network Server, Open Firmware's probe-scsi1 over an
#                      empty fast/wide bus: a 53C825A select-timeout pending
#                      (the flags were cleared on load, N9)
#   n13-lisa-midread   Lisa booting LOS from the ProFile: a read accepted and
#                      its completion pending (the handshake was reset, N13)
#
# Each row fails on a build that still normalises.  N14 (the IIfx SCSI DMA
# wrapper's fields, mid-DMA under A/UX) has no row: no A/UX image for the
# IIfx is in the test data; the 11 fields are saved (iifx.c).

TEST_NAME := Exact restore inside the storage controllers' windows
TEST_DESC := Save inside a SCSI selection, a 53C96 read, a 53C825A select and a ProFile read; restored and uninterrupted runs agree

TEST_ROM := roms/q700-q900-420dbff3.rom

TEST_RUNNER := run.sh

TEST_TIMEOUT := 1800

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
