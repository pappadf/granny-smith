-- The terminal's two forms, driven through shell.run (the line entry the
-- terminal and the daemon use).  A command line is a tree path, a command
-- word or $alias followed by argument-mode words or `= value`; anything
-- else is Lua.  Output goes to this script's output, which the checks below
-- do not read: each check asserts on the tree instead.

machine.scheduler.run(50000)

-- === Command lines ==============================================================

-- A bare path reads; an assignment writes; the right-hand side is an
-- expression, or a bare word naming nothing (an enum label).
shell.run("machine.cpu.d0 = 0x1000 + 0x234")
assert(machine.cpu.d0 == 0x1234, "assignment evaluates its expression")
shell.run("machine.cpu.d1 = (2 * 8)")
assert(machine.cpu.d1 == 16, "a parenthesised right-hand side")
shell.run("machine.scheduler.mode = turbo")
assert(machine.scheduler.mode == "turbo", "a bare word is an enum label")
shell.run("machine.cpu.d0")
shell.run("machine.cpu.d4 = 0x44  # a trailing comment")
assert(machine.cpu.d4 == 0x44, "a command line's # comment is dropped")
shell.run('files.mkdir "' .. vars.WORK_DIR .. '/has # hash" -- and a Lua-style one')
assert(files.path_exists(vars.WORK_DIR .. "/has # hash"), "a # inside quotes is text")

