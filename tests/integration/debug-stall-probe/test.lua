-- A breakpoint condition and a PC logpoint run once per execution of their
-- instruction, even when the access just before it stalls the CPU for more
-- than the debugger's one-instruction sprint (#476).  The condition records
-- machine.cpu.instr_count and returns false: one entry per execution, each
-- with its own count, and the PC logpoint on the same address counts the
-- same number of hits.

-- Watch `pc` with a recording condition and a PC logpoint, run `n`
-- instructions, and check every call saw a new instruction count.
local function probe_once(label, pc, n)
    local calls = {}
    _G.stall_calls = calls
    local bp = machine.debug.breakpoints.add(pc, "(function() table.insert(stall_calls, machine.cpu.instr_count) return false end)()")
    local lp = machine.debug.logpoints.add{addr = pc, message = "probe"}
    machine.scheduler.run(n)
    assert(#calls > 0, F"${label}: the instruction at ${pc:08x} ran")
    local seen = {}
    for _, ic in ipairs(calls) do
        assert(not seen[ic], F"${label}: the condition ran twice at instr_count ${ic} (${#calls} calls)")
        seen[ic] = true
    end
    assert(lp.hit_count == #calls, F"${label}: the PC logpoint hit ${lp.hit_count} times for ${#calls} executions")
    echo(F"${label}: ${#calls} executions, one probe each")
    bp.remove()
    lp.remove()
end

-- 68K: the SE/30 ROM's start-up touches VIA1 from its first instructions;
-- each E-synchronized access stalls for several slots.  The instruction at
-- $40802A3A follows one of them.
probe_once("se30", 0x40802A3A, 200000)

-- PowerPC: the PDM ROM's HWInit times a loop of loads while the DRAM timing
-- field is zero, and every one pays the board's wait-state penalty; the
-- instruction at $40303804 follows such a load.  (The breakpoint is set from
-- reset: single-stepping turns off branch folding, which moves the loop.)
machine.boot{model = "pm7100", ram = 24576, rom = F"${vars.TEST_DATA}/roms/pm6100-pm7100-pm8100-9feb69b3.rom"}
probe_once("pm7100", 0x40303804, 11100000)

echo("debug-stall-probe-ok")
quit()
