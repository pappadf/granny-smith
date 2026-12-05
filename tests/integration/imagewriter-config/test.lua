-- See config.mk.

local PLUS = F"${vars.TEST_DATA}/roms/plus-v3-4d1f8172.rom"
local LISA = F"${vars.TEST_DATA}/roms/lisa2-revh-098917b2.rom"

-- The option is in every profile, default none
assert(catalog.default_config("plus").options.imagewriter == "none", "the Plus has no ImageWriter option")
assert(catalog.default_config("lisa").options.imagewriter == "none", "the Lisa has no ImageWriter option")

-- AppleTalk active (the default): the modem port
machine.boot{model = "plus", rom = PLUS, config = "{\"options\":{\"imagewriter\":\"imagewriter2\"}}"}
assert(machine.printer.model == "imagewriter2", "not an ImageWriter II")
assert(machine.printer.connection == "serial-a", "not on the modem port beside AppleTalk")
assert(machine.serial.a.device == "imagewriter2", "the modem port has no printer")
assert(machine.serial.b.device == nil, "the printer port is not left to AppleTalk")
-- A serial printer and the AppleTalk ImageWriter are two printers, both there
assert(machine.appletalk.printer.connection == "localtalk", "the serial printer displaced the AppleTalk ImageWriter")

-- AppleTalk inactive: the printer port
machine.boot{model = "plus", rom = PLUS, config = "{\"options\":{\"imagewriter\":\"imagewriter\",\"appletalk\":\"inactive\"}}"}
assert(machine.printer.model == "imagewriter", "not an ImageWriter")
assert(machine.printer.connection == "serial-b", "not on the printer port")
assert(machine.serial.b.device == "imagewriter", "the printer port has no printer")

-- No option: unplugged
machine.boot{model = "plus", rom = PLUS}
assert(machine.printer.connection == "none", "a printer was plugged in unasked")
-- ...while the AppleTalk ImageWriter is on the network regardless (#345)
assert(machine.appletalk.printer.connection == "localtalk", "no AppleTalk ImageWriter by default")
assert(appletalk.nbp["Virtual ImageWriter"].type == "ImageWriter", "the AppleTalk ImageWriter is not published")

-- The Lisa: Serial A
machine.boot{model = "lisa", ram = 2048, rom = LISA, config = "{\"options\":{\"imagewriter\":\"imagewriter2\"}}"}
assert(machine.printer.connection == "serial-a", "the Lisa's printer is not on Serial A")
assert(machine.serial.a.device == "imagewriter2", "Serial A has no printer")

echo("PASS: imagewriter-config")
quit()
