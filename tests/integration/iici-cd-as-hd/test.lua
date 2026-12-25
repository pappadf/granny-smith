-- A CD image attached as a hard disk boots (see config.mk).
local mac = dofile("../lib/mac.lua")

-- The wrapper: 96 blocks of map and driver in front of the HFS partition
-- (168,324 blocks at block 192 of the disc's own map).
local img = machine.scsi.bus.device[0].image
assert(img.sectors == 96 + 168324, F"the disc was not wrapped: ${img.sectors} sectors")

-- The disc's System 7.5 Finder, with its MacTest Pro window.
mac.wait_match("finder.png", 4000000000, 250000000)
mac.check("finder.png")

echo("iici-cd-as-hd-ok")
quit()
