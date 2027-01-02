# Creating a machine

The **New Machine** dialog builds a machine to your specification: model,
memory, monitor, expansion cards, drives and the disks in them. Open it
with **New Machine...** on the Home screen. If a machine is running, shut
it down first (the power button in the toolbar).

![The New Machine dialog for a Macintosh IIcx](images/new-machine.png)

The dialog shows only what the chosen model has: a Plus has no Addressing
or Expansion Cards sections, a Lisa has a ProFile port instead of SCSI,
and so on. [Supported machines](machines.md) lists what each model offers.

## 1. Machine

1. **Model** — every model whose ROM you have loaded, under a heading for
   its family: Compact Macs, Macintosh II, Macintosh LC, Quadra and Centris,
   Power Macintosh (NuBus), Power Macintosh (PCI), Power Macintosh G3,
   Servers (the Workgroup Server 9150 and the Network Server) and Lisa (the
   Lisa 2 and Macintosh XL); oldest first within each. If the list is empty
   ("No ROMs in storage"), go **Back** and use **Load ROM...** first, or
   drop a ROM file on the dialog: it is stored and selected here (its model,
   or the one chosen when the ROM starts it too), and nothing starts until
   you click **Start**. With the Power Macintosh 7500/8500/9500 ROM the
   form opens on the 7500, which has built-in video.
2. **Memory** — the RAM installed. The default is a typical configuration
   for the model.
3. **AppleTalk** — **Active** (default) connects the Mac to Granny Smith's
   simulated AppleTalk network, with a file server and a LaserWriter (see
   [Sharing files](sharing-files.md) and [Printing](printing.md)).
   **Inactive** leaves the Mac's printer port free for a serial printer.
   System 7.5 and later keep a setting of their own on the startup disk; if
   the Chooser says **Active** or **Active on restart**, click **Inactive**
   there too, and restart the Mac when it still keeps the printer port to
   itself (Mac OS 8.1 does).
4. **ImageWriter** — **None**, **ImageWriter** or **ImageWriter II**. The
   printer is connected to the serial port AppleTalk does not use: the
   modem port while AppleTalk is active, else the printer port. Choose that
   port in the Chooser. On a Lisa it is Serial A.
5. **Addressing** (68K Macs with a choice) — **24-bit** or **32-bit**, the
   Memory control panel's setting before the first boot. System 6 needs
   24-bit; Mac OS 7.6 and later need 32-bit. When the ROM is not 32-bit
   clean (SE/30, IIx, IIcx), the dialog says that 32-bit needs MODE32 on
   the startup disk.
6. Model-specific options, such as the Network Server's **keyswitch** and
   **power supplies**.

## 2. Monitor

1. **Connected to** — shown when the machine has more than one place to
   plug the monitor in (built-in video and a display card, or two display
   cards): the one the monitor is connected to. The card list in §3 marks
   that card **connected** and the others **no monitor**.
2. **Monitor** — the display connected there. Machines with a built-in
   screen show it here without a choice.
3. **Video mode** — **Default (chosen by the Mac)** lets the Mac pick, as
   a new Mac would; or choose a resolution and colour depth to start in.
   The Macintosh II, IIx and IIcx can't start in Thousands or Millions of
   colors, so these are not in their list. With a disk that has 32-Bit
   QuickDraw, such as System 7, choose them in the **Monitors** control panel.

**The same monitor can look different on two Macs.** Each emulated monitor
has its own colour response, as a real one has, and each Mac or display card
corrects for it in its own way:

- The **16″ and 21″ Macintosh Color Displays** show neutral grays on the
  Quadra 700 and 900 and with the Display Card 8•24 and 8•24 GC. On the
  Quadra 950, the Centris and Quadra 610 to 800, the LC III and later LCs, the
  AV Macs and the Power Macs, and with the Display Card 24AC and the ATI
  cards, light grays and colours are **bluish**. This is intended: those Macs
  start with a different correction ("Mac Std Gamma"). Pure white stays white.
- In **Thousands** and **Millions** of colours most Macs and cards bypass the
  correction and the response, so the grays are darker and neutral; the Power
  Macintosh 7200, 7500, 7600 and 8500 look the same at every depth.
- To make them neutral where the Mac offers it, open the **Monitors** control
  panel, hold down **Option** while you click **Options…**, and choose
  **Page-White Gamma**.
- Or choose another monitor: the 13″ RGB and the Multiple Scan displays are
  neutral on every Mac.

Apple published no measurements of these monitors. Their response is worked
out from the corrections in Apple's own software, so take the exact tint as an
estimate.

## 3. Expansion cards

Machines with NuBus or PCI slots list their cards, each with its slot and
whether the monitor is plugged into it (**connected** / **no monitor**).

![Adding a card](images/add-card.png)

1. Click **Add card**, choose the card and the slot, and click **Add**.
2. Remove a card with its **×**.

The list offers only the cards the model takes. Every card is in
[Supported machines](machines.md) §8: four NuBus cards (the Macintosh
Display Cards 8•24, 24AC and 8•24 GC, and the Macintosh II Video Card) and
six PCI cards (the Apple Accelerated PCI Graphics Card, the ATI Rage 128 GL,
the 3dfx Voodoo2, the Apple QuickDraw 3D Accelerator Card, the Cirrus Logic
54M30 VGA card and the Symbios 53C825A SCSI card).

