-- Run to the ROM's boot-disk wait, where the keyboard driver keeps KeyMap.
machine.scheduler.run(60000000)
assert(machine.memory.peek.l(0x174) == 0 and machine.memory.peek.l(0x178) == 0 and machine.memory.peek.l(0x17C) == 0 and machine.memory.peek.l(0x180) == 0, "KeyMap idle")

-- KeyMap bit for virtual key code k: byte $174 + k/8, bit k%8.
local function arrow(name, byte_addr, mask)
    machine.input.keyboard.down(name)
    machine.scheduler.run(4000000)
    assert(machine.memory.peek.b(byte_addr) & mask, F"${name}: its arrow bit is not set")
    -- Right Shift / Option / Control are virtual $3C-$3E: byte $17B bits 4-6.
    assert((machine.memory.peek.b(0x17B) & 0x70) == 0, F"${name}: pressed a right-hand modifier")
    machine.input.keyboard.up(name)
    machine.scheduler.run(4000000)
    assert(machine.memory.peek.l(0x180) == 0, F"${name}: still held after up")
end
-- Left $7B, Right $7C, Down $7D, Up $7E: byte $183, bits 3-6.
arrow("left", 0x183, 0x08)
arrow("right", 0x183, 0x10)
arrow("down", 0x183, 0x20)
arrow("up", 0x183, 0x40)
-- The extended block by name -- Windows NT Setup pages with Page Down and
-- accepts with F8, and keyboard.down could not name either: Page Down $79 is
-- byte $183 bit 1, F8 $64 byte $180 bit 4.
arrow("pagedown", 0x183, 0x02)
arrow("f8", 0x180, 0x10)

-- keyboard.press is a tap: the key goes down, and its up waits until the
-- report carrying the down has been read -- two reports, so the guest sees
-- the key held for a moment.  With both transitions in one report the ROM
-- set and cleared the bit inside one interrupt and KeyMap never showed it.
machine.input.keyboard.press("left")
assert(machine.input.keyboard.pending, "press: the key-up is paced, not sent with the down")
local seen = false
for _ = 1, 4000 do
    machine.scheduler.run(10000)
    if machine.memory.peek.b(0x183) & 0x08 ~= 0 then
        seen = true
    end
    if seen and not machine.input.keyboard.pending and machine.memory.peek.b(0x183) & 0x08 == 0 then
        break
    end
end
assert(seen, "press: the guest never saw the key down")
assert(not machine.input.keyboard.pending and machine.memory.peek.l(0x180) == 0, "press: still held after the tap")

-- The Lisa's keymap takes the same raw codes.
machine.boot{model = "lisa", rom = F"${vars.TEST_DATA}/roms/lisa2-revh-098917b2.rom"}
-- The Lisa accepts the left arrow (a refused key is an error)
machine.input.keyboard.press("left")

echo("keyboard-arrows-ok")
quit()
