-- A monitor has one response, whatever drives it (see config.mk).

local mac = dofile("../lib/mac.lua")

-- Boot to the startup screen (System 7.5.3: the Finder) on one monitor and compare the picture on it with
-- goldens/`golden`.png.  `response`: the monitor has one that is not the
-- identity, so the DAC's bytes (machine.screen) are not the picture.
local function row(label, t)
    machine.boot{model = t.model, ram = 8192, rom = "../../data/roms/" .. t.rom, config = t.config}
    machine.rtc.time = 3000000000
    t.bus().attach_hd("../../data/systems/" .. (t.hd or "system_7_1_20mb_24ac_cd_32bit.img"), 0)
    machine.scheduler.run(t.budget)
    local s = machine.screen.source
    assert(s.width == t.width and s.height == t.height and s.depth == (t.depth or 8), F"${label}: ${s.width}x${s.height}x${s.depth}")
    local golden = F"goldens/${t.golden}.png"
    local out = mac.REGEN_MODE == "1" and golden or F"${vars.WORK_DIR}/${label}.png"
    recorder.snapshot(out)
    local diff = files.path_compare(out, golden)
    assert(diff == -1, F"${label}: the picture on the monitor differs from its golden at byte ${diff}")
    assert(machine.screen.matches(golden) == not t.response, F"${label}: the DAC's bytes are ${t.response and 'already' or 'not'} the picture")
end

-- The built-in video's document for one monitor at 256 colours
local function builtin(monitor, w, h)
    local doc = F"{\"displays\":{\"builtin\":{\"monitor\":\"${monitor}\",\"mode\":\"${w}x${h}x8\"}}}" -- not returned directly: a tail call hides the locals from F""
    return doc
end

local function scsi0() return machine.scsi[0].bus end

-- A NuBus card in slot C of a IIci as the only screen
local function nubus(card, monitor, mode)
    local doc = F"{\"cards\":[{\"slot\":\"nubus_c\",\"card\":\"${card}\"}],\"displays\":{\"builtin\":{\"monitor\":\"none\"},\"nubus_c\":{\"monitor\":\"${monitor}\",\"mode\":\"${mode}\"}}}"
    return doc
end
local function scsi() return machine.scsi.bus end

local q700, iici = "q700-q900-420dbff3.rom", "iici-368cadfe.rom"

-- Page-White loaded by default: neutral.
row("q700-16in", {golden = "q700-16in", model = "q700", rom = q700, bus = scsi0, budget = 200000000, width = 832, height = 624,
    config = builtin("16in_rgb", 832, 624), response = true})
row("q700-21in", {golden = "q700-21in", model = "q700", rom = q700, bus = scsi0, budget = 200000000, width = 1152, height = 870,
    config = builtin("21in_rgb", 1152, 870), response = true})
row("iici-mdc824-21in", {golden = "iici-mdc824-21in", model = "iici", rom = iici, bus = scsi, budget = 200000000,
    width = 1152, height = 870, response = true, config = nubus("mdc_8_24", "21in_rgb", "1152x870x8")})
-- (the 8•24 GC's 21" is 4 bpp at most at boot)
row("iici-824gc-16in", {golden = "iici-824gc-16in", model = "iici", rom = iici, bus = scsi, budget = 200000000,
    width = 832, height = 624, response = true, config = nubus("824gc", "16in_rgb", "832x624x8")})
row("iici-824gc-21in", {golden = "iici-824gc-21in", model = "iici", rom = iici, bus = scsi, budget = 200000000,
    width = 1152, height = 870, depth = 4, response = true, config = nubus("824gc", "21in_rgb", "1152x870x4")})

-- Mac Std loaded by default: the same two monitors show bluish grays.  One golden
-- per monitor for built-in video and for a 24AC in a IIci: the same Finder, to
-- the byte the same picture.
local hd_753 = "system_7_5_3_25mb_bare.img"
row("q800-16in", {golden = "16in-mac-std", model = "q800", rom = "c610-c650-q610-q650-q800-f1acad13.rom", hd = hd_753, bus = scsi,
    budget = 500000000, width = 832, height = 624, config = "{\"displays\":{\"builtin\":{\"monitor\":\"16in_rgb\"}}}", response = true})
row("iici-24ac-16in", {golden = "16in-mac-std", model = "iici", rom = iici, hd = hd_753, bus = scsi, budget = 200000000,
    width = 832, height = 624, response = true, config = nubus("display_card_24ac", "16in_rgb", "832x624x8")})
row("q950-21in", {golden = "21in-mac-std", model = "q950", rom = "q950-3dc27823.rom", hd = hd_753, bus = scsi0, budget = 500000000,
    width = 1152, height = 870, config = builtin("21in_rgb", 1152, 870), response = true})
row("iici-24ac-21in", {golden = "21in-mac-std", model = "iici", rom = iici, hd = hd_753, bus = scsi, budget = 200000000,
    width = 1152, height = 870, response = true, config = nubus("display_card_24ac", "21in_rgb", "1152x870x8")})

-- The built-in 10" colour screen, whose default is Mac RGB: neutral.
row("colorclassic-10in", {golden = "colorclassic-10in", model = "colorclassic", rom = "colorclassic-ecd99dc0.rom", hd = hd_753,
    bus = scsi, budget = 200000000, width = 512, height = 384, response = true})
-- A monochrome monitor: the driver loads the blue output only, through Mac Gray, and the monitor shows neutral grays.
row("q700-portrait", {golden = "q700-portrait", model = "q700", rom = q700, bus = scsi0, budget = 200000000,
    width = 640, height = 870, config = builtin("15in_portrait", 640, 870), response = true})

quit()
