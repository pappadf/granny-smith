-- DAFB built-in video on the 15" Portrait at 2 grays (see config.mk).
machine.scheduler.run(600000000)
assert(machine.screen.source.width == 640, F"portrait: 640 pixels across (got ${machine.screen.source.width})")
assert(machine.screen.source.height == 870, F"portrait: 870 lines (got ${machine.screen.source.height})")
assert(machine.screen.source.depth == 2, F"portrait: the 2-gray mode (got ${machine.screen.source.depth} bpp)")
-- Leave out the menu bar (the clock, the cursor).
machine.screen.match("finder-2-grays.png", 0, 0, 20, 640)
quit()
