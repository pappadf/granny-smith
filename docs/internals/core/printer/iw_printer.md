# The virtual ImageWriter

`machine.printer` is a dot-matrix printer per machine: an ImageWriter or
ImageWriter II that the guest's own printer driver prints to over a serial
port. Independent of it, every machine with AppleTalk has a second one, the
AppleTalk ImageWriter `machine.appletalk.printer`: an ImageWriter II with the
LocalTalk Option card, always on the network beside the LaserWriter (#345).
Both are the same model (`src/core/printer/iw_printer.c`); only the front
end differs.
Each job becomes a PDF that the platform keeps: headless writes it to
`--print-dir`, the browser announces it with a "Printed:" notice whose Open
shows it in the print viewer. The hardware it
models is [reference/hardware/imagewriter.md](../../../reference/hardware/imagewriter.md).

**Contents:** 1. Shape · 2. The interpreter · 3. Sheets and the PDF ·
4. Glyphs · 5. Front ends · 6. Jobs · 7. Output · 8. Object model ·
9. Checkpoints · 10. Tests · 11. Not done yet

## 1. Responsibilities & design

The printer is modelled at the command level, not by running its firmware:
one interpreter for the byte stream, whichever front end delivers it.

```
 guest driver ──SCC async──► scc.c port device ─┐
 guest driver ──LLAP/ATP/PAP──► appletalk_imagewriter.c ─┤
 script ──feed() / feed_file()───────────────────────────┤
                                                         ▼
                   iw_printer.c   device: settings, connection, jobs, checkpoint
                   iw_printer_class.c  the object: attributes, methods, build
                     iw_interp.c  parser, commands, line buffer, paper motion
                     iw_page.c    one sheet: 1-bit planes per ribbon band
                     iw_font.c    glyph lookup (iw_font_data.c, generated)
                                                         ▼ finished sheets
                   pdf_writer.c   one image per page, FlateDecode, deterministic
                                                         ▼ printer_document_t
                   printer_sink.h  platform: headless file / browser viewer
```

## 2. Key types & files

| File | Role |
|---|---|
| `src/core/printer/iw_interp.{c,h}` | The command language: state (`iw_state_t`, plain data), parser state machine, command execution, line staging, paper motion, sheet lifecycle |
| `src/core/printer/iw_page.{c,h}` | One sheet: a 1-bit plane per ribbon band at 288 or 576 dpi, allocated on the first dot; dot stamping; emission to the PDF writer; serialisation for checkpoints |
| `src/core/printer/iw_font.{c,h}`, `iw_font_data.{c,h}` | Glyphs: the generated tables (ImageWriter II draft, correspondence, NLQ, both proportional sets; the original ImageWriter's fixed and proportional sets), a built-in 5×7 placeholder where no table exists |
| `src/core/printer/pdf_writer.{c,h}` | A small PDF 1.4 writer: pages added as 1-bit stencils or 4-bit indexed images, compressed as they come; no dates, so the same pages give the same bytes |
| `src/core/printer/printer_sink.{c,h}` | The platform sinks (`printer_sink_document`, `_capture`, `_status`) with weak defaults |
| `src/core/printer/iw_printer.{c,h}` | The device: settings, connection, input queue and scheduler events, jobs, the checkpoint block |
| `src/core/printer/iw_printer_class.c`, `iw_printer_internal.h` | The object surface (the `imagewriter` class: attributes, methods, its build operations) over the device's state and operations, which the internal header shares with it |
| `src/core/network/appletalk_imagewriter.c` | The LocalTalk Option card's PAP server |

## 3. Behaviour

### 3.1 The interpreter

`iw_interp_feed()` runs bytes through a state machine (`IW_PS_*`): normal,
after ESC, collecting a command's fixed-length parameters, a tab list, a
counted graphics run, `US n`, the three states of a custom-character load,
and on the original ImageWriter the vertical format unit's programming (`GS`)
and tab channel (`US x`; imagewriter.md §4.4).
Graphics bytes are counted, never interpreted, so the Lisa Office System's
opening CAN run completes a graphics command an aborted job left unfinished.
The eighth bit is stripped before dispatch when soft switch B-6 (IW II) or DIP
1-5 (IW I) says so; raw parameter bytes (`ESC D a b`, `ESC R nnn c`) and
graphics data are taken before stripping.

**Positions are exact.** Horizontally the unit is 1/1640160 in, the least
common multiple of every dot pitch including 107.2 dpi (= 536/5); a column's
pixel is computed from its exact position once, so long lines and colour
passes do not drift. Draft glyphs are placed in half dot columns, each column
computed from the character's start. Vertically the unit is 1/144 in, which
lands on whole pixels at 288 and 576 dpi.

**Line staging.** Printable characters and graphics become staged *marks*
(`iw_mark_t`: position, 9-bit wire pattern, ribbon mask, wire spacing, vertical
offset). CR, LF and FF (only CR with A-7 open) commit the staged line to the
sheet at the current paper position; CAN erases it. This is what makes CAN,
backspace overprinting and "print, CR, print again" behave as on the printer.

**Paper.** `y` is the print line in 1/144 in from the start of the job's paper;
`tof` is top of form; `page_top` the top edge of the sheet being printed.
Power-on puts the print line `tof_offset` (default 80/144 in) below the
sheet's top edge — where both the Lisa and the Macintosh drivers expect it —
and a sheet is the form length long; a form length set while the sheet is
blank (`ESC H`) is that sheet's. Setting `paper` puts new paper in: the print
line is at its top of form again, and the form length is the paper's
(`iw_interp_new_paper`). A sheet is finished lazily, when a line
is committed below it or the job ends, so reverse feeds within a sheet work;
the paper cannot roll back above the sheet being printed. Blank sheets are
never emitted. Perforation skip and cut-sheet mode follow imagewriter.md §5.2.

### 3.2 Sheets and the PDF

A sheet has one plane on an ImageWriter, four (Y, M, C, K) on an ImageWriter
II with a colour ribbon. A dot is a disc of 1/72 in (4 px at 288 dpi) or, with
`dot_shape = "square"`, a square, stamped into each plane its ribbon mask
names: orange is a dot in the yellow and the magenta plane. A black-only sheet
goes into the PDF as a 1-bit `/ImageMask`; a coloured one as a 4-bit
`/Indexed` image whose index *is* the ribbon mask, with a 16-entry palette
mixed subtractively from the ink colours (any mix with black is black).

### 3.3 Glyphs

`iw_font_data.c` is generated by a script kept with the project's private
evidence (it reads both printers' firmware; the file holds only re-encoded
9-bit column tables, no ROM image or code). It covers every ImageWriter II
set: draft and NLQ in half columns (NLQ with its second pass, staged 1/144 in
lower), correspondence, and the correspondence and NLQ proportional sets with
each glyph's own width; MouseText and the 28 alternate-language glyphs with
the per-language substitution table. Draft with a proportional pitch prints
correspondence proportional; MouseText, which has no proportional shapes,
prints its fixed shape 16 proportional columns wide. The original
ImageWriter prints its own fixed and proportional sets (no MouseText: a high
code prints its low half). The placeholder is left for a code no table
covers; a job that used it ends with `last_outcome = "ok (placeholder font)"`.
Bold strikes each column (both NLQ passes) again 1/160 in to the right; double width doubles
each column; underline is wire 9 under the whole advance; half height and the
scripts halve the wire spacing.

### 3.4 Front ends

**Serial.** `connection = "serial-a"` / `"serial-b"` plugs the printer into
an SCC channel as the port's peer: the printer offers an `scc_port_peer_t`
(`iw_printer_port_peer()`; the interface is in `src/core/peripherals/scc.h`). The SCC hands each asynchronous byte over inside the
guest's write to WR8; the printer only queues it and interprets the queue
from a scheduler event 1 ms of guest time later. The printer's DTR drives the
port's ready line: on the Lisa the machine wires Serial A's /SYNC itself; on
a Macintosh the printer wires /CTS (not asserted when ready) on attach and
unwires it on detach. With DIP 2-3 closed it sends DC3/DC1 instead. The
`ESC ?` reply goes back byte by byte through `scc_port_rx_byte`.

The SCC paces a character to the printer at the line's rate (scc.md,
"Transmit pacing"), so the guest sees the ready line change between
characters, as on the real cable.

**The buffer.** By default the input buffer is unbounded and the ready line
only follows select and paper. `buffer_model = "2k"` or `"32k"` simulates the
real one: the queue holds at most that much (a byte sent into a full buffer is
`dropped`), the printer goes busy with 30 bytes free and ready again at 100
(266 and 337 with XON/XOFF; imagewriter.md §2), and it interprets the queue
at a rough print speed instead of all at once: a line takes one pass of the
head to its rightmost dot at 25, 18 or 4.5 in/s (draft, correspondence and
graphics, NLQ), the paper 1/24 s per 1/6 in. The drain runs every 10 ms of
guest time on what has elapsed. It is a test aid for drivers' flow control,
not a model of print time: `buffer_peak` and `buffer_waits` say how close a
job came and how often the host had to wait. Text from a fast host fills it;
a Plus printing the Finder's directory never does, even in Draft (the driver
spends longer per line than the printer), and bitmap bands, a byte per dot
column, drain faster than 9600 baud brings them. The LocalTalk card's PAP
pull is not affected.

