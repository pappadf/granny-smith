# Sharing files with the Mac

The easiest way to move files between your computer and the emulated Mac
is the **shared folder**: a folder in the browser's storage that the Mac
sees as an AppleShare file server on its network. Disk images are the
other way.

## 1. The shared folder

Granny Smith runs a small AppleShare server on the Mac's simulated
AppleTalk network. Its name is **Shared Folders**, and it offers one
volume, **Shared**, which is the folder `/opfs/shared` in the
**Filesystem** panel.

It is available on every Macintosh model when **AppleTalk** is **Active**
in the machine's configuration (the default). The Mac needs AppleShare
client software, which System 7 and later include.

The server is reached over LocalTalk (the serial port) on every model. On
the Quadra 840AV and Centris/Quadra 660AV it is also reachable over the
built-in Ethernet: choose **EtherTalk Built In** in the **Network**
control panel, and the Chooser finds the server the same way.

### 1.1 Connecting from the Mac

1. On the Mac, choose **Chooser** from the Apple menu.
2. Click **AppleShare**. If the Mac asks to turn AppleTalk on, click **OK**.
3. Select **Shared Folders** in the list of file servers and click **OK**.
4. Choose **Guest** and click **OK** (no password is needed).
5. Select the **Shared** volume and click **OK**, then close the Chooser.
6. The **Shared** volume appears on the Mac's desktop.

The volume's size and free space are capped at what the Mac's system can
show: just under 1 GB on System 6 and up to 2 GB on later systems, however
much space the browser actually has.

### 1.2 Copying files into the Mac

1. Open the **Filesystem** panel and find `/opfs/shared`.
2. Drag files from your computer onto that folder.
3. On the Mac, open the **Shared** volume and drag the files to the Mac's
   own disk.

A StuffIt archive or a BinHex file keeps its Macintosh resource fork
intact on the way; expand it on the Mac with StuffIt Expander.

### 1.3 Copying files out of the Mac

1. On the Mac, drag the files onto the **Shared** volume.
2. In the **Filesystem** panel, find them in `/opfs/shared`, right-click,
   and choose **Save to computer…**. For a Mac application, or any file
   with a resource fork, choose **Save as MacBinary…**: a plain download
   holds the data fork only (you are told when one is left out).

Mac files keep their resource forks and Finder information (type,
creator, icon position) in hidden companion files named `._<name>` next to
each file. File names longer than 31 characters — longer than a Mac allows
— are shown to the Mac in a shortened form.

### 1.4 After Resume or a checkpoint

A checkpoint does not keep the Mac's connection to the file server. When
a machine is resumed (after a reload, from the Checkpoints panel or from a
saved file), the **Shared** icon is still on the desktop, but the Mac finds
the server restarted and removes the volume the first time it is used.
Connect again from the Chooser (§1.1). The files in `/opfs/shared` are not
affected, but a document left open from **Shared** loses the changes not
yet saved: save it, or work on the Mac's own disk, before you leave the
page. The same holds for the Internet Archive volumes (§4).

## 2. Disk images

- **Into the Mac:** put files on a floppy or hard-disk image on your
  computer (or download one), then load it into the machine (drop it on
  the display, or **Insert** / **Mount** in the Images panel). Archives
  such as `.sit` or `.zip` that contain a disk image work too.
- **Looking inside an image without the Mac:** in the **Filesystem**
  panel, expand any disk image or archive to browse its files, and **Save
  to computer…** the ones you want. This shows the image as stored — not
  changes the Mac has made since (see
  [Disks and images](disks-and-images.md) §6).

## 3. Text

There is no copy and paste between your computer and the Mac yet. For
text, save it as a file and use the shared folder.

## 4. Software from the Internet Archive

One more file server is on the Mac's network beside **Shared Folders**,
for software to run straight away: **Internet Archive**, with the volumes
**Software Library**, **Shareware Games**, **HyperCard Stacks** and
**Macintosh Garden**, Macintosh collections on archive.org. A large
collection is divided into folders by the first letter of each title.

Connect to it in the Chooser as in §1.1. The volumes are read-only, and
they are filled in as you open them: a folder takes a moment the first time
it opens, and a file is downloaded the first time it is opened or copied.
The Mac waits meanwhile; when archive.org cannot be reached, or sends nothing
for 30 seconds, a notice says so. The Mac may then show the folder as empty:
close it and open it again later.
Archives and disk images (StuffIt, Compact Pro, zip, BinHex, MacBinary,
disk images) up to 64 MB appear as folders of the files inside them, with
their resource forks, so an application can be dragged to the Mac's disk
and run without expanding anything.

What has been opened once stays in the browser's storage, in
`/opfs/afp-remote`, and opens without the network after that. To free the
space, put the Archive's volumes in the Mac's Trash, then **Delete** that
folder in the **Filesystem** panel: it is emptied, and what the Mac opens
next is downloaded again.
