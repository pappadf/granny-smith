# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Added
- **Every monitor on the Display Card 8•24 GC** — the generic (built-in) video ROM offers what Apple's does: the 12", 13", 16" and 21" RGB, the 15" Portrait, the 21" two-page and the NTSC and PAL encoders, at each one's depths up to millions of colors. Both ROMs offer the encoders' full frames too (NTSC 640 × 480, PAL 768 × 576). (#154)
- **Screen recording** — the toolbar's **Record** button (or `recorder.start` / `recorder.stop`, and `--record=PATH` headless) records the Mac's screen and sound to a lossless Matroska file (`.mkv`, ZMBV video, FLAC sound) on the guest's own clock, so a recording plays at the original's speed whatever the speed mode and a paused machine records nothing; at full, half or quarter rate, with the monitor's colour response applied. The status bar shows the time recorded, the file's size and any dropped frames. Hiding the tab finishes the file at once and carries on in `name-2.mkv` when it is shown; a new screen size or another machine also starts a new file, and a checkpoint load that fits is a cut in the same one. Coding runs on a recorder thread of its own; headless recordings block on a full buffer, so they are byte-for-byte reproducible. `recorder.inspect`, `recorder.extract` (a frame to PNG, the sound to WAV) and `recorder.find` read recordings back (`docs/internals/core/record/record.md`, `docs/user/sound-and-video.md` §5; the formats in `docs/reference/formats/zmbv.md`, `flac.md` and `matroska.md`).
- **Export MP4** — a finished recording's notice and the Files tab's menu on any `.mkv` export it to an `.mp4` (H.264, and AAC or Opus sound) made in the browser with WebCodecs, at 1× to 4× with square pixels, in a worker while the machine runs on. Where the browser has no H.264 encoder the entry is greyed out with the reason and an ffmpeg command that does the same.
- **Lua is the script language** — Lua 5.4 is embedded (`third-party/lua/`, MIT) and the object tree is bound to it (`src/core/lua/`, `docs/internals/core/lua/lua.md`): a `.lua` file given to `script=`, `include` or `shell.script_run` runs on it, `shell.lua(text)` runs source text, and the integration tests and their libraries are Lua (`tests/integration/lib/mac.lua`; `scripts/script-to-lua.py` converted the corpus). The tree's root children are globals; `machine.boot{model = "plus", rom = vars.ROM}` passes named arguments as a trailing table; tree errors are Lua errors.
- **EtherTalk on the Quadra 840AV and Centris/Quadra 660AV** — the built-in Ethernet works: choose "EtherTalk Built In" in the Network control panel and the Chooser finds Granny Smith's AppleShare server over Ethernet. The AV MACE is now a real controller fed by the PSC's Ethernet DMA channels (transmit, and the chain-buffer receive model Apple's driver programs), so `.ENET` passes its three loopback self-tests and opens; the emulated AppleTalk network speaks EtherTalk Phase 2 (ELAP, AARP, extended DDP) on the machine's Ethernet port. The AV and TNT boards' MACE is one shared Curio core (`core/peripherals/mace.c`). The address PROM's checksum, which had kept `.ENET` from ever reaching the chip, is fixed.
- **Smaller `.dmg` images on request: the xz codec** — `files.convert`, `image.export`, `disk.export` and `files.udif_open` take `codec="xz"` and write LZMA chunks (hdiutil's ULMO), 14–16% smaller than the default on system disks, at about zlib level 9's encoding speed. They decode about four times slower and open in macOS 10.15 and later (not in 7-Zip or dmg2img), so the default, and every image the web app stores, stays zlib.
- **bzip2, LZFSE and LZMA disk images (UDBZ, ULFO, ULMO `.dmg`)** — every compressed UDIF format hdiutil writes now attaches, boots, verifies and converts, as ADC (UDCO) and zlib (UDZO) images already did. The decoders are the emulator's own, in a new codec library (`src/codec`) that now holds every compressor, decompressor and checksum in the tree: the DEFLATE that peeler's zip and gzip, the UDIF and QCOW2 readers, and the PNG, PDF and UDIF writers each used from different places is one implementation, and zlib streams are now checked against their Adler-32 trailer.
- **Apple QuickDraw 3D Accelerator Card** (`pci_card="qd3d"`) — the 1995 PCI rendering co-processor, for the TNT and other PCI Power Macs. Apple's own driver and RAVE plug-in drive it unmodified: QuickDraw 3D lists the "Apple PCI Hardware" engine, and Gerbils!, TextureEyes, HAVOC and Sneak3view render through the card — Gouraud, trilinear-textured and bitmap primitives, depth-sorted translucent layers and CSG, written by the card's own DMA into the screen at millions or thousands of colours. Like the Voodoo2 it renders on a worker thread of its own (`raster=thread`; `sw` and `null` per boot), byte-identical to the inline renderer.
- **Rage 128 WebGPU takeover** — the ATI Rage 128 GL's 3D engine can draw on the browser's GPU: the card's Rendering option (`raster=webgpu`, or the `rage128_webgpu` kind), offered where the page has a WebGPU device. Triangles, textures, the combine stages, fog, Z and blending run on the GPU; its colour and Z buffers stay there, read back by rows when anything else touches their VRAM, and a scanned-out GPU buffer is presented straight from the GPU. Points, lines, stencil, ROP3s and the like stay on the software rasteriser.
- **MOOF floppy images** — Applesauce `.moof` bitstream (and flux) captures of 400K and 800K Mac disks insert, boot and browse like any floppy image. The IWM and SWIM read each captured track as recorded, weak bits included, while the image's sectors serve everything else; `disk.export` to a `.moof` name writes one, and a capture marked write-protected inserts read-only.

### Changed
- New Machine: a display card on the generic video ROM and the same card on Apple's are two cards. Loading Apple's ROM lists the second one and no longer changes the card that is already chosen, nor the SE/30's **Video ROM** option.
- **New Machine** opens on the Power Macintosh 7500 for the ROM it shares with the 8500 and 9500, instead of the 9500, which has no built-in video. A ROM of several models now always preselects the one that dropping it on the page starts.
- Loading a checkpoint while a Mac is on, from the Checkpoints tab or by dropping a saved state on the display, asks first, as Shut down does.
- The question after a reload says that **Start fresh** deletes what the Mac wrote to its disks.
- New Machine no longer offers Thousands and Millions of colors as the video mode to start in on a Macintosh II, IIx and IIcx, which can't start in them.
- Fit keeps a screen at 100 % when it misses that by an eighth or less, as the Lisa's often does, and lets it scroll, instead of going to 50 %.
- **New Machine** says so when the chosen Mac OS X volume is on a SCSI disk, which it can't start from.
- **Save to computer…** and **Export as raw image…** on a disk that is in a drive save it with everything the Mac wrote to it, not as it was first loaded. The Mac can go on using the disk meanwhile: the file is the disk of one moment.
- A link that names its disk drives in the old way (`storage=ata0:0:hd`) stops with a message instead of starting the Mac without them.
- A hard disk dropped on a Mac that has none is connected, and a Mac waiting at the blinking “?” starts from it. When the Mac already has one, a notice says the dropped disk is only stored, and what to do.
- Home says that a ROM is needed while none is stored.
- New Machine says when the floppy chosen is not a startup disk.
- **0** in the Logs panel's Levels drawer takes a class or part back to its default unless its part is raised, so a profile loaded later can raise it.
- **Faster 68K Macs** — the predecoded 68K core does less work around each instruction and runs a compare together with the branch behind it: the core alone is 4–20% faster on Mac software in Chromium, depending on the software and the computer; A/UX gains nothing, and the whole web app gains less (`docs/internals/core/cpu/predecode.md` §3.5, §3.8).
- **The shell's own script language is gone: every script and every terminal line is Lua** — the terminal, the headless REPL and the daemon read a line as a **command line** when it starts with a tree path, a command word or `$alias` (`machine.floppy.drive[0].insert disk.img writable=true`, `scheduler.run 20000000`, `machine.cpu.d0 = 0x1234`, `ls /tmp` — argument mode as before, with `"${expr}"`, `'raw'`, `(expr)` and `$alias` arguments), and as Lua otherwise (`x = machine.cpu.pc + 4`, `for i = 1, 3 do … end`); an unfinished Lua block waits for its next line. `let`, `def`, `if … { }`, `include` and `.script` files are gone, and so are `shell.functions` and the `alias NAME = PATH` and `command NAME = PATH` lines (`shell.alias.add` and `shell.command.add` declare them); `shell.eval` runs Lua, `shell.keywords` lists Lua's keywords, `script=` takes a `.lua` file. Breakpoint conditions are Lua expressions (`$pc`, `&&`, `||`, `!=` still read as before) and logpoint messages keep their `${expr}` / `$value` templates. `scripts/script-to-lua.py` converts an old `.script` file (`docs/internals/core/lua/lua.md`).
- **Scripts run on the emulator thread, as coroutines** — the job thread is gone: a script is a task the mailbox drain resumes, suspended while a run it started or an I/O call it made is in flight and between 4 ms time slices, so a tree call is a plain call (no hand-off to another thread per access) and a computing script leaves the machine running. Requests, cancel, Ctrl-C and the job's output records are unchanged (`docs/internals/core/job/job.md`). `--jobs=inline` is accepted and ignored.
- **A PCI display card's monitor is chosen one way: the configuration's display** — `displays.<slot>.monitor` picks the monitor on a Mach64 GX, Rage 128 or 54M30 (as on a NuBus card), checked against the card's own monitor list; the `monitor=` card option (`pci_option="monitor=…"`, a `slots=` entry's `monitor=`) is gone and rejected like any unknown option. The Mach64's monitors now take the catalogue's names (`13in_rgb`, `multiscan_15`, `multiscan_17`, `multiscan_20`, `21in_rgb`, as `machine.pci.slot[N].card.monitor.id` reports them; the G3's built-in Rage Pro too). The Rage 128's VGA monitor without DDC is a monitor of its own (`vga_noddc`), offered in the Monitor picker, and a Rage 128 with no monitor plugged in now has no cable instead of a VGA monitor. The 9500's stand-in Control video and the 7500/8500's built-in port take their monitors from Control's own list.
- **Faster compressed disk images, and one home for every codec** — zlib (UDZO `.dmg`, zip, gzip, QCOW2, PNG) decodes 1.7–4× faster and bzip2 (UDBZ) 1.1–1.7× faster, so a compressed system disk boots and converts sooner. The StuffIt, Compact Pro and BinHex methods, System 7 compressed resources and the checkpoint file's run lengths moved into the codec library beside them (`src/codec`), so every compressor and decompressor in the tree is now one decoder interface that stops wherever its reader's buffer fills, and peeler only parses containers: each archive fork it streams is one of those decoders (gzip among them, now checking each member's header CRC too), and a BinHex file's forks now decode as far as they are read, like every other archive's, instead of the whole file at once.
- **The periodic `[status]` line on the Terminal is off by default** — `log.status_every` starts at 0; set it to a number of seconds for the machine watch's status line (run state, PC, MIPS, disk I/O, Mac OS Ticks and application, screen, alerts), or call `log.status` for one line now. The watch's own alerts (a Mac OS system error, frozen Ticks, a stuck CPU, a blocked emulator thread) are unchanged.
- **Faster bus-master writes into device memory** — a PCI card's DMA into another device (the QuickDraw 3D card's frames into the built-in video's VRAM) resolves each page once instead of taking the slow path per byte; same bytes, same order.

### Fixed
- A checkpoint saved while the Mac ran below its original speed loads again.
- Restarting in Faster no longer hangs or misboots a Mac whose ROM measures its own clock: the speed stays at 1x until the Mac first reads a disk.
- Pausing the Mac, and the Mac switching itself off (Special > Shut Down), now save a background checkpoint, so a reload loses nothing.
- A Mac that was switched off when it was saved comes back switched off.
- Sound on the Plus no longer crackles in Faster, and Max is silent instead of playing fragments.
- A saved state whose contents were damaged is refused, with the reason, instead of being loaded.
- `machine.shutdown` in the Terminal leaves the page as the toolbar's Shut down does.
- A speed set from the Terminal or the System panel shows in the toolbar.
- Resuming a Power Mac G3 saved before its screen was on no longer says it has no display.
- Running or stepping a Mac that switched itself off says so, and the Debug panel greys those buttons.
- An autosave keeps the name you gave it after a Resume; a Create Checkpoint cut short is cleaned up at the next start; a double click creates one checkpoint.
- The tooltip of Max says that there is no sound.
- LC, LC II, LC III, LC III+, Classic II and Color Classic: an alert sound no longer freezes System 7.5 and later.
- Macintosh II and II FDHD: Restart brings the Mac back instead of a black screen.
- SE/30, IIx, IIcx and II FDHD start with 64 MB of memory. The Macintosh II no longer offers 16 MB and more, which its ROM can't start with.
- Compact Macs: Special › Restart comes back with System 7.1 and 7.5 too (Plus, SE FDHD, Classic).
- A CD can be ejected in the Mac with the AppleCD SC Plus, the drive most 68k Macs come with.
- LC III: a key held or pressed while the Mac starts (Shift for no extensions) no longer freezes it.
- SE FDHD: opening a 1.4 MB floppy that was inserted together with an 800K one while the Mac was starting no longer freezes it.
- The Macintosh 512K enhanced starts with revision 1 of the Plus ROM too.
- The New Machine dialog and the guide say that a Macintosh Plus with ROM revision 1 or 2 can't start from a hard disk.
- Images tab: a CD ejected in the Mac no longer stays marked as inserted.
- LC 475, LC 575 and Quadra 605: the Mac's clock shows the present time instead of 1904.
- Holding the mouse button while the Mac starts ejects the floppy on ADB Macs (SE and later) too.
- Macintosh Display Card 24AC with the generic video ROM in a II, IIx or IIcx: Thousands and Millions work, and the Mac starts again at that depth.
- Macintosh Display Card 24AC with Apple's ROM: another resolution picked in Mac OS shows right, also after a restart, and 16 colours and 16 grays no longer give a wrong or white picture.
- Macintosh II Video Card with the generic video ROM: Power Macintoshes no longer bomb while starting.
- Macintosh Display Card 8•24 GC with 32-bit addressing: text, icons and window controls are drawn again, also with more than 16 MB.
- Platinum appearance: the machine's name in the status bar is no longer cut in half.
- **Serial ports of the PCI Power Macs.** With Mac OS 8.1, opening a serial port of a Power Macintosh 7500, 8500 or 9500, an ImageWriter print included, no longer freezes the Mac.
- **Moving the mouse during a file copy.** A Power Macintosh 6100, 7100 or 8100 no longer stands still when the mouse is moved while files are copied to or from a shared folder.
- **Large partitioned disks.** A partitioned hard disk with a volume over 4 GB and no Mac OS 9 driver, such as an installed Mac OS X 10.1, is attached again, as it is; a notice says that Mac OS 9 needs a driver on it.
- **Mac OS 9 from an ATA disk.** A beige Power Macintosh G3 starts Mac OS 8 or 9 from an ATA disk that New Machine names as the startup disk, instead of staying on a black screen.
- **Mouse in Linux.** A quick mouse movement in Debian and other Linux systems on a Macintosh with ADB moves the pointer the right way and the whole way.
- **Windows NT on the Network Server** shows the mouse pointer.
- **Power Macintosh G3 with the Rev A ROM.** Mac OS 9.2.1 starts without "The application 'Finder' has unexpectedly quit".
- **Folders can be made on, and copied to, the Shared folder from System 7 and later** — both failed with "an error of type -50".
- **Files can be copied to the Shared folder over EtherTalk** — every copy ended in "a disk error occurred".
- **AppleTalk is as fast as LocalTalk from System 7** — file copies, printing and opening files on the Shared folder waited two thirds of a second for almost every packet.
- **LaserWriter: printing works again after its interpreter could not be loaded** — the page says so at once, and the next print tries again; it stayed broken until the page was reloaded.
- **A Power Macintosh G3 with Mac OS 9 reads the Shared folder at normal LocalTalk speed** — it managed a few hundred bytes a second.
- **Internet Archive volumes: a Mac no longer stands still for minutes when archive.org does not answer** — a request is given up after 30 seconds of silence, and the page says why a folder or file could not be opened, also when there is no network.
- **A Power Macintosh G3 with Mac OS 9 can print to the Virtual LaserWriter** — every print ended in "a PostScript error".
- **ImageWriter: pages are whole after `paper` is changed** — the next print lost its top or bottom and every later one started in the middle of a sheet.
- **New Machine's AppleTalk "Inactive" works with System 7 and later** — the Mac started with AppleTalk on and the printer port taken.
- **LaserWriter: the notice says when a PostScript error ended a job** — a document cut short was announced like a whole one.
- **Internet Archive volumes: deleting `/opfs/afp-remote` in the Filesystem panel frees the space** — it failed with "Deleted 0/1" and left the volumes empty. The folder can no longer be renamed or moved, nor can `/opfs/recordings`.
- **Internet Archive volumes: Shareware Games under V and Z open like the other letters** — each game was a StuffIt archive the Mac could not open.
- **The LaserWriter driver of System 3.2 prints** — it waited at "status: processing job" for ever.
- **ImageWriter documents carry the printing application's name under System 7.5** — every one was called "Finder".
- **A Mac resumed in the middle of a LaserWriter job says that printing failed** — it used to stay at "status: starting job" until you cancelled.
- **System 7.0.1 can use the shared folder** — once it was connected, the Finder said there was not enough memory for anything. Network volumes now have an icon of their own, a folder on a cable.
- Every disk, ROM and video ROM in a zip or other archive is stored, not the first kind alone; the message lists them and says what was not stored and why.
- A disk image inside a `.tar` or `.tar.gz` is stored as the disk, whatever its size and whichever way it is added; one over 16 MB was stored as the tar itself.
- An import that fails because the browser's storage is full (or a private window's small allowance is used up) says so, and what to do, instead of "I/O error" on an internal path.
- A partitioned hard-disk image cut short gets its full size back instead of giving disk errors later, and a notice says when files were in the missing part.
- A disk that cannot start because its file list is damaged, its beginning is missing, or it is a plain HFS Plus volume now says so instead of leaving only the blinking "?". The advice for a disk with two System Folders says how to keep the choice.
- A cut-short image whose size is not a whole number of sectors can be stored and converted.
- Every blank hard disk offered can be initialised with the machine's own software: the largest is 1024 MB (was 1034), and the Lisa's 10 MB disk is a ProFile the Office System can install on.
- The Lisa Office System installer's **Start Up** restarts the Lisa instead of leaving a black screen.
- The Lisa's beep is as loud as a Macintosh's instead of practically silent.
- A diskette ejected by the Lisa no longer stays marked INSERTED in Images.
- A Lisa or Macintosh XL with an empty or blank ProFile starts from the diskette in its drive instead of stopping at error 84 or the startup menu.
- A script that moves a Lisa's mouse to an absolute position is told that this mouse takes relative moves only.
- A Mac file copied to the browser's storage shows its resource fork's size in Filesystem, and its resources can be opened there.
- A blank floppy that the emulated Mac has just initialised can be opened in Filesystem while it is in the drive.
- Filesystem says "No file system Granny Smith can read" under a disk whose partitions it can't read, instead of "(empty)".
- A `.7z` or `.rar` is named as such, with the advice to extract it on your computer first; a half-downloaded `.zip`, `.dmg`, `.sit` or `.hqx` is said to be incomplete or damaged.
- Notices show their whole text, over several lines, with the buttons below it.
- New Machine: Start waits for a disk that is still loading; a floppy the drive cannot read is refused when picked; the 128K and 512K get 400 KB blank floppies; a refused Start keeps the form.
- Recent names a missing ROM by its machine, not its checksum.
- A dead key (´, ^) on a German or French keyboard no longer stays pressed in the Mac (Chrome on Linux).
- A link's file that the browser may not download says so (network or CORS), instead of "502"; a `vrom=` for a card the Mac does not have is left out; a refused `nvram.` variable is named.
- Refusing the microphone permission keeps the chosen microphone.
- The toolbar's More menu has the recording options and the choice of microphone.
- The preview notice shows once per page where the browser blocks localStorage.
- An image or ROM that a machine in another tab of the browser is using can no longer be deleted, moved or renamed.
- A disk being compacted stays locked when you look at another tab, and its raw file is kept if a machine takes it meanwhile.
- The refusal to rename or delete the running machine's hard disk says to shut the machine down, and the Filesystem tab no longer offers a second drive for a disk that is in one.
- Debug > Memory shows the physical address and page badge from $80000000 up too, and a register field left without Enter shows the register again.
- The System tab's confirmation for a method on a list entry names the entry ("remove volumes[1]?").
- A relative path typed in the Terminal starts at the current folder (`cd`) for every method, not only `cp`, `mv` and `rm`: `files.create`, `files.convert`, `machine.screen.save`, `checkpoint.save` and others wrote to memory.
- The System tab asks before `shutdown`, `restart`, `reset`, `checkpoint.clear` and `files.rm`.
- Logs: an export whose filters match nothing says "No records to export" instead of saving an empty file; the Pivot's value filter is shown whole and closes on Escape or a click outside.
- A recording cut short by reloading the page has its length, so players can show and seek it. One that could not begin because the storage is full is one clear message, without an empty file. A recording kept in memory no longer offers Export MP4 and Show in Files.
- The page stays responsive when a busy class prints its log to the Terminal; lines past what can be drawn are left out and counted.
- `files.list`, `find` and other tables are shown in the Terminal as printed, not folded to their heading.
- When the browser refuses its storage to the emulator only, the page starts with storage in memory and says that nothing will be saved, instead of staying dead.
- The System tab shows the disks of a SCSI bus without **Advanced**.
- The open folders of the Filesystem tab show what is added elsewhere (a finished recording, the Mac writing to Shared, another tab) within seconds.
- Renaming or moving a disk image no longer greys the Recent machines that use it.
- **A breakpoint or a logpoint no longer slows the machine down** — any one armed, even if it was never reached, made a 68K Mac run 6 to 25 times slower (a Quadra 840AV fell from 220 to between 10 and 23 MIPS) and a Power Macintosh 2 to 10 times, without translation (JIT). Only the instructions it is on are checked now; everything else runs at full speed, translated code included, so the scsi-stack profile's logpoint costs a 68K Mac next to nothing. A breakpoint or logpoint on a 68K Mac also no longer shifts the timing of what the Mac does, as was already so on the Power Macs, and on the 68000 a breakpoint is hit when the program jumps to it through a pointer with a tag in its top byte.
- **A crash or power cut during an automatic save no longer costs the machine's disks or its Resume** — a computer that lost power, or a browser that was killed, while a save was writing could leave a hard disk's changes unreadable, or the disks one save ahead of the machine's state, so that nothing could be resumed. Each save now takes effect in one moment, for the state and every disk together: whatever is interrupted, the last complete save is still there, also when a save fails because the storage is full. Disk changes from earlier versions still open, and those a crash had damaged are recovered where the data is all there. (#547)
- **Damaged disk images start, or say why they cannot** — an image that holds a system but lacks something around it now boots as a hard disk, in the CD-ROM drive or as a floppy: boot blocks without their `LK` signature or missing altogether, no driver, a missing or damaged Driver Descriptor Map or partition map, a damaged volume header with a good spare, a System Folder that is there but not chosen, raw 2352-byte CD sectors, an incomplete last sector. CDs without a CD-ROM driver (Toast rebuilds, bare HFS volumes, hard-disk images) are given one. A notice says what was repaired, or in plain words why the Mac cannot start from the disk. The image file is never changed. (#555)
- **Clicks land where the pointer was, and in order with the keys, on a machine that runs slowly** — when the Mac ran much slower than the user's hand (a busy computer, a logpoint armed), a click made right after moving the pointer could press the button before the pointer had arrived, and so miss its target; the button could also come up only after the pointer had begun to move away, and on Macs with an Egret, a Cuda or the IIfx's I/O processor a Command-click could lose or gain the Command key.
- **A monitor looks the same whatever Mac or card it is connected to** — each emulated monitor now has its own colour response, where the 16" and 21" colour monitors and everything on a Rage 128 used to change theirs with the machine or card. What a Mac's own colour correction does now shows, as on real hardware: on Macs and cards that start with "Mac Std Gamma" (the Quadra 950, the Centris and Quadra 610 to 800, the Display Card 24AC, the ATI cards, the Power Macs) the 16" and 21" have bluish grays, neutral once "Page-White Gamma" is chosen in the Monitors control panel (Option-click Options). The Rage 128's picture is as bright as the other cards', and the Color Classic's screen, the 12" RGB, the 15" Portrait and the 21" two-page have the same midtones as the 13" RGB. The responses are worked out from the corrections in Apple's ROMs; no measurements are known.
- **8•24 GC: a blank gray screen, or a blue one** — the desktop shows with the generic video ROM, and with either ROM under a system without 32-bit QuickDraw (a plain System 6.0.5); a monochrome monitor (15" Portrait, 21" two-page) shows grays above 1 bpp instead of blue. (#154)
- **The 12" RGB monitor on the Quadra 700, 900 and 950 shows its picture in black and white mode** — the screen was all black, and 385 lines tall. The built-in video now follows the ROM's special programming of that one mode and shows the guest's 512×384.
- **The 16" monitor at millions of colours on the Quadra 700 and 900 is 832×624** — the built-in video took each horizontal count for two pixels there and came out 1664 wide, or black.
- **The Display Card 24AC (Apple ROM) works with 32-bit addressing on a IIcx, and under A/UX** — when the system restarted the Slot Manager while booting, the card refused its second initialisation: System 7 with MODE32 came up with no screen, and A/UX 3.0.1 on a IIci stayed at "Launching…" with noise at the top.
- **A program could crash when an instruction crossed into memory not yet loaded** — on 68020 and later machines with virtual memory (A/UX, Linux), an instruction such as MOVEM whose address word lay on a page still on disk wrote one value to a wrong address before the page was loaded. A/UX's `xclipboard` died with "Memory fault" on every start.
- **A recording of a silent Macintosh is silent** — the sound track of a screen recording held whatever level the sound chip's output rested on: a constant offset of up to about a quarter of full scale after the boot chime (Macintosh SE/30, IIcx, IIci, IIfx), and under real sound too. The recorder now takes the sound behind the machine's AC-coupled output, as the browser's live sound does, so silence is 0 and a sound swings about 0.
- **Placing the pointer on a Lisa lands on the exact pixel** — `gs.lisa.mouse_to(x, y)` stopped anywhere within 3 pixels of the target, and a move of 3 pixels or less did nothing, so a drag made of many small steps ended short. It now closes the last pixels one mouse count at a time.
- **Step Over works on the Power Macs** — on a call (`bl`, `bctrl` and the other linking branches) or `sc` it runs to the instruction after it, where it used to step into the call. On every machine, a disabled or conditional breakpoint already on that instruction no longer lets the run go past it.
- **The Filesystem tab opens a Mac file's resource fork** — expand a file inside a disk image or archive to see its resources by type and ID, and the raw fork, which listings no longer show as 0 bytes.
- **The Display Card 8•24 GC draws the same picture as QuickDraw** — at Millions and Thousands with the card's acceleration on, one-bit icons came out inverted or faint, and the pointer could leave a copy of itself behind; at any depth the desktop pattern could be drawn one pixel off after a window with a shifted pattern, and lines lacked their last pixel. The Control Panel and Finder scenes tested now match QuickDraw's own drawing to the pixel at 32, 16 and 8 bits.
- **White is white on the Display Card 8•24 GC's 16" and 21" RGB monitors** — the picture had a cream tint, because the card's driver corrects its colours for those two monitors and the emulated monitors did not undo it, as they do for the other cards.
- **The Display Card 8•24 GC keeps its picture after Special ▸ Restart** — with the card at 640×480 in 256 colours, the screen came back grey, with specks for icons: the guest had fallen back to black and white while the display went on scanning 256 colours. The card now scans the depth the guest programs, and the startup mode the emulator stores for the 640×480 configuration survives a restart, so the machine comes back in colour.
- **A breakpoint or logpoint no longer changes what a Power Macintosh does** — with any one armed, hit or not, the PowerPC ran in one-instruction steps in which no branch was folded into the instruction before it, so the guest ran on another timeline and a timing-sensitive fault could come or go. The checks now run inside the normal stretches of execution: the same commands from the same checkpoint end in the same state with and without an instrument. With only memory logpoints and watchpoints armed the machine also keeps its speed, translation (JIT) included.
- **The Terminal's signature hint closes on Enter** — it stayed over the output until the command had finished when that kept the emulator busy, and could come back after Escape.
- **A toolbar button's tooltip no longer stays over the Mac's screen after a scripted click** — a control's tooltip hides when it is pressed and comes back once the pointer has left it, also for clicks sent by Playwright or DevTools, which the browser does not count as a press.
- **A link's blank floppy that the drive cannot read is no longer created** — `fd0=blank:1440k` on a Macintosh Plus was refused at the insert, but the 1.4 MB image stayed in Images → Floppy disks. The size is now checked against the machine's drive first, and nothing is stored.
- **Saving a full checkpoint of a machine with a hard disk takes a moment in the browser again** — every 512-byte disk block went back in the file to fill in its compressed size, two seeks and two writes a block, so `checkpoint.save` with a 10 MB disk took minutes. A block's size is now known before it is written.
- **NuBus cards on the Power Macintosh 7100/8100 and the Workgroup Server 9150 get their interrupts in every slot** — the three connectors are slots $B/$C/$D, as Apple labels them (they were numbered $C/$D/$E, and $E is the PDS video pseudo-slot), and the 9150's slot A is no longer interrupt-dead: a display card there or in slot B can be the only screen and the cursor moves. A saved configuration that seats a card in socket 14 ($E) no longer applies; seat it in 11, 12 or 13.
- **A Lisa's device list no longer shows ADB** — the System panel's keyboard-and-mouse row said "ADB" on every model. It now says so only on a machine with an Apple Desktop Bus: a Lisa or Macintosh XL shows **COPS** (the microcontroller its keyboard and mouse go through) and a Macintosh Plus **Keyboard & Mouse**. The path is unchanged — `machine.adb.keyboard` / `machine.adb.mouse` work on every model as before.
- **Cancelling an import could keep half a disk** — cancelling a disk image download at the moment it was waiting for more data stored what had arrived so far as if it were the whole disk ("26 MB disk stored" of a 2 GB one) instead of discarding it. A cancelled import now always stores nothing.
- **A click on a folder's arrow could do nothing** — in the file and device trees, a click on a branch's arrow that began while its spinner showed and ended just as the listing arrived was lost, so the branch did not collapse or expand. The arrow now takes the click whichever glyph it shows.
- **The machine watch's status line no longer calls every 32-bit screen uniform** — its flat-screen check compared one byte per sampled pixel, which at 32 bpp XRGB is the unused X byte (0 everywhere), so a drawn Finder desktop read "uniform, every sampled byte 00". It now compares whole pixels, 8×8 of them across the screen, and reports the pixel's value.
- **Display cards answer misaligned word and longword accesses as the bus splits them** — a wide access at an odd address now reaches a device as byte cycles, the lowest address in the most significant byte.  The Display Card 8•24 no longer hangs a Power Macintosh's Mac OS 8.1 boot at "Welcome to Mac OS", and MacTest Pro's Expansion Card tests now find and pass the 24AC (and the 8•24 and the Mach64) on the Quadra 700, IIci, Power Macintosh 7100 and 9500, which their MacTest Pro integration tests now cover.
- **MacTest Pro finds and passes the Macintosh Display Card 8•24 GC** — its three monitor-sense lines are modelled as lines: a line the card drives reads low, and a write to the sense register drives it, as MacTest's extended-sense probe expects (it read "no monitor" and skipped the card).
- **Apple's MacTest Pro (680x0) passes on the Quadra 700 and the Macintosh IIci** — all seven tests of the February 1996 CD, the floppy test on a blank 1.44 MB disk.  A machine with one floppy drive answers "no drive" on the second drive select instead of offering a phantom Floppy Drive 2.  On the IIci, the empty cache-card window ($52000000–$52FFFFFF) bus-errors instead of mirroring the I/O devices, which had looked like a failing cache card; and the 5380 returns the bus to free when a selection is abandoned or ARBITRATE is dropped without one, where a register test had left BSY stuck and the CD unreachable.  On the Quadra 700/900/950, YANCC's write-buffer error interrupt (error and enable bits) raises level 7, and the Ethernet address PROM carries an Apple 08:00:07 address repeated across its window.  The 68000-family CPU now takes level 7 once per rise, as the real part does, instead of at every boundary while it is held.
- **A second CD-ROM on a Power Macintosh's internal MESH bus no longer aborts the emulator** — MESH's programmed-I/O DATA OUT now stops with a phase mismatch when the target leaves DATA OUT, as its DMA path already did, and the SCSI bus drops a byte offered out of phase instead of asserting.
- **Apple's MacTest Pro (PPC) passes on the Power Macintosh 8500** — all seven tests.  On the 7500/8500/9500 family: DBDMA STORE_QUAD/LOAD_QUAD are one bus access (a codec command reaches the AWACS whole) and every command but STOP writes its result word; the AWACS input channel records (silence); the RaDACal's other misc registers hold what is written; and the floppy's DMA ring is emptied when the driver stops the channel, which had made each written sector carry the previous one's data.
- **The Quadra 840AV / 660AV boot chime plays whole** — a long read of the sound phase register was assembled from byte reads taken at different moments, so a carry between them read as a wrapped phase; the chime routine then chained its next buffer early, skipping audio and stopping after 1.6 s instead of 2.24 s.
- **Apple's MacTest Pro (PPC) passes on the Power Macintosh 7100** — all seven tests of the December 1998 CD, the floppy test on a blank 1.44 MB disk.  The AWACS codec status bytes read valid with revision 2 / manufacturer 1 instead of 0 (Logic Board Components' Sound Status), and Cuda clocks each response byte at the real part's ~65 µs instead of at once, so RdTime round trips take as long as on hardware (its Keyboard Controller test times the RTC by call count).
- **Thousands of colours on the TNT built-in video** — at 16 bpp the Control's RaDACal looks its gamma table up with each 5-bit channel, but the display used the channel expanded to 8 bits and read past the 32 entries Apple's driver loads, so every colour came out grey.
- **`tools/dump` decodes dialog item lists correctly** — every `DITL` item after the first was read one byte off (the even-length pad was counted on the length byte too), and edit-text, icon and picture items had the wrong kind numbers; icon, picture and control items now show their resource ID.
- **The DSP3210 flags every underflow** — a result between 2⁻¹²⁸ and 2⁻¹²⁷, just below the smallest number the Quadra 840AV / 660AV's signal processor can hold, set only the zero flag; it now sets the underflow flag too and takes the exception when that is unmasked, and a negated 2⁻¹²⁷ is no longer dropped from a sum.
- **PlainTalk measures loudness correctly (Quadra 840AV / 660AV)** — an undocumented DSP3210 operand form, which reads through the pointer the instruction's other operand uses, was read as an accumulator. The speech front end's logarithm of the signal energy came out wrong, and the output meter that holds the recognizer off while the Macintosh makes sound could never trigger.
- **A script run through `shell.run` in the browser waits for its runs** — `shell.run("for i = 1, 5 do machine.scheduler.run(2e7) end")` asked for by the page (`gsEval`, not the Terminal, which already waited) started the first run and went straight on, so the five budgets ran as one short burst. `shell.run`, `shell.eval`, `shell.lua` and `shell.script_run` now run as jobs there too, and answer when the script has ended, as headless.
- **A notice when the microphone goes away while the Mac is recording** — disconnected with the toolbar button, unplugged, or its permission taken back: the Mac then records only noise, and nothing said why. A microphone the browser has lost also shows as disconnected, where it still looked connected.
- **A notice when the camera goes away while the Mac is capturing video** — disconnected with the toolbar button, unplugged, or its permission taken back. A camera the browser has lost now shows as disconnected, in the toolbar and to the Mac; it used to stay connected without a picture. (#566)
- Exporting a recording to MP4 again keeps the earlier MP4 and numbers the new one (`name (2).mp4`) instead of replacing it.
- **Exporting a long recording as MP4 starts at once** — the export counted the recording's frames with several reads of the file per frame, about a minute and a half for ten minutes of recording, when the dialog opened and again when the export started. (#573)

## [v0.10.1] — 2026-10-24

### Fixed
- **The speed factor shows in every mode** — 1x (or the governor's reduced factor) in Real, the multiplier in Faster, the measured emulated-to-real ratio in Max; the MIPS figure beside it is documented as the host's rate while the processor is awake.

## [v0.10.0] — 2026-10-22

### Added
- **Predecoded interpreter cores** for the 68K (68000/68030/68040) and PowerPC (601/604/750), on by default — the switch cores stay as the reference and the `predecode.enabled = 0` fallback; pm8500 at the desktop goes from 57 to 78 MIPS in the browser.
- **PowerPC WebAssembly JIT** (browser builds) — hot guest code translated to WebAssembly at run time, on by default with kernel code included, verified byte-identical against the predecoded interpreter; PM6100 2.2× in the browser.
- **Mac OS X 10.0.3 and 10.1** boot to the Finder on the beige Power Macintosh G3, from an ATA disk or the ATAPI install CD.
- **QCOW2 (v2/v3) disk import** — staged and converted to UDIF on the fly, in bounded memory.
- **Open Firmware NVRAM in the machine configuration**, and 64-bit disk offsets so a 10 GiB disk is addressed in full on wasm32.
- **CPU engine in the status bar** — click-open menu picks the engine (switch / predecoded / JIT).
- **URL parameters** — `cd=`, `storage=`, `startup=` and `nvram.<name>=`.
- Floppy images insert straight into a drive from the Images tab; an interactive Mac OS X scenario benchmark and a beige-G3 boot row.

### Changed
- **The speed governor runs in Real-Time too, and below 1×** — a host that cannot keep up gets a slower Mac, not a slow-motion one (the clock, VBL and sound stay real-time); `pacing.min_speed` floors it.
- **Authentic speeds** — the 68040 Quadras run at CPI 1; uncached reads are priced on the AVs.
- **Turbo re-enters at once** (16 ms slices) instead of filling 70% of each display frame; canvas/WebGL render on their own thread.
- **Rage Pro** — 6 MB VRAM by default, no VRAM alias past installed memory, fixed hardware cursor; BMAC reports no cable by default.
- **PowerPC soft-float host fast path** — in round-to-nearest with normal operands and a normal result, fadd/fsub/fmul/fdiv/fmadd run one host double op, bit-exact including FPSCR flags; all special cases keep the integer soft-float path.
- PowerPC boot performance: device pages in the MMU fast table and loop speedups.
- Scheduler: the governor and pacing settings are their own modules; web2 on Vite 8.

### Fixed
- **Mac OS X starts from New Machine on the G3** — every new beige G3 carries Apple's Mac OS X NVRAM patch, and **Start up from** lists a disk's volumes by name, the chosen ATA volume becoming Open Firmware's `boot-device` (`startup=bus:unit:partition` in a link); before, a Mac OS X disk showed the flashing ? unless its configuration carried the patch.
- **SCSI: 53C96 data-out byte loss** — every WRITE came up short, hanging System 7.1 on the Quadra 700/900/950.
- **PowerPC `sraw` carry**; CI runs the predecoded CPU suites.
- **Storage and checkpoints** — Save State restore writes only changed blocks (a second restore of a large machine no longer runs out of browser storage); named checkpoint copies listed beside the autosaves; shut down discards the autosave; 768 MB machines checkpoint again; the PM 7500/8500/9500 get a CD-ROM drive.
- **Uploads and media** — the Images pickers accept any file (`.vrom`, `.dmg`, `.qcow2`, extension-less); a multi-file drop stores every file; a dropped HFS/partitioned image is a hard disk, only ISO 9660 is a CD; floppies inserted from Images are writable; 720K MFM floppies accepted; refusals say why.
- **Clock and keys** — the guest clock is seeded with the host's local time; browser shortcuts (F5, Ctrl-D) are suppressed while the screen holds the keyboard; two Lisa/Mac XL ROM chips interleave into one ROM.
- **Lisa restore** — a checkpoint with a diskette no longer re-inserts it and latches level 1; a machine restored in user mode no longer runs through the supervisor memory view.
- Verbose logging at Max speed no longer hangs the page; zoom fits the display and goes down to 50%.

## [v0.9.4] — 2026-10-11

### Added
- **Lisa: AppleTalk on Serial B** — the Lisa's AppleBus port (channel B of the SCC) is now on the emulated AppleTalk network, so LocalTalk software on a Lisa has something to talk to. Serial A and the ImageWriter on it are unchanged.

### Fixed
- **Lisa: LisaOS timing runs at the right speed** — the Lisa 2/5's VIAs are clocked at CPU/10, so the system tick is 20 ms; `DELAY_TIME` and the millisecond timer no longer run 2.5× fast against the clock.
- **FPU accuracy** (checked against the MC68881/882 manual and the 68040 FPSP) — multiplication of packed operands, `FMOVECR $3F`, denormal trig functions, unnormals, `FSCALE` overflow, correctly rounded `FDIV`/`FSQRT`, and packed-decimal loads and stores (rounding, exponent digits, Inf/NaN).
- **68K and PowerPC** — `LINK`/`UNLK`/`MOVEM` keep their registers on a faulting access; `FSAVE`/`FRESTORE` roll back on a fault; RTE frame formats depend on the CPU model; the 601 runs POWER `svc` forms. Disassembler fixes.
- **Disks** — an unreadable block of a disk image is now the device's own read error (SCSI MEDIUM ERROR, bad floppy checksum, ProFile error, …) instead of zeros; exports and checkpoints fail rather than embed zeros. SWIM/ISM writes land on the right sector.
- **Checkpoints** — restoring no longer double-arms video and Cuda timers (AV, TNT, MCU/DAFB machines); consolidated saves are written to a temporary file and renamed when complete; the Images panel shows the mounts of a restored machine.
- **Debugger** — a breakpoint fires on every arrival, not every other one, and one on the current PC is stepped over on resume.
- **Quieter terminal** — uploading ROMs and disks no longer fills it with `mkdir: … File exists`, image-validation and download lines; commands answer through their result.
- Sound: ASC restore no longer doubles the FIFO drain, and its period no longer drifts. The IIcx soft power fires once.
- Hardening against crafted input: guest- and checkpoint-supplied sizes are bounded in SCSI, Sonic and the video cards; over-long shell identifiers, deep expressions and oversize argument lists are refused.

### Changed
- Internal clean-up after two code reviews (~800 findings): `status_t` results, module prefixes in place of `gs_`, private globals. The WASM export `get_gs_mailbox` is now `get_mailbox`.
- Headless: `--cycles` bounds the REPL and daemon loops; the daemon keeps a locked PID file.

## [v0.9.3] — 2026-10-10

### Fixed
- **Lisa: boots with a diskette already inserted** — LOS no longer hangs at the hourglass when a floppy is in the drive at power-on (e.g. a URL boot with both `hd0=` and `fd0=`); the floppy controller's interrupt mask is now honoured.

## [v0.9.2] — 2026-10-10

### Added
- **Lisa: save a diskette** — `export` on the floppy drive writes DiskCopy 4.2 with its sector tags, so a disk the Office System initialized or repaired comes out usable.
- Floppy export for every Mac too (`.dc42`/`.image` = DiskCopy 4.2 with tags, else raw), in the web UI's Save As.
- Release assets: the web build as a self-hostable zip, static `gs-headless` for Linux x86_64/arm64, and `SHA256SUMS`.
- `machine.adb.mouse.pending` / `keyboard.pending` for scripts that wait for input to land.

### Fixed
- **Lisa: the clock now runs** — `GET_TIME` no longer stays at 1 January 1984.
- Floppy sector tags are kept on raw-image disks and across checkpoints.
- Quick mouse clicks are no longer lost (ADB and Plus); serial input arrives at the line rate.
- Idle 604/750 PowerPC machines nap instead of spinning.

## [v0.9.1] — 2026-10-09

### Fixed
- **Disk conversion on Windows hosts** — storing a downloaded or dropped disk as UDIF ("Compressing…") took minutes in Windows browsers: the image was read one 512-byte block at a time, and each file access is slow there. Images are now read, written and verified in large pieces (a 51 MB disk: from 2–3 minutes to about 10 s; a 20 MB disk: 41,886 file reads down to 87).
- URL boot downloads a Mac archive once: when the disk inside a `.sit` has to be unpacked first (a Disk Copy 6 image), the archive already downloaded is used instead of being fetched again.

## [v0.9.0] — 2026-10-08

### Added
- **PowerPC: the 601, 604 and 750 (G3) CPU cores** — with each model's MMU (BATs, segments, hashed page table), timebase, and little-endian mode on the 604.
- **Power Macintosh 6100, 7100 and 8100** (PDM) — HMC, BART and NuBus slots, SWIM III floppy, CD bay. Boots System 7.5 – 7.6 and Mac OS 8.1 – 9.0.4. **Copland D11E4 boots to the Finder** on the 7100.
- **Power Macintosh 7500, 8500 and 9500** (TNT) — Hammerhead, Bandit, Grand Central, DBDMA, Cuda. Boots System 7.6 and Mac OS 8.1.
- **Power Macintosh G3 (beige)** (Gossamer, `pmg3dt` / `pmg3mt`) — Grackle, Heathrow, MESH, the on-board Rage Pro; Mac OS 9.2.1 installs from CD and boots.
- **Apple Network Server 500 and 700** — Open Firmware and the 53C825 SCRIPTS engine; AIX 4.1.5 installs and boots, as does Windows NT 4.0 for PowerPC.
- **MkLinux DR3** boots on the 6100/7100/8100 and the 7500.
- **PCI** — a generic PCI bus and card architecture beside NuBus, with the Apple Accelerated PCI Graphics Card (ATI Mach64 GX, run from its own FCode ROM) and the **3dfx Voodoo2** (Glide and Quake render; optional WebGPU rasteriser as `voodoo2_webgpu`).
- **LaserWriter printing to PDF** — a PostScript printer on AppleTalk per machine, interpreted by EfterScript's platen; LaserWriter 8 prints, with a PDF viewer and printer status in the web UI.
- **ImageWriter printing to PDF** — ImageWriter and ImageWriter II on a Mac serial port, the ImageWriter II with LocalTalk Option on AppleTalk (in the Chooser beside the LaserWriter), and an ImageWriter on the Lisa's Serial A, so the Lisa Office System prints. The guest's unmodified drivers print with the printers' own fonts, graphics modes, colour ribbons and flow control; selectable in the New Machine dialog.
- **AppleTalk PPC Toolbox and Apple events** (ADSP) for scripted guest control, and a complete **AppleShare (AFP) server**; IIfx and Quadra 900/950 get AppleTalk through the SCC IOP.
- **Floppy on the Quadra 840AV and Centris 660AV** — the New Age controller, so the AV machines read, write, format and boot from floppies.
- **Disk images** — UDIF (`.dmg`) read and write; **UDIF is now the stored format** (streamed import, compressed, compact deltas); bare HFS volumes and driverless partitioned disks (such as many archive.org images) boot as SCSI disks; LisaEm ProFile images attach as they are; one byte-source model for images, filesystems and archives (ISO 9660 and MFS in the image VFS).
- **URL boot** — ROMs and disks fetched from any CORS-enabled URL, also from inside a `.zip` or `.sit` (`…/x.zip/<member>`); download progress, and a disk downloaded once is reused.
- **Machine configuration** — one configuration tree per model drives `machine.boot`, URLs and one New Machine dialog; 24/32-bit addressing is an option.
- **Object model, console and command browser** — a self-describing tree (docs, types, defaults); a new Terminal console (replacing xterm.js) with syntax highlighting, completion, signature hints and object links; a structural command browser; SYSTEM-tab editing; shell **commands** (`ls`, `cd`, `cp`, `run`, `step`, …).
- **MMU inspection on every MMU kind** — `machine.cpu.mmu.translate` / `walk` / `map` / `descriptor` on the 68030, 68040, PowerPC and Lisa MMUs, also in the Debug view.
- **Skins** — Midnight (the new default), Starlight and Aqua, and Platinum redrawn after Mac OS 8; skins are simply light or dark.
- SCC serial output capture to a file (`machine.scc.<ch>.output`); factory NVRAM on new TNT and G3 machines; three-state screen mode (normal / full screen / no toolbars); complete end-user documentation in `docs/user/`.

### Changed
- **New threading architecture** — the emulated machine runs alone on its thread; the shell and host I/O (copies, exports, downloads, checkpoint writes) run on their own threads and talk to it through a mailbox, so the Mac keeps running during them (a 192 MB copy no longer freezes it for seconds).
- **Object model reorganised** (no compatibility aliases) — root is `machine scheduler checkpoint files debug log shell catalog appletalk`; `storage`, `vfs`, `archive` merge into `files`; `machine.models`/`profile` move to `catalog`; `find` → `debug.find`; `debug.log` → `log`.
- **Reset levels** — `machine.restart` power-cycles in place; new `machine.rebuild`. Machines build beside the running one and swap (no more staged state).
- **ROM identity** is the ROM's own verified checksum, from one table of every known ROM.
- Mouse and ADB reworked — the guest cursor follows the host pointer without lag; the ADB mouse reports only changes, as real hardware does.
- Code-review sweep across machines, floppy, SCSI, video, chipsets, CPU/MMU, I/O, storage, network, frontend and build.

### Fixed
- Safari: the emulator starts on static hosts, and grabbing the mouse works.
- Save State with a hard disk saves and opens in seconds, and a wrapped volume restores wrapped.
- Mac OS 8.1 crash on mouse move on the PDM machines; the 6100 with one SIMM bank; the 7500's sound; System 7.5.3 on the 7500; AV memory banks.
- CD-ROM drives present 2048-byte blocks; trimmed archive.org HFS volumes open at their claimed size; "Save image…" takes seconds instead of minutes.
- System 7.5 Find File on AppleShare volumes; LaserWriter jobs kept past a clean close.
- A long list of open bug tickets and web-UI fixes.

## [v0.8.0] — 2026-08-11

### Added
- **Macintosh Quadra 700, 900, and 950** — the 68040 generation: MC68040 core (MOVE16, 040 MMU/cache ops, access-error frames), MCU memory controller, DAFB video, Caboose and the 900/950 IOPs, SONIC and EASC. Boot System 7.1 through 7.6 to the Finder.
- **Macintosh Quadra 840AV and Centris 660AV** — the AV family: YMCA, PSC interrupt controller and DMA, Cuda, CIVIC video, New Age floppy, MACE. Boots System 7.1 to the Finder.
- **AT&T DSP3210 and Singer sound on the AV machines** — the on-board DSP runs Apple's own RTM kernel and sound modules out of the ROM, so the guest gets audio out, text-to-speech, and sound recording. **PlainTalk speech recognition works**: spoken commands are recognized and executed. Sound input is also modeled, and the browser's microphone feeds the Singer input.
- **AV video input** — SAA7191B/SAA7186 digitizer behind Cuda's I2C, with the browser's webcam as a live NTSC source.
- **Generic NuBus declaration ROM** — display cards run from a runtime-generated declaration ROM when no dump is available, and it can synthesize custom resolutions.
- **Shell language v2** — typed parsing, control flow, and user-defined functions, plus named arguments and configuration-document boot.
- Multi-card NuBus: machines declare slot topology, cards declare attachment, and several cards can be staged per boot.
- Scheduler accelerated mode: a real-time timebase with an adaptive governor, and the effective CPU speed shown in the status bar.
- IIci boots from CD-ROM, and AppleDouble forks round-trip losslessly.

### Changed
- Performance: +51% headless and +40% browser turbo, mostly from an ATC-style MMU block cache replacing the eager page-coverage fill, plus core fast paths.
- ROM provisioning is content-addressed — the core never fabricates or interprets a path.
- Integration suite reworked from 119 directories to 77 across nine machine suites, with a static coverage matrix and three new gates.
- Shell and terminal UX: state-aware prompt, working tab completion, quieter checkpoints, persistent history.

### Fixed
- The emulator defect ledger is closed: 11 of 11.
- 68020+ bit-field conformance, inverted `FMOVEM.X` direction for control-mode EAs, `CHK` N-flag, `MOVES` same-register store, and aborted writes on extension-word fetch faults.
- IIfx/SWIM IOP: 24-bit master-pointer flags no longer abort the Mac OS 7.6 Installer, which now installs end to end.
- Compressed resources decode through `dcmp` 3 instead of disassembling as garbage.
- Sony vendor READ TOC (C1h) returns the real CDU-541 format.
- web2: a duplicate floppy name no longer freezes New Machine at "Scanning ROMs…".

## [v0.7.0] — 2026-07-15

### Added
- **Sound on every machine** — one platform audio stream with per-machine producers: the Apple Sound Chip (SE/30, IIx/IIcx, IIci, IIsi, IIfx) and a per-scanline PWM buffer scan on the Plus. Boot chimes, system beeps, and application audio (four-voice MusicWorks playback) all play reasonably well.
- **Apple Macintosh Display Card 8•24 GC** — model with working QuickDraw acceleration: System 6.0.8 and 7.1 bring the accelerator up through the real .GraphAccel driver and the card renders the desktop (1/8-bit pixel-exact; runtime 32-bit via Monitors).
- **Apple Macintosh Display Card 24AC** — NuBus colour card with QuickDraw acceleration engine; boots System 7.1 to an 8-bit colour desktop.
- Disk Copy 6.x (NDIF) images mount read-only in the image VFS (with raw export), and the VFS also reads HFS+ / HFSX volumes.

### Changed
- Scheduler: two pacing modes (paced / turbo) with a single authentic CPI per machine; the Plus CPU speed is calibrated against real-hardware workloads.
- System object model: devices hang off one faithful `machine.*` tree (meta objects stay at root).
- VIA bus accesses synchronise to the E clock.

### Fixed
- Plus mouse: physical quadrature interrupt pacing and ratio-preserving delta scaling — no more 45° staircase movement, queued-up cursor gliding, or audio breakup during mouse movement.
- web2 audio delivery: AudioWorklet start-gate re-arm and a speaker-model DC blocker remove the clicks and crackle that followed the first sound after page load.
- web2 uploads stream to OPFS on the worker, fixing Safari's "Upload failed".
- SCSI transfers larger than 128 KB (e.g. the System 7.1 installer writing the System file) no longer assert.
- External-floppy insert no longer bombs the Finder (SWIM drive select), and ADB no longer drops keyboard bytes on aborted SRQ scans.
- The 68k RESET instruction resets external peripherals, fixing warm-restart hangs with NuBus cards.

### Removed
- **Legacy web UI** (`app/web-legacy/`) and its Playwright suite (`tests/e2e/specs/`). The web2 Svelte UI (`app/web2/`) is now the only frontend; `make run-legacy` is gone. Coverage that was unique to the legacy e2e was ported to the web2 Playwright specs (`tests/e2e/web2-specs/`) and the headless integration tests before removal, and CI now runs the web2 e2e suite.

## [v0.6.1] — 2026-06-24

### Added
- **SCO Xenix 3.0** boots from the Lisa 2 ProFile with no floppy — ProFile reads now complete on a deferred data-ready edge, as the OS disk driver expects.
- web2: create blank ProFile hard-disk images (5 / 10 MB) directly from the New Machine dialog.

### Fixed
- web2 Lisa keyboard: host Control maps to Apple/Command (so SCO Xenix Ctrl-D works), and held keys are released on focus/pointer-lock loss so a browser accelerator can't strand a key down.
- Lisa Office System install now produces a cleanly-unmounted ProFile image (no scavenge prompt on the next boot).

## [v0.6.0] — 2026-06-24

### Added
- **Apple Lisa 2 / Macintosh XL** — boots MacWorks XL to the Mac Finder and Lisa Office System 3.1 to the desktop, including the parallel-port ProFile hard disk (install and boot).
- **Macintosh IIci** (RBV built-in video) and **Macintosh IIsi** (Egret + V8 built-in video) — both boot System 7.1 to the Finder.
- Mac resource-fork support: parser, `/rsrc/<TYPE>/<id>` VFS paths, and System 7 resource decompression; plus `tools/dump`, a standalone tool for forked files and A/UX COFF.
- web2: Filesystem-tab image tools (browse, copy-out, multi-select).

### Changed
- Multi-machine architecture refresh — 68030 Macs are modeled as sibling chipset families on a shared substrate, with a capability probe the UI and debugger read instead of guessing from the model name.
- Storage now supports non-512 block geometries; the Lisa ProFile shares the same base+delta image engine as the Macs (immutable read-only source, writes land in a per-instance delta) and is captured through checkpoints.
- Lisa 2 reports its non-square (2:3) pixel aspect ratio to the frontend so its 720×364 raster renders undistorted; the Lisa also models a soft power-off.

### Fixed
- Lisa Office System: spurious "micro diskette is not in the standard format" alert when booting the ProFile with no floppy (the floppy controller leaked a stale status code into the OS drive-init check).
- Lisa/XL: mouse and keyboard input, the no-floppy boot screen, and cursor/blink timing.
- RTC: map legacy PRAM to the extended-RTC layout (fixes IIcx/IIfx caret blink, double-click, and keyboard).
- VFS: HFS extents-overflow walker and slash/colon name handling.

## [v0.5.0] — 2026-06-07

### Added
- **Macintosh IIfx boots A/UX 3.0.1 to a graphical login** — first A/UX on the IIfx, with working mouse and keyboard, in both 1-bit and 8-bit color modes.
- Integration + E2E coverage for the IIfx A/UX login (8-bit), IIfx MacTest (8bpp), and IIcx MacTest.

### Changed
- Scheduler unified to a single frame-VBL run path (`run_wasm` and the separate cycle-VBL path removed), so headless runs are now bit-identical to the browser.
- web2 UI: always-visible upload icon on the Images tab, drag-hover flicker fixed, Welcome config dropdowns re-scan after upload/rename/delete, `vrom.identify` returns canonical content-derived metadata, and "Upload ROM…" no longer auto-boots.

### Fixed
- IIfx SCSI: chip-faithful OSS SCSIDMA model — the A/UX kernel's chunked-DMA exec-loads and `FastReadOSS`/`FastWriteOSS` paths now work.
- SWIM IOP ADB: autonomous Auto/SRQ polling, which A/UX relies on for mouse and keyboard input after enabling it once.
- IIfx 8-bit boot hang: route PMMU instruction-fetch faults through bus-error *retry* (Format $B) instead of the same-PC double-fault HALT, which falsely fired on a demand-paged text page's first retry.
- JMFB / WASM boot: seed `PRAMInitTbl` defaults when stamping video-mode PRAM tokens, so the ROM still selects the right boot driver instead of falling back to floppy.
- Memory: strip 24-bit master-pointer flags before device dispatch, and fault (rather than identity-pass) a failed MMU walk in the IIfx ROM device window.

## [v0.4.4] — 2026-05-19

### Fixed
- Macintosh IIfx scheduler-event registration: the SWIM IOP scheduled three periodic events (`swim_main_loop_tick`, `swim_drive_poll_tick`, `swim_adb_response`) but never registered them with the scheduler. Symptom was a recurring `scheduler_checkpoint` assertion ("event at timestamp N has no registered type") on every background-checkpoint save once IIfx booted to A/UX Startup. Added the missing `scheduler_new_event_type` calls via a new `register_events` callback in `iop_behavior_t`, wired from `iop_init`.
- Cross-machine scheduler state leak in `debug_mac.c::mouse_guard_tick` / `trace_mouse` and `appletalk.c::atp_register_scheduler_events`: each guarded its registration with a translation-unit-local `static bool`, so the second `machine.boot` (boot-matrix style) hit a fresh scheduler with `num_event_types = 0` while the flag still said "already registered". Dropped the redundant guards — `scheduler_new_event_type` is idempotent and updates entries in place.

### Added
- Schedule-time assertion in `scheduler_new_cpu_event`: rejects calls for any `(callback, source)` pair that wasn't first registered with `scheduler_new_event_type`. Previously this class of bug surfaced ~30 s later at the next checkpoint save, with no useful provenance. The new assert fingers the offending caller at the actual schedule site. Caught three latent bugs the same commit fixes.
- **Staging deployment workflow** at `.github/workflows/publish-staging.yml`. Manual (`workflow_dispatch`) trigger that builds the WASM + new UI bundle and pushes it to a SEMI-HIDDEN `/staging/` directory on `gs-pages`. Never touches `/latest/`, never rewrites the landing page — so it's reachable only via `https://pappadf.github.io/gs-pages/staging/` (which testers must know). New release process: merge → run `publish-staging` → exercise on real GitHub Pages → if good, cut a tagged Release to fire the existing `publish.yml`. Catches deploy-environment bugs (origin-rooted URLs, COI service worker handshake, etc.) BEFORE they land under a real version tag.

## [v0.4.3] — 2026-05-18

### Fixed
- Welcome-view HD / CD-ROM upload validation no longer requires a running machine. The `scsi.identify_hd` and `scsi.identify_cdrom` methods are now mounted on a static `scsi` singleton at root (via `scsi_class_register` from `shell_init`), matching the pattern `rom.identify` already follows. Per-machine `scsi_init` swaps the singleton out for the full bus-bound object; `scsi_delete` restores it. Symptom in v0.4.2 was "'…' is not a valid Hard Disk image" on fresh deploys, because cold-boot pages have no machine on the tree yet.

### Added
- **Production-bundle smoke test** under `tests/e2e/ui-prod-smoke/`. Builds `app/web2/dist/`, serves it from a SUBPATH (`127.0.0.2:18181/sub/path/`) with NO COOP/COEP headers, then asserts the page reaches `window.__gsReady === true`, `crossOriginIsolated === true`, and produces no console errors or 4xx responses. Mirrors the GitHub Pages deploy environment — would have caught the v0.4.0, v0.4.1 and v0.4.2 deploy regressions on the original push. Runnable via `make ui2-prod-smoke` and wired into the `ui` CI job.
- **Static dist validation** at `scripts/check-dist.mjs`: parses `dist/index.html`, fails on any origin-rooted `src=` / `href=` and on a missing COI service worker. Cheap (sub-second, no browser); runs immediately after Vite build in CI. Runnable locally via `make ui2-check-dist`.
- `app/web2/public/coi-serviceworker.js` — copied into Vite's `public/` so the bundle is self-contained even without `make ui2`.

## [v0.4.2] — 2026-05-18

### Fixed
- GitHub Pages deployment, take two: dynamic `import('./main.mjs')` inside the Vite bundle resolves relative to the bundle's URL, not the document, so it fetched `…/assets/main.mjs` and 404d. Also the codicon sprite was referenced as `/icons/sprite.svg`. Both are now resolved against `document.baseURI` so the bundle works under any deploy path.

## [v0.4.1] — 2026-05-18

> **Note:** v0.4.1's deploy fix was incomplete — the bundle still 404s on `main.mjs` and the icon sprite under `gs-pages/<version>/`. Use [v0.4.2](#v042--2026-05-18) instead.

### Fixed
- GitHub Pages deployment: Vite's default `/`-rooted asset paths 404 under the `gs-pages/<version>/` and `gs-pages/latest/` subpaths, so v0.4.0 loaded a blank page in production. Switched to relative asset URLs and re-registered the COOP/COEP service worker that the legacy UI shipped.

## [v0.4.0] — 2026-05-18

> **Note:** v0.4.0 does not deploy correctly to GitHub Pages — the published bundle loads a blank page. Use [v0.4.2](#v042--2026-05-18) instead. The source code itself is unaffected; the issue is in the deploy step.

### Added
- **Macintosh IIcx, IIx, and IIfx** — first non-SE/30 68030 machines; boot 7.x to Finder
- **Color graphics** — NuBus subsystem with the JMFB display adapter (8-bit and deeper modes)
- **New browser UI** — Svelte 5 + Vite + TypeScript frontend with overhauled panels (Terminal, Logs, Machine, Filesystem, Images, Checkpoints, Debug)
- **Typed object model** — `cpu.pc`, `memory.peek.bytes(...)`, etc. as a single dispatch tree replacing the legacy shell command surface

### Changed
- Legacy UI retained at `app/web-legacy/` (reachable via `make run-legacy`) during soak

### Fixed
- MMU hot-path performance: force-inlined `phys_to_host` / `phys_read32` / `phys_is_writable`; lazy identity-SoA install
- Numerous smaller fixes uncovered by the IIcx / IIfx bring-up and a code-review sweep across CPU, SCSI, ASC, IOP, and scheduler

## [v0.3.0] — 2026-05-01

### Added
- **A/UX 3.0.1 boot and install on SE/30** — boots from a pre-installed HD image, and runs the retail Easy Install from boot floppy + CD-ROM end-to-end
- CD-ROM emulation (AppleCD SC Plus / Sony CDU-8002)
- Tab completion and a richer headless debugger (find, logpoint value filters, MMU/SoA inspection)

### Fixed
- 68030 PMMU and CPU bus-error retry semantics across `MOVEM`/`MOVE`/`PUSH`/`CAS`/etc., so demand-paged faults restart cleanly
- NCR 5380 SCSI: non-arbitrated pseudo-DMA, ATN/MESSAGE OUT, and status-phase handling needed by the A/UX kernel
- Numerous smaller MMU, SCC, ADB, IWM, scheduler, and disassembler issues uncovered while bringing up A/UX

## [v0.2.1] — 2026-04-11

### Fixed
- GitHub Pages deployment: add COOP/COEP service worker to enable SharedArrayBuffer (required by pthreads since v0.2.0)

## [v0.2.0] — 2026-04-09

### Added
- Macintosh SE/30 emulation: 68030 CPU, MMU, FPU, ASC sound, ADB
- Machine configuration dialog with model selection, RAM sizing, and media dropdowns
- Unified upload pipeline: validate, extract archives (StuffIt/BinHex/ZIP), and persist to OPFS
- Unified command architecture (`fd insert/create/probe/validate`, `hd attach/validate`, `cdrom validate/attach`, `scc loopback`, `hd loopback`)
- Configurable RAM size per machine model
- Headless daemon mode with TCP shell for scripted debugging
- SCSI and SCC loopback test modes for MacTest compatibility
- 13 integration tests (boot, checkpoint, MacTest, SCSI, floppy, A/UX)
- E2E Playwright tests for config dialog and upload workflow

### Changed
- Storage backend migrated from IDBFS to OPFS for better performance and larger file support
- Media uploads stage to OPFS directly (no WASM heap pressure for large images)
- Floppy subsystem rewritten for accurate timing (MacTest-verified on Plus and SE/30)

### Fixed
- FPU: transcendentals, FMOD/FREM, packing, FMOVEM, FRESTORE null state
- SIT archive extraction for archives containing folders (peeler submodule)
- Path quoting for filenames with spaces throughout upload and boot pipeline

### Removed
- Legacy shell commands (`insert-fd`, `attach-hd`, `insert-disk`, `new-fd`, `scc-loopback`, `scsi-loopback`) replaced by unified commands

## [v0.1.0] — 2026-02-15

### Added
- Checkpoint save/restore dialog on page load

### Fixed
- Checkpoint behaviour at startup
- Flaky play/pause e2e test
- Simplified CI/CD configuration

## [v0.0.0] — 2026-02-15

### Added
- Initial open-source release
- Macintosh Plus emulation: 68000 CPU, VIA, SCC, SCSI, IWM floppy, keyboard, mouse
- Browser-based UI with WebAssembly (Emscripten), xterm.js terminal
- Drag-and-drop ROM and disk image loading
- URL parameter boot (`rom=`, `fd0=`, `hd0=`)
- AppleTalk networking (LocalTalk emulation, ATP/ASP/AFP protocols)
- Devcontainer with prebuilt image for development
- E2E test suite (Playwright) and CI via GitHub Actions

---

[Unreleased]: https://github.com/pappadf/granny-smith/compare/v0.10.1...HEAD
[v0.10.1]: https://github.com/pappadf/granny-smith/compare/v0.10.0...v0.10.1
[v0.10.0]: https://github.com/pappadf/granny-smith/compare/v0.9.4...v0.10.0
[v0.9.4]: https://github.com/pappadf/granny-smith/compare/v0.9.3...v0.9.4
[v0.9.3]: https://github.com/pappadf/granny-smith/compare/v0.9.2...v0.9.3
[v0.9.2]: https://github.com/pappadf/granny-smith/compare/v0.9.1...v0.9.2
[v0.9.1]: https://github.com/pappadf/granny-smith/compare/v0.9.0...v0.9.1
[v0.9.0]: https://github.com/pappadf/granny-smith/compare/v0.8.0...v0.9.0
[v0.8.0]: https://github.com/pappadf/granny-smith/compare/v0.7.0...v0.8.0
[v0.7.0]: https://github.com/pappadf/granny-smith/compare/v0.6.1...v0.7.0
[v0.6.1]: https://github.com/pappadf/granny-smith/compare/v0.6.0...v0.6.1
[v0.6.0]: https://github.com/pappadf/granny-smith/compare/v0.5.0...v0.6.0
[v0.5.0]: https://github.com/pappadf/granny-smith/compare/v0.4.4...v0.5.0
[v0.4.4]: https://github.com/pappadf/granny-smith/compare/v0.4.3...v0.4.4
[v0.4.3]: https://github.com/pappadf/granny-smith/compare/v0.4.2...v0.4.3
[v0.4.2]: https://github.com/pappadf/granny-smith/compare/v0.4.1...v0.4.2
[v0.4.1]: https://github.com/pappadf/granny-smith/compare/v0.4.0...v0.4.1
[v0.4.0]: https://github.com/pappadf/granny-smith/compare/v0.3.0...v0.4.0
[v0.3.0]: https://github.com/pappadf/granny-smith/compare/v0.2.1...v0.3.0
[v0.2.1]: https://github.com/pappadf/granny-smith/compare/v0.2.0...v0.2.1
[v0.2.0]: https://github.com/pappadf/granny-smith/compare/v0.1.0...v0.2.0
[v0.1.0]: https://github.com/pappadf/granny-smith/compare/v0.0.0...v0.1.0
[v0.0.0]: https://github.com/pappadf/granny-smith/releases/tag/v0.0.0
