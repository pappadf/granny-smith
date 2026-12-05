-- A write under the ROM overlay misses the ROM (see config.mk).
local failures = {}

-- Power on afresh, then run a store to $100 from RAM at $600000 while the
-- overlay is still armed (the reset vector has not yet run code that clears
-- it).  `logpoint`: also watch the store with a write logpoint.
local function case(logpoint)
  machine.boot{model = "plus", rom = vars.ROM}
  local rom_long = machine.memory.peek.l(0x400100)
  -- move.l #$12345678,($0100).w ; bra.s *
  machine.memory.poke.l(0x600000, 0x21FC1234)
  machine.memory.poke.l(0x600004, 0x56780100)
  machine.memory.poke.w(0x600008, 0x60FE)
  if logpoint then
    machine.debug.logpoints.add{addr = 0x100, width = "l", mode = "write", message = "store"}
  end
  machine.cpu.pc = 0x600000
  machine.debug.step(2)
  local rom_after = machine.memory.peek.l(0x400100)
  local ram_after = machine.memory.peek.l(0x600100)
  local tag = logpoint and "with logpoint" or "plain"
  echo(F"${tag}: ROM $400100 ${rom_long:08x} -> ${rom_after:08x}, RAM $600100 ${ram_after:08x}")
  if rom_after ~= rom_long then failures[#failures + 1] = tag .. ": the store landed in the ROM" end
  if ram_after ~= 0x12345678 then failures[#failures + 1] = tag .. ": the store did not reach the RAM" end
end

case(false)
case(true)
assert(#failures == 0, table.concat(failures, "; "))
quit()
