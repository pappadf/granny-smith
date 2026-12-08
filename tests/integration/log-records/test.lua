-- Record classes and logpoints (check.py judges the files).

-- The logpoint gate passes every logpoint by default: nothing raised it
local function gate_of(cls)
    for _, g in ipairs(log.levels{all = true}.gates) do
        for _, c in ipairs(g.classes) do
            if c == cls then return g end
        end
    end
end
assert(gate_of("logpoint").level == 99 and gate_of("logpoint").from == "default", "the logpoint gate's default")

-- SCSI with its data phases, from power-on (the ROM's ID scan included)
local summary = log.set{class = "scsi_bus", level = 4, stdout = false, file = F"${vars.WORK_DIR}/scsi.jsonl", format = "jsonl"}
assert(gs.contains(summary, "scsi_bus role=scsi_bus level=4 (class)"), "log.set returns its summary: " .. tostring(summary))
-- Only the logpoints' sink: the level stays the default
log.set{class = "logpoint", stdout = false, file = F"${vars.WORK_DIR}/lp.jsonl", format = "jsonl"}
assert(gate_of("logpoint").level == 99, "a sink setting leaves the logpoint level alone")

-- From the terminal: a {k="template", ...} map, values kept raw and filled
-- in at each hit (spaces inside the ${} included)
shell.run('machine.debug.logpoints.add addr=0x16A mode=write width=l name=ticks level=3 fields={val="${$value:08x}", sum="${1 + 2}", word=w}')
-- The call form, for comparison
machine.debug.logpoints.add{addr = 0x16A, mode = "write", width = "l", name = "ticks_call", level = 7,
                            fields = {val = "${$value:08x}"}}
-- A bad map is an error
assert(not gs.ok(function() return shell.run('machine.debug.logpoints.add addr=0x16A fields={=1}') end), "a bad map literal")
-- A template that does not compile is refused at add, saying why; one that
-- fails only when it runs (a nil index) is kept, its field reading "error: ..."
local function refusal(args)
    local ok, err = pcall(machine.debug.logpoints.add, args)
    assert(not ok, "a broken template was accepted")
    return tostring(err)
end
local n_before = #machine.debug.logpoints.entries
assert(not gs.ok(function() return shell.run('machine.debug.logpoints.add addr=0x16A mode=write width=l fields={a="${1 +}"}') end),
       "a field that does not compile, from the terminal")
local why = refusal{addr = 0x16A, mode = "write", width = "l", fields = {a = "${1 +}"}}
assert(gs.contains(why, "field 'a' does not compile"), "the refusal names the field: " .. why)
why = refusal{addr = 0x16A, mode = "write", width = "l", message = "x=${(}"}
assert(gs.contains(why, "message= does not compile"), "the refusal names the message: " .. why)
assert(not gs.contains(why, "gs_lua_lib"), "the refusal is the template's error, not where it was raised: " .. why)
assert(#machine.debug.logpoints.entries == n_before, "a refused logpoint was added")
shell.run('machine.debug.logpoints.add addr=0x16A mode=write width=l name=nilidx fields={a="${nosuch.thing}"}')

machine.scheduler.run(60000000)

-- Host input: a button where the pointer is, a move where it goes and by how
-- much, a key by its name and direction
log.set{class = "host_mouse", level = 3, stdout = false, file = F"${vars.WORK_DIR}/input.jsonl", format = "jsonl"}
log.set{class = "host_keyboard", level = 2, stdout = false, file = F"${vars.WORK_DIR}/input.jsonl", format = "jsonl"}
machine.input.mouse.move(100, 80, "global")
machine.scheduler.run(2000000)
machine.input.mouse.move(5, -3, "relative")
machine.input.mouse.click(true)
machine.input.mouse.click(false)
machine.input.keyboard.press("a")
machine.input.keyboard.press("return")
machine.scheduler.run(2000000)
log.set{class = "host_mouse", file = "off"}
log.set{class = "host_keyboard", file = "off"}

-- log.set class=logpoint level=N still lowers it
log.set{class = "logpoint", level = 2}
assert(gate_of("logpoint").level == 2 and gate_of("logpoint").from == "class", "logpoint level lowered")
log.set{class = "logpoint", level = "inherit"}
assert(gate_of("logpoint").level == 99, "inherit restores the logpoint default")

log.set{class = "scsi_bus", file = "off"}
log.set{class = "logpoint", file = "off"}

-- Indexed paths, as records name their sources: a SCSI bay logs through its
-- bus, so the bus's class is what a path to the bay sets and filters
local function pcall_msg(f, ...)
    local ok, err = pcall(f, ...)
    return ok, tostring(err)
end
local ok, why = pcall_msg(log.filter, "machine.scsi.bus.device[0]")
assert(ok, "log.filter of a bay: " .. why)
assert(gate_of("scsi_bus").filtered, "a bay's filter limits its bus's class")
log.filter()
ok, why = pcall_msg(log.set, {path = "machine.scsi.bus.device[0]", level = 2})
assert(ok and gs.contains(why, "scsi_bus role=scsi_bus level=2"), "log.set path= of a bay: " .. why)
local lp = machine.debug.logpoints.add{addr = 0x16A, mode = "write", width = "l", name = "pathcheck"}
ok, why = pcall_msg(log.filter, tostring(lp))
assert(ok, "log.filter of a logpoint entry " .. tostring(lp) .. ": " .. why)
log.filter()
lp.remove()

-- A log.set that fails changes nothing
local before = gate_of("scsi_bus")
ok, why = pcall_msg(log.set, {class = "scsi_bus", level = 5, stdout = true, file = F"${vars.WORK_DIR}/no/such/dir/x.jsonl",
                    format = "text", ts = true})
assert(not ok and gs.contains(why, "cannot set log file"), "a bad file is refused: " .. why)
local after = gate_of("scsi_bus")
assert(after.level == before.level and after.stdout == before.stdout and after.format == before.format and
       after.ts == before.ts, "the refused log.set applied part of itself")
log.set{class = "scsi_bus", level = "inherit"}

-- log.events lists a shared gate's events under each of its classes, and
-- the SCSI data event draws no host time as a duration
local listed = {}
for _, e in ipairs(log.events) do
    listed[e.class .. "." .. e.name] = e
end
for _, c in ipairs({"ppc601", "ppc604", "ppc750"}) do
    assert(listed[c .. ".exception"], "log.events has no " .. c .. ".exception")
end
assert(listed["scsi_bus.data"] and listed["scsi_bus.data"].duration == nil, "scsi data has a duration")
assert(listed["m68000.exception"] and listed["m68000.fault"], "the 68K exception and fault events")

-- The 68000's exceptions: named, with no fault fields unless a bus error
log.set{class = "m68000", level = 3, stdout = false, file = F"${vars.WORK_DIR}/cpu.jsonl", format = "jsonl"}
machine.scheduler.run(2000000)
log.set{class = "m68000", level = "inherit", file = "off"}

-- A state logpoint whose value is its message
ok, why = pcall_msg(shell.run, 'machine.debug.logpoints.add addr=0x0910 mode=write width=l name=task kind=state ' ..
                    'field=message message="${gs.fourcc($value)}"')
assert(ok, "kind=state field=message: " .. why)
machine.debug.logpoints.clear()
print("log-records: done")
quit()
