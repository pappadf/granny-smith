-- hd= went to the default configuration's hard disk (front bay 2, id 2),
-- cdrom= to its CD-ROM drive (front bay 0, id 0).
assert(machine.scsi.bus.device[2].type == "hd", "hd= in the default hard disk's place")
assert(machine.scsi.bus.device[0].type == "cdrom", "cdrom= in the default CD-ROM drive")

-- The profile's default configuration says the same.
local d = catalog.default_config("ans500")
assert(d.storage[1].bus == "scsi" and d.storage[1].unit == 0 and d.storage[1].type == "cd", "default CD-ROM drive")
assert(d.storage[2].bus == "scsi" and d.storage[2].unit == 2 and d.storage[2].type == "hd", "default hard disk")
assert(d.startup.bus == "scsi" and d.startup.unit == 2, "the startup device is the default hard disk")

-- The bays are objects, found by role: every device of the configuration,
-- with a medium in it or not -- what the web app rebuilds its mounts from
-- after a checkpoint restore, which attached nothing through it.
local bays = find{role = "scsi_device"}
assert(#bays == 2, F"${#bays} SCSI bays")
assert(tostring(bays[1]) == "machine.scsi.bus.device[0]" and tostring(bays[2]) == "machine.scsi.bus.device[2]", "in tree order")
assert(machine.scsi.bus.device[2].image.source == F"${vars.WORK_DIR}/hd.img", "the hard disk's bay holds its image")
assert(machine.scsi.bus.device[2].unit == 2 and machine.scsi.bus.device[2].present, "at unit 2, present")
assert(machine.scsi.bus.device[0].image.source == F"${vars.WORK_DIR}/cd.iso", "the CD-ROM drive holds the disc")
assert(machine.scsi.bus.device[0].model ~= "", "a CD-ROM drive names its model")
assert(catalog.profile("lisa").storage[1].id == "profile", "the Lisa's disk is on the ProFile port")
assert(#catalog.profile("lisa").storage == 1, "no phantom SCSI bus on the Lisa")
assert(catalog.default_config("plus").storage[2].type == "cd", "the Plus has an external CD-ROM drive")

-- A bus's attach_hd puts a disk at any ID: the second fast/wide channel's
-- front bay 4.
assert(machine.scsi2.bus.attach_hd(F"${vars.WORK_DIR}/hd2.img", 4), "attach_hd on machine.scsi2")
assert(machine.scsi2.bus.device[4].type == "hd", "the disk is on machine.scsi2")

-- An occupied position, a unit the bus does not have, a second CD: refused,
-- not overwritten.
assert(gs.try(function() return machine.attach_hd(F"${vars.WORK_DIR}/hd2.img") end, "refused") == "refused", "occupied hard disk refused")
assert(gs.try(function() return machine.attach_hd(F"${vars.WORK_DIR}/hd2.img", 1) end, "refused") == "refused", "a second default hard disk does not exist")
assert(not gs.truthy(function() return machine.scsi2.bus.attach_hd(F"${vars.WORK_DIR}/hd2.img", 8) end), "no ID 8 on the emulated bus")
assert(not gs.truthy(function() return machine.scsi.bus.attach_hd(F"${vars.WORK_DIR}/hd2.img", 7) end), "the initiator's ID")
assert(gs.try(function() return machine.attach_cdrom(F"${vars.WORK_DIR}/cd.iso") end, "refused") == "refused", "occupied CD-ROM drive refused")

-- The bay's eject takes it back: a hard disk comes off the bus.
assert(machine.scsi2.bus.device[4].eject(), "the bay's eject")
assert(gs.try(function() return machine.scsi2.bus.device[4].present end, "gone") ~= true, "nothing left at ID 4")

-- A bay is where a drive sits, not which IDs exist: any ID but the
-- initiator's on either bus, past the bays wired to it (OS/2 PPC's disk
-- loader wants its disk at ID 6 on bus 0, whose bays are 0-3).
assert(machine.scsi.bus.attach_hd(F"${vars.WORK_DIR}/hd2.img", 6), "ID 6 on bus 0")
assert(machine.scsi.bus.device[6].type == "hd", "the disk is on machine.scsi")
machine.scsi.bus.device[6].eject()

-- The Plus's external CD-ROM drive is at ID 3, its hard disk at ID 0; both
-- bays exist before anything is in them, and attach answers the bay.
machine.boot{model = "plus", rom = F"${vars.TEST_DATA}/roms/plus-v3-4d1f8172.rom"}
assert(not machine.scsi.bus.device[0].present and machine.scsi.bus.device[0].type == "hd", "an empty hard-disk bay at ID 0")
local c = machine.attach_cdrom(F"${vars.WORK_DIR}/cd.iso")
assert(tostring(c) == "machine.scsi.bus.device[3]" and c.unit == 3, "the Plus's CD-ROM drive at id 3")
local h = machine.attach_hd(F"${vars.WORK_DIR}/hd.img")
assert(tostring(h) == "machine.scsi.bus.device[0]" and h.unit == 0, "a Plus's first disk at id 0")
assert(h.eject(), "the bay's eject")
assert(machine.scsi.bus.device[0].type == "hd" and not machine.scsi.bus.device[0].present, "the empty bay stays")
assert(machine.scsi.bus.device[0].insert(F"${vars.WORK_DIR}/hd.img"), "the bay's insert")
assert(machine.scsi.bus.device[0].present, "the disk is back in its bay")

-- A configuration without a CD-ROM drive has none to insert into.
machine.boot{model = "plus", rom = F"${vars.TEST_DATA}/roms/plus-v3-4d1f8172.rom", config = "{\"storage\":[{\"bus\":\"scsi\",\"unit\":0,\"type\":\"hd\"}]}"}
assert(gs.try(function() return machine.scsi.bus.device[3].type end, "none") ~= "cdrom", "no CD-ROM drive when the configuration has none")

-- Only a CD-ROM goes in a CD-ROM drive, even an empty one: a disk at the
-- IIcx's CD-ROM drive would save a checkpoint no restore of it can rebuild.
machine.boot{model = "iicx", rom = F"${vars.TEST_DATA}/roms/iix-iicx-se30-97221136.rom"}
assert(machine.scsi.bus.device[3].type == "cdrom", "the IIcx's CD-ROM drive is id 3")
assert(machine.scsi.bus.attach_hd(F"${vars.WORK_DIR}/hd2.img", 3) == false, "a disk in the CD-ROM drive refused")
assert(machine.scsi.bus.device[3].type == "cdrom", "the CD-ROM drive keeps its drive")

-- The configuration places CD-ROM drives anywhere a bus takes one: two here.
machine.boot{model = "iicx", rom = F"${vars.TEST_DATA}/roms/iix-iicx-se30-97221136.rom", config = "{\"storage\":[{\"bus\":\"scsi\",\"unit\":0,\"type\":\"hd\"},{\"bus\":\"scsi\",\"unit\":4,\"type\":\"cd\"},{\"bus\":\"scsi\",\"unit\":5,\"type\":\"cd\"}]}"}
assert(machine.scsi.bus.device[4].type == "cdrom", "a CD-ROM drive at id 4")
assert(machine.scsi.bus.device[5].type == "cdrom", "and one at id 5")
assert(gs.try(function() return machine.scsi.bus.device[3].type end, "none") ~= "cdrom", "and none at the default id 3")

-- A bus id of the configuration is not a bay's name: the G3's second ATA
-- bus (ata1) is the ATA controller's channel[1], and its master's bay
-- holds the image.
machine.boot{model = "pmg3dt", rom = F"${vars.TEST_DATA}/roms/pmg3dt-pmg3mt-78f57389.rom", config = "{\"storage\":[{\"bus\":\"ata0\",\"unit\":0,\"type\":\"hd\"},{\"bus\":\"ata1\",\"unit\":0,\"type\":\"hd\"}]}"}
local ata = machine.board.grackle.heathrow.ata
assert(ata.channel[1].device[0].insert(F"${vars.WORK_DIR}/hd2.img"), "the bay's insert")
assert(ata.channel[1].device[0].image.source == F"${vars.WORK_DIR}/hd2.img", "the ATA disk's image is in ata1's master")
assert(not ata.channel[0].device[0].present, "an empty device holds no image")
assert(ata.channel[1].device[0].position == "Secondary ATA bus \u{b7} Master", F"its position: ${ata.channel[1].device[0].position}")

-- An ATA bus takes an ATAPI CD-ROM drive too: the secondary bus's master
-- (ata1 unit 0), where the Mac OS X 10.0 install CD boots from.
machine.boot{model = "pmg3dt", rom = F"${vars.TEST_DATA}/roms/pmg3dt-pmg3mt-78f57389.rom", config = "{\"storage\":[{\"bus\":\"ata0\",\"unit\":0,\"type\":\"hd\"},{\"bus\":\"ata1\",\"unit\":0,\"type\":\"cd\"}]}"}
ata = machine.board.grackle.heathrow.ata
assert(ata.channel[1].device[0].type == "atapi", "the configuration's ATA CD-ROM drive is ata1's master")
assert(ata.channel[1].device[0].insert(F"${vars.WORK_DIR}/hd2.img"), "a disc into it")
assert(ata.channel[1].device[0].image.source == F"${vars.WORK_DIR}/hd2.img", "the drive holds the disc's image")

echo("media-bays-ok")
quit()
