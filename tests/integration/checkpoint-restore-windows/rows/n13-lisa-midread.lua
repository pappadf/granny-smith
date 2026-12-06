-- Lisa booting the Office System from its ProFile: save while a read is
-- accepted and its completion pending.
return {
    setup = function()
        machine.boot{model = "lisa", ram = 2048, rom = vars.ROM}
        machine.disk.insert(F"${vars.WORK}/lisa-profile.image")
    end,
    slice = 2000,
    tries = 200000,
    pending = function()
        local ev = F"${machine.scheduler.events}"
        return gs.contains(ev, "\"lisa_profile\"") and gs.contains(ev, "\"complete\"")
    end,
    after = 5000000,
}
