# Integration test: a checkpoint's media are their parameters.
#
#   stale      a quick restore refuses a delta committed since it was saved:
#              snapshot A, the guest writes, snapshot B commits; A is
#              refused (its commit generation is not the delta's), B loads.
#   read-only  a read-only disk (a CD-ROM of incompressible bytes) is carried
#              once by a consolidated checkpoint, however many bays hold it,
#              and not at all by a quick one: the files' sizes say so.
#   geometry   a consolidated checkpoint restores with every base file
#              deleted: the hard disk (a bare volume, wrapped again from the
#              parameters recorded at attach) and the CD-ROM are rebuilt
#              from their recorded geometry and filled from the checkpoint;
#              both export as they were, the machine runs on, and a quick
#              checkpoint of the rebuilt disks round-trips.

TEST_NAME := A checkpoint's media are their parameters
TEST_DESC := SE/30: a stale quick checkpoint is refused; a CD-ROM is carried once; a consolidated restore needs no base file

TEST_ROM := roms/iix-iicx-se30-97221136.rom

TEST_RUNNER := run.sh

TEST_TIMEOUT := 900

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := matrix
