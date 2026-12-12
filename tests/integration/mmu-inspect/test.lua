-- The MMU's inspection methods, the same on every MMU kind:
--   translate(addr)  {phys, valid, via, access}
--   walk(addr)       translate's map plus `steps`, one per register, table
--                    level or page-table group the MMU consulted
--   map()            the runs that translate linearly
--   descriptor(...)  raw descriptors decoded
-- Each machine is checked for agreement between the four on its live tables.

-- The MMU: the Lisa's is board logic (machine.board.mmu), the others' the CPU's.
local function mmu()
    return machine.id == "lisa" and machine.board.mmu or machine.cpu.mmu
end

-- walk answers what translate answers, and its last step resolved it.
local function check_walk(addr)
    local t = mmu().translate(addr)
    local w = mmu().walk(addr)
    assert(w.valid == t.valid, "walk and translate agree on validity")
    assert(w.via == t.via, "walk and translate agree on via")
    if t.valid then
        assert(w.phys == t.phys, "walk and translate agree on phys")
        assert(w.access == t.access, "walk and translate agree on access")
        if #w.steps > 0 then
            assert(w.steps[#w.steps].outcome == "hit", "a valid walk ends on a hit")
        end
    elseif #w.steps > 0 then
        assert(w.steps[#w.steps].outcome == "fault", "an invalid walk ends on a fault")
    end
end

-- The PC is mapped, and every run of the map translates linearly: its first
-- and last byte land where the run says.
local function check_map(pc)
    local m = mmu().map{limit = 64}
    assert(#m > 0, "something is mapped")
    local hit = false
    for _, r in ipairs(m) do
        local first = mmu().translate(r.start)
        assert(first.valid, "a run's start translates")
        assert(first.phys == r.phys, "a run's start lands on its phys")
        local last = mmu().translate(r.start + r.size - 1)
        assert(last.phys == ((r.phys + r.size - 1) & 0xffffffff), "a run is linear to its last byte")
    end
    local around = mmu().map(pc & 0xfffff000, (pc & 0xfffff000) + 0x1000)
    assert(#around == 1, "the PC's page is one run")
    assert(around[1].phys == (mmu().translate(pc & 0xfffff000).phys), "the PC's run agrees with translate")
end

-- The descriptor the PC's walk read last decodes to the same word.
local function check_descriptor(format)
    local w = mmu().walk(machine.cpu.pc)
    local s = w.steps[#w.steps]
    local d = mmu().descriptor(s.addr, 1, format)
    assert(d[1].desc == s.desc, "descriptor() reads the word the walk read")
    assert(d[1].type == "page", "the PC's leaf is a page descriptor")
end

-- 68030 PMMU.
machine.boot{model = "se30", rom = "../../data/roms/iix-iicx-se30-97221136.rom"}
machine.scheduler.run(30000000)
assert(mmu().enabled, "the ROM turned the PMMU on")
check_walk(machine.cpu.pc)
check_walk(0x50000000)
local w030 = mmu().walk(machine.cpu.pc)
assert(w030.steps[1].step == "tt", "the 030 checks TT first")
assert(w030.steps[2].step == "root", "then the root pointer")
assert(w030.steps[3].step == "level" and w030.steps[3].name == "A", "then level A")
check_map(machine.cpu.pc)
-- The root pointer's DT says whether the tables hold short or long descriptors.
local fmt030 = "short"
if (mmu().crp_hi & 3) == 3 then
    fmt030 = "long"
end
check_descriptor(fmt030)
assert(mmu().translate(machine.cpu.pc, {fetch = true}).valid, "fetch-side translation")
-- The template helpers read logical, as the 68K's default memory.peek does.
assert(gs.mem(machine.cpu.pc) == mmu().peek(machine.cpu.pc, 4), "gs.mem reads through the 030 PMMU")
assert(gs.mem(machine.cpu.pc) == machine.memory.peek.l(machine.cpu.pc), "68K memory.peek is logical")

-- 68040.
machine.boot{model = "q700", rom = "../../data/roms/q700-q900-420dbff3.rom"}
machine.scheduler.run(80000000)
assert(mmu().enabled, "the ROM turned the 040 MMU on")
check_walk(machine.cpu.pc)
check_walk(0x00000000)
local w040 = mmu().walk(machine.cpu.pc)
assert(w040.steps[3].name == "root" and w040.steps[4].name == "pointer", "root, pointer, page levels")
check_map(machine.cpu.pc)
check_descriptor("page")

-- PowerPC 601: segment first, then the BATs.
machine.boot{model = "pm7100", rom = "../../data/roms/pm6100-pm7100-pm8100-9feb69b3.rom"}
-- At reset MSR[IR] and MSR[DR] are clear: a logical address IS the physical
-- one, and the answers say so.  A peek reads what a physical peek reads,
-- unbacked space (all ones) and the ROM alike, never a translation error (#479).
assert((machine.cpu.msr & 0x30) == 0, "the 601 comes out of reset with translation off")
local off = mmu().translate(0xC403FD60)
assert(off.valid and off.via == "identity" and off.phys == 0xC403FD60, "translation off: logical = physical")
assert(off.translation == "off", "translate says translation is off")
local offmap = mmu().map(0xC4000000, 0xC4100000)
assert(#offmap == 1 and offmap[1].translation == "off", "map says translation is off")
for _, a in ipairs({0xC403FD60, 0xFFF00100, 0xFFF00FFE}) do
    assert(mmu().peek(a, 4) == machine.memory.peek.l(a), F"peek ${a:08x} with translation off reads the physical address")
    assert(gs.mem(a) == machine.memory.peek.l(a), F"gs.mem ${a:08x} with translation off reads the physical address")
end
machine.scheduler.run(60000000)
assert(mmu().translate(machine.cpu.pc).translation == nil, "no translation flag once the ROM turns translation on")
-- Translation on, the same address has no page: the error names it and why.
local pok, perr = pcall(function() return mmu().peek(0xC403FD60, 4) end)
assert(not pok and string.find(tostring(perr), "$C403FD60 (no page-table entry, MSR[DR]=1)", 1, true),
    F"an unmapped peek names the address and the reason: ${tostring(perr)}")
check_walk(machine.cpu.pc)
check_walk(0x00000000)
check_walk(0x68000000)
assert(mmu().walk(machine.cpu.pc).steps[1].step == "segment", "the 601 consults the segment register first")
assert(not gs.ok(function() return gs.mem(0xC403FD60) end), "gs.mem of an unmapped address is an error (#506)")
check_map(machine.cpu.pc)

-- PowerPC 604: the BATs first, then the segment and the hashed page table.
machine.boot{model = "pm8500", rom = "../../data/roms/pm7500-pm8500-pm9500-96cd923d.rom"}
machine.scheduler.run(60000000)
check_walk(machine.cpu.pc)
check_walk(0x00000000)
local w604 = mmu().walk(machine.cpu.pc)
assert(w604.steps[1].step == "bat", "the 604 consults the BATs first")
assert(w604.via == "page" and w604.steps[#w604.steps].step == "pteg", "the PC is in the page table")
check_map(machine.cpu.pc)
check_descriptor("pte")
-- A page-table entry names the address it maps, and that address translates
-- back to the entry's page.
local leaf = w604.steps[#w604.steps]
local pte = mmu().descriptor(leaf.addr + leaf.slot * 8, 1)[1]
assert(pte.ea == (machine.cpu.pc & 0xfffff000), "the entry's ea is the PC's page")
assert(mmu().translate(pte.ea).phys == pte.phys, "and translates to its page")
-- With translation on, the template helpers and memory.peek with space
-- "logical" read what the CPU sees, as mmu.peek does; a plain memory.peek
-- stays physical (#506).  Take a mapped byte whose logical and physical
-- reads differ.
local diff
for _, r in ipairs(mmu().map{limit = 256}) do
    if r.phys ~= r.start then
        for a = r.start, r.start + math.min(r.size, 0x4000) - 4, 0x40 do
            if mmu().peek(a, 4) ~= machine.memory.peek.l(a) then
                diff = a
                break
            end
        end
    end
    if diff then break end
end
assert(diff, "a mapped address whose logical bytes differ from the physical ones")
local lg = mmu().peek(diff, 4)
assert(gs.mem(diff) == lg, F"gs.mem ${diff:08x} reads logical: ${gs.mem(diff):08x} != ${lg:08x}")
assert(gs.mem(diff, 2) == lg >> 16 and gs.mem(diff, 1) == lg >> 24, "gs.mem widths 1 and 2 read logical")
assert(machine.memory.peek.l(diff, "logical") == lg, "memory.peek.l logical")
assert(machine.memory.peek.l(diff) == machine.memory.peek.l(diff, "physical"), "a plain memory.peek is physical")
assert(machine.memory.peek.l(diff) == mmu().peek(diff, 4, "physical"), "and reads mmu.peek's physical")
local cs = gs.cstr(diff, 4)
assert(cs == machine.memory.peek.bytes(diff, #cs, "logical"), "gs.cstr reads logical")
assert(gs.pstr(diff) == machine.memory.peek.bytes(diff + 1, lg >> 24, "logical"), "gs.pstr reads logical")

-- Lisa: one step, the segment descriptor.
machine.boot{model = "lisa", rom = "../../data/roms/lisa2-revh-098917b2.rom"}
machine.scheduler.run(3000000)
check_walk(machine.cpu.pc)
local wl = mmu().walk(machine.cpu.pc)
assert(#wl.steps == 1 and wl.steps[1].step == "segment", "one segment step")
assert(wl.space == "rom", "the boot ROM's space")
local seg = mmu().descriptor(wl.steps[1].index, 1, 0)[1]
assert(seg.slr == wl.steps[1].slr and seg.sor == wl.steps[1].sor, "descriptor() reads the walk's SOR/SLR")
check_map(machine.cpu.pc)

-- No MMU, no node.
machine.boot{model = "plus", rom = "../../data/roms/plus-v3-4d1f8172.rom"}
assert(not gs.ok(function() return mmu().walk(0) end), "a Plus has no MMU")

echo("mmu-inspect-ok")
quit()
