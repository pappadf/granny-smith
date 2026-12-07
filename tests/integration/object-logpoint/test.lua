-- Integration: logpoint messages use ${...} interpolation.
--
-- The VBL handler bumps Ticks ($00016A.l) once per VBL — set a write
-- logpoint there with a message that exercises:
--   ${machine.cpu.pc}              — register read at fire time (object path)
--   ${$value:08x}          — per-fire bound name, format spec
--   ${$addr:08x}           — per-fire bound name
--   ${$size}               — default formatter
-- `message=` is a template slot (OBJ_ARG_TEMPLATE; docs/internals/core/lua/lua.md, "Conditions and templates"):
-- the string body is stored raw and evaluated per fire with $value/$addr/$size
-- bound.
-- After running long enough for at least one VBL, the harness
-- captures the formatted line and the run continues to `quit`.

log.set{class = "memory", level = 5}
log.set{class = "logpoint", level = 5}

machine.debug.logpoints.add{addr = 0x16A, width = "l", mode = "write", level = 5, message = "Ticks bumped pc=${machine.cpu.pc} addr=${$addr:08x} val=${$value:08x} size=${$size}"}

-- Bad input is an error, never an entry: an unknown kind, a value field
-- that is not one of the logpoint's fields, and an inverted range.
assert(not gs.ok(function() return machine.debug.logpoints.add{addr = 0x400, kind = "nosuchkind"} end), "an unknown kind was accepted")
assert(not gs.ok(function() return machine.debug.logpoints.add{addr = 0x400, kind = "counter", field = "nosuchfield"} end), "an unknown value field was accepted")
assert(not gs.ok(function() return machine.debug.logpoints.add{addr = 0x400, ["end"] = 0x3FF} end), "end below addr was accepted")

-- Call form keeps a whole "..." message as its template, as argument mode
-- does: it is filled in at each fire, not once now (it used to be
-- interpolated here, so every hit printed the same stale values).
local lpc = machine.debug.logpoints.add{addr = 0x16A, width = "l", mode = "write", level = 5, message = "call form val=${$value:08x}"}
assert(lpc.message == 'call form val=${$value:08x}', "the call-form message was interpolated at add time")
-- A message built by an expression is an expression: evaluated now.
local lpe = machine.debug.logpoints.add{addr = 0x16A, width = "l", mode = "write", level = 5, message = "built " .. F"${1 + 1}"}
assert(lpe.message == "built 2", "an expression message was not evaluated")

machine.scheduler.run(5000000)

-- The template helpers read guest structures: a Pascal string, a C string,
-- a four-character code, a word
for i, b in ipairs({3, 0x41, 0x42, 0x43, 0}) do
    machine.memory.poke.b(0x1000 + i - 1, b)
end
assert(gs.fourcc(0x54455854) == "TEXT", "gs.fourcc")
assert(gs.fourcc(0x41000142) == "A..B", "gs.fourcc keeps four characters")
assert(gs.pstr(0x1000) == "ABC", "gs.pstr")
assert(gs.pstr(0x1000, 2) == "AB", "gs.pstr with a cap")
assert(gs.cstr(0x1001) == "ABC", "gs.cstr")
assert(gs.mem(0x1000, 4) == 0x03414243 and gs.mem(0x1001, 2) == 0x4142 and gs.mem(0x1000, 1) == 3, "gs.mem")

echo(F"${#machine.debug.logpoints.entries} logpoints")
quit()
