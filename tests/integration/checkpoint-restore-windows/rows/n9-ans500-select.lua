-- Network Server: Open Firmware's probe-scsi1 over an empty fast/wide bus
-- selects every ID; save with a 53C825A select-timeout pending.
mac = dofile("../../lib/mac.lua")
dofile("../../lib/ans.lua")
return {
    setup = function()
        ans_boot_serial("ans500", 32768)
        ans_send("probe-scsi1")
        machine.board.pci_bridge[0].gc.serial.a.receive("\r")
    end,
    slice = 5000,
    tries = 400000,
    pending = function()
        return gs.contains(F"${machine.scheduler.events}", "select-timeout")
    end,
    after = 5000000,
}