A card marked **ROM needed** cannot be added until its ROM is loaded:
choose it, and the form says "Needs the card's expansion ROM (.prom)" (a
PCI card) or "Needs the card's declaration ROM (.vrom)" (a NuBus card) and
offers **Load ROM...**.

A NuBus display card that can run Granny Smith's own declaration ROM is
listed once per ROM: **… (generic video ROM)**, on Granny Smith's ROM,
always; and **… (real video ROM)**, on Apple's, once you have loaded that
ROM. On the SE/30 the same choice is the
**Video ROM** option (§1): **Real video ROM** (once its ROM is loaded) or
**Generic video ROM**. The choice is yours: if you load Apple's ROM while the
form is open, the card already in it keeps the ROM it has. To change it,
remove the card and add the other one.

Some cards have options on their row. Where your browser supports WebGPU,
the 3dfx Voodoo2 and the ATI Rage 128 have a **Rendering** menu,
**Software** or **WebGPU** (see [Sound, camera and 3D](sound-and-video.md)
§3); the Rage 128 also has **Video memory**. The options of the card the
monitor is connected to are shown in the Monitor section (§2) instead.

## 4. Floppy drives

Each drive has a menu:

- **(no disk)** — leave it empty.
- A disk you have loaded before that the drive can read (an 800K drive does
  not list 1.4 MB disks; a `.moof` disk is always listed) and that the other
  drive does not have.
- **Load image...** — pick a floppy image from your computer; it is stored
  and selected. A disk this drive cannot read is stored too, but not
  selected, and a notice says why.
- **Create blank image...** — a new, empty 800K or 1.4 MB floppy (400K for
  the 400K drives of the 128K and 512K). The
  dialog asks for its name, filled in as **Untitled 800 KB** or
  **Untitled 1.4 MB**; a name already taken gets a number (**Untitled
  800 KB 2**).

Where the model allows a second drive, its type menu offers **None** or
the drive type (for example **SuperDrive (1.4 MB)**, or an **800K drive**
on the Plus).

## 5. Storage

1. Each bus (SCSI, ATA, or the Lisa's ProFile port) lists its devices. A
   hard disk and a CD-ROM drive have an **ID** menu and a media menu; the
   **×** removes the device, and **Add device** adds another.
2. The hard disk's menu offers the disks you have stored that suit the bus
   (the Lisa's ProFile port lists ProFile images only, and a SCSI or ATA bus
   lists no ProFile image), **Load image...**
   and **Create blank image...**. A blank hard disk is made at the size of
   a real Apple drive (from 20 MB, HD20SC, up to 1 GB, HD1000SC) and is
   unformatted, like a new drive: initialise it from the installer or with
   Apple HD SC Setup / Drive Setup. The dialog's **Name** is filled in from
   the size (**Untitled 20 MB**) and can be changed before **Create**; it
   becomes the image's file name, with a number added if the name is
   taken.

   ![Creating a blank hard disk](images/create-blank.png)

3. The CD-ROM drive's menu offers your stored CD images and
   **Load image...**.
4. **Start up from** — the disk the Mac starts from (it sets the Startup
   Disk control panel), or **No default (search all drives)**. A startup
   floppy in the internal drive is always tried first, as on a real Mac
   (not on a Lisa, below).
   A hard disk with no image starts empty (mount an image into it from
   the **Images** panel while the machine runs), so it cannot be the
   startup disk: until you choose its image this shows **No default**. A
   Lisa or Macintosh XL starts from its ProFile and not from the floppy, except
   that an empty or blank ProFile leaves a startup floppy (MacWorks, an
   installation diskette) to start.
   A disk image's Mac OS volumes are listed by name, one entry each
   ("Hard disk · Primary ATA bus Master · Macintosh HD"). On the Power
   Mac G3 the volume chosen on an ATA disk is the one Open Firmware
   starts, so this is how a Mac OS X disk boots: choose its volume (a
   Mac OS X volume is chosen for you when the disk has one). Every new G3
   carries Apple's Mac OS X patch in its NVRAM, as one that has run
   Mac OS X does, and still starts Mac OS 8 and 9 from SCSI or ATA. Mac
   OS X starts from an ATA disk only; the form says so when its volume is
   on a SCSI disk.
   The Plus has no **Start up from**: its ROM always starts from the disk
   with the highest SCSI ID.

## 6. Start

- **Start** builds and starts the machine. The status bar then shows the
  model and memory size. While an image is still loading, its menu says so
  and **Start** waits for it. If the machine cannot be started, a notice
  says why and the form stays as you left it.
- **Reset to defaults** returns every option to the model's default.
- **Back** returns to the Home screen without starting anything.

The machine you start is added to **RECENT** on the Home screen; click it
there next time to boot the same configuration again.

## 7. The same thing as a link

Everything in this dialog can also be written into the page's address, so
a link starts a ready-made machine: `model=`, `memory=`, `addressing=`,
`monitor=`, `mode=`, the media slots and more. See
[URL parameters](url-parameters.md).
