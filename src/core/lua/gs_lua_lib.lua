-- SPDX-License-Identifier: MIT
-- Copyright (c) pappadf
-- gs_lua_lib.lua -- the script standard library's Lua half, run once when
-- the state is made (gs_lua.c).  The C half made `gs` (bytes, node, fmt,
-- path, is_node, none, quit_signal, interrupt_signal), `echo`, `print`,
-- `quit` and `vars`.  docs/internals/core/lua/lua.md documents all of it.

local gs = gs
local debug = luadebug -- Lua's debug library; `debug` itself is the tree's debugger
local QUIT, INTERRUPT = gs.quit_signal, gs.interrupt_signal

-- A quit or an interrupt must unwind the whole script: re-raise them past
-- any gs.try / gs.ok.
local function passthrough(e)
  if e == QUIT or e == INTERRUPT then error(e, 0) end
end

-- gs.try(fn, fallback): fn's result, or `fallback` (called with the error
-- when it is a function) if fn raised.
function gs.try(fn, fallback)
  local ok, r = pcall(fn)
  if ok then return r end
  passthrough(r)
  if type(fallback) == "function" then return fallback(r) end
  return fallback
end

-- gs.ok(fn): true when fn ran without raising.
function gs.ok(fn)
  local ok, e = pcall(fn)
  if not ok then passthrough(e) end
  return ok
end

-- gs.truthy(fn): fn()'s result read as the old language read a value in
-- a condition: false when fn raised, and false for nil, false, 0, "" and an
-- empty table (what `!call(...)` tested).
function gs.truthy(fn)
  local ok, r = pcall(fn)
  if not ok then passthrough(r); return false end
  if r == nil or r == false or r == 0 or r == "" or r == gs.none then return false end
  if type(r) == "table" and next(r) == nil then return false end
  return true
end

-- gs.hex(v [, width]): zero-padded lowercase hex, no prefix.
function gs.hex(v, width)
  return string.format("%0" .. (width or 8) .. "x", v)
end

-- gs.errtext(e): an error's text, whatever raised it.
function gs.errtext(e)
  return tostring(e)
end

-- --- Templates: "a ${expr} b ${expr:08x}" -----------------------------------
--
-- A template is compiled once into a function of an environment: literal
-- runs are kept, `${expr}` becomes tostring(expr) and `${expr:spec}` a
-- string.format with the spec (printf letters; a leading % is optional).
-- The spec is the rightmost `:` at the top level of the body, when what
-- follows it is a spec.

-- The compiled-code caches below map source text to a function.  Text built
-- at run time (a template per loop iteration) would grow them for the life
-- of the process, so each is a bounded cache: at CACHE_MAX entries it starts
-- over (a recompile costs about 20 us).
local CACHE_MAX = 1024
local function new_cache() return { n = 0, t = {} } end
local function cache_put(c, k, v)
  if c.n >= CACHE_MAX then c.t, c.n = {}, 0 end
  c.t[k] = v
  c.n = c.n + 1
end

local compiled = new_cache()

-- The index just past the `}` closing a `${` whose body starts at `j`, and
-- the depth left open (0 when closed).  Braces inside a "..." or '...'
-- string literal (with \ escapes) do not count: `${ "}" }` is one splice.
local function close_brace(s, j)
  local depth, quote = 1, nil
  while j <= #s and depth > 0 do
    local c = s:sub(j, j)
    if quote then
      if c == "\\" then j = j + 1
      elseif c == quote then quote = nil end
    elseif c == '"' or c == "'" then quote = c
    elseif c == "{" then depth = depth + 1
    elseif c == "}" then depth = depth - 1 end
    j = j + 1
  end
  return j, depth
end

-- Split one `${...}` body into its expression and its format spec.
local function split_spec(body)
  local depth, quote, last = 0, nil, nil
  local i = 1
  while i <= #body do
    local c = body:sub(i, i)
    if quote then
      if c == "\\" then i = i + 1
      elseif c == quote then quote = nil end
    elseif c == '"' or c == "'" then quote = c
    elseif c == "(" or c == "[" or c == "{" then depth = depth + 1
    elseif c == ")" or c == "]" or c == "}" then depth = depth - 1
    elseif c == ":" and depth == 0 then last = i end
    i = i + 1
  end
  if not last then return body, nil end
  local spec = body:sub(last + 1)
  if not spec:match("^%%?[-+ 0#]*%d*%.?%d*[dixXsfeEgGoc]$") then return body, nil end
  if spec:sub(1, 1) ~= "%" then spec = "%" .. spec end
  return body:sub(1, last - 1), spec
end

