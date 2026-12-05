-- Walk the machine's tree and assert every object is reached once, by its
-- own path (see config.mk).
local seen, count = {}, 0
local classes = {} -- class name -> its member names, as first met

-- One class name is one class: every object of it has the same attributes
-- and methods (its children vary: a seated card, a bus).
local function check_class(o)
  local names = {}
  for _, m in ipairs(o.meta.members()) do
    if m.kind ~= "child" then names[#names + 1] = m.name end
  end
  local sig = table.concat(names, " ")
  local cls = o.meta.class
  local was = classes[cls]
  assert(not was or was.sig == sig,
    F"class ${cls}: ${o.meta.path} has members [${sig}], ${was and was.path or ''} has [${was and was.sig or ''}]")
  classes[cls] = was or {sig = sig, path = o.meta.path}
end

local function walk(o, reached)
  local p = o.meta.path
  assert(p == reached, F"${reached} reaches ${p}: a second path to it")
  assert(not seen[p], F"${p} is reached twice")
  seen[p] = true
  count = count + 1
  check_class(o)
  for _, m in ipairs(o.meta.members()) do
    if m.kind == "child" and not m.reference then
      if m.indexed then
        for _, i in ipairs(o.meta.indices(m.name) or {}) do
          local ok, c = pcall(function() return o[m.name][i] end)
          local at = m.name == "entries" and F"${reached}[${i}]" or F"${reached}.${m.name}[${i}]"
          if ok and c then walk(c, at) end
        end
      else
        local ok, c = pcall(function() return o[m.name] end)
        if ok and c then walk(c, reached .. "." .. m.name) end
      end
    end
  end
end

walk(machine, "machine")
-- Each class's members, for the runner to compare across models
for cls, c in pairs(classes) do echo(F"CLASS ${cls} [${c.sig}] ${c.path}") end
echo(F"one-path-ok ${machine.id} ${count} objects")
quit()
