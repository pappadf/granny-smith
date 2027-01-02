# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Added
- **Scripts can ask the Mac's applications for things, and have them do things** — `gs.aevt` in the Terminal and in script files, over System 7's program linking: `gs.aevt.app("Finder").startup_disk.items["SimpleText"]:open()` launches an application, and the Finder answers what is on a disk, renames, moves windows, restarts and shuts down ([Scripting the Mac](docs/user/scripting-the-mac.md)).
- `appletalk.aevt.send` takes `machine`, for a port several Macs offer, and a finished event's `forget()` makes room for another.

### Changed
- **A Mac saved by an earlier version is kept** — its automatic save is left alone and a notice says which version can resume it, instead of the next start writing over it. A Mac saved by this version does the same for the next one.
- A saved Mac is refused when another disk is stored under the name of one of its hard disks or CDs, instead of mixing the two.
- A file dropped in the Filesystem panel gets a second name when its own is taken, instead of replacing the stored one.

### Fixed
- **Slow disk downloads in Firefox** — a disk, CD or ROM from a link no longer fails when its download takes longer than 30 seconds.
- **Saving** — a full storage is said as such, and the save is tried again every 15 seconds, for a paused Mac too; deleting or renaming a disk names the saved Macs that need it; **Save to computer…** on an ejected floppy saves what the Mac wrote to it; **Export as raw image…** no longer cuts the end off a disk whose file was cut short.
- **Importing** — archives inside archives are searched; encrypted disk images, QCOW2 files that cannot be read and zips with padding at the end are no longer called damaged. A `.dmg` with extra bytes at its end, and a `.gz` made of two parts or padded, are read.
- **New Machine** — ROMs loaded while the browser refuses storage are offered; a disk cannot be moved while its image loads; a hard disk and a CD of the same file name no longer blank the menu; **Start up from** reads a replaced disk anew.
- **Input** — quick mouse movements left and up in A/UX; Command-Option-P-R at the start in Faster; the same dead key twice in quick succession.
- **Display and recording** — the 17" monitor on the Power Macintosh 8500 and 8600; recording over a Power Mac's start makes no 8 × 1 pixel file that stops the MP4 export.
- **Rhapsody DR2 on the Power Macintosh 8500** — installs on and starts from a hard disk on **Internal fast SCSI**, where New Machine puts it.
- **Lisa** — LisaDraw's "Getting Started" opens, instead of the Lisa stopping with error 40.
- **Printing and sharing** — A4 and Legal in the ImageWriter's Page Setup print on one sheet each, the AppleTalk ImageWriter II prints in colour, and files added to the Shared folder keep their places in its window.
- **Terminal and debugger** — `machine.input.mouse.move … "global"` draws the pointer at its new place on a Power Mac; `find role=…` shows its table; the hint underlines the argument in calls with parentheses; a breakpoint condition that fails says why; `machine.boot` from the Home screen shows the machine; Continue after a breakpoint in Max no longer stands still for seconds.
- A private window no longer loses its stored files after ten minutes without use.

## [v0.11.0] — 2027-01-02

### Added
- **32 more Macs** — each boots to the Finder on its original ROM:
  - **Compact:** 128K, 512K, 512K enhanced, SE, SE FDHD, Classic, Classic II, Color Classic and Color Classic II.
  - **Macintosh II and LC:** II (optionally with the 68851 PMMU, on a new 68020 core), II FDHD, LC, LC II, LC III, LC III+, LC 475, LC 520, LC 550 and LC 575.
  - **Centris and Quadra:** Centris 610 and 650, Quadra 605, 610, 650 and 800.
  - **Power Macintosh:** 7200, 7300, 7600, 8600 and 9600, and the Workgroup Server 9150/80 and 9150/120.
