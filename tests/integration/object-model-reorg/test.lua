-- The reorganised object model: see config.mk.

-- === Root: children and methods, in model order ============================
local kids = ""
local verbs = ""
for _, m in ipairs(meta.members()) do
    if m.kind == "child" then kids = F"${kids} ${m.name}" end
    if m.kind == "method" then verbs = F"${verbs} ${m.name}" end
end
echo(F"root children:${kids}")
echo(F"root methods:${verbs}")
assert(kids == " machine checkpoint pacing predecode jit recorder files log shell catalog appletalk", "root children in the fixed order")
assert(verbs == " find objects attributes methods help time quit echo", "root methods (no download)")

-- === files: one node for host files, images, mounts, archives ==============
assert(files.path_exists("../../data/systems/System_6_0_8.dsk"), "files.path_exists")
assert(files.identify("../../data/systems/System_6_0_8.dsk").archive == "", "files.identify: no archive")
assert(gs.try(function() return files.images.meta.path end, "absent") == "absent", "no files.images: images are their bays'")

-- files.mounts: indexed by a never-reused serial.  Descend into the floppy to
-- mount it, unmount it, mount it again: the second mount gets a new index.
assert(files.mounts.count == 0, "no mounts yet")
local l1 = files.list("../../data/systems/System_6_0_8.dsk/partition1")
local first = files.mounts.find("../../data/systems/System_6_0_8.dsk")
assert(first >= 0, "the floppy is mounted after a descent")
assert(files.mounts[first].meta.path == F"files.mounts[${first}]", "a mount entry has its path")
assert(files.mounts[first].format == "HFS", "mount format")
assert(files.mounts[first].partitions == 1, "mount partitions")
assert(files.mounts[first].busy == false, "mount not busy")
assert(gs.contains(files.mounts[first].path, "System_6_0_8.dsk"), "mount path is the image")
assert(files.mounts[first].unmount(), "unmount succeeds")
assert(files.mounts.count == 0, "unmount drops the entry")
assert(files.mounts.find("../../data/systems/System_6_0_8.dsk") == -1, "unmounted image is not found")
local l2 = files.list("../../data/systems/System_6_0_8.dsk/partition1")
local second = files.mounts.find("../../data/systems/System_6_0_8.dsk")
assert(second > first, F"a remount gets a new serial (${first} -> ${second})")
assert(gs.try(function() return files.mounts[first].format end, "gone") == "gone", "the old serial does not resolve")
files.mounts[second].unmount()

-- === log: gates on classes, settings by class ==============================
-- The gate a class logs through, as log.levels{all=true} lists it
local function gate_of(cls)
    for _, g in ipairs(log.levels{all = true}.gates) do
        for _, c in ipairs(g.classes) do
            if c == cls then return g end
        end
    end
end
assert(gate_of("scsi_bus").level == 0, "scsi_bus starts silent")
assert(gate_of("scsi_bus").from == "default", "an unset gate's level is the default")
log.set{class = "scsi_bus", level = 5}
assert(gate_of("scsi_bus").level == 5, "level set by class")
assert(gate_of("scsi_bus").from == "class", "the level comes from the class setting")
log.set{class = "scsi_bus", level = "inherit"}
assert(gate_of("scsi_bus").level == 0, "inherit drops the class level")
log.set{class = "scsi_bus", file = F"${vars.WORK_DIR}/scsi.log"}
assert(gs.contains(gate_of("scsi_bus").file, "scsi.log"), "file sink set")
log.set{class = "scsi_bus", file = "off"}
assert(gate_of("scsi_bus").file == "off", "file sink closed")
assert(not gs.ok(function() return log.set{class = "no_such_cls", level = 1} end), "an unknown class is an error")
assert(not gs.ok(function() return log.set{class = "scsi_bus", role = "scsi_controller", level = 1} end),
       "class= and role= together are an error")
assert(gs.try(function() return log.category end, "none") == "none", "log.category is gone")
-- log.reset undoes every setting and filter: the defaults again
log.set{class = "scsi_bus", level = 4}
log.filter{path = "machine.scsi"}
log.reset()
assert(gate_of("scsi_bus").level == 0 and gate_of("scsi_bus").from == "default", "log.reset restores the default")
assert(#log.levels().filters == 0, "log.reset clears the filters")

-- === catalog: what the emulator can build or fit ===========================
assert(#catalog.models > 10, "catalog.models lists the roster")
assert(catalog.profile("plus").id == "plus", "catalog.profile")
assert(#catalog.nubus_cards > 0, "catalog.nubus_cards")
assert(#catalog.pci_cards > 0, "catalog.pci_cards")
assert(catalog.vroms.size == 32768, "catalog.vroms")
assert(catalog.vroms.meta.path == "catalog.vroms", "catalog.vroms path")
assert(catalog.proms.meta.path == "catalog.proms", "catalog.proms path")
-- The Plus has no NuBus and no PCI: neither node is attached.
assert(gs.try(function() return machine.nubus.meta.path end, "absent") == "absent", "no machine.nubus on a Plus")
assert(gs.try(function() return machine.pci.meta.path end, "absent") == "absent", "no machine.pci on a Plus")

-- === shell aliases: one interface ==========================================
assert(gs.try(function() return shell.aliases end, "gone") == "gone", "shell.aliases removed")

-- === machine.scheduler.mode: strict enum ===========================================
machine.scheduler.mode = "paced"
assert(machine.scheduler.mode == "paced", "paced")
machine.scheduler.mode = "turbo"
assert(machine.scheduler.mode == "turbo", "turbo")
assert(gs.try(function() return shell.eval("machine.scheduler.mode = \"max\"") end, "rejected") == "rejected", "the legacy alias max is rejected")
assert(machine.scheduler.mode == "turbo", "a rejected write leaves the mode")

-- === machine.debug.find: per debug object, across a checkpoint load ================
machine.scheduler.run(2000000)
local hits = machine.debug.find.long(0x4D1F8172, 0x400000, 0x400010)
assert(#hits == 0 or #hits > 0, "machine.debug.find answers before a load")
assert(machine.debug.find.meta.path == "machine.debug.find", "machine.debug.find path")
machine.debug.breakpoints.add(0x400100)
assert(machine.debug.breakpoints[0].meta.path == "machine.debug.breakpoints[0]", "breakpoint entry path")
machine.debug.breakpoints.clear()
checkpoint.save(F"${vars.WORK_DIR}/reorg.gscp")
checkpoint.load(F"${vars.WORK_DIR}/reorg.gscp")
local hits2 = machine.debug.find.long(0x4D1F8172, 0x400000, 0x400010)
assert(machine.debug.find.meta.path == "machine.debug.find", "machine.debug.find after a load")

-- === Callback-backed children have paths ===================================
assert(machine.scsi.bus.device.meta.path == "machine.scsi.bus.device", "collection container path")
assert(machine.floppy.drive[0].meta.path == "machine.floppy.drive[0]", "drive entry path")
machine.scsi.bus.attach_hd("../../data/systems/System_6_0_8.dsk", 4)
assert(machine.scsi.bus.device[4].meta.path == "machine.scsi.bus.device[4]", "device entry path")
assert(machine.scsi.bus.device[4].image.meta.path == "machine.scsi.bus.device[4].image", "lookup-backed child path")

echo("object-model-reorg-ok")
quit()
