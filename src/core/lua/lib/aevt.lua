-- SPDX-License-Identifier: MIT
-- Copyright (c) pappadf
-- aevt.lua -- gs.aevt: ask the guest's applications for things, and have them
-- do things, with Apple events over program linking.
--
--   local finder = gs.aevt.app("Finder")
--   finder.startup_disk.name:get()                  --> "Macintosh HD"
--   finder.startup_disk.items["SimpleText"]:open()
--
-- A *reference* (finder.startup_disk.name) names something in the
-- application; building one sends nothing.  Its methods, and `.count`, send
-- one event each and wait for the reply.  The transport and the event text
-- are C: docs/internals/core/network/ppc_appleevents.md §3.4.2, §4.
-- docs/internals/core/lua/lua.md §3.7 documents this file.

local aevt = {}

-- How long a reply may take, in guest instructions: a busy application can
-- need far more than the few million an idle Finder does.
local BUDGET = 400000000
-- How far a stopped machine is run between two looks at the event.
local SLICE = 2000000
-- Guest seconds: the longest wait for a reply whatever the instruction count
-- says (a processor that sleeps retires none), the longest browse, and how
-- long after the last machine answered a browse is taken to be over.
local REPLY_SECONDS, BROWSE_SECONDS, QUIET_SECONDS = 600, 10, 1

-- Names for the Finder's four-character codes, each checked against the
-- System 7.5 Finder.  ref:elements(code) and ref:prop(code) take any other.
local CLASSES = {
  aliases = "alia", applications = "appf", containers = "ctnr", disks = "cdis", documents = "docf",
  files = "file", folders = "cfol", items = "cobj", processes = "prcs", windows = "cwin",
}
local PROPS = {
  bounds = "pbnd", capacity = "capa", comment = "comt", creator = "fcrt", desktop = "desk",
  file_sharing = "fshr", free_space = "frsp", frontmost = "pisf", index = "pidx", kind = "kind",
  label = "labi", name = "pnam", physical_size = "phys", position = "posn", selection = "sele",
  size = "ptsz", startup_disk = "sdsk", system_folder = "macs", trash = "trsh", version = "vers",
  view = "pvew", visible = "pvis",
}

-- What the common error numbers mean (Inside Macintosh: Interapplication
-- Communication, and Files).
local ERRORS = {
  [-43] = "no such file or folder", [-128] = "cancelled by the user",
  [-1700] = "a value of the wrong type", [-1701] = "a part of the event is missing",
  [-1708] = "the application does not handle this event",
  [-1712] = "the application's own timeout ran out", [-1728] = "no such object",
}

-- --- Errors -------------------------------------------------------------------

local ERROR_MT = { __tostring = function(e) return e.text end }

-- Raise `text`; `errn` is the guest's error number when it gave one.
local function fail(text, errn)
  error(setmetatable({ text = text, kind = "error", errn = errn }, ERROR_MT), 0)
end

-- Lists and records we return print as their contents, as the tree's do.
local VALUE_MT = { __tostring = function(t) return gs.str(t) end }
local function value(t) return setmetatable(t, VALUE_MT) end

-- --- Waiting --------------------------------------------------------------------

local function guest_seconds()
  return machine.scheduler.cycles / machine.scheduler.frequency
end

local CANNOT_WAIT = "gs.aevt: cannot wait for the Mac here (in a breakpoint condition, a log message, "
  .. "or a coroutine the script made)"

-- Refuse before anything is sent where a running machine could not be waited for.
local function check_can_wait()
  if machine.scheduler.running and not gs._can_wait() then fail(CANNOT_WAIT) end
end

-- Wait until done() holds: true, or false after `seconds` of guest time.
-- A machine that is running is left to run on, and nothing here starts or
-- stops it: scheduler.run(n) would replace its run and leave it stopped.  A
-- stopped one is run in slices and is stopped again at the end, so a headless
-- script keeps its timeline.  `may_stop` takes a Mac that stops or switches
-- itself off for an answer ("stopped") rather than an error.
local function wait(done, seconds, may_stop)
  local limit = guest_seconds() + seconds
  local live = machine.scheduler.running
  while not done() do
    local before = machine.scheduler.cycles
    if live then
      if not gs._can_wait() then fail(CANNOT_WAIT) end
      gs._yield()
    else
      machine.scheduler.run(SLICE)
      -- Still running: this call could not be suspended, so it did not wait
      if machine.scheduler.running then fail(CANNOT_WAIT) end
    end
    local stopped
    if live then stopped = not machine.scheduler.running else stopped = machine.scheduler.cycles == before end
    if stopped and not done() then
      if may_stop then return "stopped" end
      fail(live and "the Mac was stopped while waiting for it to answer"
        or "the Mac is not running: is it switched off?")
    end
    if guest_seconds() > limit then return false end
  end
  return true
