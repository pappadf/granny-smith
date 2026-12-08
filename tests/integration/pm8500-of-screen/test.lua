-- The Power Macintosh 8500's Open Firmware 1.0.5 on its own screen and
-- keyboard: output-device /chaos/control, input-device kbd.
--
-- WHY THE PATH.  The firmware's aliases list no `screen` (only kbd, ttya,
-- ttyb, fd, enet, scsi, scsi-int, the bridges), so the factory setting
-- `output-device screen` fails to open and (install-console) falls back to
-- ttya.  The Control display package exists at /chaos/control (open, write,
-- draw-logo, fill-rectangle, ...), and naming it works.
--
-- WHAT IT PINS.  Control's pixel 0 (control.c control_pixel0_off).  The
-- firmware programs 8 bpp, mode 2, pitch 640, start address 0, and a pipe
-- delay (piped $48) one unit short of heblank ($49) -- eight units later than
-- controlfb's 8 bpp mode-2 setting -- and draws its pixel 0 at the start
-- address itself.  A model that always put pixel 0 sixteen bytes in, as the
-- Mac OS modes do, showed the console shifted left by 16 pixels, every line's
-- first glyph wrapped to the right-hand edge.
--
--   1  the console is on Control: the banner on the screen, nothing on ttya
--   2  pixel 0 is the start address: the scan base is the VRAM aperture's
--      usable half itself, not 16 bytes in
--   3  `1 2 + .` typed on the ADB keyboard prints 3, and the screen matches
--      the golden (the banner's first column intact at the left margin)

local mac = dofile("../lib/mac.lua")

assert(machine.boot{model = "pm8500", rom = vars.ROM, config = "{\"model\":\"pm8500\",\"nvram\":{\"auto-boot?\":\"false\",\"input-device\":\"kbd\",\"output-device\":\"/chaos/control\"}}"}, "the 8500 did not build")
machine.scheduler.run(2000000000)

-- 1
local ser = machine.board.pci_bridge[0].gc.serial.a.sent()
assert(not gs.contains(ser, "0 > "), F"1: the prompt went to ttya, not the screen: ${ser}")
assert(machine.screen.source.width == 640 and machine.screen.source.height == 480, "1: Control is not in its 640x480 mode")
echo("1: Open Firmware's console is on Control")

-- 2
local base = machine.screen.source.base
assert(base % 0x1000 == 0, string.format("2: pixel 0 is not at the start address: scan base $%X", base))
echo(string.format("2: pixel 0 at the start address ($%X)", base))

-- 3
machine.input.keyboard.type("1 2 + .\n")
machine.scheduler.run(600000000)
mac.check("of-prompt.png")
echo("3: `1 2 + .` on the ADB keyboard printed 3 on the 8500's screen")

echo("pm8500-of-screen: Open Firmware 1.0.5 runs on the 8500's own display and keyboard through /chaos/control")
quit()