Front-panel deselect (`selected = false`) and `paper_out` drop the ready line
and pause the printer: its queue holds what arrived, the idle timer waits,
and selecting again prints the rest — a host DC3 instead makes the
interpreter ignore input until DC1, as the printer does.

Deselected *before* the Macintosh driver opens the port (System 6.0.8,
ImageWriter 2.7), the driver says "The Printer is not responding" without
sending a byte, and a single select followed by its OK does not resume it:
the driver takes the CTS interrupt but waits on. Deselecting and selecting
again while the alert shows, then OK, prints the job. Deselected mid-job, the
driver resumes on its own. Whether a real Macintosh behaves the same is not
known.

**LocalTalk.** The AppleTalk ImageWriter (`machine.appletalk.printer`, built with `network`,
connection fixed at `localtalk`, model fixed at the ImageWriter II)
publishes the card; the machine's serial printer refuses `localtalk`: `appletalk_imagewriter.c` registers `localtalk_name:ImageWriter@*`
on its own PAP socket (9), separate from the LaserWriter's server
(appletalk_printer.c), so both printers can be on the network together. It
accepts one connection, pulls data with SendData (flow quantum 8, 10 ms of
guest time between transactions, held while the printer is paused), feeds
each Data packet to `iw_printer_feed()`, and ends the job at the EOF. It
answers OpenConn and SendStatus with the statusBits payload (imagewriter.md §8):
paper out, or, with paper, bit 11 while the printer is deselected, so the
driver shows "The 'select' light is off" with Continue. It holds the
workstation's own reads until the job ends, then answers them with EOF.
Nothing travels back over AppleTalk for `ESC ?`. As PAP asks, its SendData
is retried without end and it sends its own Tickle every 60 s: the driver can
sit on that alert for minutes, and without our Tickles the workstation's
connection timer ran out after two and its next write failed ("The AppleTalk
network is not responding").

The PAP session itself is the LaserWriter's too, once, in
`src/core/network/pap_server.c` (`pap_session_t`): the connection and its
client, the SendData pacing with its gap and connection timers, the Tickle,
the workstation's held reads, the status-reply prefix, the CloseConn request
(exactly-once with SendData's release hint, retried five times) and the
session predicate. Each printer gives it a callback table for what differs:
where the data goes, when it may read, and what a finished read or a dead
connection means to its job. So does the OpenConn rule.
While withdrawn, or for an OpenConn with less than its 4 bytes of data, the
card stays silent rather than answering PrinterBusy, which the workstation
would retry without end. `localtalk_name` follows NBP's name rule: 32
MacRoman characters, MacRoman-encodable. The shared rename helper
(`atalk_nbp_rename`) reports why a name is refused.

### 3.5 Jobs

A job starts with the first byte after idle. It ends after `idle_timeout_ms`
(default 5000) of guest time with no serial input — drivers rarely end with a
form feed — at the PAP EOF, on `eject()`, or when the connection changes.
A run of 16 CANs on a job that has printed starts a new job (the Office
System opens every job that way). A CAN counts only when the interpreter
takes it as a command: inside `ESC G` graphics data or a command's
arguments it is data, so a ruled line of `0x18` columns does not split a
job. A job that put nothing on
paper (the Macintosh driver's lone `ESC ?`) makes no document and gives its
number to the next job. The interpreter's settings persist from job to job,
as a printer keeps them until reset.
Until a job has put something on paper (a sheet, or marks on the page or the
line), its status reads `idle`: the driver's query job would otherwise show as
printing, then idle, then the real job printing again (E5-03; `mac-imagewriter`
polls the status through a print, `imagewriter-names` feeds a query).

### 3.6 Output

The byte stream carries no title. On a Macintosh the machine glue gives the
printer a title source (`iw_printer_set_title_source`) that reads the
foreground application's name from the low-memory global `CurApName` as the
job begins and with each piece of it until its first sheet is done (the Finder
for Print Directory). The name found most often is the title: under System 7
another application may have the processor as the first byte arrives. On the Lisa, or when the global
holds no name (the boot prompt), the title is `Print`. It names the PDF's
document title and its file.

At the end of a job the PDF goes to `printer_sink_document()`
(`printer_sink.h`, the sink the LaserWriter's documents and captures use too).
Both platforms name the file by `printer_file_name()`, whose title rule
(`printer_safe_title()`: one `_` per run of anything outside
`[A-Za-z0-9.-]`, none leading, "untitled" when nothing is left) is the one
the page's `documentName` mirrors; unit suite `printer_sink`:

- **Headless** (`headless_main.c`): `<print-dir>/<slug>-<job:05>-<title>.pdf`
  (`imagewriter2-00001-Finder.pdf`), and with `capture` the job's raw input as
  `<slug>-<job:05>.iw` beside it. The AppleTalk ImageWriter is a printer of
  its own, with its own job numbers: its name is "AppleTalk ImageWriter" and
  its slug `appletalk-imagewriter`, so its first document does not take the
  serial printer's first document's name (E5-02).
- **Browser** (`em_main.c`): the same names (the browser used to write one
  `_` per character, `My__Doc`); the bytes go to the page over the download path
  (I/O job, transfer buffer, `download_chunk` events) with
  `kind: "document"`, the printer's name, job, pages and title;
  `bus/download.ts` hands them to the print viewer (announced with a
  notice, `state/printer.svelte.ts`), or saves them where the
  browser shows no PDF inline. Status changes are the LaserWriter's
  `printer_status` event with a `printer` field (docs/guide/web.md).

## 4. Object-model / shell surface

The machine configuration's `imagewriter` option (`none`, `imagewriter`,
`imagewriter2`; the dialog's "ImageWriter" menu, every model, default
`none`) plugs the printer in when the machine is built (`machine_serial_connect`,
`iw_printer_install`): on the serial port AppleTalk does not use -- the
modem port (channel A) while the `appletalk` option is active, else the
printer port (channel B) -- and on the Lisa, Serial A. A checkpoint restore
keeps the checkpoint's printer instead; the object can change it at any
time. The option never touches the AppleTalk ImageWriter, which every
machine with AppleTalk builds.

`machine.appletalk.printer` has the same members; its `connection` is
always `localtalk` and its `model` always `imagewriter2`. It is a part of
the machine (rebuilt on each boot, saved in the checkpoint), a child of the
machine's AppleTalk link (`atalk_link_children`); the old machine's goes
with it when a boot or load destroys it, and the new machine's takes the
card over.

`machine.printer` (every machine with an SCC): `model`
(`imagewriter` / `imagewriter2`), `connection`, `localtalk_name`, `status`,
`busy`, `dip1`/`dip2`, `color_ribbon`, `sheet_feeder`, `paper`
(`fanfold-letter`, `letter`, `a4`, `legal`, `fanfold-15in`), `paper_mode`,
`idle_timeout_ms`, `buffer_model`, `resolution`, `dot_shape`, `tof_offset`,
`selected`, `paper_out`, `capture`; counters `jobs`, `pages`, `bytes`,
`buffered`, `buffer_peak`, `buffer_waits`, `dropped`, `last_job_pages`,
`last_outcome`, `last_pdf_crc`, `last_pdf_bytes`; read-outs `pitch`,
`line_spacing`, `soft_switches`; methods `eject()`, `reset()`, `feed(data)`,
`feed_file(path)`. `model`, `connection`, `paper`, `paper_mode`,
`buffer_model` and `dot_shape` are enum attributes: their values are names,
completion and the object view offer them, and any other name is refused
before the setter runs. `machine.serial.<ch>.device` names a device plugged
into a channel. `help machine.printer` has the full text.

## 5. Checkpointing

The printer's settings live in the machine checkpoint, as AppleTalk's do, so
they persist across sessions wherever the machine does; a fresh boot starts
from the defaults.

The printer is an object the build engine makes (`machine.printer`, emitted by
`machine_serial_children`), and its checkpoint block is: its settings and job state, the interpreter state as one block,
the sheet in progress (its planes run-length coded with GSRLE, which is
much faster than deflate at every checkpoint taken mid-job), the document so far (the PDF
writer's buffer), the input queue and the capture. Its scheduler events
(`process`, `idle`, `reply`, whose source is the printer's path) are
registered at construction, so the scheduler's saved queue binds to them on
a restore. The connection is configuration: a restore plugs the
printer back into its port or re-publishes the card. The AppleTalk
ImageWriter is its own object with its own block, and its events are keyed
by its own path.

## 6. Testing

| Test | What it covers |
|---|---|
| unit `imagewriter` | parser, switches, tabs, pixel-exact columns for every pitch, interleave, opaque graphics, the CAN recovery, pages, perforation skip, colour planes, self ID, the eighth bit, custom characters, ROM glyphs (draft, NLQ passes, proportional widths, the original ImageWriter's), its vertical format unit, PDF structure, determinism and serialisation |
| unit `scc_port` | the port-device seam: bytes to the device, ready line, RX injection |
| unit `pap_imagewriter` | the LocalTalk card's PAP server: silent while withdrawn or for a short OpenConn, busy for a second connection, the CloseConn's parameters, the NBP name rule |
| `lisa-imagewriter` | LOS 3.1 prints the Calculator tape on Serial A; PDF golden |
| `mac-imagewriter` | a Plus with System 6.0.8 prints Faster, Best (deselected mid-job), Draft, and Faster through the 2 KB buffer on the printer port; PDF goldens |
| `appletalk-imagewriter` | the same over the LocalTalk card, with paper-out alert and recovery |
| `imagewriter-handshake` | a scripted host fills the simulated 2 KB buffer through the SCC and waits on CTS each time the printer goes busy; nothing is lost |
| `imagewriter-checkpoint` | a checkpoint mid-job restores to the same PDF |
| `imagewriter-config` | the configuration's `imagewriter` option plugs the chosen printer into the port AppleTalk leaves free (Plus, Lisa) |
| e2e `imagewriter-print` | a job is announced with a notice whose Open shows the print viewer |

The goldens are CRCs (`last_pdf_crc`): every output is deterministic.

## 7. Known debts

- **No printer section in the machine settings.** The SYSTEM tab edits
  `machine.printer`, and the status bar's printer item opens it there.
- **Lisa jobs have no title.**
- **A finished page at 576 dpi stalls the emulator thread** for 40–90 ms
  while it is compressed into the PDF (under 10 ms at 288 dpi):
  granny-smith issue #553.

## 8. See also

- [imagewriter.md](../../../reference/hardware/imagewriter.md) (reference): the printer.
- [laserwriter_job.md](../network/laserwriter_job.md): the network's other printer.
- [scc.md](../peripherals/scc.md): the serial port a device plugs into.
- [pap.md](../../../reference/protocols/pap.md) (reference): the Printer Access Protocol the LocalTalk card serves.
