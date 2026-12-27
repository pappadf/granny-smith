-- Integration test: the debugger on a running Lisa (see config.mk).
--
-- The Office System desktop runs processes in contexts 1-3 beside the
-- operating system's context 0, which is what makes the Lisa's MMU worth
-- inspecting: one logical address leads somewhere different in each.

machine.disk.insert(F"${vars.WORK_DIR}/profile.image")
assert(machine.disk.pram_init(2, false), "pram_init failed")
-- The desktop is complete by ~35M instructions (the suite-lisa row's golden).
machine.scheduler.run(45000000)
assert(machine.board.mmu.start == false, "the MMU is still in START mode")

-- ---- MMU: an explicit context ---------------------------------------------
-- translate / walk / map answer for any context, and agree with the
-- descriptor of that context's segment.
local seg = 1
local la = seg * 0x20000
local distinct = 0
local prev = nil
for _, c in ipairs({0, 1, 2, 3}) do
    local t = machine.board.mmu.translate(la, {context = c})
    local d = machine.board.mmu.descriptor(seg, 1, c)[1]
    assert(t.valid == (d.type ~= "invalid"), F"ctx ${c}: translate and descriptor disagree on validity")
    if t.valid then
        assert(t.phys == d.phys, F"ctx ${c}: translate phys != the descriptor's page 0")
        assert(t.space == "ram", F"ctx ${c}: segment 1 is not RAM")
        local w = machine.board.mmu.walk(la, {context = c})
        assert(w.phys == t.phys, F"ctx ${c}: walk != translate")
        assert(w.steps[1].context == c, F"ctx ${c}: the walk read another context")
        -- The mapped run starting at the address is that context's too.
        local r = machine.board.mmu.map(la, la + 0x20000, {context = c})[1]
        assert(r.start == la and r.phys == t.phys, F"ctx ${c}: map disagrees")
        -- The segment's length in pages, decoded from its limit.
        assert(d.pages == 256 - d.limit, F"ctx ${c}: pages != 256 - limit for a growing segment")
        -- peek in the context reads the physical RAM translate names.
        assert(machine.board.mmu.peek(la, 4, "logical", c) == machine.board.mmu.peek(t.phys, 4, "physical"), F"ctx ${c}: logical and physical peeks differ")
        if prev ~= nil and prev ~= t.phys then
            distinct = distinct + 1
        end
        prev = t.phys
    end
end
-- Context 0 (the operating system) has no segment 1; the three user
-- contexts map it to three different programs.
assert(machine.board.mmu.translate(la, {context = 0}).valid == false, "context 0 maps segment 1")
assert(distinct == 2, "the user contexts do not map segment 1 to three different places")
-- Omitting the context keeps the old behaviour: the CPU's own choice.
-- Compared while a desktop process holds the latch: the operating system's
-- context 0 maps no segment 1, so there would be no address to compare.
-- The OS and the processes alternate many times a second; at a fixed 45M
-- instructions this used to land inside a level-1 interrupt storm (the
-- ProFile driver's Timer-2 race, fixed with the Lisa's E-synchronized VIA
-- cycles), which happened to leave context 2 latched.
local tries = 0
while machine.board.mmu.context == 0 and tries < 200 do
    machine.scheduler.run(10000)
    tries = tries + 1
end
local cur = machine.board.mmu.context
assert(cur ~= 0, "no desktop process took the CPU within 2M instructions")
assert(machine.board.mmu.translate(la, false).phys == machine.board.mmu.translate(la, {context = cur}).phys, "user = the latch context")
assert(machine.board.mmu.translate(la, true).valid == machine.board.mmu.translate(la, {context = 0}).valid, "supervisor = context 0")
assert(gs.try(function() return machine.board.mmu.translate(la, {context = 4}) end, "refused") == "refused", "context 4 accepted")
assert(gs.try(function() return machine.board.mmu.peek(la, 4, "physical", 1) end, "refused") == "refused", "a physical peek took a context")

-- ---- Memory views: a context, and physical --------------------------------
local t1 = machine.board.mmu.translate(la, {context = 1})
local b1 = machine.memory.peek.bytes(la, 16, "logical", 1)
assert(b1 == machine.memory.peek.bytes(t1.phys, 16, "physical"), "peek.bytes: context 1 != physical")
assert(b1 ~= machine.memory.peek.bytes(la, 16, "logical", 2), "contexts 1 and 2 read the same bytes")
assert(gs.try(function() return machine.memory.peek.bytes(la, 16, "physical", 1) end, "refused") == "refused", "peek.bytes: physical took a context")
-- dump and disasm take the same argument (their text output is not checked
-- here, only that they accept it and refuse a bad one).
machine.memory.dump(la, 16, "logical", 1)
machine.memory.dump(t1.phys, 16, "physical")
machine.debug.disasm(la, 2, {context = 1})
assert(gs.try(function() return machine.debug.disasm(la, 2, 9) end, "refused") == "refused", "disasm accepted context 9")
-- The view is restored after each request: the plain read is the CPU's again.
assert(machine.memory.peek.l(la) == machine.board.mmu.peek(la, 4), "a context outlived its request")

-- ---- Physical memory logpoints and watchpoints ------------------------------
-- The screen lives at the top of main memory; the operating system reaches
-- it through a logical segment in context 0.  A physical logpoint used to
-- count nothing on the Lisa (only logical pages were checked).
local scr = machine.board.mmu.translate(0xFA0200, {context = 0})
assert(scr.valid and scr.space == "ram", "the screen segment is not RAM")
local lphys = machine.debug.logpoints.add{addr = scr.phys, ["end"] = scr.phys + 0x7DFF, mode = "write", space = "physical", level = 9}
local llog = machine.debug.logpoints.add{addr = 0xFA0200, ["end"] = 0xFA7FFF, mode = "write", level = 9}
machine.input.mouse.move(30, 20)
machine.scheduler.run(3000000)
assert(machine.debug.logpoints[llog.id].hit_count > 0, "the pointer drew nothing on the screen")
assert(machine.debug.logpoints[lphys.id].hit_count == machine.debug.logpoints[llog.id].hit_count, "physical and logical logpoints disagree")
machine.debug.logpoints.clear()
local wp = machine.debug.watchpoints.add{addr = scr.phys, ["end"] = scr.phys + 0x7DFF, mode = "write", space = "physical"}
machine.input.mouse.move(-30, -20)
machine.scheduler.run(3000000)
assert(machine.debug.watchpoints[wp.id].hit_count >= 1, "a physical watchpoint did not stop the machine")
machine.debug.watchpoints.clear()

-- ---- No Macintosh names under the Lisa's own system -------------------------
-- A line-A word in LOS code is not a Macintosh trap: the disassembler shows
-- it raw, and machine.debug.mac refuses -- unless asked for explicitly.
assert(machine.debug.mac.mode == "auto", "machine.debug.mac.mode does not start at auto")
assert(machine.debug.mac.active == false, "the Macintosh views apply under LOS")
local la_word = machine.debug.find.word(0xA022, 0x500000, 0x540000)[1]
assert(machine.debug.frame(la_word, 1, 0).rows[1].mnem == "LINEA", "a line-A word disassembles as a Macintosh trap")
assert(gs.try(function() return machine.debug.mac.atrap(0xA022) end, "refused") == "refused", "machine.debug.mac.atrap answered on a Lisa")
assert(gs.try(function() return machine.debug.mac.globals.read("Ticks") end, "refused") == "refused", "machine.debug.mac.globals.read answered on a Lisa")
machine.debug.mac.mode = "on"
assert(machine.debug.mac.atrap(0xA022) == "_NewHandle", "machine.debug.mac.mode = on does not force the names")
assert(machine.debug.frame(la_word, 1, 0).rows[1].mnem == "_NewHandle", "the disassembler ignores machine.debug.mac.mode")
machine.debug.mac.mode = "auto"

-- ---- keyboard.type takes a whole line --------------------------------------
-- The transitions are paced in guest time, so a line longer than the COPS
-- FIFO is not refused (it was, past 24 bytes: 11 plain characters).
assert(machine.input.keyboard.type("A1b2C3d4E5f6G7h8I9j0") == 20, "a 20-character line was refused")
machine.scheduler.run(10000000)

-- ---- A breakpoint in a segment that is not present --------------------------
-- Open the Calculator: its process faults on its first code segment, the
-- operating system loads it and returns to the faulting instruction.  A
-- breakpoint there must fire when the instruction runs, not before the
-- fetch faults (as it did).
local function lclick(x, y)
    gs.lisa.mouse_to(x, y)
    machine.scheduler.run(3000000)
    machine.input.mouse.click(true)
    machine.scheduler.run(800000)
    machine.input.mouse.click(false)
    machine.scheduler.run(800000)
end
local function menu_pick(mx, ix, iy)
    gs.lisa.mouse_to(mx, 8)
    machine.scheduler.run(3000000)
    machine.input.mouse.click(true)
    machine.scheduler.run(3000000)
    gs.lisa.mouse_to(ix, iy)
    machine.scheduler.run(3000000)
    machine.input.mouse.click(false)
end
lclick(657, 340)
machine.scheduler.run(5000000)
menu_pick(100, 140, 83)
machine.scheduler.run(60000000)
lclick(309, 62)
machine.scheduler.run(5000000)
menu_pick(100, 140, 83)
-- The operating system's bus-error handler, entered for the new process
-- (context 1); the fault address is in its exception frame.
machine.debug.breakpoints.add(0x2E257E, "machine.board.mmu.context == 1")
machine.scheduler.run(30000000)
assert(machine.cpu.pc == 0x2E257E, "the Calculator never faulted")
local fa = machine.memory.peek.l(machine.cpu.a7 + 34) & 0xFFFFFF
assert(machine.board.mmu.descriptor(fa >> 17, 1, 1)[1].type == "invalid", "the faulting segment is present")
machine.debug.breakpoints.clear()
machine.debug.breakpoints.add(fa, "machine.board.mmu.context == 1")
machine.scheduler.run(60000000)
assert(machine.cpu.pc == fa, "the breakpoint did not fire")
assert(machine.board.mmu.translate(fa, false).valid, "the breakpoint fired before the segment was present")
machine.debug.breakpoints.clear()

-- ---- Memory reads right after a checkpoint load -----------------------------
-- Stopped in user code (context 1): a save and load must leave the debugger
-- reading through the CPU's own context at once, not the supervisor's (it
-- read $FFFF at the PC until the next step).
assert((machine.cpu.sr & 0x2000) == 0, "not stopped in user mode")
local code_word = machine.memory.peek.w(machine.cpu.pc)
assert(code_word ~= 0xFFFF, "the code at the PC does not read")
assert(checkpoint.save(F"${vars.WORK_DIR}/user-stop.gscp"), "checkpoint.save failed")
assert(checkpoint.load(F"${vars.WORK_DIR}/user-stop.gscp"), "checkpoint.load failed")
assert(machine.memory.peek.w(machine.cpu.pc) == code_word, "the code at the PC reads differently after a load")
assert(machine.debug.frame(machine.cpu.pc, 1, 0).rows[1].mnem ~= "DC.W", "the disassembly after a load is not code")
-- A memory logpoint added after a load fires, on RAM and on the MMU's
-- context latch alike.
local latch = machine.debug.logpoints.add{addr = 0xFCE008, ["end"] = 0xFCE00F, mode = "write", level = 9}
machine.scheduler.run(3000000)
assert(machine.debug.logpoints[latch.id].hit_count > 0, "a latch logpoint added after a load never fired")
machine.debug.logpoints.clear()

-- ---- The absolute mouse move after a checkpoint save and load ---------------
-- Reported to do nothing until one relative move; it must steer the cursor
-- (the OS's globals $CC00F0/$CC00F2, context 0) straight away.  The COPS takes
-- no absolute position (it is a chip model): "global" is refused, and the
-- command line's gs.lisa.mouse_to places the cursor.
assert(not gs.ok(function() machine.input.mouse.move(150, 40, "global") end),
       "the COPS took a global mouse move")
local lx, ly, los = gs.lisa.cursor()
assert(lx and los == "los", "gs.lisa.cursor found no Office System cursor")
local function cursor_at(x, y)
    local cx = machine.board.mmu.peek(0xCC00F0, 2, "logical", 0)
    local cy = machine.board.mmu.peek(0xCC00F2, 2, "logical", 0)
    return cx + 3 >= x and cx <= x + 3 and cy + 3 >= y and cy <= y + 3
end
assert(checkpoint.save(F"${vars.WORK_DIR}/mouse.gscp"), "checkpoint.save failed")
gs.lisa.mouse_to(150, 40)
machine.scheduler.run(3000000)
assert(cursor_at(150, 40), "the absolute move after a save did not reach (150, 40)")
assert(checkpoint.load(F"${vars.WORK_DIR}/mouse.gscp"), "checkpoint.load failed")
gs.lisa.mouse_to(500, 250)
machine.scheduler.run(3000000)
assert(cursor_at(500, 250), "the absolute move after a load did not reach (500, 250)")

-- ---- Soft power-off, and on again -------------------------------------------
-- The OS puts everything away and tells the COPS to switch the supply off.
-- The machine then stops (it used to loop on with a black screen); powering
-- it on again is a power cycle that keeps the ProFile and parameter memory.
assert(machine.cops.power.state == "on", "the machine starts off")
machine.cops.power.off()
local budget = 0
while machine.cops.power.state == "on" and budget < 40 do
    machine.scheduler.run(5000000)
    budget = budget + 1
end
assert(machine.cops.power.state == "off", "the OS never switched the supply off")
local off_at = machine.cpu.instr_count
machine.scheduler.run(5000000)
assert(machine.cpu.instr_count == off_at, "the CPU kept executing after power-off")
assert(gs.try(function() return machine.cops.power.on() end, "x") ~= "x", "power.on failed")
assert(machine.cops.power.state == "on", "power.on did not switch the machine on")
assert(gs.try(function() return machine.cops.power.on() end, "refused") == "refused", "power.on accepted a machine already on")
-- The ROM's self-test and the OS come up again from the ProFile.
machine.scheduler.run(120000000)
assert(machine.disk.present, "the ProFile went with the power")
assert(machine.board.mmu.start == false, "the OS did not come back after power-on")

echo("lisa-debugger: all checks passed")
quit()
