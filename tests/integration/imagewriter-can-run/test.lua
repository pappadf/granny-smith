-- See config.mk.

local PLUS = F"${vars.TEST_DATA}/roms/plus-v3-4d1f8172.rom"
machine.boot{model = "plus", rom = PLUS, config = "{\"options\":{\"imagewriter\":\"imagewriter2\"}}"}
local p = machine.printer

-- Twenty 0x18 graphics columns in one feed with the text before and after:
-- one document.
p.feed("Line one\r\n")
p.feed("\x1bG0020" .. string.rep("\x18", 20) .. "\r\nLine three\r\n")
p.eject()
assert(p.jobs == 1, F"graphics columns of 0x18 split the job (jobs ${p.jobs})")

-- Sixteen CANs taken as commands, after something printed: two documents.
p.feed("Job A\r\n" .. string.rep("\x18", 16) .. "Job B\r\n")
p.eject()
assert(p.jobs == 3, F"a CAN run did not start a new job (jobs ${p.jobs})")

echo("PASS: imagewriter-can-run")
quit()