end

-- --- Ports ------------------------------------------------------------------------

-- The ports the last browse found, as plain tables.
local function ports()
  local out = {}
  for _, p in ipairs(gs.list(appletalk.ppc.ports.entries)) do
    out[#out + 1] = value{ name = p.name, machine = p.machine, type = p.type, auth_required = p.auth_required }
  end
  return value(out)
end

local function has_port(port, mac)
  for _, p in ipairs(ports()) do
    if p.name == port and (not mac or p.machine == mac) then return true end
  end
  return false
end

-- Browse the network and wait until it is quiet again.
local function browse()
  check_can_wait()
  appletalk.ppc.browse()
  local quiet
  wait(function()
    local now = guest_seconds()
    -- Nothing tells when the last machine has answered: take a quiet second
    if appletalk.ppc.browsing or not quiet then quiet = now + QUIET_SECONDS end
    return now >= quiet
  end, BROWSE_SECONDS)
end

-- gs.aevt.browse(): look for applications that accept links; a list of
-- {name, machine, type, auth_required}.
function aevt.browse()
  browse()
  return ports()
end

-- Make sure `port` has been discovered, browsing once if it has not.
local function locate(port, mac)
  if type(port) ~= "string" or port == "" then fail("gs.aevt: an application's name is a string") end
  if has_port(port, mac) then return end
  browse()
  if has_port(port, mac) then return end
  local where = mac and ("on '" .. mac .. "'") or "on the network"
  if #ports() == 0 then
    fail("'" .. port .. "' was not found: no Mac " .. (mac and where or "on the network")
      .. " accepts program links. On the Mac, start Program Linking in the Sharing Setup control panel, and"
      .. " allow <Guest> to link in Users & Groups")
  end
  fail("'" .. port .. "' was not found " .. where .. ": is it running, and does it allow remote program linking?")
end

-- --- Events -----------------------------------------------------------------------

local function options(opts)
  if opts == nil then return {} end
  if type(opts) ~= "table" then fail("gs.aevt: options are a table, {budget = ..., machine = ...}") end
  return opts
end

-- Send `event`, wait, and forget it: its state, reply, errn and failure.
-- "stopped" is also a state when `may_stop`.
local function exchange(port, event, opts, may_stop)
  check_can_wait()
  locate(port, opts.machine)
  local e = appletalk.aevt.send(port, event, { timeout = opts.budget or BUDGET, machine = opts.machine or "" })
  local r = wait(function()
    local s = e.state
    return s ~= "queued" and s ~= "sent"
  end, REPLY_SECONDS, may_stop)
  if r == "stopped" then return "stopped" end
  if not r then fail(port .. ": no reply") end
  local state, reply, errn, why = e.state, e.reply, e.errn, e.error
  -- Every outcome gives its place back, or 256 failures would end the session
  e.forget()
  return state, reply, errn, why
end

-- gs.aevt.ask(port, event [, {budget, machine}]): send an event written as
-- text; the reply as a map, and its error number.  An error is raised only
-- when no reply came.
function aevt.ask(port, event, opts)
  local state, reply, errn, why = exchange(port, event, options(opts))
  if state ~= "replied" then fail(port .. ": " .. why) end
  return reply, errn
end

-- --- Values -------------------------------------------------------------------------

local new_ref, is_ref, ref_spec

local function quote(s)
  return '"' .. s:gsub('[\\"]', "\\%0") .. '"'
end

local function code(c)
  if type(c) ~= "string" or (#c ~= 4 and not c:match("^%$%x%x%x%x%x%x%x%x$")) then
    fail("gs.aevt: a code is four characters, not " .. tostring(c))
  end
  return c:match("^%a%w+$") and c or "'" .. c .. "'"
end

-- A descriptor's hex as bytes.
local function unhex(hex)
  return (hex:gsub("%x%x", function(h) return string.char(tonumber(h, 16)) end))
end

-- A descriptor of a reply as event text, to send back inside a reference.
local function descriptor(d)
  if d.hex then return "hex(" .. code(d.type) .. ", " .. quote(d.hex) .. ")" end
  if d.type == "obj " or d.type == "reco" then
    local parts = {}
    for k, v in pairs(d.data) do parts[#parts + 1] = code(k) .. ":" .. descriptor(v) end
    return (d.type == "obj " and "obj{" or "rec{") .. table.concat(parts, ", ") .. "}"
  end
  if d.type == "list" then
    local parts = {}
    for i, v in ipairs(d.data) do parts[i] = descriptor(v) end
    return "[" .. table.concat(parts, ", ") .. "]"
  end
  if d.type == "type" or d.type == "enum" then return d.type .. "(" .. code(d.data) .. ")" end
  if d.data == nil then return "null()" end
  return type(d.data) == "string" and quote(d.data) or tostring(d.data)
end

-- Structures the Finder answers with, read from their bytes.
local DECODE = {
  QDpt = function(b) local y, x = string.unpack(">i2i2", b); return value{ x = x, y = y } end,
  qdrt = function(b)
    local top, left, bottom, right = string.unpack(">i2i2i2i2", b)
    return value{ left = left, top = top, right = right, bottom = bottom }
  end,
  -- A version resource: the short string is what the user sees
  vers = function(b) return (string.unpack("s1", b, 7)) end,
}

-- A reply's descriptor as a plain Lua value: a list of values as a list, an
-- object as a reference, and bytes we have no reading for as {type, hex}.
local function plain(target, d)
  if d.hex then
    local decode = DECODE[d.type]
    if decode then
      local ok, v = pcall(decode, unhex(d.hex))
      if ok then return v end
    end
    return value{ type = d.type, hex = d.hex }
  end
  if d.type == "true" then return true end
  if d.type == "fals" then return false end
  if d.type == "obj " then return new_ref(target, descriptor(d), "(object)") end
  if d.type == "list" then
    local out = {}
    for i, v in ipairs(d.data) do
      local x = plain(target, v)
      if x == nil then x = gs.none end
      out[i] = x
    end
    return value(out)
  end
  if type(d.data) == "table" then
    local out = {}
    for k, v in pairs(d.data) do out[k] = plain(target, v) end
    return value(out)
  end
  return d.data
end

-- A Lua value as event text, for set().
local function literal(v)
  local t = math.type(v) or type(v)
  if is_ref(v) then return ref_spec(v) end
  if t == "string" then return quote(v) end
  if t == "boolean" or t == "integer" then return tostring(v) end
  if t == "float" and math.tointeger(v) then return tostring(math.tointeger(v)) end
  if t == "table" then
    if v.type and v.hex then return "hex(" .. code(v.type) .. ", " .. quote(v.hex) .. ")" end
    if v.x and v.y then return ("hex(QDpt, \"%s\")"):format((string.pack(">i2i2", v.y, v.x):gsub(".", function(c)
      return ("%02X"):format(c:byte())
    end))) end
    local parts = {}
    for i, x in ipairs(v) do parts[i] = literal(x) end
    if #parts > 0 or next(v) == nil then return "[" .. table.concat(parts, ", ") .. "]" end
  end
  fail("gs.aevt: cannot send " .. (t == "float" and "a fraction" or "this " .. type(v))
    .. ": use a string, a whole number, a boolean, a list, {x, y}, a reference or {type, hex}")
end

-- --- References ---------------------------------------------------------------------

-- What a reference stands for: {target = {port, machine}, spec = its object
-- specifier, path = how it is written, many = whether it names every one of
-- something}.  Kept out of the reference, so
-- a property may have any name.
local PARTS = setmetatable({}, { __mode = "k" })

function is_ref(v) return type(v) == "table" and PARTS[v] ~= nil end
function ref_spec(v) return PARTS[v].spec end

-- One event about the reference, `event` with `more` parameters beside its
-- direct object: the reply's direct object as a plain value.
local function direct(part, event, more)
  local t = part.target
  local reply, errn = aevt.ask(t.port, event .. "{'----':" .. part.spec .. (more or "") .. "}", t)
  if errn ~= 0 then
    local errs = reply.errs and type(reply.errs.data) == "string" and reply.errs.data ~= "" and reply.errs.data
    local why = errs or ERRORS[errn]
    local what = part.path ~= "" and (part.path .. ": ") or ""
    fail(t.port .. ": " .. what .. (why and ("%s (error %d)"):format(why, errn) or ("error %d"):format(errn)), errn)
  end
  local d = reply["----"]
  if d == nil then return nil end
  return plain(t, d)
end

local function specifier(form, want, seld, from)
  return ("obj{form:enum(%s), want:type(%s), seld:%s, from:%s}"):format(form, code(want), seld, from)
end

local function dotted(path, name)
  return path == "" and name or path .. "." .. name
end

local function property(part, c, name)
  return new_ref(part.target, specifier("prop", "prop", "type(" .. code(c) .. ")", part.spec), dotted(part.path, name),
    part.many)
end

-- The elements of one class in `part`: [n] the n-th (-1 the last), ["name"] the
-- one of that name, .every all of them, .count how many.  Called, (x) is
-- [x] also for something named "every" or "count".
local function elements(part, c, name)
  local path = dotted(part.path, name)
  local function pick(_, sel)
    if math.type(sel) == "integer" then
      return new_ref(part.target, specifier("indx", c, tostring(sel), part.spec), ("%s[%d]"):format(path, sel),
        part.many)
    elseif type(sel) == "string" then
      return new_ref(part.target, specifier("name", c, quote(sel), part.spec), ("%s[%s]"):format(path, quote(sel)),
        part.many)
    end
    fail("gs.aevt: " .. path .. "[...] takes a name or a number")
  end
  return setmetatable({}, {
    __index = function(t, sel)
      if sel == "every" then
        return new_ref(part.target, specifier("indx", c, "hex(abso, \"616C6C20\")", part.spec), path .. ".every", true)
      elseif sel == "count" then
        return direct({ target = part.target, spec = part.spec, path = path .. ".count" },
          "core/cnte", ", kocl:type(" .. code(c) .. ")")
      end
      return pick(t, sel)
    end,
    __call = pick,
    __newindex = function() fail("gs.aevt: " .. path .. " cannot be assigned to") end,
    __tostring = function() return part.target.port .. ": " .. path end,
  })
end

local methods = {}

-- ref:get(): its value; of every one of something, always a list (the Finder
-- answers for a single one with the value alone).
function methods.get(ref)
  local part = PARTS[ref]
  local v = direct(part, "core/getd")
  if part.many and not (type(v) == "table" and not is_ref(v) and v[1] ~= nil) then v = value{ v } end
  return v
end

-- ref:set(v): change it.
function methods.set(ref, v) direct(PARTS[ref], "core/setd", ", data:" .. literal(v)) end

-- ref:open(): open it, as a double-click does.  Opening an application is how
-- to start one.
function methods.open(ref) direct(PARTS[ref], "aevt/odoc") end

-- ref:prop(code), ref:elements(code): by four-character code, for what has no
-- name here.
function methods.prop(ref, c) return property(PARTS[ref], c, "prop(" .. tostring(c) .. ")") end
function methods.elements(ref, c) return elements(PARTS[ref], c, "elements(" .. tostring(c) .. ")") end

local REF_MT = {
  __index = function(ref, k)
    local part = PARTS[ref]
    if methods[k] then return methods[k] end
    if PROPS[k] then return property(part, PROPS[k], k) end
    if CLASSES[k] then return elements(part, CLASSES[k], k) end
    fail(("gs.aevt: no property or class is called '%s': use ref:prop(code) or ref:elements(code)"):format(tostring(k)))
  end,
  __newindex = function(ref, k)
    fail(("gs.aevt: use %s:set(value)"):format(dotted(PARTS[ref].path, tostring(k))))
  end,
  __tostring = function(ref)
    local part = PARTS[ref]
    return part.path == "" and part.target.port or part.target.port .. ": " .. part.path
  end,
}

function new_ref(target, spec, path, many)
  local ref = setmetatable({}, REF_MT)
  PARTS[ref] = { target = target, spec = spec, path = path, many = many }
  return ref
end

-- gs.aevt.app(port [, machine]): the application, as a reference.  Looks for it
-- when it is not known yet; `machine` says whose when several Macs have one.
function aevt.app(port, mac)
  locate(port, mac)
  return new_ref({ port = port, machine = mac }, "null()", "")
end

-- --- Verbs --------------------------------------------------------------------------

-- gs.aevt.quit(port [, machine]): have an application quit.
function aevt.quit(port, mac)
  local _, errn = aevt.ask(port, "aevt/quit", { machine = mac })
  if errn ~= 0 then fail(("%s: quit: %s (error %d)"):format(port, ERRORS[errn] or "refused", errn), errn) end
end

-- The Finder's Restart and Shut Down.  The Mac may be gone before its reply
-- is, which is the point and no error.
local function power(event, mac)
  local state, _, errn, why = exchange("Finder", event, { machine = mac }, true)
  if state == "stopped" then return end
  if state ~= "replied" then fail("Finder: " .. why) end
  if errn ~= 0 then fail(("Finder: %s (error %d)"):format(ERRORS[errn] or "refused", errn), errn) end
end

-- gs.aevt.restart([machine]), gs.aevt.shutdown([machine]): as the Finder's
-- Special menu does, so applications are asked to quit first.
function aevt.restart(mac) power("fndr/rest", mac) end
function aevt.shutdown(mac) power("fndr/shut", mac) end

return aevt
