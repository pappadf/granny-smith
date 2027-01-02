# Disks and images

Everything the emulated Mac reads — its ROM, floppies, hard disks and CDs —
comes from image files. This page explains which files work, how to load
them, and how to manage the ones you have stored.

## 1. What you can load

| Kind | Typical files | Notes |
|---|---|---|
| ROM | the ROM chip's contents, any name | Recognised by its checksum; see [Supported machines](machines.md) §1 |
| Video ROM (VROM) | a NuBus display card's declaration ROM | Optional: every NuBus display card (the Display Cards 8•24, 24AC and 8•24 GC, the Macintosh II Video Card) runs a generic video ROM without it ([Supported machines](machines.md) §8) |
| PCI ROM | a PCI card's option ROM | Needed by the Apple Accelerated PCI Graphics Card and the ATI Rage 128 ([Supported machines](machines.md) §8). A PCI ROM for a card Granny Smith does not emulate is refused with a message |
| Floppy disk | 400K, 800K, 720K (MFM, a SuperDrive reads it) and 1.4 MB images: raw `.dsk`/`.img`/`.image`, Disk Copy 4.2; Applesauce `.moof` captures of 400K and 800K disks | Recognised by size; a `.moof` by its contents. A `.moof` keeps the disk's own tracks: the Mac reads the captured bits, gaps and all, so copy protection that checks what is on the track works on the Plus, SE and II-family machines, including "weak bit" areas that read differently every time (not copy protection that measures timing). A `.moof` whose original was write-protected inserts locked unless you ask for it writable |
| Hard disk | raw `.img`/`.hda`/`.dsk`, Disk Copy 6 (NDIF), `.dmg` (UDIF), QCOW2 (`.qcow2`) | Partitioned disks, and single-volume (HFS) images without a partition map, both boot. QCOW2 is converted when it loads (§2.1) |
| CD-ROM | `.iso`, `.toast`, `.cdr`, `.dmg` | ISO 9660, HFS or partitioned. A dropped image is a CD only when it holds ISO 9660 (§1.1); add an HFS or partitioned disc through the Images panel's CD-ROM section |
| Lisa ProFile | raw ProFile images; Disk Copy 4.2 ProFile images with tag bytes | For the Lisa and Macintosh XL hard disk |

Wrappers and archives are opened for you: **zip**, **gzip** (`.gz`),
**StuffIt** (`.sit`, `.sea`), **Compact Pro** (`.cpt`), **BinHex**
(`.hqx`), **MacBinary** (`.bin`) and **tar**. The ROMs, video ROMs and disks
inside one of them are found and taken out automatically; when there are
several, all are stored, and the message lists them, with the reason for
any that was not. A disk image that is only wrapped
(a MacBinary or BinHex Disk Copy 6 image, such as `name.img.bin`) is
the disk itself: it is stored and used as a hard disk as it is, wrapper
and all. (7-Zip and RAR archives are not supported: extract them on your
computer first.) An archive or `.dmg` whose download was cut off is refused
as incomplete or damaged: download it again.

### 1.1 How a file is recognised

The file name does not matter; the contents do. When you drop or load a
file without saying what it is, Granny Smith tries in turn: ROM, video
ROM, PCI ROM, floppy (exact floppy sizes only), CD-ROM (an ISO 9660 file system), an
archive (looks inside), and finally hard disk — any other non-empty image.
So an HFS or partitioned image is filed as a hard disk, even a CD's; to use
one as a CD, add it in the Images panel's CD-ROM section, which takes ISO
9660, HFS and partitioned discs.

