-- Integration test: the 8•24 GC on every monitor it drives.  See config.mk.
--
-- Each cell boots the IIcx with the GC's genuine declaration ROM, the given
-- monitor on its connector and a boot mode, runs System 7.0.1 from floppy to
-- the Finder and checks the card's raster: the monitor's geometry and depth,
-- the configuration PrimaryInit chose (the config code it keeps in slot
-- PRAM, $49's low three bits) and the picture.
local mac = dofile("../lib/mac.lua")

local function cell(mode, w, h, depth, config, ref)
    machine.boot{model = "iicx", ram = 8192, video_card = "824gc", video_mode = mode, rom = vars.ROM}
    machine.floppy.drive[0].insert("../../data/systems/System_7_0_1.image")
    machine.scheduler.run(300000000)
    mac.wait_stable(600000000)
    local s = machine.screen.source
    assert(s.width == w and s.height == h, F"${mode}: raster ${s.width}x${s.height}, want ${w}x${h}")
    assert(s.depth == depth, F"${mode}: depth ${s.depth}, want ${depth}")
    assert((machine.rtc.pram.peek(0x49) & 7) == config,
           F"${mode}: PrimaryInit chose configuration ${machine.rtc.pram.peek(0x49) & 7}, want ${config}")
    mac.check(ref)
    mac.report_row("7.0.1", "824gc", F"fd-boot ${mode}")
end

cell("gc_13in_rgb_8bpp", 640, 480, 8, 6, "gc-13in-rgb-640x480x8.png")
cell("gc_12in_rgb_8bpp", 512, 384, 8, 2, "gc-12in-rgb-512x384x8.png")
cell("gc_15in_bw_1bpp", 640, 870, 1, 1, "gc-15in-bw-640x870x1.png")
cell("gc_832x624_8bpp", 832, 624, 8, 5, "gc-16in-rgb-832x624x8.png")
cell("gc_21in_rgb_4bpp", 1152, 870, 4, 7, "gc-21in-rgb-1152x870x4.png")
cell("gc_21in_mono_1bpp", 1152, 870, 1, 3, "gc-21in-mono-1152x870x1.png")
cell("gc_ntsc_8bpp", 512, 384, 8, 4, "gc-ntsc-512x384x8.png")
cell("gc_640x480_8bpp", 640, 480, 8, 0, "gc-pal-640x480x8.png")

quit()
