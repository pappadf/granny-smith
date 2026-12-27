-- Integration test: a write logpoint on the 8•24 GC's command-block doorbell
-- only observes (#469).  See config.mk.
--
-- Guest code rings the doorbell for a HELLO RPC with the MMU on, once plain
-- and once with a write logpoint on the doorbell longword; the card must
-- serve the RPC both times.

local failures = {}

local function case(logpoint)
  machine.boot{model = "iicx", ram = 8192, video_card = "824gc", rom = vars.ROM}
  -- Let the ROM bring the PMMU up (24-bit tables; slot space by TT)
  machine.scheduler.run(60000000)
  local tc = machine.cpu.mmu.tc
  assert(tc & 0x80000000 ~= 0, "the ROM did not enable the MMU")
  -- The card's boot handshake and the HELLO staging are reached in 32-bit
  -- super-slot space, which the ROM's 24-bit tables cannot address, so the
  -- code turns the MMU off for them, back on, then rings the doorbell through
  -- the standard-slot CB window the driver uses ($F9908C14 = CB+$14).
  local words = {
    0xF039, 0x4000, 0x0001, 0x0100, --         pmove ($10100).l,tc   (MMU off)
    0x23FC, 0x4200, 0x5300, 0x9C00, 0x6400, -- move.l #$42005300,$9C006400 (boot magic)
    0x23FC, 0x0000, 0x0001, 0x9C00, 0x7048, -- move.l #1,$9C007048   (func HELLO)
    0x23FC, 0x0000, 0x0000, 0x9C00, 0x704C, -- move.l #0,$9C00704C   (seq 0)
    0xF039, 0x4000, 0x0001, 0x0104, --         pmove ($10104).l,tc   (MMU on)
    0x23FC, 0xFFFF, 0xFFFF, 0xF990, 0x8C14, -- move.l #-1,$F9908C14  (doorbell)
    0x60FE, --                                 bra.s *
  }
  for i, w in ipairs(words) do machine.memory.poke.w(0x10000 + (i - 1) * 2, w) end
  machine.memory.poke.l(0x10100, 0)
  machine.memory.poke.l(0x10104, tc)
  local lp
  if logpoint then
    lp = machine.debug.logpoints.add{addr = 0xF9908C14, width = "l", mode = "write", message = "doorbell"}
  end
  machine.cpu.sr = 0x2700
  machine.cpu.pc = 0x10000
  -- Six instructions, stepped one at a time to the `bra.s *`.  A step can
  -- run none: the CPU first pays a bus stall the ROM's last I/O access left
  -- owing (scheduler.c, io_stall_slots), so the count of steps is not fixed.
  for _ = 1, 12 do
    if machine.cpu.pc == 0x10038 then break end
    machine.debug.step(1)
  end

  local tag = logpoint and "with logpoint" or "plain"
  local gc = machine.nubus.slot[9].card.gc
  local doorbell = machine.cpu.mmu.peek(0x9C007014, 4, "physical")
  echo(F"${tag}: state=${gc.state} rpc_count=${gc.rpc_count} doorbell=${doorbell:08x}")
  if machine.cpu.pc ~= 0x10038 then failures[#failures + 1] = tag .. ": the code did not run to its end" end
  if gc.state ~= "booted" then failures[#failures + 1] = tag .. ": the boot handshake did not land" end
  if gc.rpc_count ~= 1 then failures[#failures + 1] = tag .. ": the doorbell RPC was not served" end
  if doorbell ~= 0 then failures[#failures + 1] = tag .. ": the doorbell was not cleared" end
  if logpoint and lp.hit_count ~= 1 then failures[#failures + 1] = tag .. ": the logpoint did not fire once" end
end

case(false)
case(true)
assert(#failures == 0, table.concat(failures, "; "))
quit()