A Mac CD image works as a hard disk too. It has no driver a Mac loads from
a hard disk (a CD's drivers are for a CD-ROM drive), so when it is
attached as one, Granny Smith puts a partition map and its own driver in
front of the disc's HFS volume, as it does for any HFS volume without a
driver: the Mac mounts it, and can start up from it. The image file is not
changed. That driver cannot reach a volume over 4 GB: a partitioned disk with
one is attached as it is, for Mac OS X, and a message says so.

### 1.2 Damaged images

Many images hold a complete system but lack something the Mac needs to start
from them: a CD rebuilt from its files, a volume saved without its partition
map, a download cut short. Granny Smith finds the Mac volume in such an image
and supplies what is missing, whether it is used as a hard disk, a CD or a
floppy: the startup signature or all of the boot blocks, the partition map,
the driver, the volume header (from the volume's spare copy), which folder is
the System Folder when there is only one, or the 2048 data bytes out of each
raw 2352-byte CD sector.

A notice says once what was repaired, and so does the Terminal. If the disk
holds a system but cannot be made to start, it says why: for example, that
there are two System Folders and none is chosen, that the list of its files
is damaged, or that the beginning of the image is missing. An image cut
short gets its full size back, and the notice tells you when files were in
the part that is gone.

Choosing between two System Folders (open the one to use, then close it)
changes the running Mac's disk only, and the Mac writes the choice at its next
restart. So choose **Special › Restart**, then save the disk as below. Shut
down without saving it, and the choice is lost with it.

The image file is never changed, and converting it (**Compact**, or **Export
as raw image…** while it is in no drive) keeps the damage. To get a repaired
copy, put the disk in a drive and click **Save to computer…** in its menu in
the Images panel (§4),
or export it in the Terminal: `find role=scsi_device` lists the drives of the
running Mac by path (it differs between models), and
`<path>.image.export "/opfs/images/hd/copy.img"` saves the disk. The System
panel has the same drives under the Mac's SCSI part, **bus** › **Devices**.

What cannot be repaired this way is damage to the files and folders
themselves; run Disk First Aid in the Mac for that.

## 2. Loading images

| Where | How |
|---|---|
| New Machine dialog | A drive's menu → **Load image...** ([Creating a machine](new-machine.md)); or drop a ROM on the dialog: it is stored and selected there |
| Home screen | **Load ROM...** (several files at once); or drop a ROM on it: it is stored and its machine starts |
| The display | Drop files on the screen: ROMs are stored; floppies and CDs go into the running machine's drives, a hard disk into a machine that has none |
| Images panel | The add button of a section, or drop files on the section (each checked strictly against that kind; only the first goes into the machine) |
| Filesystem panel | Drop files into a folder (§5) |
| A link | `rom=`, `fd0=`, `hd0=`, `cd=` … ([URL parameters](url-parameters.md)) |

Every image you load is stored in the browser (under `/opfs/images/`), so
next time it is already in the menus. A disk you load again — under another
name, or from another link — is recognised by its contents: the copy
already stored is used, and the message says **already stored**. A
different disk with the name of one stored is stored beside it
(`name 2.dmg`).

A medium the drive cannot read is refused, with the reason, wherever it
comes from: a 1.4 MB floppy for the 800K drive of a Plus, SE or Mac II
(and an 800K one for a 400K drive), in a link, a drop or the Images panel.
A file dropped on a **running** machine is stored only when that machine
has a drive for it: a hard-disk image when every hard-disk position is
taken, a CD image on a machine without a CD-ROM drive, or a floppy none of
its drives reads is refused and not stored. Add such a disk in the Images
panel to use it in New Machine.

A **hard disk** dropped on a Mac that has none is connected at once: a Mac
waiting at the blinking “?” starts from it. One that has already started
(from a floppy or a CD) shows the disk after a restart. When the Mac already has a
hard disk, the dropped one is stored but not connected, and the notice
says so: choose **Mount** in its menu under Images › Hard Disk and restart
the Mac, or pick it in New Machine.

### 2.1 Compact storage

The browser counts a stored file's full size against the site's storage
allowance, including empty space. So hard-disk and CD images larger than
16 MB are stored **compressed, as `.dmg` (UDIF) files**: empty space costs
nothing and the rest is compressed — a 2 GB disk with a small system on it
takes tens of MB. They are converted while they load (a zip or gzip is
unpacked on the way), so the full-size disk never has to fit in storage.
The rule is the same however the image arrives — a drop, **Load ROM…**,
a section's add button, or out of an archive or a MacBinary file — and it
goes by the size of the disk, not of the file you add.
A `System 7.5.3.img` you add is stored as `System_7.5.3.dmg`.

A **QCOW2** image, the disk format of the QEMU virtualiser, is converted <!-- lint-allow: QEMU -->
too, whatever its size (QEMU is named here only because it defined the <!-- lint-allow: QEMU -->
format; the images are read for compatibility). It is first stored as it
arrives, then turned into a `.dmg` and the QCOW2 copy removed, so for a
moment it needs room for both. An *overlay* (a QCOW2 that records only
its changes to another image), an encrypted image, or one compressed with
zstd cannot be read: make a standalone copy first with
`qemu-img convert -O qcow2 overlay.qcow2 standalone.qcow2`. The message says
which of these it is.

A `.dmg` you save to your computer opens in macOS (`hdiutil`), 7-Zip and
`dmg2img`; **Export as raw image…** gives a plain image instead. The
Terminal can also write a `.dmg` about 15% smaller (`files.convert` with
`codec=xz`, [Terminal guide](terminal.md) §3.1), which opens in macOS 10.15 and
later but not in 7-Zip or `dmg2img`.

## 3. Blank disks

- **Floppy:** **Create blank image...** in a floppy menu — 800K or 1.4 MB,
  or 400K for a 128K or 512K.
- **Hard disk:** **Create blank image...** in a hard-disk menu, sized as an
  Apple drive from 20 MB (HD20SC) to 1 GB (HD1000SC); or `hd0=blank:…` in
  a link for any size up to 2 GB.

A blank disk is unformatted. Initialise it from the Mac — the Finder offers
to initialise a blank floppy; a hard disk is initialised with Apple HD SC
Setup, Drive Setup or the system installer.

## 4. The Images panel

![The Images panel, with the context menu of a mounted hard disk](images/panel-images.png)

The **Images** tab lists what you have stored, in sections: **ROM**,
**VROM**, **PCI ROM**, **Floppy Disk**, **Hard Disk** and **CD-ROM**, each
with its count. ROMs are listed by checksum, with the ROM's or card's name
beside it. A disk the running machine is using is marked
(**INSERTED · DRIVE 1**, **MOUNTED**); one being compacted shows its
progress (**COMPACTING · 40 %**) and cannot be used until it is done.

Right-click an image:

| Action | What it does |
|---|---|
| **Insert** / **Eject** | Put a floppy or CD into the running machine's drive, or take it out. With several drives, choose which ("Insert into …"). Ejecting a floppy here asks first: it pulls the disk out without the Mac's knowledge, so anything the Mac has not yet written to it is lost. To eject a floppy safely, eject it in the Mac (drag it to the Trash or press ⌘E). Once ejected, either way, the floppy's file is free again: it can be renamed, replaced or deleted, and the files on it copied out. A disk the Mac wrote to keeps those writes: inserted again into the same machine, unchanged, it comes back as the Mac left it (`machine.ejected` lists such disks, and `machine.export_ejected` saves one to a file). That holds after the file was renamed or moved here, or deleted and loaded again; a different disk loaded under the same name opens as it is. (A MOOF floppy, and a hard disk, lose those writes when their file is renamed, replaced or deleted.) (A Lisa keeps each disk it has had open until the machine shuts down.) |
| **Mount** / **Unmount** | Attach a hard-disk image to the running machine, or detach it. A hard disk is not unmounted while the machine is running or paused (the item is greyed): the Mac has it mounted, and pulling it out from under it crashes the Mac. Shut the machine down first. |
| **Save to computer…** | Download the image. A floppy or hard disk that is in a drive of this machine is saved as the Mac has it now, with everything it wrote to it (an installed System, say), as one new image that another machine can start from; any other image as it is stored. The Mac can go on using the disk while it is saved. It may still hold its latest changes in memory: for a clean disk, shut the Mac down inside itself first (Special › Shut Down). A floppy the Mac wrote to and has ejected is saved as the Mac left it. |
| **Export as raw image…** | Download a `.dmg` as a plain, uncompressed image; one that is in a drive with the Mac's changes, as above. |
| **Compact (store as .dmg)** | Convert a large raw hard-disk or CD image to compact storage and remove the raw file. Saved machines that use the raw file will no longer find it; the **RECENT** machines on the Home screen use the compact one from then on. |
| **Rename** | Rename the stored file. Not while it is inserted or mounted (the item is greyed): eject a floppy or CD first; for a hard disk, shut the machine down. |
| **Delete** | Remove it (asks first). Not while it is inserted or mounted. Not the ROM of the running machine either (greyed, as is **Rename**): its saved state needs the file to resume. Shut the machine down first. Both are greyed too while a machine in another tab of the browser uses the file. When a saved machine needs the file to resume, the question says which. |

## 5. The Filesystem panel

![The Filesystem panel](images/panel-filesystem.png)

The **Filesystem** tab shows the browser storage the emulator uses:

| Folder | Holds |
|---|---|
| `/opfs/images/rom`, `vrom`, `prom`, `fd`, `hd`, `cd` | Your stored images, by kind |
| `/opfs/images/fdhd` | 1.4 MB floppies stored by an earlier version; the Images panel lists them with the other floppies |
| `/opfs/checkpoints` | Saved machines ([Saving and resuming](saving-and-resuming.md)) |
| `/opfs/shared` | The folder shared with the Mac over AppleTalk ([Sharing files](sharing-files.md)) |
| `/opfs/afp-remote` | What the Mac has opened from the Internet Archive server ([Sharing files](sharing-files.md) §4) |
| `/opfs/recordings` | Screen recordings and their MP4 exports ([Sound, camera and 3D](sound-and-video.md) §5) |
| `/opfs/upload` | Yours to use for anything. Its `.scratch` folder holds files on their way somewhere else (an upload being checked, a download); the emulator empties it itself |

What you can do:

- **Browse inside** disk images and archives: expand them like folders to
  see the Mac files on an HFS disk, the members of a StuffIt archive, and
  so on (read-only). A disk or archive stored compressed inside an archive
  (a disk in a `.sit.hqx`, say) expands too when it is at most 64 MB
  unpacked; a larger one does not, so a listing never unpacks one that big.
  A Mac file's **Size** counts both its forks, so a file that is all
  resource fork (a Control Panel, the Finder) does not show as 0 B; hover
  it to see the data and resource fork sizes apart. Expand a
  file that has a resource fork to see its resources: a folder for each
  type (`CODE`, `MENU`), in it each resource by its ID with an `.info` file
  (its name and attributes), and `_raw`, the whole fork. (A file that is
  itself a disk image or an archive opens to what it holds instead.)
- A disk the running machine is using opens the same way: you see it as the
  Mac had written it when you opened each folder, read-only (nothing can be
  copied into it, renamed or deleted inside it). Switch to another tab and
  back to see what the Mac has written since. While the Mac is busy
  changing the disk, a folder can briefly fail to open; try again a moment
  later. Replacing the disk's file itself (copying another file over it) is
  refused until the machine lets go of it.
- An open folder follows what is added or removed elsewhere (the Mac writing
  to Shared, a finished recording, another browser tab) within a few seconds.
- **Right-click** an item: **Rename**, **Save to computer…** (several
  selected: **Save files…**), **Export as raw image…**, **Unpack** (extract
  an archive or a disk's files into a folder next to it), **Delete**. The
  keys **Delete** and **F2** delete and rename the selection; **←** goes
  to the folder an item is in. The running machine's ROM file (or a folder
  holding it) cannot be renamed, moved or deleted until the machine is shut
  down.
- **New Folder** (right-click a folder, the **/opfs** row, or the empty
  space below the list, which means **/opfs**) makes an **untitled
  folder** there (**untitled folder 2** when that name is taken) and asks
  for its name at once. Not inside a disk image or archive.
- **Save to computer…** on a Mac file saves its data fork only: a browser
  download has no place for the resource fork, and you are told when one
  is left out. A 68K application keeps all its code there, so it comes out
  empty. **Save as MacBinary…** saves the whole Mac file instead — both
  forks and its Finder information, as one `.bin` that StuffIt Expander
  or The Unarchiver opens. It is offered for a file inside an image or
  archive, and for a Mac file in the browser's storage (one copied out of
  an image, or one the Mac put in the shared folder), whose resource fork
  is in its hidden `._` companion.
- A disk image, inside an image or archive or anywhere in the browser's
  storage, can be put straight into the machine: **Insert into floppy
  drive**, **Attach as hard disk**, **Insert into CD-ROM drive** (not one
  that is in a drive already).
- A partitioned disk shows only its partitions with a file system the
  emulator reads (`partitionN`, numbered as in the disk's partition map):
  drivers, free space and partitions of other systems (A/UX swap, Linux)
  are not shown. `files.partmap` in the [Terminal](terminal.md) prints the
  whole map.
- A disk that cannot be listed says why in place of its contents: one the
  running machine is using ("In use by the running machine").
- **Drop files** from your computer onto a folder to copy them in. Drag
  items within the panel to move them; drag them out of an image to copy.
- The folders in the table above stay where they are: they cannot be
  renamed, moved or deleted (what is in them can). **Delete** on
  `/opfs/afp-remote` empties it; what is in that one goes only together
  ([Sharing files](sharing-files.md) §4). Nor can an image the
  running machine is using, or a folder holding one: eject it first.

## 6. Your stored images are never changed

The Mac never writes to a stored image. What it writes — new files,
installed software, a formatted blank disk — is kept with that machine,
alongside its saved state. This means:

- Several machines can use the same image without affecting each other.
- Starting a *new* machine with an image always starts from the image as
  you loaded it. To continue with your changes, resume the machine
  ([Saving and resuming](saving-and-resuming.md)).
- To get a disk out with the Mac's changes, click **Save to computer…** (or
  **Export as raw image…**) on it while it is in a drive of the machine, in
  the Images or the Filesystem panel (§4). Another machine can start from
  that file. Once it is in no drive, or in a machine in another tab, you get
  the original file. You can also copy your work to the shared folder
  ([Sharing files](sharing-files.md)), or save the whole machine with
  **Save State**.
- The Terminal can write the disk out too. On a Lisa, `machine.disk.image.export "<new
  name>"` in the Terminal writes the ProFile as it is now (its contents and
  the changes, one self-contained file) and
  `machine.floppy.drive[0].image.export "<new name>"` the diskette (one the
  Lisa has ejected with changes on it is listed by `machine.ejected` and
  saved with `machine.export_ejected "<its file>" "<new name>"`);
  attach that new image to the new machine.
  Shut the Office System down first (`machine.cops.power.off` in the Terminal) so the disk is
  written in a clean state.

## 7. Storage space

The first time you import a large image, the page asks the browser to keep
its data permanently, so it is not cleared when the disk fills up. If an
import does not fit, a notice says how much space is free ("Not enough
browser storage for …"). Free space by deleting images and checkpoints you
no longer need (Images and Checkpoints panels).

Clearing the browser's site data for the emulator's page removes
everything it has stored — ROMs, images and saved machines.
