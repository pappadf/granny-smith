-- The picture on the monitor is neutral (see config.mk).

local mac = dofile("../lib/mac.lua")

-- Boot to the startup screen on one monitor and compare the picture on it with
-- goldens/`golden`.png.  `corrected`: the driver pre-distorts for this
-- monitor, so the DAC's bytes (machine.screen) are not the picture.
local function row(label, t)
    machine.boot{model = t.model, ram = 8192, rom = "../../data/roms/" .. t.rom, config = t.config}
    machine.rtc.time = 3000000000
    t.bus().attach_hd("../../data/systems/system_7_1_20mb_24ac_cd_32bit.img", 0)
    machine.scheduler.run(t.budget)
    local s = machine.screen.source
    assert(s.width == t.width and s.height == t.height and s.depth == (t.depth or 8), F"${label}: ${s.width}x${s.height}x${s.depth}")
    local golden = F"goldens/${t.golden}.png"
    local out = mac.REGEN_MODE == "1" and golden or F"${vars.WORK_DIR}/${label}.png"
    recorder.snapshot(out)
    local diff = files.path_compare(out, golden)
    assert(diff == -1, F"${label}: the picture on the monitor differs from its golden at byte ${diff}")
    assert(machine.screen.matches(golden) == not t.corrected, F"${label}: the DAC's bytes are ${t.corrected and 'already' or 'not'} the picture")
end

-- The built-in video's document for one monitor at 256 colours
local function builtin(monitor, w, h)
    local doc = F"{\"displays\":{\"builtin\":{\"monitor\":\"${monitor}\",\"mode\":\"${w}x${h}x8\"}}}" -- not returned directly: a tail call hides the locals from F""
    return doc
end

local function scsi0() return machine.scsi[0].bus end

local q700 = "q700-q900-420dbff3.rom"
row("q700-16in", {golden = "q700-16in", model = "q700", rom = q700, bus = scsi0, budget = 200000000, width = 832, height = 624,
    config = builtin("16in_rgb", 832, 624), corrected = true})
-- One golden for both Quadras: the Quadra 700's cream, through the response, is
-- to the byte the picture the Quadra 950 draws with the neutral table.
row("q700-21in", {golden = "quadra-21in", model = "q700", rom = q700, bus = scsi0, budget = 200000000, width = 1152, height = 870,
    config = builtin("21in_rgb", 1152, 870), corrected = true})
-- (The Quadra 950 shows the startup screen from about 210 M to 310 M instructions.)
row("q950-21in", {golden = "quadra-21in", model = "q950", rom = "q950-3dc27823.rom", bus = scsi0, budget = 260000000, width = 1152, height = 870,
    config = builtin("21in_rgb", 1152, 870), corrected = false})
-- A monochrome monitor: the driver loads the blue output only, and that is gray.
row("q700-portrait", {golden = "q700-portrait", model = "q700", rom = q700, bus = scsi0, budget = 200000000,
    width = 640, height = 870, config = builtin("15in_portrait", 640, 870), corrected = false})
row("iici-mdc824-21in", {golden = "iici-mdc824-21in", model = "iici", rom = "iici-368cadfe.rom", bus = function() return machine.scsi.bus end,
    budget = 200000000, width = 1152, height = 870, corrected = true,
    config = "{\"cards\":[{\"slot\":\"nubus_c\",\"card\":\"mdc_8_24\"}],\"displays\":{\"builtin\":{\"monitor\":\"none\"},\"nubus_c\":{\"monitor\":\"21in_rgb\",\"mode\":\"1152x870x8\"}}}"})
-- The 8•24 GC, whose ROM names Page-White for both monitors (the 21" is 4 bpp
-- at most at boot)
row("iici-824gc-16in", {golden = "iici-824gc-16in", model = "iici", rom = "iici-368cadfe.rom", bus = function() return machine.scsi.bus end,
    budget = 200000000, width = 832, height = 624, corrected = true,
    config = "{\"cards\":[{\"slot\":\"nubus_c\",\"card\":\"824gc\"}],\"displays\":{\"builtin\":{\"monitor\":\"none\"},\"nubus_c\":{\"monitor\":\"16in_rgb\",\"mode\":\"832x624x8\"}}}"})
row("iici-824gc-21in", {golden = "iici-824gc-21in", model = "iici", rom = "iici-368cadfe.rom", bus = function() return machine.scsi.bus end,
    budget = 200000000, width = 1152, height = 870, depth = 4, corrected = true,
    config = "{\"cards\":[{\"slot\":\"nubus_c\",\"card\":\"824gc\"}],\"displays\":{\"builtin\":{\"monitor\":\"none\"},\"nubus_c\":{\"monitor\":\"21in_rgb\",\"mode\":\"1152x870x4\"}}}"})

quit()
