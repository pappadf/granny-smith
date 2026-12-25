-- M7e integration: `floppy` object class.
-- fd0 is loaded with a System 6.0.8 disk, fd1 is empty. The script
-- walks both drives, verifies present/disk reflect the load state,
-- exercises eject() and confirms present flips to false afterwards.

machine.scheduler.run(50000)

-- Top-level floppy. Plus uses the IWM controller; sel is the active
-- drive selector.
local _ = machine.floppy
assert(machine.floppy.type == "iwm", "Plus floppy controller is iwm")
local _ = machine.floppy.sel

-- Drives collection.
local _ = machine.floppy.drive

-- Drive 0: populated by --fd0=. After 50K cycles the head is at
-- track 0, side 0, motor still spinning up. The inserted medium is a
-- first-class node now (drive[N].image); its delta stem is image.delta.
assert(machine.floppy.drive[0].unit == 0)
assert(machine.floppy.drive[0].type == "floppy")
assert(machine.floppy.drive[0].label == "Internal floppy drive", F"drive 0 is '${machine.floppy.drive[0].label}'")
assert(machine.floppy.drive[0].present == true)
assert(machine.floppy.drive[0].track == 0)
assert(machine.floppy.drive[0].side == 0)
-- At power-on the IWM's /RESET holds both /ENBL lines high, and a drive
-- with /ENBL high presets its control latches (drive spec 3.2.14): the
-- motor is off until the ROM enables the drive and sends MotorOn.
assert(machine.floppy.drive[0].motor_on == false, "drive 0's motor runs before any MotorOn")
assert(machine.floppy.drive[1].motor_on == false, "drive 1's motor runs before any MotorOn")
assert(machine.floppy.drive[0].present == true, "drive 0 holds a disk")
local _ = machine.floppy.drive[0].image.delta
-- The one image node (image_class.c): what every drive mounts.
assert(machine.floppy.drive[0].format == "gcr800", "drive 0 does not hold an 800K GCR disk")
assert(machine.floppy.drive[0].image.kind == "floppy")
assert(machine.floppy.drive[0].image.encoding == "raw")
assert(machine.floppy.drive[0].image.sectors == 1600)
assert(machine.floppy.drive[0].image.size == 819200)
assert(machine.floppy.drive[0].image.tag_bytes == 12, "a GCR floppy carries 12 tag bytes beside each sector")
assert(machine.floppy.drive[0].image.writable, "inserted writable by default")
assert(gs.contains(machine.floppy.drive[0].image.source, "System_6_0_8.dsk"))

-- Drive 1: empty — the image node is absent (no medium loaded).
assert(machine.floppy.drive[1].unit == 1)
assert(machine.floppy.drive[1].present == false)
assert(machine.floppy.drive[1].format == "")
assert(gs.try(function() return machine.floppy.drive[1].image.kind end, "none") == "none", "an empty drive has an image node")

-- The latch preset when the enable drops.  The IWM's state bits through its
-- window ($DFE1FF, A9-A12 pick the bit, an even offset clears it, odd sets
-- it): Motor-On (ENABLE) enables drive 0, MotorOn is CA0=0 CA1=1 CA2=0 then
-- an LSTRB pulse, and clearing Motor-On raises /ENBL (the ROM disables the
-- IWM's one-second timer only later; this runs with it off, mode bit 2 set
-- through the Mode Set state: L6, L7 with Motor-On clear, a write).
local iwm = 0xDFE1FF
local function bit(n, on) machine.memory.poke.b(iwm + (n * 2 + (on and 1 or 0)) * 0x200, 0) end
-- SEL (VIA1 PA5, which floats high out of reset) low, so the strobe
-- addresses the MotorOn latch: vDirA ($EFE7FE) bit 5 an output, vBufA
-- ($EFFFFE) bit 5 clear.
local dira, bufa = 0xEFE7FE, 0xEFFFFE
machine.memory.poke.b(dira, machine.memory.peek.b(dira) | 0x20)
machine.memory.poke.b(bufa, machine.memory.peek.b(bufa) & 0xDF)
assert(machine.floppy.sel == false, "SEL is high")
bit(6, true); bit(7, true)
machine.memory.poke.b(iwm + 15 * 0x200, 0x1F) -- L7 set again, a write: mode $1F
bit(7, false); bit(6, false)
assert(machine.floppy.controller.iwm_mode == 0x1F, F"IWM mode is ${machine.floppy.controller.iwm_mode}")
bit(4, true) -- Motor-On: /ENBL1 low
bit(0, false); bit(1, true); bit(2, false); bit(3, true); bit(3, false)
assert(machine.floppy.drive[0].motor_on == true, "MotorOn did not start drive 0's motor")
bit(4, false) -- Motor-On cleared: /ENBL1 high, the latches preset
assert(machine.floppy.drive[0].motor_on == false, "drive 0's motor still runs with /ENBL high")

-- Eject drive 0 — present must flip to false and the image node disappears.
echo(F"${machine.floppy.drive[0].eject()}")
assert(machine.floppy.drive[0].present == false)

-- Ejecting an already-empty drive is an error (the method is honest
-- rather than silently no-op'ing — the harness shouldn't fail on
-- this since echo ${} prints the error and continues).

-- The other two controller types live where their machines do: `swim`
-- on the SE/30 (suite-030) and `swim3` on the PDM family, whose
-- pdm-floppy-* rows in suite-pdm walk this same tree on a booted 7100
-- (type, present, and the image node either side of an insert).
-- Both need their machine's ROM, which this unit-tier row does not have.

quit()
