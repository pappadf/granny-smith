# Printing

Three printers are available to the emulated Mac: an **ImageWriter**
dot-matrix printer on a serial port, and on the AppleTalk network an
**AppleTalk ImageWriter** and a **LaserWriter**. The network printers are
always there; the serial one is yours to add, and all three can be used
side by side. Whatever the Mac prints arrives in your browser as a PDF.

## 1. The ImageWriter

### 1.1 Connecting it

1. In the [New Machine dialog](new-machine.md), set **ImageWriter** to
   **ImageWriter** or **ImageWriter II** (or add `imagewriter=imagewriter2`
   to a [link](url-parameters.md)).
2. The printer is plugged into the serial port AppleTalk does not use: the
   **modem port** while AppleTalk is active, the **printer port** when it
   is inactive. On a Lisa it is **Serial A** — in the Lisa Office System,
   assign it there under Preferences → Device Connections.

### 1.2 Printing from the Mac

1. Open the **Chooser** from the Apple menu.
2. Select **ImageWriter** and click the port it is connected to (§1.1).
3. Close the Chooser and print from any application.

Nothing on the Mac tells you when no ImageWriter is connected to that port
(**ImageWriter** is **None** in the New Machine dialog unless you change it):
the application prints as usual, and no document appears. Check §1.1 then.

A few seconds after the last data arrives, a notice says **Printed:** and
the document's name (§3). Text prints in the ImageWriter II's own draft and
correspondence fonts; colour jobs print in colour.

### 1.3 Printer settings

The ImageWriter's settings are under **ImageWriter** in the System panel's
**MACHINE** section (`machine.printer`), or in the terminal (right-click the printer in the status bar for a
shortcut):

```
machine.printer.model = "imagewriter"        the original ImageWriter (or "imagewriter2")
machine.printer.paper = "a4"                 letter, a4, legal, fanfold-letter, fanfold-15in
machine.printer.connection = "serial-b"      "serial-a" (modem port), "serial-b" (printer port) or "none"
```

### 1.4 The AppleTalk ImageWriter

Like the LaserWriter, an ImageWriter II with the LocalTalk Option card is
on the AppleTalk network with no setup, whatever is on the serial ports. In
the Chooser, select **AppleTalk ImageWriter**, then **Virtual
ImageWriter**. Its settings are under **AppleTalk ImageWriter** in the
System panel's **MACHINE** section (`machine.appletalk.printer`, the same
settings as §1.3 except the model and connection; `localtalk_name` renames
it).

## 2. The LaserWriter

When AppleTalk is active, the network has a PostScript printer named
**Virtual LaserWriter**.

1. In the Chooser, select **LaserWriter** (with AppleTalk active).
2. Select **Virtual LaserWriter** and close the Chooser.
3. Print as usual.

## 3. The print viewer

A finished job does not interrupt what you are doing on the Mac: a notice,
**Printed:** and the document's name, offers **Open**, which shows the
document in the print viewer, and **Save**, which downloads the PDF. The
mouse stays captured until you release it (Esc) to click them. When a
PostScript error ends a LaserWriter job, the notice says so (**Printed only
in part:** or **Not printed:**) and names the error.

The viewer is titled with the printer, the document name and the number of
pages. The file name starts with the printer
(`imagewriter2-00001-Finder.pdf` from the serial ImageWriter II,
`appletalk-imagewriter-00001-Finder.pdf` from the AppleTalk ImageWriter), so
documents from the two ImageWriters do not overwrite each other.

- **Save to computer…** downloads the PDF.
- **Open in new tab** shows it in a browser tab.
- **Close** dismisses the viewer.

Printed documents are not stored by the emulator; save the ones you want.
The printer button in the status bar reopens the last document; it goes
when the machine is shut down or replaced by another. In a
browser without a built-in PDF viewer, the PDF is downloaded directly, with
no notice.
