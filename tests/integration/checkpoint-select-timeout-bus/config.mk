# Integration test: a restored SCSI selection time-out belongs to the bus
# that armed it.
#
# Every SCSI bus registers the event ("scsi", "select_timeout"), and a
# restore binds a saved event to the first registered type whose two names
# match.  On a Quadra 900 (two 53C96 buses) a time-out armed by the second
# bus is restored onto the first.  It is harmless today only because the
# time-out's callback is not saved, so a restored time-out does nothing.
# The fix keys each event by its object's path: the event's source must
# name the bus, and the bus must resolve.

TEST_NAME := A restored select time-out stays on its bus
TEST_DESC := Quadra 900: every pending select_timeout names its own bus, before and after a save and load

TEST_ROM := roms/q700-q900-420dbff3.rom
TEST_ARGS := model=q900

# Scheduler events keyed by object path.
TEST_EXPECT_FAIL := every bus registers the same event name; fixed when scheduler events are keyed by object path

# CI tier (docs/guide/TESTING.md, "Tiers"): unit | matrix | extended
TEST_TIER := unit
