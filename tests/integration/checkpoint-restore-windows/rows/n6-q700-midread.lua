-- Quadra 700 booting System 7.1 from its hard disk: save while the 53C96 is
-- in a CPU-driven DATA IN (the bus in a data phase).
return {
    setup = function()
        machine.boot{model = "q700", ram = 8192, rom = vars.ROM}
        machine.scsi[0].bus.attach_hd(F"${vars.WORK}/q700-hd.img", 0)
    end,
    start = 100000000,
    slice = 200,
    tries = 1000000,
    pending = function()
        return gs.contains(F"${machine.scsi[0].bus.phase}", "data")
    end,
    after = 5000000,
}
