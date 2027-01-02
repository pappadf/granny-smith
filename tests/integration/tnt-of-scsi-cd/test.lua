-- The 8500's Open Firmware opens a CD-ROM on the 53C94 and a disk on the MESH
-- (see config.mk).
local CD = "../../data/apps/mactest_pro_ppc_dec_1998.iso"

-- Open Firmware stops at its prompt, its console on the modem port
assert(machine.boot{model = "pm8500", ram = 32768, rom = vars.ROM,
    config = "{\"model\":\"pm8500\",\"nvram\":{\"auto-boot?\":\"false\",\"input-device\":\"ttya\",\"output-device\":\"ttya\"}}"})
local gc = machine.board.pci_bridge[0].gc
assert(gc.scsi[0].bus.attach_cdrom(CD, 3), "the CD did not attach")
assert(gc.scsi[1].bus.attach_hd("../../data/systems/system_7_6_170mb_24ac.img", 0), "the disk did not attach")
local tty = gc.serial.a

-- What it prints up to its next prompt
local function answer(what)
    local s = ""
    for _ = 1, 400 do
        machine.scheduler.run(10000000)
        s = s .. tty.sent()
        if s:find("0 > ", 1, true) then return s end
    end
    error(what .. ": no Open Firmware prompt")
end
answer("startup")

-- open-dev leaves the instance, 0 when the device would not open
for _, path in ipairs{"scsi/@3,0", "scsi/@3,0:0", "scsi-int/@0,0", "scsi-int/@0,0:0"} do
    tty.receive(F"\" ${path}\" open-dev .\r")
    local s = answer(path)
    local ihandle = s:match("(%-?%x+)  ok")
    assert(ihandle, path .. ": no answer from open-dev: " .. s)
    assert(ihandle ~= "0", "Open Firmware could not open " .. path)
    echo(F"${path}: open (${ihandle})")
end
quit()
