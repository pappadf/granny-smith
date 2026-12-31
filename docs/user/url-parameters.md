# URL parameters

A link to the emulator page can carry a whole machine: its ROM, its disks
and its configuration. Opening such a link downloads the files, stores them
in the browser, and boots the machine straight away — no Home screen, no
dialog, no questions. Use links to share a ready-made machine, or to
bookmark one you use often.

All URLs below are examples of the *form* a link takes; `example.com`
stands for wherever your files are hosted.

## 1. A first example

```
https://<emulator page>/?rom=https://example.com/roms/MacIIci.rom&hd0=https://example.com/disks/System753.img
```

1. The page downloads the ROM, identifies it (a Macintosh IIci ROM), and
   picks the model.
2. It downloads the hard-disk image, stores it, and attaches it as the
   startup disk.
3. The machine starts. While files download, the screen shows one row per
   file with its progress, and **Cancel**, which stops the downloads,
   removes the partly downloaded files and goes back to the Home screen
   (files already downloaded stay in Images).

![Downloading the machine's ROM and disks](images/url-boot-progress.png)

## 2. Media

| Parameter | What it does |
|---|---|
| `rom=<url>` | The machine's ROM. Required to boot: a link without `rom=` opens the Home screen (offering **Resume** as usual); its floppies go into the running or resumed machine, and any other media are only stored in Images, with a notice saying so. |
| `rom=<url>&rom=<url>` | A ROM dumped as two chip halves (the Lisa's and the Macintosh XL's boot ROMs). Order does not matter; the page tries both and keeps the one whose checksum is correct. |
| `fd0=<url>`, `fd1=<url>` | Floppy for the first or second floppy drive (when the model has that drive). |
| `hd0=<url>`, `hd1=<url>`, … | Hard disk for the model's first, second, … hard-disk position. `hd0` is the startup disk — on SCSI, IDE or the Lisa's ProFile alike. With `config=` (§3), the positions are that configuration's hard disks, its startup disk first — so a configuration that puts the disk on another bus gets it there. |
| `cd=<url>` | CD image for the CD-ROM drive, on a model that has one. With `config=` (§3), the drive is that configuration's — on the G3, a configuration can put it on the secondary ATA bus, where Mac OS X 10.0 boots its install CD. |
| `vrom=<url>` | A display card's declaration ROM, used for this boot ahead of any other stored revision (SE/30, IIcx, IIfx and other NuBus machines). It does not add the card: choose that with `config=` (§3). The ROM of a card the machine does not have is left out, with a notice. |

Short forms: `hd=` means `hd0=`, `fd=` means `fd0=`. Parameter names are
not case-sensitive (`ROM=`, `Rom=` and `rom=` are the same); if a name is
given twice, the first one counts (except `rom=`, above).

### 2.1 Blank disks

Instead of a URL, a hard-disk or floppy slot can take `blank:` and a size,
which creates a new, empty disk — for example an empty drive to install
system software on:

```
?rom=…&cd=https://example.com/cds/System75.iso&hd0=blank:HD230SC   an Apple HD230SC (230 MB) drive
?rom=…&fd0=https://example.com/disks/Install1.dsk&hd0=blank:80mb  80 MB, rounded up to an Apple drive size (HD80SC)
?rom=…&hd0=blank:100m                                         exactly 100 MiB, no particular drive model
?rom=…&fd1=blank:800k                                         a blank 800K floppy (or 1440k)
```

- A hard disk takes an Apple drive model (`HD20SC` … `HD1000SC`), a size in
  MB or GB rounded up to the next model (`40mb`, `1gb`; a size past the
  largest model, about 1 GB, is refused), or an exact size (`100m`,
  `512k`, `2048m`), up to 2 GB. Apple HD SC Setup before 7.3.5 can't
  initialise a disk larger than 1024 MB, which `1gb` and `HD1000SC` are
  (1034 MB): use `1024m` with it. On a Lisa: `blank:5mb` or `blank:10mb`
  (the two ProFile sizes).
- The disk is unformatted, like a new drive: initialise it from the
  installer or with the disk setup utility.
- Reloading the same link attaches the *same* blank disk again rather than
  making another; `blank!:` instead of `blank:` replaces it with a fresh
  one.
- An impossible size is reported, and the machine boots without that disk.

### 2.2 Files inside archives

A value may point into a `.zip`, `.sit`, `.sea`, `.cpt`, `.hqx` or `.bin`
archive by continuing the path after the archive's name:

```
rom=https://example.com/files/roms.zip/Mac%20IIci/iici.rom
fd1=https://example.com/files/Games.sit/Dark%20Castle.img
```

The archive is downloaded whole and the named member taken out (matched
exactly, then ignoring case, then by a unique base name). An archive named
with no member gives its first suitable file: the first that is a medium
of the parameter's kind (a read-me beside the disk is passed over).
Compressed `.gz` files and zip members are unpacked as they download.

## 3. Configuration

Every option of the [New Machine dialog](new-machine.md) can be set by
name. The value may be the option's id or its label, ignoring case and
spaces.

| Parameter | Example | Meaning |
|---|---|---|
| `model=` | `model=q900` | Which model to boot when the ROM serves several (here the Quadra 900 rather than the 700). Ids are in [Supported machines](machines.md). A model the ROM cannot boot is ignored, with a notice naming the models it can. |
| `memory=` (or `ram=`) | `memory=32MB`, `memory=32768` | RAM size (MB with a unit, or KB as a number). |
| `addressing=` | `addressing=32` | 24- or 32-bit addressing on 68K Macs that have the choice. Use `32` for Mac OS 7.6 and later, `24` for System 6 – 7.5. |
| `appletalk=` | `appletalk=inactive` | Connect to the simulated AppleTalk network or not. |
| `imagewriter=` | `imagewriter=imagewriter2` | Attach an ImageWriter (`imagewriter`, `imagewriter2`) or not (`none`). |
| `monitor=` | `monitor=21in_rgb` | The monitor (`13in_rgb`, `12in_rgb`, `15in_portrait`, `21in_rgb`, …). |
| `mode=` | `mode=1152x870x8` | Startup video mode: width × height × bits per pixel; `1152x870` alone picks the deepest mode at that size. |
| `display=` | `display=nubus_9` | Which display device the monitor is plugged into, on a machine with several. |
| model options | `keyswitch=service`, `power_supplies=two` | Any other option the model has. |
| `storage=` | `storage=machine.scsi.bus.device[0]:hd,machine.scsi.bus.device[4]:cd` | The drives, replacing the model's default list: `bay:type` entries (`hd` or `cd`), separated by commas, each drive by its bay's path in the machine (`machine.scsi.bus.device[0]` is SCSI ID 0 on a 68K Mac; on a G3 the primary ATA bus's master is `machine.board.grackle.heathrow.ata.channel[0].device[0]`; `catalog.profile` in the terminal lists every bus's bays). `hd0=`, `hd1=` and `cd=` then go to these drives (blank disks included): `hd0=` to the startup disk, the others in bus and ID order. A SCSI CD-ROM drive may name which Apple drive it is, `machine.scsi.bus.device[3]:cd@applecd600i`: `applecd` (AppleCD SC Plus), `applecd300i`, `applecd300iplus`, `applecd600i`, `applecd600i-sony`, `applecd1200i`, `applecd1600i` or `applecd24x`. Without one, it is the drive the model shipped with. |
| `startup=` | `startup=machine.scsi.bus.device[0]`, `startup=machine.scsi.bus.device[0]:3`, `startup=none` | The startup device, as its bay's path, and on the Power Mac G3 optionally the startup volume's partition number on that disk, as `bay:partition` (`files.identify` in the terminal lists a disk's volumes and their numbers). Without it, a `storage=` starts up from its first hard disk on a bus the startup record can name. The Plus has no startup device setting, so it ignores `startup=`. |
| `nvram.<variable>=` | `nvram.boot-command=0 bootr` | An Open Firmware variable, set before the machine first runs (Power Mac 7500/8500/9500, the G3): any variable `printenv` lists, booleans `true`/`false`, numbers hex, strings as given. `nvram.nvramrc=` may span lines (`%0A`). One the firmware does not have stops the boot with a message naming it. |
| `config=` | `config=<…>` | A complete configuration, as the dialog holds it (base64url-encoded JSON). The other parameters then edit it. Everything but the expansion cards can be said with the readable parameters above, so links rarely need it. |

A value the model does not offer is shown in a notice and left out — the
machine boots without that change. A link that names its drives by bus and
number, as older ones did (`storage=ata0:0:hd`), is not started at all: a
message says so, and nothing is downloaded. An option the model does not have at
all (`addressing=` on a Plus) is ignored.

Example — a Macintosh IIfx with 16 MB, in 32-bit mode from the first
instruction, on a 21″ monitor at 1152 × 870 in 256 colours:

```
?rom=https://example.com/roms/MacIIfx.rom&vrom=https://example.com/roms/824-card.rom&hd0=https://example.com/disks/MacOS81.img&memory=16MB&addressing=32&monitor=21in_rgb&mode=1152x870x8
```

Example — a Power Macintosh G3 booting Mac OS X from a disk on the primary
ATA bus, with the CD-ROM drive on the secondary bus. The startup device names
the disk's Mac OS X volume, partition 3 (what `files.identify` reports among the `volumes` of
a disk with no driver partition); a new G3's NVRAM already carries Apple's
Mac OS X patch, and the partition becomes Open Firmware's `boot-device`:

```
?rom=https://example.com/roms/G3.rom&hd0=https://example.com/disks/MacOSX.img&model=pmg3dt&storage=machine.board.grackle.heathrow.ata.channel[0].device[0]:hd,machine.board.grackle.heathrow.ata.channel[1].device[0]:cd&startup=machine.board.grackle.heathrow.ata.channel[0].device[0]:3
```

## 4. Page settings

| Parameter | Values | Meaning |
|---|---|---|
| `speed=` | `paced`, `accelerated`, `turbo` | Start in **Real**, **Faster** or **Max** speed (see [The interface](interface.md) §2). Any other value is ignored, with a notice. |
| `skin=` | `midnight`, `starlight`, `platinum`, `aqua`, `workbench`, `workbench-light` | Show this visit in another appearance. Not saved; an unknown name is ignored. |

## 5. Writing links that work

### 5.1 Encoding

Browsers let `:` and `/` through as they are, so most hand-typed links
work. Encode a value (as JavaScript's `encodeURIComponent` does) when it
contains:

- `&` — it would end the value (write `%26`);
- `#` — it would end the address (`%23`);
- `+` — it would become a space (`%2B`);
- `%` — it would start an escape (`%25`);
- a `?` query string of its own — encode the whole value.

Spaces can be typed or written `%20`.

### 5.2 Where the files can live

The page fetches each URL exactly as written, from your browser. The
server must therefore allow other sites to read the file — it must send
*CORS* headers (`Access-Control-Allow-Origin`). Many file hosts do not; a
link to such a host fails with a network or CORS error in the progress
view. A page served over `https://` also cannot fetch `http://` files: such
a value is refused before downloading, with a message saying so.

Files are always downloaded whole, so a large disk takes as long as its
size (a 2 GB disk is several minutes on a fast connection).

### 5.3 What is stored, and what happens on reload

- Each file is stored in the browser under its own name from the URL
  (`System 7.5.3.img`; the member's name for a file inside an archive). A
  URL that names no file (one ending in `/`, or a server script such as
  `…/download.php?id=…`) is named after its slot and the time it was fetched
  (`hd0_2026-10-04_17-42-05`). A ROM is stored under its checksum. You will
  find them in the Images panel.
- Hard disks and CDs are stored compressed (`.dmg`) and remember the URL
  they came from. Opening a link again with the same `hd0=`/`cd=` value
  reuses the stored copy ("Already stored") instead of downloading it
  again. Floppies and ROMs are downloaded every time.
- The stored disk is never changed by the Mac: what the Mac writes is kept
  with the running machine. Reopening the link therefore starts from the
  original disk again. To continue a machine you started from a link, use
  **Resume** or the Home screen (see [Saving and resuming](saving-and-resuming.md)).
  The machine is also listed under **RECENT** on the Home screen, which
  starts a new one from the stored disks without downloading them again.

### 5.4 When something fails

- **The ROM** cannot be downloaded or is not a ROM: the page says "The
  machine could not be started", shows the reason under the file, and
  offers **Try again** (the link again; what was already stored is not
  downloaded twice) and **Go to the start screen**.
- **A download stalls**: a file that brings no data for 60 seconds fails
  with "no data for 60 seconds: the download stalled", as any failed
  download does. When it was a disk, the notice that the machine booted
  without it has **Retry**.

  ![A link whose ROM could not be downloaded](images/boot-error.png)

- **A disk** cannot be downloaded or is not valid for its slot (an 800K
  floppy image given as `hd0=`), or the drive cannot read it (a 1.4 MB
  floppy, or `blank:1440k`, for the 800K drive of a Plus): the machine
  boots without it, and says so
  — "Started the Macintosh Plus without Hard disk 1: … not found" — in a notice and in the
  terminal.
