-- Run a few thousand instructions so PC has actually moved.
machine.scheduler.run(50000)

-- Object-model resolver checks. Hardware-constant attributes are
-- pinned with assert; cpu.pc / cpu.d0 / cpu.a7 are bare-read because
-- their values depend on how far through boot we ran.
assert(machine.id == "plus", "expected Plus machine")
assert(machine.freq == 7833600, "Plus runs at 7.83 MHz")
assert(machine.memory.ram_size == 4194304, "Plus has 4 MiB RAM")
assert(machine.memory.rom_size == 131072, "Plus has 128 KiB ROM")
local _ = machine.name
local _ = machine.cpu.pc
local _ = machine.cpu.d0
local _ = machine.cpu.a7

-- Bare object reads return an object reference.
local _ = machine.cpu
local _ = scheduler

-- Mac low-memory globals via machine.debug.mac.globals.read — value lookup
-- delegates to mac_globals_data.c.
echo(F"${machine.debug.mac.globals.read(\"MBState\")}")
echo(F"${machine.debug.mac.globals.read(\"Ticks\")}")
echo(F"${machine.debug.mac.globals.read(\"ROMBase\")}")

-- Globals wider than 4 bytes read back as a byte buffer rather than a
-- uint (issue #106): the read method's result slot is polymorphic, and
-- reading one of the 49 wide entries used to abort the process on the
-- object model's return-kind assertion.
assert(#machine.debug.mac.globals.read("KeyMap") == 16, "KeyMap should read as a 16-byte buffer")
assert(#machine.debug.mac.globals.read("EventQueue") == 10, "EventQueue should read as a 10-byte buffer")
echo(F"${machine.debug.mac.globals.read(\"KeyMap\")}")
local _ = machine.cpu.ccr
local _ = machine.cpu.sp

-- Setter form — write through node_set, then assert the round-trip.
-- sound.enabled is a writable VK_BOOL attribute; the assert form is a
-- stronger check than a bare-read whose output used to be eyeballed.
machine.board.sound.enabled = false
assert(machine.board.sound.enabled == false)
machine.board.sound.enabled = true
assert(machine.board.sound.enabled == true)

-- Bare reads of a leaf attribute.
local _ = machine.id
local _ = machine.cpu.pc

-- meta.members describes every member in one call: the attributes, the
-- methods and the children (class and attached) -- nothing more, nothing less.
assert(#machine.cpu.meta.members() == #machine.cpu.meta.attributes + #machine.cpu.meta.methods + #machine.cpu.meta.children, "cpu: members is attributes + methods + children")
assert(#machine.meta.members() == #machine.meta.attributes + #machine.meta.methods + #machine.meta.children, "machine: members is attributes + methods + children")
assert(#meta.members() == #meta.attributes + #meta.methods + #meta.children, "root: members is attributes + methods + children")

quit()
