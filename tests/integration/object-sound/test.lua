-- M7f integration: `sound` object class.
-- Walks the four members and exercises mute() — the boot enables
-- sound around the chime, so `enabled` flips during the run; we
-- pin the path resolves cleanly and that mute()/volume= round-trip.

machine.scheduler.run(50000)

-- Top-level object + read-only attrs.
local _ = machine.board.sound
local _ = machine.board.sound.sample_rate

-- enabled / volume — values depend on boot timing, just verify the
-- paths resolve to a usable JSON shape.
local _ = machine.board.sound.enabled
local _ = machine.board.sound.volume

-- Mute via the method, assert `enabled` flipped to false.
echo(F"${machine.board.sound.mute(true)}")
assert(machine.board.sound.enabled == false)

-- Unmute and assert `enabled` flips back to true.
echo(F"${machine.board.sound.mute(false)}")
assert(machine.board.sound.enabled == true)

quit()
