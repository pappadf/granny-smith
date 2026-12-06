-- Quadra 700, no disk: the boot's bus scan arms a selection time-out per
-- empty ID; save with one pending.
return {
    setup = function()
        machine.boot{model = "q700", ram = 8192, rom = vars.ROM}
    end,
    slice = 50000,
    tries = 3000,
    pending = function()
        return gs.contains(F"${machine.scheduler.events}", "\"select_timeout\"")
    end,
    after = 5000000,
}
