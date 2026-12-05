# Integration test: a restored SCSI selection time-out belongs to the bus
# that armed it.
#
# Every SCSI bus used to register the event ("scsi", "select_timeout"), and
# a restore binds a saved event to the registered type whose two names
# match: on a Quadra 900 (two 53C96 buses) a time-out armed by the second
# bus was restored onto the first.  Each bus's events are now keyed by its
# object path (machine.scsi[0], machine.scsi[1]), and the scheduler refuses two
# event types of one name.  The event's source must name the bus, and the
# bus must resolve.

TEST_NAME := A restored select time-out stays on its bus
TEST_DESC := Quadra 900: every pending select_timeout names its own bus, before and after a save and load

TEST_ROM := roms/q700-q900-420dbff3.rom
TEST_ARGS := model=q900

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
