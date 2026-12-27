-- Display dirty-flag audit -- see config.mk.

local function audit(model, rom, budget, ram)
    machine.boot{model = model, ram = ram or 8192, rom = F"../../data/roms/${rom}"}
    machine.screen.dirty_audit = true
    local first = machine.screen.checksum()
    machine.scheduler.run(budget)
    assert(machine.screen.checksum() ~= first, F"${model}: the screen never changed, so nothing was audited")
    local misses = machine.screen.dirty_misses
    assert(misses == 0, F"${model}: ${misses} frame(s) changed outside the rows the dirty flags named")
    echo(F"display-dirty-audit ${model}: ok")
end

audit("plus", "plus-v3-4d1f8172.rom", 20000000, 4096) -- RAM frame buffer, 68000
audit("se30", "iix-iicx-se30-97221136.rom", 30000000) -- the SE/30's own VRAM
audit("iicx", "iix-iicx-se30-97221136.rom", 30000000) -- JMFB card VRAM
audit("iici", "iici-368cadfe.rom", 30000000) -- RBV, frame buffer in RAM
audit("lc", "lc-350eacf0.rom", 30000000, 4096) -- V8 VRAM
audit("q700", "q700-q900-420dbff3.rom", 60000000) -- DAFB VRAM
audit("q840av", "q840av-q660av-5bf10fd1.rom", 300000000) -- Civic VRAM
audit("pm6100", "pm6100-pm7100-pm8100-9feb69b3.rom", 400000000, 16384) -- PDM, frame buffer in RAM
audit("pm7500", "pm7500-pm8500-pm9500-96cd923d.rom", 400000000, 16384) -- Control, a host-backed PCI aperture
audit("pm7200", "pm7500-pm8500-pm9500-96cd923d.rom", 400000000, 16384) -- Platinum

quit()
