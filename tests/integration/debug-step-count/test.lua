-- machine.debug.step(n) advances instr_count by exactly n, paced and at every
-- accelerated speed (see config.mk).
local function check(speed)
    for _, n in ipairs{1, 1, 1, 1, 10, 100, 1000, 100003} do
        local before = machine.cpu.instr_count
        machine.debug.step(n)
        local ran = machine.cpu.instr_count - before
        assert(ran == n, F"${machine.id} ${speed}: step(${n}) ran ${ran}")
    end
end

local function check_machine()
    machine.scheduler.mode = "paced"
    check("paced")
    for _, speed in ipairs{1, 2, 4, 8} do
        machine.scheduler.mode = "accelerated"
        machine.scheduler.speed = speed
        machine.scheduler.run(1000000)
        check(F"${speed}x")
    end
    echo(F"${machine.id}: every step exact")
end

check_machine()
machine.boot{model = "pm6100", rom = F"${vars.TEST_DATA}/roms/pm6100-pm7100-pm8100-9feb69b3.rom"}
check_machine()
quit()
