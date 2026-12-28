-- TNT NVRAM lifetime -- see config.mk.

machine.boot{model = "pm7500", ram = 32768, rom = vars.ROM}
local blank = machine.board.pci_bridge[0].gc.nvram.snapshot()

-- A short run: Open Firmware is part-way through formatting the virgin store.
machine.scheduler.run(100000)
local torn = machine.board.pci_bridge[0].gc.nvram.snapshot()
assert(torn ~= blank, "the run did not reach the NVRAM format, so this row proves nothing")

-- The same machine keeps its store through both levels that keep the machine.
machine.reset()
assert(machine.board.pci_bridge[0].gc.nvram.snapshot() == torn, "I2: NVRAM lost on machine.reset")
machine.restart()
assert(machine.board.pci_bridge[0].gc.nvram.snapshot() == torn, "I2: NVRAM lost on machine.restart")

-- A new machine inherits nothing (R1).
machine.boot{model = "pm7500", ram = 32768, rom = vars.ROM}
assert(machine.board.pci_bridge[0].gc.nvram.snapshot() == blank, "R1: machine.boot inherited the previous machine's NVRAM (#112)")

-- ...and the machine built after the torn one boots: Mac OS's tick counter
-- runs, rather than the ROM sitting in Open Firmware's console read loop.
machine.scheduler.run(400000000)
assert(machine.debug.mac.globals.read("Ticks") > 0x100, "a machine.boot after a torn store did not boot (#112)")
echo("tnt-nvram-lifetime ok")
quit()
