-- Integration test: Plus MacTest
-- Boots Macintosh Plus from MacTest floppy, deselects unsupported tests,
-- runs the hardware test suite, and verifies each stage via screenshot match.

-- Boot to MacTest UI
machine.scheduler.run(50000000)
machine.screen.match("mactest-booted.png")

-- Deselect short RAM test: drag from (100, 10) to (100, 90)
machine.input.mouse.move(100, 10)
machine.scheduler.run(2000000)
machine.input.mouse.click(true)
machine.scheduler.run(2000000)
machine.input.mouse.move(100, 90)
machine.scheduler.run(2000000)
machine.input.mouse.click(false)
machine.scheduler.run(2000000)

-- Deselect logic board 2 test: drag from (100, 10) to (100, 75)
machine.input.mouse.move(100, 10)
machine.scheduler.run(2000000)
machine.input.mouse.click(true)
machine.scheduler.run(2000000)
machine.input.mouse.move(100, 75)
machine.scheduler.run(2000000)
machine.input.mouse.click(false)
machine.scheduler.run(2000000)

-- Deselect serial loopback test: drag from (100, 10) to (100, 125)
machine.input.mouse.move(100, 10)
machine.scheduler.run(2000000)
machine.input.mouse.click(true)
machine.scheduler.run(2000000)
machine.input.mouse.move(100, 125)
machine.scheduler.run(2000000)
machine.input.mouse.click(false)
machine.scheduler.run(2000000)

-- Deselect SCSI loopback test: drag from (100, 10) to (100, 140)
machine.input.mouse.move(100, 10)
machine.scheduler.run(2000000)
machine.input.mouse.click(true)
machine.scheduler.run(2000000)
machine.input.mouse.move(100, 140)
machine.scheduler.run(2000000)
machine.input.mouse.click(false)
machine.scheduler.run(2000000)

-- Click START button at (340, 210)
machine.input.mouse.move(340, 210)
machine.scheduler.run(2000000)
machine.input.mouse.click(true)
machine.scheduler.run(2000000)
machine.input.mouse.click(false)

-- Logic test completes within ~1M instructions of clicking START
machine.scheduler.run(2000000)
machine.screen.match("mactest-logic.png")

-- Floppy test completes within ~7M instructions of logic match
machine.scheduler.run(8000000)
machine.screen.match("mactest-floppy.png")

-- Success screen within ~24M instructions of floppy match
machine.scheduler.run(25000000)
machine.screen.match("mactest-success.png")

quit()