- **More operating systems verified** — OS/2 Warp PowerPC Edition and Rhapsody DR2 on the 8500 (install Rhapsody on a hard disk at ID 0 of the CD-ROM drive's bus, **SCSI**, not on **Internal fast SCSI**, where New Machine puts it), Mac OS 8.6 and 9 on the 7500, Debian Linux on the IIci and Quadra 950, and A/UX 1.1 (IIx) and 2.0.1 (IIci).
- **ATI Rage 128 GL** — a PCI card with 2D and 3D acceleration, on the browser's GPU where WebGPU is available; runs Quake III Arena on the G3.
- **Apple QuickDraw 3D Accelerator Card** — the 1995 PCI card, driven by Apple's own driver and RAVE plug-in.
- **More cards** — the Macintosh II Video Card (NuBus); the Cirrus 54M30 VGA and Symbios 53C825A SCSI chips of the Network Server as cards for any PCI slot. The Display Card 8•24 GC supports every monitor of Apple's ROM, on the generic ROM too.
- **Screen recording** — the toolbar's **Record** button (or `recorder.start`, or `--record=PATH` headless) records screen and sound losslessly to `.mkv`, at the original's speed; **Export MP4** converts a recording in the browser.
- **Internet Archive file server** — four read-only volumes of Macintosh software from archive.org in the Chooser, fetched as they are opened, with archives and disk images shown as folders.
- **EtherTalk on the Quadra 840AV and 660AV** — the built-in Ethernet reaches the AppleShare server.
- **Lua 5.4 is the script language** of the Terminal, headless scripts and breakpoint conditions.
- **Structured logging** — the Logs panel rebuilt with table, timeline, sequence and pivot views, typed events for SCSI, AppleTalk, exceptions, input and video, and export for other tools.
- **Disk images** — Applesauce MOOF floppies; bzip2, LZFSE and LZMA `.dmg` (xz writing on request).
- Period-correct Apple CD-ROM drives per model.

### Changed
- **Checkpoints and saved states from earlier versions cannot be loaded** — start the machine again from its disks. Stored ROMs and images are kept, but what the Mac wrote to its disks is only in the automatic save of 0.10.1, and starting any Mac in 0.11.0 overwrites that save. To keep those changes, first resume the Mac in [v0.10.1](https://pappadf.github.io/gs-pages/v0.10.1/) and copy the files out through the Shared folder.
- **The old shell script language and `.script` files are gone** (no compatibility) — `scripts/script-to-lua.py` converts them. Command lines such as `ls /tmp` work as before.
- **One tree of objects per machine** — some paths changed, and `storage=` and `startup=` in links now name a drive by its path (`machine.scsi.bus.device[0]:hd`); links in the old form stop with a message.
- PCI display cards take their monitor from the machine's display setting; the `monitor=` card option is gone. NuBus slots on the 7100, 8100 and 9150 are numbered as Apple labels them.
- **Performance** — a faster 68K core, and floating point in the PowerPC JIT; compressed images decode up to 4× faster, and large file copies in the browser take a fraction of the time. Breakpoints and logpoints no longer slow the machine down.
- **Each monitor has its own colour response**, the same on every Mac and card at up to 256 colours (most show Thousands and Millions without it); on many Macs the 16" and 21" now show bluish grays until "Page-White Gamma" is chosen, as Apple's software sets them up.
- New Machine groups models by family, lists a card once per video ROM (real or generic), and opens on the 7500 for the ROM it shares with the 8500 and 9500.
- The AppleTalk ImageWriter II is always in the Chooser, beside a serial ImageWriter, instead of one or the other.
- Loading a checkpoint over a running Mac asks first; **Save to computer…** on a disk in use includes what the Mac wrote to it.

### Fixed
- **Disk corruption in Faster on 68K Macs** — SCSI writes could lose bytes (Finder error 41, A/UX hangs, a blinking "?" after a restart).
- **Saving is crash-safe** — a crash, power cut or full storage during an automatic save no longer costs the disks or the Resume; pausing or switching off the Mac saves too, and large saved states load in seconds.
- **Damaged disk images start, or say why they cannot** — missing boot blocks, drivers or partition maps are repaired in memory; the image file is never changed.
- **Firefox shows the Mac's screen** — it stayed black while the Mac ran.
- **Ejected floppies** keep what the Mac wrote to them when their file is moved, renamed or deleted.
- **Two tabs** no longer crash on Resume, delete each other's autosave, or change images the other is using.
- **Restart** works on the Plus and with Mac OS on the G3; the Lisa Office System installer's **Start Up** restarts the Lisa.
- **MacWorks XL 3.0 starts from a ProFile hard disk too** — it stopped with error 23; starting from floppies already worked.
- **Display cards** — the 24AC and 8•24 GC with 32-bit addressing, at Thousands and Millions, and after a restart; the 12" monitor on the Quadra 700, 900 and 950, and the 16" on the 700 and 900; Thousands on the PCI Power Macs' built-in video.
- **Power Macintosh** — sound on the G3, serial ports under Mac OS 8.1, Mac OS 9 from an ATA disk on the G3, and mouse movement during file copies on the 6100, 7100 and 8100.
- **AV Quadras** — the date, the whole boot chime, and speech recognition's loudness; a notice when the camera or microphone goes away.
- **Sharing and printing** — folders and copies on the Shared folder from System 7, AppleTalk speed, and LaserWriter printing from Mac OS 9 on the G3 and from System 3.2.
- **Input** — clicks land where the pointer was and in order with the keys on a slow host; quick mouse movements in Linux; dead keys on German and French keyboards.
- **Apple's MacTest Pro** passes on the Quadra 700, IIci and Power Macintosh 7100 and 8500, with many fixes to SCSI, sound, video and interrupts behind it.
- 68K, FPU, MMU and PowerPC accuracy fixes, two code-review sweeps, and a long list of web-UI, import and debugger fixes.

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

[Unreleased]: https://github.com/pappadf/granny-smith/compare/v0.11.0...HEAD
[v0.11.0]: https://github.com/pappadf/granny-smith/compare/v0.10.1...v0.11.0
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