-- Compile a template into `function(_ENV) ... end`.
local function compile(s)
  local parts = {}
  local pos = 1
  while true do
    local a, b = s:find("${", pos, true)
    if not a then
      parts[#parts + 1] = string.format("%q", s:sub(pos))
      break
    end
    parts[#parts + 1] = string.format("%q", s:sub(pos, a - 1))
    -- the matching close brace
    local j, depth = close_brace(s, b + 1)
    if depth ~= 0 then error("template: unclosed ${ in " .. s, 3) end
    local expr, spec = split_spec(s:sub(b + 1, j - 2))
    if spec then
      parts[#parts + 1] = string.format("string.format(%q, (%s))", spec, expr)
    else
      parts[#parts + 1] = string.format("gs.str(%s)", expr)
    end
    pos = j
  end
  local src = "return function(_ENV) return " .. table.concat(parts, " .. ") .. " end"
  local chunk, err = load(src, "=template", "t")
  if not chunk then error("template: " .. tostring(err) .. " in " .. s, 3) end
  return chunk()
end

-- gs.template(s): the compiled template, a function of an environment table.
function gs.template(s)
  local f = compiled.t[s]
  if not f then
    f = compile(s)
    cache_put(compiled, s, f)
  end
  return f
end

-- The environment a template evaluates in: the caller's locals and upvalues,
-- then the globals (and through them the tree).
local function caller_env(level)
  local env = {}
  local info = debug.getinfo(level, "f")
  if info and info.func then
    local i = 1
    while true do
      local name, value = debug.getupvalue(info.func, i)
      if not name then break end
      if name ~= "_ENV" then env[name] = value end
      i = i + 1
    end
  end
  local i = 1
  while true do
    local name, value = debug.getlocal(level, i)
    if not name then break end
    if name:sub(1, 1) ~= "(" then env[name] = value end
    i = i + 1
  end
  return setmetatable(env, { __index = _G })
end

-- F"text ${expr:spec}": the template filled from the caller's scope.
function F(s)
  return gs.template(s)(caller_env(3))
end

-- gs.str(v): a value as the old `${…}` spliced it.  A list is `[a, b]`
-- with its items as plain text; a map is its compact JSON (strings quoted,
-- nested lists JSON too); nil is the empty string.  pairs keeps a tree map's order.
local function is_sequence(t)
  local n = #t
  for k in next, t do
    if type(k) ~= "number" or k < 1 or k > n or k % 1 ~= 0 then return false end
  end
  return true
end

local MAPMT = luadebug.getregistry()["gs.map"] -- a tree map, or one gs.map tagged

local str
local function json(v)
  local tv = type(v)
  if v == nil or v == gs.none then return "null" end
  if tv == "string" then return string.format("%q", v):gsub("\\\n", "\\n") end
  if tv == "table" then
    if getmetatable(v) ~= MAPMT and is_sequence(v) then
      local parts = {}
      for i = 1, #v do parts[i] = json(v[i]) end
      return "[" .. table.concat(parts, ",") .. "]"
    end
    local parts = {}
    for k, x in pairs(v) do parts[#parts + 1] = string.format("%q", tostring(k)) .. ":" .. json(x) end
    return "{" .. table.concat(parts, ",") .. "}"
  end
  return tostring(v)
end

function str(v)
  if v == nil or v == gs.none then return "" end
  if type(v) ~= "table" then return tostring(v) end
  if getmetatable(v) ~= MAPMT and is_sequence(v) then
    local parts = {}
    for i = 1, #v do parts[i] = str(v[i]) end
    return "[" .. table.concat(parts, ", ") .. "]"
  end
  return json(v)
end
gs.str = str

-- echo(map) and tostring(map) read as the JSON text too.
MAPMT.__tostring = str

-- gs.contains(haystack, needle): a plain substring test over two strings,
-- or, over a list haystack (files.identify(p).fits), whether one of its
-- items is `needle`.
function gs.contains(haystack, needle)
  if type(haystack) == "table" then
    for _, v in ipairs(haystack) do
      if v == needle then return true end
    end
    return false
  end
  return string.find(haystack, needle, 1, true) ~= nil
end

-- --- Guest structures: helpers for logpoint templates ------------------------
--
-- What a guest structure holds, read in one call from a template:
-- `${gs.fourcc(value)}`, `${gs.pstr(machine.cpu.a0)}`.  Reads are logical,
-- through the CPU's translation (memory.peek with space "logical"), so they
-- see what the running code sees: on a PowerPC machine too, where a plain
-- machine.memory.peek is physical.  An address with no translation
-- is an error naming it.

-- The byte at `addr`
local function peek_b(addr)
  return machine.memory.peek.b(addr, "logical")
end

-- gs.fourcc(v): a 32-bit value as its four-character code ('TEXT'); a
-- byte outside printable ASCII reads as '.'.
function gs.fourcc(v)
  local out = {}
  for shift = 24, 0, -8 do
    local c = (v >> shift) & 0xFF
    out[#out + 1] = (c >= 0x20 and c < 0x7F) and string.char(c) or "."
  end
  return table.concat(out)
end

-- gs.pstr(addr [, max]): the Pascal string at `addr` (a length byte, then
-- the characters), at most `max` (255) of them.
function gs.pstr(addr, max)
  local n = peek_b(addr)
  if max and n > max then n = max end
  local out = {}
  for i = 1, n do
    out[i] = string.char(peek_b(addr + i))
  end
  return table.concat(out)
end

-- gs.cstr(addr [, max]): the NUL-terminated string at `addr`, at most
-- `max` (256) bytes.
function gs.cstr(addr, max)
  local out = {}
  for i = 0, (max or 256) - 1 do
    local c = peek_b(addr + i)
    if c == 0 then break end
    out[#out + 1] = string.char(c)
  end
  return table.concat(out)
end

-- gs.mem(addr [, width]): the big-endian value of `width` bytes (1, 2 or
-- 4; default 4) at `addr`.
function gs.mem(addr, width)
  local w = width or 4
  local peek = machine.memory.peek
  if w == 1 then return peek.b(addr, "logical") end
  if w == 2 then return peek.w(addr, "logical") end
  if w == 4 then return peek.l(addr, "logical") end
  error("gs.mem: width is 1, 2 or 4", 2)
end

-- --- The Lisa's cursor: absolute positioning from the command line ----------
--
-- A Lisa's mouse is relative and its COPS a chip model, so nothing in the
-- hardware knows where the cursor is: that is a fact of the guest's
-- software.  These read it where the running system keeps it and steer it
-- there with relative moves (machine.input.mouse.move dx dy).
--
--   Office System  words at $CC00F0 (x) and $CC00F2 (y), its cursor tracker's,
--                  supervisor context; a report of more than its threshold
--                  (8 counts, |dx| + |dy|) moves 3/2 pixel per count in x and
--                  1 in y, one at or below it 1 in x and 5/8 (rounded) in
--                  y (Lisa OS source, LIBHW MOUSE.TEXT, MouseMovement)
--   MacWorks       the Macintosh low-memory global Mouse ($830 v, $832 h),
--                  in the flat map MacWorks sets up in context 0
--
-- Under any other system (Xenix) there is no probe: gs.lisa.cursor returns
-- nil and a reason, and gs.lisa.mouse_to fails with it.

gs.lisa = {}

-- A word or long of context 0 (the supervisor's), or nil when it is unmapped
local function lisa_peek(addr, size)
  local ok, v = pcall(machine.board.mmu.peek, addr, size, "logical", 0)
  return ok and v or nil
end

-- Whether MacWorks runs: ROMBase ($2AE) points at the Macintosh ROM image it
-- loads above $400000 in RAM, and the line-A vector ($28) leads into it
local function lisa_macworks()
  local rom, line_a = lisa_peek(0x2AE, 4), lisa_peek(0x28, 4)
  if not rom or not line_a then return false end
  rom, line_a = rom & 0xFFFFFF, line_a & 0xFFFFFF
  return rom >= 0x400000 and rom < 0xF00000 and line_a >= rom and line_a - rom < 0x80000
end

-- A signed 16-bit word
local function s16(v)
  return v >= 0x8000 and v - 0x10000 or v
end

-- gs.lisa.cursor(): the guest cursor's x, y and the system that reported it
-- ("los" or "macworks"); nil and the reason when no probe applies.
function gs.lisa.cursor()
  -- A tree path that does not exist is an error, not nil
  local ok, cops = pcall(function() return machine.cops end)
  if not ok or cops == nil then
    return nil, "gs.lisa.cursor: this machine is not a Lisa"
  end
  local x, y, os
  if lisa_macworks() then
    local v, h = lisa_peek(0x830, 2), lisa_peek(0x832, 2)
    if v and h then x, y, os = s16(h), s16(v), "macworks" end
  else
    local cx, cy = lisa_peek(0xCC00F0, 2), lisa_peek(0xCC00F2, 2)
    if cx and cy then x, y, os = s16(cx), s16(cy), "los" end
  end
  -- A plausible screen position, or the globals mean something else here
  if not x or x < -64 or x > 1023 or y < -64 or y > 511 then
    return nil, "gs.lisa.cursor: no cursor probe applies (the Office System or MacWorks is not running)"
  end
  return x, y, os
end

-- Guest cycles between looks at the cursor while it moves: about 4 ms on
-- the Lisa's 5 MHz CPU, one COPS mouse report interval at its shortest
local LISA_STEP_CYCLES = 20000

-- Move the Lisa's mouse by (dx, dy) counts from a cursor at (cx, cy) and run
-- until the cursor has moved and come to rest; returns where it is.
local function lisa_mouse_step(cx, cy, dx, dy)
  machine.input.mouse.move(dx, dy)
  local moved = false
  for _ = 1, 50 do
    machine.scheduler.run(LISA_STEP_CYCLES)
    local nx, ny = gs.lisa.cursor()
    if not nx then error("gs.lisa.mouse_to: the cursor probe stopped applying", 3) end
    if nx ~= cx or ny ~= cy then
      cx, cy, moved = nx, ny, true
    elseif moved then
      return cx, cy
    end
  end
  if not moved then
    error("gs.lisa.mouse_to: the cursor did not move (are mouse reports on, and the target on the screen?)", 3)
  end
  return cx, cy
end

-- gs.lisa.mouse_to(x, y): steer the guest's cursor to screen pixel (x, y),
-- running the machine while it moves; returns where it ended, (x, y).
-- A closed loop: read the cursor, move by the remaining distance, wait for
-- the guest to take it, again.  Far off, a move is the distance in counts (at
-- most 120, so a report carries it whole); within 3 pixels it is a lone
-- count on one axis, which moves the cursor one pixel.  Fails when no probe
-- applies or the guest does not move its cursor (mouse reports off).
function gs.lisa.mouse_to(x, y)
  local cx, cy = gs.lisa.cursor()
  if not cx then error(cy, 2) end
  local function clamp(v) return v > 120 and 120 or (v < -120 and -120 or v) end
  local function sign(v) return v > 0 and 1 or (v < 0 and -1 or 0) end
  -- Whether a lone count moves two pixels in x: a guest whose threshold is
  -- set to 0 scales every report by 3/2, rounded away from zero
  local coarse = false
  for _ = 1, 120 do
    local ex, ey = x - cx, y - cy
    if ex == 0 and ey == 0 then return cx, cy end
    local dx, dy
    if ex >= -3 and ex <= 3 and ey >= -3 and ey <= 3 then
      dx, dy = sign(ex), ex == 0 and sign(ey) or 0
      -- One pixel in steps of two and three: three past it, then two back
      if coarse and (ex == 1 or ex == -1) then dx = 2 * dx end
    else
      -- Counts for the remaining distance at 3/2 pixel a count in x, rounded
      -- toward zero; the loop corrects whatever the rounding leaves
      local q = ex * 2 / 3
      dx = clamp(q >= 0 and math.floor(q) or math.ceil(q))
      dy = clamp(ey)
    end
    local nx, ny = lisa_mouse_step(cx, cy, dx, dy)
    if dy == 0 and (dx == 1 or dx == -1) then coarse = math.abs(nx - cx) == 2 end
    cx, cy = nx, ny
  end
  error(string.format("gs.lisa.mouse_to: did not reach (%d, %d); the cursor is at (%d, %d)", x, y, cx, cy), 2)
end

-- gs.is_none(v): true for nil and for the gs.none a list carries in place
-- of a VK_NONE item.
function gs.is_none(v)
  return v == nil or v == gs.none
end

-- --- The shell spelling: conditions and templates the debugger stores -------
--
-- A breakpoint condition and a logpoint message are text a person typed, in
-- the spelling the terminal shares with the old shell: `$name` names an
-- alias (`$pc`) or a variable, `&&` `||` `!=` `!` are the C operators.  They
-- are translated once into Lua and compiled; docs/internals/core/lua/lua.md.

-- `$name` -> the alias's path, else the bare name (a global).
local function dollar(name)
  return gs._alias(name) or name
end

-- Translate the code parts of `s` (outside string literals) with `fn`.
local function outside_strings(s, fn)
  local out, i, n, start = {}, 1, #s, 1
  while i <= n do
    local c = s:sub(i, i)
    if c == '"' or c == "'" then
      out[#out + 1] = fn(s:sub(start, i - 1))
      local j = i + 1
      while j <= n and s:sub(j, j) ~= c do
        if s:sub(j, j) == "\\" then j = j + 1 end
        j = j + 1
      end
      out[#out + 1] = s:sub(i, j)
      i, start = j + 1, j + 1
    else
      i = i + 1
    end
  end
  out[#out + 1] = fn(s:sub(start))
  return table.concat(out)
end

-- `$name` read when the code runs (an alias may come and go after a
-- condition or a template was compiled): the aliased path's value, else the
-- environment's `name`.
local alias_readers = new_cache()
function gs._dref(env, name)
  local p = gs._alias(name)
  if not p then return env[name] end
  local f = alias_readers.t[p]
  if not f then
    f = assert(load("return " .. p, "=alias", "t"))
    cache_put(alias_readers, p, f)
  end
  return f()
end

-- The text `$name` splices into a template: an alias to an attribute keeps
-- the tree's presentation (hex for an address); a logpoint's `value` and
-- `addr` read as hex.
function gs._dtext(env, name)
  local p = gs._alias(name)
  if p then
    local ok, text = pcall(gs.fmt, p)
    if ok then return text end
    return gs.str(gs._dref(env, name))
  end
  local v = env[name]
  if (name == "value" or name == "addr") and math.type(v) == "integer" then
    return string.format("0x%x", v)
  end
  return gs.str(v)
end

-- The shell's spelling of an expression, as Lua.
local function shell_expr(code)
  return outside_strings(code, function(t)
    t = t:gsub("%$([%a_][%w_]*)", function(name) return 'gs._dref(_ENV, "' .. name .. '")' end)
    t = t:gsub("&&", " and "):gsub("||", " or "):gsub("!=", "~=")
    t = t:gsub("!", " not ")
    return t
  end)
end

local conditions = new_cache()

-- gs.condition(text): a breakpoint condition compiled to a function (nil
-- and the message when it does not compile).
function gs.condition(text)
  local f = conditions.t[text]
  if f then return f end
  local err
  f, err = load("return (" .. shell_expr(text) .. ")", "=condition", "t")
  if not f then return nil, err end
  cache_put(conditions, text, f)
  return f
end

-- The truth of a condition's value: false, nil, 0 and none are false.
function gs.condition_true(v)
  return not (v == nil or v == false or v == 0 or v == gs.none)
end

-- True when `body` is a bare path into the tree (`machine.cpu.pc`,
-- `machine.nubus.slot[9].card.id`): its text then keeps the presentation
-- the tree gives it (hex for an address), as the terminal prints it.
local function tree_path(body)
  if not body:match("^[%a_][%w_]*[%w_%.%[%]]*$") then return false end
  local root = body:match("^[%a_][%w_]*")
  if rawget(_G, root) ~= nil then return false end
  return gs.ok(function() gs.node(root) end) and body:find("[%.%[]") ~= nil
end

local shell_templates = new_cache()

-- gs.shell_template(text): a template in the shell's spelling compiled to
-- a function of an environment.  `$name` is `${name}`; inside `${}` the
-- body is a shell expression; a bare tree path keeps the tree's text; the
-- bindings `value` and `addr` (a logpoint's) read as hex.
function gs.shell_template(text)
  local f = shell_templates.t[text]
  if f then return f end
  -- `$name` outside `${...}` is `${name}`.
  local t, pos, out = text, 1, {}
  while true do
    local a = t:find("%$", pos)
    if not a then out[#out + 1] = t:sub(pos); break end
    out[#out + 1] = t:sub(pos, a - 1)
    if t:sub(a + 1, a + 1) == "{" then
      local j = close_brace(t, a + 2)
      local body = t:sub(a + 2, j - 2)
      local expr, spec = body:match("^(.-):(%%?[-+ 0#]*%d*%.?%d*[dixXsfeEgGoc])$")
      expr = expr or body
      expr = expr:gsub("^%s+", ""):gsub("%s+$", "")
      local name = expr:match("^%$([%a_][%w_]*)$")
      if not spec and name then
        expr = 'gs._dtext(_ENV, "' .. name .. '")'
      elseif not spec and (expr == "value" or expr == "addr") then
        expr = 'gs._dtext(_ENV, "' .. expr .. '")'
      elseif not spec and tree_path(expr) then
        expr = string.format("gs.fmt(%q)", expr)
      else
        expr = shell_expr(expr)
      end
      out[#out + 1] = "${" .. expr .. (spec and (":" .. spec) or "") .. "}"
      pos = j
    else
      local name = t:match("^[%a_][%w_]*", a + 1)
      if name then
        out[#out + 1] = '${gs._dtext(_ENV, "' .. name .. '")}'
        pos = a + 1 + #name
      else
        out[#out + 1] = "$"
        pos = a + 1
      end
    end
  end
  f = gs.template(table.concat(out))
  cache_put(shell_templates, text, f)
  return f
end

-- A template's error without where it was raised: "template:1: attempt
-- to index a nil value" is "attempt to index a nil value"; a compile
-- error's "template: " and its " in <the template as compiled>" go too.
local function template_why(e)
  local m, compiled = gs.errtext(e), false
  repeat
    local before = m
    m = m:gsub("^[^%s:]+:%d+: ", "")
    if m:sub(1, 10) == "template: " then m, compiled = m:sub(11), true end
  until m == before
  local cut = compiled and m:find(" in ", 1, true)
  if cut then m = m:sub(1, cut - 1) end
  return m
end

-- gs.template_check(text): nil when the shell template compiles, else why
-- not (a syntax error; what fails only when it runs cannot be known here).
function gs.template_check(text)
  local ok, e = pcall(gs.shell_template, text)
  if ok then return nil end
  passthrough(e)
  return template_why(e)
end

-- gs.expand(text, bindings): the shell template filled: the bindings, then
-- the globals.  A failure reads as "error: " and its message.
function gs.expand(text, bindings)
  local ok, r = pcall(function()
    return gs.shell_template(text)(setmetatable(bindings or {}, { __index = _G }))
  end)
  if ok then return r end
  passthrough(r)
  return "error: " .. template_why(r)
end

-- --- The terminal: one line, a command or a Lua chunk ------------------------
--
-- A line whose head is a tree path (`machine.cpu.pc`, `files.ls /tmp`), a
-- command word (`ls`, `run`) or `$alias` is a COMMAND LINE: a bare head is
-- read (a method is called), `head = value` assigns, and anything else is
-- the method's arguments in argument mode -- positional words and
-- `name=value`, "..." interpolating `${expr}`, 'raw', (lua expr), $name, and
-- bare words (true, false, none, numbers like 0x10 or -3, else strings).
-- Results print as the tree formats them.  Any other line is Lua: tried as
-- `return <line>` first so an expression prints its value, `$name` reading
-- the alias or global of that name.  A method followed by `(` is a Lua call
-- (`machine.memory.poke.l(a, v)`), and an attribute followed by anything
-- but `=` an expression (`machine.cpu.pc + 4`).

local function trim(s)
  return (s:gsub("^%s+", ""):gsub("%s+$", ""))
end

-- `$name` -> the alias's path or the global's name, outside string literals.
local function dollar_rewrite(s)
  return outside_strings(s, function(t)
    return (t:gsub("%$([%a_][%w_]*)", dollar))
  end)
end

-- The index of the bracket closing the one at `i` (strings skipped).
local function close_bracket(s, i, open, close)
  local depth, j, q = 1, i + 1, nil
  while j <= #s do
    local d = s:sub(j, j)
    if q then
      if d == "\\" then j = j + 1 elseif d == q then q = nil end
    elseif d == '"' or d == "'" then q = d
    elseif d == open then depth = depth + 1
    elseif d == close then
      depth = depth - 1
      if depth == 0 then return j end
    end
    j = j + 1
  end
  return nil
end

local function eval_expr(src)
  local f, err = load("return (" .. shell_expr(src) .. ")", "=stdin", "t")
  if not f then error(err, 0) end
  return f()
end

-- A path continuation at `i`: `.name` and `[...]` segments, the bracket
-- evaluated (`[0]`, `["key"]`, `[$i + 1]`) when `eval`.  Returns the text and
-- the index after it.
local function scan_continuation(s, i, eval)
  local out = {}
  while true do
    local c = s:sub(i, i)
    if c == "." then
      local seg = s:match("^[%a_][%w_]*", i + 1)
      if not seg then return nil end
      out[#out + 1] = "." .. seg
      i = i + 1 + #seg
    elseif c == "[" then
      local j = close_bracket(s, i, "[", "]")
      if not j then return nil end
      local inner = s:sub(i + 1, j - 1)
      if eval and not inner:match("^%s*%d+%s*$") and not inner:match('^%s*"[^"]*"%s*$') then
        local v = eval_expr(inner)
        if math.type(v) == "integer" then inner = tostring(v)
        elseif type(v) == "string" then inner = string.format("%q", v)
        else error("index '" .. inner .. "' is not an integer or a key", 0) end
      end
      out[#out + 1] = "[" .. trim(inner) .. "]"
      i = j + 1
    else
      return table.concat(out), i
    end
  end
end

-- The head of a command line at the start of `line`: the tree path it
-- dispatches to, and the index after it; nil when the line is not one.
local function command_head(line, eval)
  if line:sub(1, 1) == "$" then
    local name = line:match("^%$([%a_][%w_]*)")
    if not name then return nil end
    local cont, i = scan_continuation(line, 2 + #name, eval)
    if not cont then return nil end
    local base = gs._alias(name)
    if not base then
      local g = rawget(_G, name)
      if not gs.is_node(g) then return nil end
      base = tostring(g)
    end
    return base .. cont, i
  end
  local root = line:match("^[%a_][%w_]*")
  if not root then return nil end
  -- A global shadows a command of the same name, except a root method the
  -- library also offers as a global (`echo`) followed by words that are not
  -- Lua (`echo hello world`): that line has no Lua reading, so it is the
  -- method's argument form.
  if rawget(_G, root) ~= nil then
    if gs._kind(root) ~= "method" or not line:sub(#root + 1, #root + 1):match("%s") then return nil end
    local src = dollar_rewrite(line)
    if load("return " .. src, "=stdin", "t") or load(src, "=stdin", "t") then return nil end
  end
  local cont, i = scan_continuation(line, 1 + #root, eval)
  if not cont then return nil end
  local path = root .. cont
  if gs._kind(path) then return path, i end
  if cont == "" then
    local target = gs._command(root)
    if target then return target, i end
  end
  return nil
end

-- One "..." body: escapes decoded, `${}` filled from the globals.
local function expand_dq(body)
  local held = {}
  body = body:gsub("\\(.)", function(c)
    if c == "n" then return "\n" elseif c == "t" then return "\t" elseif c == "r" then return "\r"
    elseif c == "$" then held[#held + 1] = "$"; return "\1" .. #held .. "\2"
    else return c end
  end)
  local text = gs.shell_template(body)(setmetatable({}, { __index = _G }))
  return (text:gsub("\1(%d+)\2", function(k) return held[tonumber(k)] end))
end

-- The end of a "..." string opening at `i` (a `${...}` may hold quotes).
local function close_dq(s, i)
  local j = i + 1
  while j <= #s do
    local c = s:sub(j, j)
    if c == "\\" then j = j + 2
    elseif c == '"' then return j
    elseif c == "$" and s:sub(j + 1, j + 1) == "{" then
      local k = close_bracket(s, j + 1, "{", "}")
      if not k then return nil end
      j = k + 1
    else j = j + 1 end
  end
  return nil
end

local LDQ, RDQ = "\226\128\156", "\226\128\157" -- the curly quotes a paste brings

local arg_value

-- A `{name=value, ...}` map literal whose body is `body`: a table of the
-- values, each read as an argument is (`raw` as for the argument).
local function map_value(body, raw)
  local t, k = {}, 1
  while true do
    k = body:find("[^%s,]", k)
    if not k then break end
    local key = body:match("^([%a_][%w_]*)%s*=", k)
    if not key then error("expected name=value in a {...} map argument", 0) end
    k = body:find("%S", body:find("=", k, true) + 1)
    if not k then error("empty value for '" .. key .. "' in a {...} map argument", 0) end
    local v
    v, k = arg_value(body, k, raw, true)
    t[key] = v
    k = body:find("%S", k)
    if not k then break end
    if body:sub(k, k) ~= "," then error("expected ',' or '}' after '" .. key .. "' in a {...} map argument", 0) end
    k = k + 1
  end
  return t
end

-- One argument at `i`: its value and the index after it.  `raw` keeps a
-- "..." body as typed (a template slot: the subsystem expands it later).
-- `in_map`: inside a {...} map literal, where a bare word also ends at ','.
function arg_value(s, i, raw, in_map)
  local c = s:sub(i, i)
  if c == "{" then
    local j = close_bracket(s, i, "{", "}")
    if not j then error("expected '}' after a {...} map argument", 0) end
    return map_value(s:sub(i + 1, j - 1), raw), j + 1
  end
  if c == '"' then
    local j = close_dq(s, i)
    if not j then error("unterminated string literal", 0) end
    local body = s:sub(i + 1, j - 1)
    return raw and body or expand_dq(body), j + 1
  end
  if s:sub(i, i + 2) == LDQ then
    local j = s:find(RDQ, i + 3, true)
    if not j then error("unterminated curly-quoted string", 0) end
    local body = s:sub(i + 3, j - 1)
    return raw and body or expand_dq(body), j + 3
  end
  if c == "'" then
    local out, j = {}, i + 1
    while j <= #s and s:sub(j, j) ~= "'" do
      if s:sub(j, j + 1) == "\\'" then out[#out + 1] = "'"; j = j + 2
      else out[#out + 1] = s:sub(j, j); j = j + 1 end
    end
    if j > #s then error("unterminated raw string", 0) end
    return table.concat(out), j + 1
  end
  if c == "(" then
    local j = close_bracket(s, i, "(", ")")
    if not j then error("expected ')' after expression argument", 0) end
    return eval_expr(s:sub(i + 1, j - 1)), j + 1
  end
  -- `$` before a name is a binding; before a digit, a hex number (`$1F`)
  if c == "$" and not s:match("^%$%d", i) then
    local name = s:match("^%$([%a_][%w_]*)", i)
    if not name then error("expected a name after '$'", 0) end
    local cont, j = scan_continuation(s, i + 1 + #name, true)
    if not cont then error("bad path after '$" .. name .. "'", 0) end
    return eval_expr(dollar(name) .. cont), j
  end
  -- A bare word: up to whitespace, a backslash escaping the next character.
  local out, j = {}, i
  while j <= #s and not s:sub(j, j):match("%s") and not (in_map and s:sub(j, j) == ",") do
    if s:sub(j, j) == "\\" and j < #s then j = j + 1 end
    out[#out + 1] = s:sub(j, j)
    j = j + 1
  end
  local word = table.concat(out)
  if word == "true" then return true, j end
  if word == "false" then return false, j end
  if word == "none" then return nil, j end
  if word:match("^[-+%d]") or word:match("^%$%d") then
    local n = gs._literal(word)
    if n ~= nil then return n, j end
  end
  return word, j
end

-- Run `path`'s method with the argument-mode text `rest`.  Where each word
-- begins and ends is the one lexer's (gs._args, syntax.h): this only reads
-- each word it is given, and a word it would read past is an error.
local function run_command(path, rest)
  local pos, n, named, any_named = {}, 0, {}, false
  for _, span in ipairs(gs._args(rest)) do
    local word = rest:sub(span[1], span[2])
    local i = 1
    local name = word:match("^([%a_][%w_]*)=")
    if name and word:sub(#name + 2, #name + 2) == "=" then name = nil end
    if name then
      i = #name + 2
      if i > #word then
        error("empty value for argument '" .. name .. "' (omit the argument instead)", 0)
      end
    end
    local v
    v, i = arg_value(word, i, gs._template_slot(path, not name and n or nil, name))
    if i <= #word then
      error("unexpected '" .. word:sub(i) .. "' after an argument", 0)
    end
    if name then
      named[name] = v
      any_named = true
    else
      if any_named then error("positional argument after named argument", 0) end
      n = n + 1
      pos[n] = v
    end
  end
  if gs._kind(path) ~= "method" then
    if n == 0 and not any_named then return gs._show(path) end
    error("'" .. path .. "' is not a method (it takes no arguments)", 0)
  end
  if any_named then
    pos[n + 1] = named
    return gs._call_show(path, table.unpack(pos, 1, n + 1))
  end
  return gs._call_show(path, table.unpack(pos, 1, n))
end

-- `path = rhs`: a bare word that names nothing is a string (an enum label:
-- `scheduler.mode = turbo`); anything else is an expression.
local function run_assign(path, rhs)
  rhs = trim(rhs)
  if rhs == "" then error("expected a value after '='", 0) end
  local v
  if rhs:match("^[%a_][%w_]*$") and rhs ~= "true" and rhs ~= "false" and rhs ~= "nil"
      and rawget(_G, rhs) == nil and not gs.ok(function() gs.node(rhs) end) then
    v = rhs
  else
    local f = load("return (" .. shell_expr(rhs) .. ")", "=stdin", "t")
    if f then v = f()
    else
      v = gs._literal(rhs)
      if v == nil then error("cannot read '" .. rhs .. "' as a value", 0) end
    end
  end
  local set = assert(load("local v = ...; " .. path .. " = v", "=stdin", "t"))
  set(v)
end

-- A Lua line: an expression's results print; a statement runs.
local function run_lua(line)
  local src = dollar_rewrite(line)
  local f = load("return " .. src, "=stdin", "t")
  if f then
    gs._print_values(f())
    return
  end
  local err
  f, err = load(src, "=stdin", "t")
  if not f then error(err, 0) end
  f()
end

-- A command line without its trailing comment: `#` or `--` at the start or
-- after a blank, outside quotes, a backslash escaping the next byte
-- (`files.ls /tmp  # where`) -- the one lexer's rule (gs._lex, syntax.h).
local function strip_comment(line)
  local c = gs._lex(line).comment
  if not c then return line end
  return trim(line:sub(1, c - 1))
end

-- gs.classify(line): "command" or "lua" (nothing evaluated).
function gs.classify(text)
  local line = trim(text)
  if not line:find("\n") then
    local bare = strip_comment(line)
    if bare ~= line and bare ~= "" and gs.classify(bare) == "command" then return "command" end
  end
  if line:find("\n") then return "lua" end
  local ok, path, i = pcall(command_head, line, false)
  if not ok or not path then return "lua" end
  local rest = trim(line:sub(i))
  if rest == "" or rest:match("^=[^=]") or rest == "=" then return "command" end
  -- A method followed by anything but a Lua call's `(`, `{` (a table of
  -- named arguments: `machine.debug.logpoints.add{addr = pc}`) or `:` takes
  -- arguments (`files.ls /tmp`, `machine.scheduler.run 20000000`); after an
  -- attribute the rest is an expression (`machine.cpu.pc + 4`).
  if gs._kind(path) == "method" and not rest:match("^[(:{]") then return "command" end
  return "lua"
end

-- One statement the terminal or the daemon sent: a command line, or a Lua
-- chunk (several lines when it was continued).
local function shell_statement(text)
  local line = trim(text)
  if line == "" then return end
  if gs.classify(line) == "command" then
    line = strip_comment(line)
    local path, i = command_head(line, true)
    local rest = trim(line:sub(i))
    if rest == "" then
      if gs._kind(path) == "method" then return gs._call_show(path) end
      return gs._show(path)
    end
    if rest:sub(1, 1) == "=" then return run_assign(path, rest:sub(2)) end
    return run_command(path, rest)
  end
  -- A bare word naming a global function (`quit`) is a call; one that names
  -- nothing is a mistyped command, not a nil to print.
  if line:match("^[%a_][%w_]*$") then
    local g = rawget(_G, line)
    if type(g) == "function" then return g() end
    if g == nil then error("unknown command or name '" .. line .. "'", 0) end
  end
  return run_lua(line)
end

-- gs.shell_lua(text): run text as the terminal runs a line it classifies as
-- Lua -- an expression's results print as the terminal prints them -- for
-- shell.lua, which skips the classification.
function gs.shell_lua(text)
  local line = trim(text)
  if line == "" then return end
  return run_lua(line)
end

-- Whether one statement is an incomplete Lua chunk (its error is at the end
-- of the input); a command line is always whole.
local function statement_open(text)
  if trim(text) == "" or gs.classify(text) == "command" then return false end
  local src = dollar_rewrite(text)
  if load("return " .. src, "=stdin", "t") then return false end
  local f, err = load(src, "=stdin", "t")
  if f then return false end
  return err:sub(-5) == "<eof>"
end

-- A block of lines (a paste) cut into statements the way the daemon's
-- statement assembler cuts its input: line by line, a line joining the one
-- before while that one is an open Lua chunk.  Returns the statements (blank
-- ones left out) and the trailing open chunk, if any.
local function split_statements(text)
  local stmts, cur = {}, nil
  for line in (text .. "\n"):gmatch("([^\n]*)\n") do
    cur = cur and (cur .. "\n" .. line) or line
    if not statement_open(cur) then
      if trim(cur) ~= "" then stmts[#stmts + 1] = cur end
      cur = nil
    end
  end
  return stmts, cur
end

-- gs.shell_line(text): run what the terminal or the daemon sent.  A block of
-- several statements (a paste) runs them in turn, as if typed one by one,
-- and stops at the first that fails -- except a block that is all Lua and
-- compiles as one chunk, which runs as that chunk (so its `local`s carry
-- from line to line).
function gs.shell_line(text)
  if not text:find("\n") then return shell_statement(text) end
  local stmts, open = split_statements(text)
  if open then stmts[#stmts + 1] = open end
  if #stmts <= 1 then return shell_statement(stmts[1] or "") end
  local all_lua = true
  for _, st in ipairs(stmts) do
    if gs.classify(st) == "command" then all_lua = false break end
  end
  if all_lua and load(dollar_rewrite(text), "=stdin", "t") then return shell_statement(text) end
  for _, st in ipairs(stmts) do shell_statement(st) end
end

-- gs.needs_continuation(text): true while the last statement of `text` is an
-- incomplete Lua chunk; a command line is always whole.
function gs.needs_continuation(text)
  local _, open = split_statements(text)
  return open ~= nil
end
