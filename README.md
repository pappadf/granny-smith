# Granny Smith

[![CI](https://github.com/pappadf/granny-smith/actions/workflows/tests.yml/badge.svg)](https://github.com/pappadf/granny-smith/actions/workflows/tests.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](LICENSE)

**Granny Smith** is a browser-first Macintosh and Apple Lisa emulator spanning 56 computer models (57 machine profiles), from the Lisa 2 to the beige Power Macintosh G3 and the Apple Network Server.

> **See it:** [Demos of PlainTalk speech recognition, A/UX, Marathon, and more](GALLERY.md)

> **Try it:** [Run Granny Smith in your browser](https://pappadf.github.io/gs-pages/v0.10.1/)
> Use Chromium browser

[![WebAssembly JIT Booting Mac OS X 10.0](https://i.ytimg.com/vi/ZQJO3JfnMM4/hq720.jpg)](https://www.youtube.com/watch?v=ZQJO3JfnMM4)

## Emulated Computer Models

All models run their original ROMs unpatched, with devices emulated closely enough so that original drivers work.

- **Apple Lisa 2 and Macintosh XL**
- **Macintosh 128K, 512K, 512Ke, Plus, SE, SE FDHD, and Classic** (the compact 68000 Macs)
- **Macintosh II, II FDHD, SE/30, IIx, and IIcx** (the "GLUE" family; the Macintosh II with its AMU or an optional MC68851 PMMU)
- **Macintosh IIfx**
- **Macintosh IIci and IIsi** (the "MDU" family)
- **Macintosh LC, LC II, Classic II, and Color Classic** (the "V8" family)
- **Macintosh LC III, LC III+, LC 520, LC 550, and Color Classic II** (the "Sonora" family)
- **Macintosh Quadra 700, 900, and 950** (the "MCU" family)
- **Macintosh Centris 610 and 650, and Quadra 610, 650, and 800** (the "MEMC" family)
- **Macintosh LC 475, LC 575, and Quadra 605** (the "MEMCjr" family)
- **Macintosh Quadra 840AV and Centris 660AV** (the "AV" family)
- **Power Macintosh 6100, 7100, and 8100, and Workgroup Server 9150** (the "PDM" family)
- **Power Macintosh 7200, 7300, 7500, 7600, 8500, 8600, 9500, and 9600** (the "TNT" family)
- **Power Macintosh G3 (beige)** (the "Gossamer" family)
- **Apple Network Server 500 and 700** ("Shiner" based on the "TNT" family)

## Emulated NuBus Cards

NuBus display cards fit any machine with free slots, even one with built-in video. 

- **Apple Display Card 8•24** (the standard "JMFB" card)
- **Apple Display Card 24AC** (including hardware QuickDraw acceleration)
- **Apple Display Card 8•24 GC** (including hardware QuickDraw acceleration)

## Emulated PCI Cards and Devices

- **ATI Mach64 GX (Apple "Accelerated" PCI Card)** (including 2D hardware acceleration)
- **ATI Rage Pro** (the beige G3's on-board video)
- **ATI Rage 128** (full 2D and 3D with WebGPU acceleration)
- **3dfx Voodoo2** (full 3D with WebGPU acceleration)
- **Apple QuickDraw 3D Accelerator Card** (also known as "Gotham")
- **Cirrus Logic 54M30** (mainly used by ANS 700/500)
- **Symbios Logic 53C825A** (fast/wide SCSI with the on-chip SCRIPTS DMA engine)

## Emulated Printers

- **LaserWriter** — a virtual PostScript printer on each machine's AppleTalk network
- **ImageWriter** - on a Mac/Lisa serial port (incl. printing from Lisa Office System)
- **ImageWriter II** — on a Mac serial port
- **ImageWriter II with LocalTalk** - selectable in the Chooser


## Verified Guest/Target Operating Systems

The emulated computer models have been tested with various combinations of the following operating systems:

- **Mac OS System 2 to 9.2.1**
- **Mac OS X 10.0.3 and 10.1**
- **A/UX 1.x to 3.x**
- **Lisa Office System 3.1**
- **Lisa Xenix 3.0**
- **Lisa MacWorks XL 3.0**
- **Copland D11E4**
- **MkLinux DR3**
- **AIX 4.1.5**
- **Windows NT 4.0 (PowerPC)** (on the Apple Network Server)
- **OS/2 (PowerPC Edition)** (on ANS and Power Macintosh 8500)


## Work In Progress

- Power Macintosh 9500MP running BeOS

## Project Principles

Two principles guide the project: **stay true to the hardware**, and **keep it simple**. That may sound like a contradiction, as faithful hardware emulation rarely is simple, but we try to find a sweet spot between the two:

True to the hardware means that compatibility is achieved by behaving like the real underlying hardware, not by patching around differences. Machines boot their original, unpatched ROMs, and every needed on-board device the software touches is modeled. Chip behaviour is pinned against published Apple documentation and chip datasheets.

Keeping it simple means for users that the emulator runs in the browser with no installation. For developers, it means a highly portable C11 core with no special runtime requirements.

## Getting Started

1. **[Open Granny Smith](https://pappadf.github.io/gs-pages/v0.10.1/)** in a Chromium-based browser.
2. Load a ROM for the machine you want (Granny Smith includes no Apple ROMs) and a disk with system software.
3. Choose **New Machine**, pick the model and its disks, and click **Start**.

[Getting started](docs/user/getting-started.md) walks through each step; the rest of the user guide is in [docs/user/](docs/user/).

Disk images can be raw (`.dsk`, `.img`), UDIF (`.dmg`, read and written), QCOW2 (imported and staged, then converted on the fly), bare HFS volumes or driverless partitioned disks (such as many archive.org images), compressed (`.sit.hqx`), or packaged in `.zip` archives. They are decompressed transparently via the in-tree [peeler](src/peeler) library.

Every subsystem is exposed through a self-describing object model, reachable from the built-in Terminal console (syntax highlighting, completion, signature hints, and a structural command browser) and from Lua scripts — breakpoints, watchpoints, logpoints, and MMU translation on every MMU kind.

For build, test, and contribution instructions, see [CONTRIBUTING.md](CONTRIBUTING.md). Architecture and design docs live in [docs/guide/ARCHITECTURE.md](docs/guide/ARCHITECTURE.md), and coding guidelines in [AGENTS.md](AGENTS.md).

## Known Limitations

- **Safari** - starts and runs (v0.9.0 fixed startup on static hosts and mouse grabbing), but known rendering and audio issues remain
- **Firefox** - works, but is tested less than the Chromium-based browsers
- **Ethernet** - the AV machines' built-in Ethernet (MACE) carries EtherTalk to the emulated AppleTalk network (choose "EtherTalk Built In" in the Network control panel); the Quadras' SONIC, the PCI Power Macs' MACE and the beige G3's BMAC are modeled at the register level but have no cable; nothing is bridged to a host network, and everywhere else networking is AppleTalk over LocalTalk (serial)
- **Sound input** - modeled on the AV machines (Singer): the browser microphone reaches the guest's Sound control panel and PlainTalk speech recognition. The PDM and TNT machines' AWACS plays sound but its input is not modeled, and the Quadras' EASC runs as an ASC-compatible core

## A Note on AI

This project allows the use of AI. This is not limited to code generation or code review; it also includes documentation and reverse engineering of the hardware involved.
There is no intention to track, at the file or commit level, which code was generated with AI assistance and which was not. I know that AI may be a red flag for some people, and I fully respect that.

## Related Projects

Sibling projects this one is built on:

- **[powerpc-sail](https://github.com/pappadf/powerpc-sail)** - a formal, executable Sail specification of the PowerPC ISA
- **[powerpc-test](https://github.com/pappadf/powerpc-test)** - single-instruction test vectors for the PowerPC 601, generated from `powerpc-sail`
- **[m68k-sail](https://github.com/pappadf/m68k-sail)** - a formal, executable Sail specification of the 68000 family
- **[m68k-test](https://github.com/pappadf/m68k-test)** - the same idea for the 68k, generated from the `m68k-sail` model
- **[peeler](https://github.com/pappadf/peeler)** - a C library for unpacking legacy Macintosh archive formats
- **[EfterScript](https://github.com/efterscript/efterscript)** - a PostScript interpreter; its `platen` library renders LaserWriter print jobs to PDF
- **[emu-core-bench](https://github.com/pappadf/emu-core-bench)** - measured comparisons of interpreter-core designs

## Acknowledgments

- [raddad772](https://github.com/raddad772) for the 68K test suite ([single-step-tests](https://github.com/SingleStepTests/m68000))
- [Emscripten](https://emscripten.org/) for the WebAssembly toolchain

## Trademarks

All trademarks referenced in this project are the property of their respective owners and are used for identification purposes only. This project does not claim any endorsement by or affiliation with the trademark holders.

## License

[MIT](LICENSE)
