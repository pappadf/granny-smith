# LaserWriter Driver Workflow

Classic Macintosh systems running the LaserWriter driver follow a repeatable sequence any time a user prints over AppleTalk. The notes below describe that sequence from the driver and printer perspective, using examples captured from original PostScript traffic. The AppleTalk layers underneath are [appletalk.md](appletalk.md) and [pap.md](pap.md); the controller board inside a real LaserWriter II NT is [laserwriter-iint.md](../hardware/laserwriter-iint.md).

## 1. Discovery and Session Establishment

1. **NBP lookups.** The workstation issues Name Binding Protocol lookups for type `LaserWriter` in the chosen AppleTalk zone until it finds the desired printer.
2. **PAP OpenConn.** Once selected, the driver opens a Printer Access Protocol connection. The OpenConn payload specifies the client socket, desired flow quantum (usually 8), and optional status socket/interval. The printer replies with a status string such as `status: print spooler processing job` and both sides record the negotiated flow control parameters.
3. **Initial SendData credit.** Immediately after OpenReply, the driver sends a PAP `SendData` to provide the printer with a credit to deliver PostScript output (query responses) to the workstation; status text is not sent this way, it answers `SendStatus`. Credits continue to be granted this way throughout the session.
4. **Keepalives.** PAP tickles and explicit `SendStatus` calls are used to confirm the printer is alive and to fetch the current status text while no job data is pending.

## 2. PatchPrep Capability Query

Before streaming any user document, the driver determines whether the printer already holds Apple’s PatchPrep procset. The query is a small PostScript program sent over the newly opened PAP data channel:

```postscript
%!PS-Adobe-2.0 Query
%%Title: Query for PatchPrep
%%?BeginProcSetQuery: "(AppleDict md)" 71 0
userdict/PV known{userdict begin PV 1 ge{(1)}{(2)}ifelse end}{/md where{pop(2)}{(0)}ifelse}ifelse = flush
%%?EndProcSetQuery: unknown
```

* The driver expects the printer to execute this code and send the numeric result (`0`, `1`, or `2`) back over the printer-to-workstation data stream, terminated with CR/LF, exactly as a PostScript `=` operator would print it.
* A real LaserWriter answers `0` if PatchPrep is not installed and `1` once it has been successfully loaded. The query answers `2` when `PV` is defined but less than 1, or when `md` is defined without `PV`: an older or foreign AppleDict, not a newer one.

### 2.1 PatchPrep Upload

If the reply indicates PatchPrep is missing, the driver immediately transmits the full procset (roughly 2.4 KB) as ordinary PostScript data. The transfer begins with:

```postscript
%!PS-Adobe-2.0 ExitServer
%%BeginExitServer: 0000000000
serverdict begin exitserver
%%EndExitServer
%%Title: "PatchPrep -- The Apple PostScript Header"
%%Creator: Apple Software Engineering
%%CreationDate: Thursday, August 17, 1989
%%Patches version #1 0
%% ... hex payload follows ...
```

The printer ingests this payload, writes it into `userdict`, and responds with the value `1` when the upload is complete so the driver knows not to resend it in the future.


## 3. Font Directory Query

After resolving PatchPrep, the driver inventories the fonts it can expect on the device. The PostScript query looks like this:

```postscript
%!PS-Adobe-2.0 Query
%%Title: Query for list of known fonts
%%?BeginFontListQuery
save/scratch 100 string def FontDirectory{pop =}forall
systemdict/filenameforall known{(fonts/*){(.)search {pop pop pop}{dup length 6 sub 6 exch getinterval =}ifelse}scratch filenameforall}if
(*) = flush restore
%%?EndFontListQuery: *
```

The script prints each resident font name followed by a newline, then emits `*` to mark the end of the list. The driver continuously issues PAP `SendData` requests so the printer can deliver these strings over its data stream to the workstation. A conventional LaserWriter reports the standard 13 built-in fonts (Courier, Helvetica, Times families, and Symbol) before the terminating asterisk.

## 4. Document Transmission

With the environment prepared, the driver streams the actual PostScript job:

1. **SendData requests.** The printer alternates between issuing PAP SendData transactions (requests for more PostScript) and waiting for responses. Each response corresponds to a segment of the document.
2. **Placeholder EOFs.** While the driver is waiting to start the real job it may send empty writes carrying the PAP EOF. To a printer an EOF ends a (possibly empty) job, and the printer answers it with EOF on the workstation's next read, as it ends every job's output; the driver waits for that EOF before it goes on.
3. **Status updates.** Throughout the job the driver polls for status text (`SendStatus`; the printer answers with its `status: …` string) and may show progress messages to the user.
4. **Completion.** When the PAP EOF that ends the document arrives, the printer closes the job and answers the outstanding read with the job's last output and EOF; its status string, answered to SendStatus, returns to `status: idle`. The driver either issues CloseConn or keeps the PAP session alive for the next print request.

## 5. Summary of expected printer behaviour

* **Status strings** should follow the PAP format (`status: …`) and be ready any time the driver issues a `SendStatus`.
* **PatchPrep handshake** always precedes the first real page. Answer the initial query (`0` or `1`); an upload that follows is a job of its own, acknowledged by its `exitserver` and ended, like every job, with EOF on the read channel.
* **Font list reply** is newline-delimited, terminated by `*`, and delivered over the printer-to-workstation data stream using the `SendData` credits supplied by the workstation.
* **Flow control** relies entirely on the PAP SendData bitmap/credit scheme; the printer must not send unsolicited data.

If PatchPrep is never acknowledged, the driver keeps repeating the procset upload and never advances to the font query or the document.

## 6. Open questions

- The PostScript procset the PatchPrep upload carries is not decoded here.

## Appendix A. Granny Smith implementation notes

The emulated LaserWriter, its spool-only and interpreter builds and the
PDF path are
[laserwriter_job.md](../../internals/core/network/laserwriter_job.md).

## References

1. Apple Computer, *Inside AppleTalk*, 2nd ed., Addison-Wesley, 1990,
   ch. 10 "Printer Access Protocol".
2. Adobe Systems, *PostScript Language Document Structuring Conventions
   Specification*, version 3.0, 1992 (the query comments).
