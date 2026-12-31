-- Cold boot of an installed Windows NT 4.0 on an Apple Network Server 500
-- with the PRODUCTION ROM -- Open Firmware 1.1.22, the one every Network
-- Server shipped with.  ans-nt-installed-boot is the same boot on the 2.26NT
-- ROM Apple built for NT.
--
-- WHY A ROW OF ITS OWN.  powermac-nt-hal's firmware (arcfw, an XCOFF the
-- ROM's own xcoff-loader starts) takes nothing from the 2.26NT ROM: the
-- firmware stays big-endian on both ROMs and the floppy's stage0
-- switches the machine to little-endian itself (no NVRAM setting), the
-- floppy's scripts map through /chosen's mmu instance instead of pe-loader's
-- map-space, and the ARC firmware walks
-- FAT and ISO 9660 itself and reads the disk raw, because this ROM's
-- fat-files stops one directory down and its partition instances open and
-- then answer 0 bytes to every read.  This row proves the NT ROM is not
-- required, and it is the boot a person with a real Network Server and no
-- ROM dump can make.
--
-- WHAT IT EXERCISES IN THE EMULATOR that the 2.26NT row does not: this
-- ROM's POST, its xcoff-loader laying out a big-endian XCOFF, and its client
-- interface and device tree as the floppy's stage0 reads them before it
-- switches the 604 and the bridges to little-endian.  The rungs, the disk and the goldens are
-- ans-nt-installed-boot's (lib/nt.lua, nt_installed_boot_rungs):
--
--   B1  the production firmware reaches `0 >` on ttya
--   B2  the firmware is big-endian and little-endian? is false, as shipped
--   B3  bootdisk.of starts arcfw, OSLOADER loads the kernel, NT runs on the HAL
--   B4  the logon screen
--   B5  Ctrl+Alt+Del, Return: Administrator is on the desktop
--
-- BUDGET.  4.6 G instructions to the desktop, against 6.0 G on the 2.26NT
-- ROM: this ROM's POST is the shorter.  The desktop golden holds the taskbar
-- clock at 9:00, which turns to 9:01 some 2.4 G after the desktop is complete.

local mac = dofile("../lib/mac.lua")
dofile("../lib/ans.lua")
dofile("../lib/nt.lua")

local nt_rom = "../../data/roms/ans500-ans700-962f6c13.rom"
local nt_disk = "../../data/systems/winnt_4_0_ppc_ans_512mb_hal5663262.img"
local nt_floppy = "../../data/systems/ans_nt_boot_floppy_9b7f7b7.img"

if mac.have_media(nt_rom) and mac.have_media(nt_disk) and mac.have_media(nt_floppy) then
    nt_installed_boot_rungs(nt_rom, nt_disk, nt_floppy, "ans-nt-stock-boot", "nt-logon.png", "nt-logon-information.png", "nt-desktop.png")
else
    mac.skip_test("ans-nt-stock-boot (the installed NT disk or the boot floppy is not in tests/data -- gs-test-data 065c46e or later; run scripts/fetch-test-data.sh)")
end

quit()
