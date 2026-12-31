# Sound, camera and 3D

## 1. Sound output

The Mac's sound plays through your browser. Browsers allow a page to play
sound only after you have interacted with it, so the sound starts with your
first click or key press on the page (a link that boots straight away may
be silent until then).

There is no volume control in the emulator: use the Mac's own **Sound**
control panel (levels 0–7) and your computer's volume.

In **Real** and **Faster** the sound plays at its proper speed and pitch.
In **Max** it does not run fast: once the machine runs at more than a few
times the original's speed you hear nothing (see
[The interface](interface.md) §2).

## 2. Microphone and camera (Quadra 840AV, Centris/Quadra 660AV)

The AV Macs have a sound input and a video input. Granny Smith can connect
them to your computer's microphone and camera; the toolbar then shows a
microphone and a camera button. Your browser asks for permission the first
time.

### 2.1 Microphone

1. Click the **microphone** button ("Connect microphone to the sound
   input"). The browser asks to use the microphone.
2. Once connected, click the button again for a menu: **Disconnect
   microphone**, **System default**, or a specific input device by name.

The browser's echo cancellation, noise suppression and automatic gain are
turned off, so the Mac hears the microphone as it is. If the Mac starts
recording while nothing is connected, a notice says so. The same goes for
a microphone that goes away while the Mac is recording, because you
disconnect it, unplug it or take back the permission: the button shows it
as disconnected, and a click connects again. If the device you chose is
gone by then, the system default is used.

### 2.2 Camera

Click the **camera** button ("Connect camera to the video input") to
connect your camera, and click it again to disconnect. The Mac sees it as
a video source (for example in the Apple Video Player); the picture is
about 640 × 480.

If the camera goes away while the Mac is capturing, because you disconnect
it, unplug it or take back the permission, a notice says so: the button
shows it as disconnected, and a click connects again.

### 2.3 Speech recognition

With the microphone connected, the AV Macs' own PlainTalk speech
recognition works as on the real machines: install and turn on Speakable
Items / Speech Recognition on the Mac and speak commands such as "What day
is it?".

Say the name and the command in one breath: "Computer what day is it". After
a pause of about a quarter of a second or more after "Computer", the Mac may
answer "Pardon me?" or do nothing. How loud you speak matters much less.

## 3. 3D graphics: the Voodoo2 card

The PCI Power Macs (7500, 8500, 9500, G3) and the Network Servers can take
a **3dfx Voodoo2** 3D card: in the [New Machine dialog](new-machine.md),
**Add card** → **3dfx Voodoo2**. Games that use it (Glide or the Mac's 3D
drivers) then render through it.

The card has a **Rendering** option, a menu on its row in the dialog's
card list:

- **Software** works in any browser.
- **WebGPU** uses your graphics card. The menu is shown only when your
  browser supports WebGPU; without it the card renders in software.

The ATI Rage 128 has the same option.

A machine saved with WebGPU rendering and restored in a browser without
WebGPU falls back to software rendering.

If the browser loses its graphics card while the Voodoo2 draws with
WebGPU (a crash or reset of the browser's graphics process), the card
switches to software rendering and says so. The page then keeps WebGPU
off in that browser tab, even after a **Reload** and **Resume**: the
restored machine draws in software, with a note saying so, instead of
failing the same way again. To try WebGPU again, open the emulator in a
new tab or restart the browser.

## 4. Display requirements

The emulator draws the Mac's screen with WebGL 2. If the browser cannot
provide it, or its graphics stop working, the page is replaced by a short
explanation — for example **WebGL 2 is required** or **The browser’s
graphics stopped working** — with what to try and a **Reload** button. See
[Troubleshooting](troubleshooting.md) §1 for each message.

## 5. Recording the screen and sound

The **Record** button on the toolbar (●) records the Mac's screen and
sound to a video file, exactly as the Mac drew them: nothing is lost to
compression, and the recording follows the Mac's own clock, so it plays at
the original's speed whatever the speed mode (§2 of
[The interface](interface.md)). A paused machine records nothing; Max
speed records the same video, only sooner.

1. Click **Record**, choose the options if you want others than last
   time — the frame rate (**Full Rate (60 fps)**, **Half Rate (30 fps)**,
   **Quarter Rate (15 fps)**) and **Record Sound** — and click **Start
   Recording**. The status bar shows a red dot, the time recorded and the
   file's size.
2. Click the red stop button to finish. A notice names the file, with
   **Download** (saves it to your computer), **Export MP4…** (below) and
   **Show in Files** (the Filesystem tab, where every recording is kept, in
   `/opfs/recordings/`).

The file is a Matroska video (`.mkv`). It plays in VLC, mpv and ffplay,
and YouTube takes Matroska uploads; browsers, QuickTime Player and phones do
not play it.

**Export MP4…** makes the version that plays everywhere: an `.mp4` with
H.264 video and AAC sound, made by the browser itself from the recording.
It is in the notice when a recording finishes, and in the Filesystem tab on any
`.mkv` (right-click it).

1. Choose the size: the recording's own (a Plus at 512 × 342) or two,
   three or four times that, with every Mac pixel a sharp square. At the
   recording's own size a one-pixel coloured detail is slightly softened
   (MP4 video stores colour at half resolution; black-and-white screens are
   not affected). YouTube gives small videos its lowest quality, so for an
   upload choose 2× to 4×, or upload the `.mkv` itself.
2. Click **Export**. A bar shows the frames done; **Cancel export**
   stops and removes the partial file, **Hide** lets it carry on while you
   use the emulator (the machine keeps running, and you can record again).
3. When it is done, a notice offers **Download**. The `.mp4` is kept
   beside the recording in `/opfs/recordings/`. Exporting the same recording
   again, at another size say, keeps the first and numbers the new one
   (`name (2).mp4`); delete those you no longer need in the Filesystem tab.
   A recording that went on
   in several files (**-2**, **-3**) gives one `.mp4` for each.

What the export can do depends on the browser. Chrome and Edge on Windows
and macOS, and Safari 26 or later, export picture and sound. Where the
browser has no AAC encoder (Chrome and Edge on Linux) the sound is Opus,
which plays in Chrome, Edge, Firefox and current Safari; where it has no
sound encoder at all (Safari before 26) the MP4 has no sound, and the
dialog says so. A browser that cannot encode H.264 at all shows **Export
MP4…** greyed out; hover over it for the reason. There, and for a
recording made with the headless emulator, ffmpeg does the same job; this
command also scales up four times with square pixels:

```bash
ffmpeg -i plus.mkv -vf scale=iw*4:ih*4:flags=neighbor -c:v libx264 -crf 16 -pix_fmt yuv420p -c:a aac -b:a 160k -movflags +faststart plus.mp4
```

Good to know:

- **Hiding the tab** (switching tabs, minimising, closing) finishes the
  file at once, so it is complete even if the browser then closes the
  tab. When you come back, the recording carries on in a new file named
  with **-2**, **-3** and so on; **Download** saves all of them.
- **Reloading the page** can cut off the last second or so of the
  recording; the rest of the file is there and plays.
- **A new screen size** the recording cannot hold (a larger resolution,
  or thousands of colours after a recording started in 256), and starting
  a different machine, also carry on in a new file.
- **Dropped frames**: when your computer cannot keep up, a frame is
  repeated instead, and the status bar counts it. The sound stays in
  step. Half or quarter rate needs less.
- **3D and GPU-drawn screens** (the Voodoo2 or Rage 128 with WebGPU
  rendering) are recorded at half rate at most.
- If the page shows that browser storage could not be opened, a
  recording is lost when the page closes: download it first. A notice
  says so when you start.
