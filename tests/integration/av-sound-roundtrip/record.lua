-- Drive the guest's own recorder through the shipped GUI, then dump what it
-- plays back so compare.py can measure it against the input.
--
-- Boot to the Finder -> Apple menu -> Control Panels -> Sound -> "Alert
-- Sounds" -> "Add..." -> Record -> Stop -> Play.  Cancel at the end so the
-- sound is never added to the System file (the disk image stays pristine;
-- GS_STORAGE_CACHE keeps the deltas out of tests/data in any case).
local mac = dofile("../lib/mac.lua")

local av_rom = "../../data/roms/q840av-q660av-5bf10fd1.rom"
local av_hd = "../../data/systems/system_7_1_77mb_av.img"
-- Synthesized, not recorded, and NON-COMMERCIALLY licensed: see
-- speech/NOTICE in gs-test-data.  Conditioned to the PlainTalk microphone
-- contract, so it is exactly the shape a real mic would deliver.
local utterance = "../../data/speech/sr-what-day-is-it.wav"

machine.boot{model = "q840av", ram = 16384, rom = av_rom}
machine.rtc.time = 3000000000
machine.scsi.bus.attach_hd(av_hd, 0)
machine.board.psc.sound.audioin.monitor = true
machine.board.psc.sound.audioin.source = "wav"
machine.board.psc.sound.audioin.load(utterance)
assert(machine.board.psc.sound.audioin.connected, "roundtrip: the WAV source is not connected")
machine.scheduler.run(600000000)
mac.wait_stable(1500000000)

-- Volume up: the disk ships at 0, and the playback would be silent for a
-- reason that has nothing to do with the recording.
machine.input.mouse.move(50, 50, "global")
mac.run_ticks(30)
machine.input.mouse.move(14, 8, "global")
mac.run_ticks(20)
machine.input.mouse.click(true)
mac.run_ticks(40)
machine.input.mouse.move(70, 150, "global")
mac.run_ticks(30)
machine.input.mouse.click(false)
mac.run_ticks(400)
mac.check("goldens/01-control-panels.png")
mac.double_click(104, 131) -- the Sound cdev icon
mac.run_ticks(600)
mac.check("goldens/02-sound-cdev.png")
machine.input.mouse.move(173, 205, "global")
mac.run_ticks(20)
machine.input.mouse.click(true)
mac.run_ticks(15)
machine.input.mouse.move(173, 165, "global")
mac.run_ticks(15)
machine.input.mouse.move(173, 128, "global")
mac.run_ticks(15)
machine.input.mouse.click(false)
mac.run_ticks(300)

-- "Add..." opens the standard SndRecord dialog (Record/Stop/Pause/Play).
mac.click(261, 240)
mac.run_ticks(600)
mac.check("goldens/03-record-dialog.png")

-- REWIND IMMEDIATELY BEFORE RECORDING.  The WAV source is consumed by any
-- input DMA, and this disk's PlainTalk extensions open the input during
-- startup — load it at boot and the utterance is long gone by the time the
-- dialog is up, leaving the recorder nothing but the codec's dither. That
-- reads as a healthy full-scale recording, because the AGC amplifies it.
machine.board.psc.sound.audioin.load(utterance)
machine.board.psc.sound.audioin.rewind()
local samples_before = machine.board.psc.sound.audioin.samples


mac.click(138, 152) -- Record
mac.run_ticks(20)
assert(machine.board.psc.sound.in_enabled, "roundtrip: input DMA not running while recording")

-- Sample the meter ACROSS the take, not after it.  machine.board.psc.sound.audioin.peak is
-- a rolling quarter-second window, so reading it once at the end reports
-- the silence after the utterance ended and reads as a dead source however
-- well the recording went — which is exactly the wrong conclusion to draw,
-- and the one this test drew first.
local heard_peak = 0
local ticks_left = 400
while ticks_left > 0 do
    mac.run_ticks(20)
    ticks_left = ticks_left - 20
    if machine.board.psc.sound.audioin.peak > heard_peak then heard_peak = machine.board.psc.sound.audioin.peak end
end
assert(machine.board.psc.sound.audioin.samples > samples_before, "roundtrip: no samples pulled from the WAV while recording")
assert(heard_peak > 1000, F"roundtrip: the source peaked at only ${heard_peak} counts across the take — the utterance never reached the codec")
echo(F"@@RECORD heard_peak=${heard_peak}")
mac.click(174, 152) -- Stop
mac.run_ticks(200)
-- The dialog after Stop: the recorded sound's duration is drawn here, so
-- this golden pins that the guest believes it stored something.
mac.check("goldens/04-recorded.png")

-- Play it back with the capture running: this is the host's ear on what the
-- guest actually stored.
machine.board.psc.sound.capture.start()
mac.click(248, 152) -- Play
mac.run_ticks(400)
assert(machine.dsp.emr == 0x8000, F"roundtrip: emr=${machine.dsp.emr:04x} after playback — kernel died")
machine.board.psc.sound.capture.stop(F"${vars.WORK_DIR}/playback.wav")
echo(F"@@PLAYBACK frames=${machine.board.psc.sound.capture.frames} peak=${machine.board.psc.sound.capture.peak}")

mac.click(377, 169) -- Cancel — never Save
mac.run_ticks(100)
quit()
