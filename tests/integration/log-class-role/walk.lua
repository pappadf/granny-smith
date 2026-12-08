-- Prints every object of the tree (the machine and the process-level
-- objects) as "C <path> <class> <role>", then every log gate as
-- "G <gate> <classes> <role>".  check.py joins the models' lists.
--
-- vars.FLOPPY: a disk to insert (write-protected), so the image objects
-- are in the tree.  vars.CARDS = "pci" or "nubus": boot vars.MODEL with
-- each card kind the catalog has, in turn, and walk each.

-- The object at `path`, or nil
local function get(path)
    local ok, o = pcall(load("return " .. path))
    if ok then
        return o
    end
end

-- Prints one object and walks its children; a collection's elements are
-- its `entries` indices
local function walk(path, depth)
    if depth > 16 then
        return
    end
    local ok, names = pcall(objects, path)
    if not ok or not names then
        return
    end
    for _, n in ipairs(names) do
        local p = path == "" and n or path .. "." .. n
        if n == "entries" then
            local o = get(path)
            local ok2, idx = pcall(function() return o.meta.indices("entries") end)
            for _, i in ipairs(ok2 and idx or {}) do
                local ep = path .. "[" .. tostring(i) .. "]"
                local e = get(ep)
                if e then
                    print("C " .. ep .. " " .. tostring(e.meta.class) .. " " .. table.concat(e.meta.roles or {}, ","))
                    walk(ep, depth + 1)
                end
            end
        else
            local o = get(p)
            if o then
                print("C " .. p .. " " .. tostring(o.meta.class) .. " " .. table.concat(o.meta.roles or {}, ","))
            end
            walk(p, depth + 1)
        end
    end
end
-- Boots, makes the objects only a use makes, and walks
local function run_and_walk()
    machine.scheduler.run(200000)
    machine.debug.logpoints.add{addr = 0x400, message = "walk"}
    local drives = find{role = "floppy_drive"}
    if vars.FLOPPY and #drives > 0 then
        drives[1].insert(vars.FLOPPY, false)
    end
    walk("", 0)
end

if vars.CARDS then
    local kinds = vars.CARDS == "pci" and catalog.pci_cards or catalog.nubus_cards
    for _, card in ipairs(kinds) do
        local opts = {model = vars.MODEL, ram = 32768, rom = vars.ROM}
        opts[vars.CARDS == "pci" and "pci_card" or "video_card"] = card
        local ok, err = pcall(machine.boot, opts)
        if ok then
            run_and_walk()
        else
            print("card " .. card .. " did not boot: " .. tostring(err))
        end
    end
else
    run_and_walk()
end

for _, g in ipairs(log.levels(true).gates) do
    print("G " .. g.gate .. " " .. table.concat(g.classes, ",") .. " " .. (g.role or ""))
end
print("log-class-role: walked")
quit()
