-- Integration test: ejecting an ATA hard disk (see config.mk), through the
-- unit's own eject: the image has none of its own.

local n = #find{role = "image"}
assert(gs.try(function() return machine.board.grackle.heathrow.ata.channel[0].device[0].type end, "none") == "none",
       "unit 0 is a bay before anything configures it")
assert(machine.board.grackle.heathrow.ata.attach_hd(F"${vars.WORK_DIR}/ata.img", 0), "attach an ATA hard disk as the primary bus's master")
-- The attach added unit 0's bay to the description.
local unit = machine.board.grackle.heathrow.ata.channel[0].device[0]
assert(#find{role = "image"} == n + 1, "its image is in its bay")
assert(unit.type == "hd", F"unit 0 is ${unit.type}, not a hard disk")
assert(gs.try(function() return machine.board.grackle.heathrow.ata.channel[0].device[1].type end, "none") == "none", "unit 1 is a bay, but nothing configures it")
assert(unit.present, "unit 0 holds no image")
assert(unit.image.kind == "hd", F"unit 0's image is a ${unit.image.kind}")
assert(unit.image.source == F"${vars.WORK_DIR}/ata.img", "unit 0's image came from elsewhere")
assert(unit.eject(), "the unit's eject")
assert(unit.type == "hd", F"the attach made unit 0 a bay, which stays after the eject: unit 0 is ${unit.type}")
assert(not unit.present, "unit 0 still holds an image")
assert(gs.try(function() return unit.image.kind end, "gone") == "gone", "the image node outlived the eject")
assert(#find{role = "image"} == n, "the ejected disk's image is still open")
assert(not unit.eject(), "nothing left to eject at unit 0")
assert(gs.try(function() return unit.image.eject end, "gone") == "gone", "an image has no eject of its own")

-- The unit's insert puts the disk back on the bus.
assert(unit.insert(F"${vars.WORK_DIR}/ata.img"), "the unit's insert")
assert(unit.type == "hd" and unit.present, "the disk is back as unit 0")
assert(unit.eject(), "and comes off again")
echo("gossamer-ata-eject-ok")
quit()