-- $alias heads and arguments, (expr), "${...}" templates, named arguments.
shell.run("$d2 = 7")
assert(machine.cpu.d2 == 7, "an alias is a place")
shell.run("machine.debug.breakpoints.add ($pc + 0x10)")
assert(#machine.debug.breakpoints.entries == 1, "a (expr) argument")
assert(machine.debug.breakpoints.entries[0].addr == machine.cpu.pc + 0x10, "the computed address")
shell.run("machine.debug.breakpoints.add $pc space=physical")
assert(machine.debug.breakpoints.entries[1].addr == machine.cpu.pc, "a $alias argument")
assert(machine.debug.breakpoints.entries[1].space == "physical", "a named enum argument")
machine.debug.breakpoints.clear()
x = 21
shell.run('files.mkdir "' .. vars.WORK_DIR .. '/n${x * 2}"')
assert(files.path_exists(vars.WORK_DIR .. "/n42"), "a \"...\" argument fills ${...} from the globals")
shell.run("files.mkdir '" .. vars.WORK_DIR .. "/raw${x}'")
assert(files.path_exists(vars.WORK_DIR .. "/raw${x}"), "a '...' argument is raw")
shell.run("files.mkdir " .. vars.WORK_DIR .. "/bare_word")
assert(files.path_exists(vars.WORK_DIR .. "/bare_word"), "a bare word is a string")

-- A template slot keeps its "..." text raw: the logpoint expands it later.
shell.run('machine.debug.logpoints.add addr=0x16A message="t=${value:x} $pc"')
assert(machine.debug.logpoints.entries[0].message == "t=${value:x} $pc", "a template argument is not expanded")
machine.debug.logpoints.clear()

-- Command words run their method.
shell.run("run 1000")
shell.run("stop")

-- Errors: an unknown path, a method's own refusal, a bad argument.
assert(not gs.ok(function() shell.run("nosuch.member.anywhere") end), "an unknown path fails")
assert(not gs.ok(function() shell.run("ghostword") end), "an unknown word fails")
assert(not gs.ok(function() shell.run("machine.cpu.pc 5") end), "an attribute takes no arguments")
assert(not gs.ok(function() shell.run("machine.debug.breakpoints.add space=physical 0x10") end),
    "a positional argument after a named one fails")

-- Register widths are unsigned (E3-03): the whole range is writable, and a
-- value too wide is refused rather than truncated.
local sr0 = machine.cpu.sr
shell.run("machine.cpu.sr = 0xa71f")
assert(machine.cpu.sr == 0xa71f, "sr takes a value with the trace bit set")
machine.cpu.sr = sr0
shell.run("machine.cpu.ccr = 0x1f")
assert(machine.cpu.ccr == 0x1f, "ccr takes all five flags")
assert(gs.ok(function() machine.cpu.ccr = 0xff end), "ccr = 0xff fits one byte")
assert(not gs.ok(function() machine.cpu.sr = 0x10000 end), "a value wider than sr is refused")
assert(not gs.ok(function() machine.cpu.ccr = 0x100 end), "a value wider than ccr is refused")
machine.cpu.d0 = 0xffffffff
assert(machine.cpu.d0 == 0xffffffff, "d0 takes the full 32 bits")
machine.cpu.d0 = -1
assert(machine.cpu.d0 == 0xffffffff, "a negative value is its two's complement")
assert(not gs.ok(function() machine.cpu.d0 = 0x123456789 end), "a value wider than d0 is refused")
assert(machine.cpu.d0 == 0xffffffff, "and d0 is unchanged")
assert(not gs.ok(function() machine.cpu.pc = 0x100000000 end), "a value wider than pc is refused")
assert(not gs.ok(function() machine.cpu.c = 2 end), "a flag is 0 or 1")
machine.cpu.c = 1
assert(machine.cpu.c == 1, "a flag takes 1")
machine.cpu.sr = sr0

-- === Lua lines ==================================================================

shell.run("y = 6 * 7")
assert(y == 42, "a statement runs")
shell.run("machine.cpu.d3 = machine.cpu.d2 * 3")
assert(machine.cpu.d3 == 21, "an assignment whose value reads the tree")
shell.run("machine.memory.poke.b(0x1000, 0x5A)")
assert(machine.memory.peek.b(0x1000) == 0x5A, "a method followed by ( is a Lua call")
shell.run("z = $d2 + 1")
assert(z == 8, "$alias in a Lua line reads the alias")
shell.run("for i = 1, 3 do w = (w or 0) + i end")
assert(w == 6, "a block on one line")
assert(not gs.ok(function() shell.run("y = = 1") end), "a syntax error fails")
assert(not gs.ok(function() shell.run("error('boom')") end), "a raised error fails")

-- quit is a call when typed alone (not exercised: it would end the test);
-- a global function typed alone is called.
function bump() bumped = (bumped or 0) + 1 end
shell.run("bump")
assert(bumped == 1, "a bare global function is called")

-- === Continuation ===============================================================

assert(shell.needs_continuation("for i = 1, 3 do"), "an open block continues")
assert(shell.needs_continuation("function f()\n  return 1"), "an open function continues")
assert(shell.needs_continuation("s = [[long"), "an open long string continues")
assert(not shell.needs_continuation("for i = 1, 3 do end"), "a closed block does not")
assert(not shell.needs_continuation("files.ls /tmp"), "a command line never continues")
assert(not shell.needs_continuation("y = = 1"), "a syntax error is not a continuation")

-- === Blocks (a paste) ============================================================

-- Several command lines run in turn, as typed (E3-01); the terminal's own
-- "Copy as commands" output is such a block.
shell.run("machine.cpu.d5 = 5\nmachine.cpu.d6 = 6\n\nmachine.cpu.d7 = machine.cpu.d5 + machine.cpu.d6")
assert(machine.cpu.d5 == 5 and machine.cpu.d6 == 6 and machine.cpu.d7 == 11, "a block of command lines runs line by line")
-- Command lines and a multi-line Lua construct mixed.
shell.run("machine.cpu.d5 = 0\nfor i = 1, 4 do\n  q = (q or 0) + i\nend\nmachine.cpu.d6 = q")
assert(machine.cpu.d5 == 0 and machine.cpu.d6 == 10, "a multi-line Lua block inside a block of command lines")
-- An all-Lua block runs as one chunk: its locals carry from line to line.
shell.run("local a = 20\nlocal b = a + 1\nblk = b * 2")
assert(blk == 42, "an all-Lua block is one chunk")
-- The first statement that fails stops the block.
machine.cpu.d5 = 1
assert(not gs.ok(function() shell.run("machine.cpu.d5 = 2\nnosuch.member.anywhere\nmachine.cpu.d5 = 3") end),
    "a failing statement fails the block")
assert(machine.cpu.d5 == 2, "the statements after the failing one do not run")
assert(shell.needs_continuation("machine.cpu.d0\nfor i = 1, 3 do"), "a block whose last statement is open continues")
assert(not shell.needs_continuation("machine.cpu.d0\nobjects machine"), "a block of command lines is whole")

-- A root method the library also has as a global takes argument words when
-- the line is no Lua (E3-02); a Lua call still is one.
assert(gs.classify("echo hello world") == "command", "echo with words is a command line")
assert(gs.classify('echo "a b" c') == "command", "echo with a quoted word and a bare one")
assert(not shell.needs_continuation('echo "a b" c'), "echo with words does not continue")
assert(gs.classify('echo("x")') == "lua" and gs.classify('echo "x"') == "lua", "echo as a Lua call")
assert(gs.ok(function() shell.run("echo hello world") end), "echo hello world runs")

-- === Completion =================================================================

local function cands(line) return gs.str(shell.complete(line, #line).candidates) end
assert(cands("if x then machine.cp") == "[machine.cpu.]", "a tree path inside a Lua line completes")
assert(cands("print(machine.floppy.drive[0].ins") == "[machine.floppy.drive[0].insert]", "an indexed path inside a call")
assert(cands('print("machine.cp') == "[]", "nothing inside a string")
assert(cands("files.ls /tmp -- note") == "[]", "nothing inside a command line's comment")

-- === Files: require and dofile resolve against the running file ===================

local probe = require("lib.probe")
assert(probe.double(21) == 42, "require finds lib/probe.lua beside this file")
assert(probe.loaded_from == "lib/probe.lua", "the module's table")
assert(require("lib.probe") == probe, "require loads a module once")

-- === Templates ===================================================================

assert(shell.expand("pc=${machine.cpu.pc}") == "pc=" .. gs.fmt("machine.cpu.pc"), "a tree path keeps its text")
assert(shell.expand("${y + 1}") == "43", "an expression")
assert(shell.expand("${y:04x}") == "002a", "a format spec")
assert(shell.expand("$pc") == gs.fmt("machine.cpu.pc"), "an alias")

print("shell-terminal-ok")
quit()
