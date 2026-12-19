# Gallery

Demos of Granny Smith running real Macintosh (and Lisa) software. Click any thumbnail to watch on YouTube.

> [Try Granny Smith yourself →](https://pappadf.github.io/gs-pages/latest/)

---

## Operating Systems

### Booting Copland (Mac OS 8) on an Emulated Power Macintosh 7100

[![Copland D11E4 booting to the Finder desktop on an emulated Power Macintosh 7100](https://i.ytimg.com/vi/BelSAvdV2A0/hq720.jpg)](https://www.youtube.com/watch?v=BelSAvdV2A0)

Apple's Copland — the next-generation "Mac OS 8" that was cancelled before it shipped — booting to the Finder desktop on an emulated Power Macintosh 7100. This is the D11E4 developer release, running unmodified: the emulated 7100 brings up Copland's microkernel, mounts the boot volume, and hands off to the Finder. *(August 2026)*

### WebAssembly JIT Booting Mac OS X 10.0

[![Mac OS X 10.0 booting in the browser](https://i.ytimg.com/vi/ZQJO3JfnMM4/hq720.jpg)](https://www.youtube.com/watch?v=ZQJO3JfnMM4)

Mac OS X 10.0 booting in a browser tab. The emulator's JIT translates the guest's PowerPC code to WebAssembly on the fly, which is what makes an operating system of this size usable in the browser. *(October 2026)*

### Installing Rhapsody DR2 on an Emulated Power Macintosh 8500

[![Rhapsody DR2 installing on an emulated Power Macintosh 8500](https://i.ytimg.com/vi/Soog3vr1nmI/hq720.jpg)](https://www.youtube.com/watch?v=Soog3vr1nmI)

A complete, unedited install of Rhapsody Developer Release 2, Apple's 1998 preview of what became Mac OS X. The Power Mac 8500 is configured on camera, boots the installer CD under Mac OS 8, formats a blank disk with Drive Setup, installs Rhapsody and logs in to the Workspace Manager desktop. *(November 2026)*

### Emulated Apple Network Server 700 Booting AIX 4.1.5

[![AIX 4.1.5 booting on an emulated Apple Network Server 700](https://i.ytimg.com/vi/_4h7tP0lUMk/hq720.jpg)](https://www.youtube.com/watch?v=_4h7tP0lUMk)

IBM's AIX 4.1.5 booting on an emulated Apple Network Server 700, Apple's PowerPC server that ran AIX instead of the Mac OS. The system was installed from the AIX CD-ROM in the emulator beforehand. *(September 2026)*

### Emulated Power Macintosh 7100 Booting MkLinux DR3

[![MkLinux DR3 booting on an emulated Power Macintosh 7100](https://i.ytimg.com/vi/HemS_rO3BHM/hq720.jpg)](https://www.youtube.com/watch?v=HemS_rO3BHM)

MkLinux Developer Release 3, the Apple-sponsored Linux that runs on top of the Mach microkernel, booting on an emulated Power Macintosh 7100. *(August 2026)*

### Emulated Macintosh IIfx Booting A/UX 3.0.1

[![A/UX 3.0.1 booting on an emulated Macintosh IIfx](https://i.ytimg.com/vi/KlJAWr3AL9s/hq720.jpg)](https://www.youtube.com/watch?v=KlJAWr3AL9s)

A/UX 3.0.1 booting on an emulated IIfx — an interesting workload because it's one of the few that exercises the IIfx's bus-master DMA. Where its contemporaries drove the NCR 53C80 SCSI controller by hand, the IIfx pairs it with a dedicated SCSIDMA engine that moves entire transfers to and from memory on its own. *(June 2026)*

### Installing A/UX 2.0.1 from Floppies and CD-ROM on an Emulated Macintosh IIci

[![A/UX 2.0.1 installation on an emulated Macintosh IIci](https://i.ytimg.com/vi/rZcQEmM4GyQ/hq720.jpg)](https://www.youtube.com/watch?v=rZcQEmM4GyQ)

A/UX 2.0.1 (1991), Apple's UNIX for the Macintosh, installed from scratch on an emulated IIci by following Apple's own Installation Guide: partitioning the disk with HD SC Setup, installing the Mac OS from floppies, booting the installer from the Floppy Launch and Floppy Root disks, and installing the rest from the CD-ROM. Nothing is cut. *(November 2026)*

### Installing Windows NT 4.0 for PowerPC on an Emulated Apple Network Server 500

[![Windows NT 4.0 for PowerPC installing on an emulated Apple Network Server 500](https://i.ytimg.com/vi/E61rIaY2BjY/hq720.jpg)](https://www.youtube.com/watch?v=E61rIaY2BjY)

Windows NT 4.0 for PowerPC, the port Microsoft shipped in 1996 for IBM and Motorola machines but never for Apple's, installed on an emulated Apple Network Server 500. *(September 2026)*

### Installing and Booting OS/2 for PowerPC on an Emulated Apple Network Server 500

[![OS/2 Warp, PowerPC Edition on an emulated Apple Network Server 500](https://i.ytimg.com/vi/4-sT5AOjN9Q/sddefault.jpg)](https://www.youtube.com/watch?v=4-sT5AOjN9Q)

OS/2 Warp, PowerPC Edition — IBM's rare PowerPC port of OS/2, which never ran on Apple hardware — installed and booted on an emulated Apple Network Server 500 with the help of [powermac-os2](https://github.com/pappadf/powermac-os2). *(November 2026)*

---

## Graphics and 3D Acceleration

### Quake III on an Emulated Power Mac G3: Software vs. WebGPU Rendering

[![Quake III Arena side by side with software and WebGPU rendering](https://i.ytimg.com/vi/J0f7PesRQIo/hq720.jpg)](https://www.youtube.com/watch?v=J0f7PesRQIo)

Quake III Arena's demo "four" on an emulated Power Macintosh G3 with an ATI Rage 128 under Mac OS 9.2.1, side by side. The only difference is the emulated card's Rendering option: drawn on the CPU, the guest slows down and Quake manages about 6 fps; drawn by the host GPU through WebGPU, it runs at full speed and reaches about 41 fps. *(November 2026)*

### Power Macintosh 7500 and Voodoo2 Emulated in the Browser

[![Quake running on an emulated Power Macintosh 7500 with a Voodoo2](https://i.ytimg.com/vi/XTK3rPJIl8c/hq720.jpg)](https://www.youtube.com/watch?v=XTK3rPJIl8c)

Quake on an emulated Power Macintosh 7500 fitted with a 3dfx Voodoo2. The emulated card translates everything the guest asks it to draw into native WebGPU calls, so the host GPU does the rendering. *(September 2026)*

### Emulating Apple's QuickDraw 3D Accelerator Card: Virtual Wings Comparison

[![Virtual Wings with software rendering and with the emulated QuickDraw 3D Accelerator Card](https://i.ytimg.com/vi/tGFOB9cw02Q/hq720.jpg)](https://www.youtube.com/watch?v=tGFOB9cw02Q)

Virtual Wings (1997) on an emulated Power Mac 8500, side by side: QuickDraw 3D software rendering on the left, and Apple's rare QuickDraw 3D Accelerator Card (codename "Gotham") on the right, emulated and driven by Apple's original drivers. Virtual Wings only draws textured terrain when it finds 3D hardware. *(November 2026)*

### Macintosh Display Card 8•24 GC — with Working Acceleration

[![The 8•24 GC accelerator benchmarked in the emulator](https://i.ytimg.com/vi/Rhv8IiNycAw/hq720.jpg)](https://www.youtube.com/watch?v=Rhv8IiNycAw)

Apple's first "GPU": the 1990 Display Card 8•24 GC, a $1,999 NuBus card with an AMD Am29000 RISC processor that offloaded QuickDraw from the CPU. Here it runs in an emulated IIcx under System 7.1 with unmodified Apple drivers. Rather than emulating the Am29000 itself, the card's drawing engine is implemented natively in the emulator - the command protocol, RPC channel and drawing queue behave exactly like the real firmware's, and the Mac-side software can't tell the difference. Norton System Info's video benchmark runs twice to measure the effect: acceleration off, then on. *(July 2026)*

### Marathon on a Virtual Macintosh IIfx — 8•24 GC Accelerated

[![Marathon running on an emulated IIfx with 8•24 GC](https://i.ytimg.com/vi/7fpy4xqSDLw/hq720.jpg)](https://www.youtube.com/watch?v=7fpy4xqSDLw)

Bungie's Marathon on an emulated Macintosh IIfx with the Display Card 8•24 GC. The card has no "3D" acceleration, but Marathon renders to an offscreen bitmap and blits each frame with CopyBits — so the emulated QuickDraw acceleration genuinely improves the frame rate. *(July 2026)*

### Benchmarking the Macintosh Display Card 24AC: Acceleration On vs. Off

[![Norton System Info benchmarking the emulated 24AC](https://i.ytimg.com/vi/oXxxA1ID1pA/hq720.jpg)](https://www.youtube.com/watch?v=oXxxA1ID1pA)

The emulated Display Card 24AC running Norton System Info 3.1's video benchmark under System 7.1, with hardware acceleration on and off. Absolute numbers depend as much on the host as on the emulated target, but the relative comparison is what's interesting. *(July 2026)*

---

## Speech, Video, Networking and Printing

### PlainTalk Speech Recognition on an Emulated Quadra 840AV (DSP3210)

[![PlainTalk speech recognition running on an emulated Quadra 840AV](https://i.ytimg.com/vi/gxC3R-aSVM4/hq720.jpg)](https://www.youtube.com/watch?v=gxC3R-aSVM4)

Apple's 1993 PlainTalk speech recognition taking a series of spoken commands, from "Computer, open the Trash" to a short conversation about restarting. The interesting part is where the work happens: the Quadra 840AV shipped with an on-board AT&T DSP3210, a 32-bit floating-point DSP running alongside the 68040, and PlainTalk was its flagship application. Every command is processed, sample by sample, by PlainTalk's original DSP code inside a full emulation of that chip. *(November 2026)*

### Emulating the Video Input Path of the Macintosh Quadra 840AV

[![Live webcam video digitized by the emulated 840AV](https://i.ytimg.com/vi/zUiRTOQy7RM/hq720.jpg)](https://www.youtube.com/watch?v=zUiRTOQy7RM)

The browser's webcam fed into the emulated 840AV's video digitizer as a live NTSC source - real-time video capture on a 1993 Mac, running in a browser tab. *(August 2026)*

### Browsing the Internet Archive over AFP/AppleShare

[![An emulated Macintosh browsing the Internet Archive as an AppleShare volume](https://i.ytimg.com/vi/eUWYaMLy4co/hq720.jpg)](https://www.youtube.com/watch?v=eUWYaMLy4co)

The Internet Archive mounted in the emulated Mac as an ordinary AppleShare volume. The emulator unpacks archives, compressed files and disk images on demand and presents their contents as plain folders, so applications can be opened and launched straight from the archive. *(October 2026)*

### Emulated LaserWriter and Macintosh Running System 8.1

[![Printing to an emulated LaserWriter from System 8.1](https://i.ytimg.com/vi/vtI2QdJCNH0/hq720.jpg)](https://www.youtube.com/watch?v=vtI2QdJCNH0)

Printing from an emulated Macintosh running System 8.1 to an emulated LaserWriter, all in the browser. *(October 2026)*

### Emulated ImageWriter with Apple Lisa 2 and LisaDraw

[![LisaDraw printing to an emulated ImageWriter](https://i.ytimg.com/vi/7lkppjkcnKE/hq720.jpg)](https://www.youtube.com/watch?v=7lkppjkcnKE)

A LisaDraw drawing printed from an emulated Apple Lisa 2 to an emulated ImageWriter. *(October 2026)*

---

## Apple Lisa

### Booting Lisa Office System 3.1 on an Emulated Apple Lisa 2

[![Lisa Office System 3.1 on an emulated Lisa 2](https://i.ytimg.com/vi/rYM1fCCsnXI/hq720.jpg)](https://www.youtube.com/watch?v=rYM1fCCsnXI)

The Lisa Office System 3.1 booting on an emulated Apple Lisa 2. *(June 2026)*

### Installing Xenix 3.0 from Floppies on an Emulated Lisa 2

[![Xenix 3.0 installation on an emulated Lisa 2](https://i.ytimg.com/vi/IyyMSOJn64Q/hq720.jpg)](https://www.youtube.com/watch?v=IyyMSOJn64Q)

Microsoft's Xenix 3.0 (a UNIX for the Lisa) installed from the original floppy set onto an emulated Lisa 2. *(June 2026)*

### Emulated Macintosh XL (Apple Lisa 2) Booting MacWorks XL 3.0

[![MacWorks XL 3.0 booting on an emulated Macintosh XL](https://i.ytimg.com/vi/8BvvyhE_fvU/hq720.jpg)](https://www.youtube.com/watch?v=8BvvyhE_fvU)

MacWorks XL 3.0 turning an emulated Lisa 2 into a Macintosh XL. *(June 2026)*
