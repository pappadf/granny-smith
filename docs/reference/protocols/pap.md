# AppleTalk Printer Access Protocol (PAP)

## 1. Overview

The **AppleTalk Printer Access Protocol (PAP)** is a **session-level, connection-oriented protocol** used to communicate between AppleTalk workstations and servers.
Historically named for printing, PAP is actually a general request/response session protocol usable by many kinds of servers—not just printers.

PAP provides:

* Connection setup and teardown
* Full-duplex data exchange
* Duplicate-free, reliable delivery via ATP (Exactly-Once transactions)
* Server discovery and status reporting via NBP
* A connection arbitration mechanism for fair job scheduling
* Detection and teardown of half-open/dead connections via tickling

PAP runs on top of **ATP** and uses **NBP** for name registration and lookup.
Workstation-side PAP and server-side PAP are intentionally asymmetric.

---

## 2. Protocol Architecture

PAP relies on lower-level AppleTalk transports as follows:

* **NBP** — used for server name registration and workstation lookup of servers
* **ATP** — transports PAP packets: exactly-once (XO) for OpenConn, SendData, SendStatus and CloseConn; at-least-once (ALO) for Tickle, whose retries must each reach the peer as a sign of life (*Inside AppleTalk* 10-9)
* **DDP** — datagram layer for ATP & NBP
* **Data Link** — physical network (LocalTalk, EtherTalk, etc.)

PAP servers open a **Session Listening Socket (SLS)** where they register at least one NBP entity name. Clients use NBP Lookup to find this SLS before initiating a PAP connection.

---

## 3. PAP Services

PAP defines several services for establishing and managing connections. The main categories:

### 3.1 Client-side services

* **PAPOpen** — Opens a connection to a server’s SLS. Performs NBP lookup (unless given direct SLS address). Returns a connection reference and status string.
* **PAPRead** — Requests incoming data; triggers a SendData request to the peer.
* **PAPWrite** — Sends data (possibly with EOF marker). Obeys flow-control rules determined by negotiated flow quantum; callers may also send a zero-length write to signal EOF explicitly.
* **PAPClose** — Closes the connection and cancels tickle transactions.
* **PAPStatus** — Retrieves the server’s current status string without requiring a connection.

### 3.2 Server-side services

* **SLInit** — Opens an SLS, registers an NBP name, sets server flow quantum.
* **GetNextJob** — Indicates server availability to accept a new job/connection. Multiple outstanding calls allow multiple simultaneous jobs.
* **SLClose** — Shuts down the SLS and terminates all active connections.
* **PAPRegName / PAPRemName** — Add or remove server names associated with an SLS.
* **HeresStatus** — Updates the server’s status string (returned in Status and OpenConnReply).

---

## 4. Server Connection States

A PAP server cycles through several states depending on outstanding **GetNextJob** calls:
(See diagram in source.)

* **Blocked** — No GetNextJob pending; server reports “busy.”
* **Waiting** — One or more GetNextJob calls queued; server can accept new jobs.
* **Arbitration (ARB)** — 2-second window to fairly select among multiple simultaneous OpenConn requests using WaitTime.
* **Unblocked** — Server has completed ARB and still has remaining GetNextJob readiness.

Servers may host multiple independent PAP “servers” by opening multiple SLS sockets via multiple SLInit calls.

---

## 5. Connection Establishment

### 5.1 Workstation Initiation

1. Client calls **PAPOpen**, giving a server name (or direct SLS address).
2. PAP performs **NBP Lookup** to obtain server’s SLS address.
3. Client opens ATP responding socket **Rw** and generates an 8-bit **ConnID**.
4. Client sends **OpenConn (TReq)** to the server. Includes:

   * ConnID
   * Rw responding socket
   * Client flow quantum
   * WaitTime (age of connection attempt)


**ConnIDs must be chosen to avoid collisions**, especially when opening many connections rapidly.

### 5.2 Server Arbitration

When an OpenConn request arrives:

* If **Blocked**, server sends OpenConnReply → *PrinterBusy*.
* If **Waiting**, the **first** OpenConn request triggers a **2-second ARB interval**, collecting additional OpenConn requests and matching them to pending GetNextJob entries. Later requests arriving during that window do not restart the timer—they are evaluated within the same interval.
* Selection is based on the client-supplied **WaitTime** to ensure fairness.
* At end of ARB, server accepts as many connections as matching GetNextJob entries, sending OpenConnReply (success) with:

  * ConnID
  * Server’s responding socket **Rs**
  * Server flow quantum
  * Status string


If no GetNextJobs remain after ARB, the server returns to **Blocked**.

During the ARB window, if all pending GetNextJob slots already track a WaitTime and a new OpenConn arrives with a **greater** WaitTime, the server replaces the slot holding the **smallest** WaitTime. Otherwise the request is rejected as “busy.”

### 5.3 Workstation Retry Behavior

If server returns *PrinterBusy*, the workstation waits ~2 seconds, increases WaitTime, and retries OpenConn (ATP retry count = 5; retry interval = 2 seconds). **Every retry must refresh the WaitTime field** with the total elapsed attempt duration so the server can compare fairness accurately. Retries continue until success or the application aborts.

---

## 6. Data Transfer Phase

After connection opens, PAP:

* Negotiates **flow quantum** for each side (max buffer units of 512 bytes).
* Enters full-duplex read-driven data transfer.

### 6.1 Read-driven model

A PAPRead call sends an ATP **SendData** request to the peer, equal in size to the read buffer (must equal the local flow quantum). The read buffer provided to PAPRead **must not be smaller** than the negotiated flow quantum; most stacks simply size the buffer exactly to that quantum.

Receipt of SendData grants **send credit** for PAPWrite at the opposite end. The direction is always reader→writer: the side that wants to read issues SendData, and the peer must remember that credit until it has real data (or an intentional EOF) ready to satisfy the read. Sending an empty **Data** response without EOF simply causes the reader to immediately retry, so robust implementations queue the PAPWrite until credit exists and only return zero-length Data when they simultaneously assert EOF.

SendData (the ATP TReq generated by PAPRead) uses **infinite retries** with a **15-second retry interval** (the connection timer, not a retry count, ends a session whose workstation is gone). The request carries an ATP bitmap that advertises how many 512-byte buffers are available. PAP sets this bitmap to match the local flow quantum so the peer knows exactly how much data it may transmit.


### 6.2 Writing

A PAPWrite will transmit data only if send credit is available—otherwise it queues until a SendData arrives. The writer never fabricates its own SendData sequence; instead it waits for the peer’s PAPRead-driven credit and consumes that credit when emitting Data responses.
Data is transmitted using ATP **Data** responses:

* ≤512 bytes per packet
* Last packet has **EOM** bit set
* EOF indicator may be included in the last write **or carried in a zero-length write** dedicated to EOF


Flow-control rule: **PAPWrite cannot exceed the peer’s flow quantum**. If a caller attempts to send more data than the available credit allows, PAPWrite must immediately return an error without transmitting anything.

### 6.3 Tickle mechanism & connection timer

To detect half-open connections, each side maintains a **2-minute connection timer**
:

* Any received PAP/ATP packet resets the timer.
* Each side sends ATP **Tickle** requests periodically, from the moment the connection opens. The retry interval is defined as **half the connection timeout** (120s timeout → 60s tickle cadence) and retry count is infinite. A printer that does not tickle loses the connection after two minutes whenever the workstation's driver waits while the printer sends nothing new (*observed* with System 6.0.8).
* Receiver resets timer but sends no response.
* If timer expires → connection considered dead; PAP tears down the connection.

### 6.4 Printer-to-workstation chatter

LaserWriter-class devices occasionally deliver PostScript status text back to the workstation (for example, to display `%%[ status: printing; jobname=Foo ]%%` dialogs). That path still follows the read-driven model: the workstation issues PAPRead (which becomes a SendData TReq aimed at the printer’s responding socket) and the printer answers with a Data response only when it has status bytes or wants to signal EOF. Real hardware often batches several status strings per SendData credit; conversely, a server that has nothing to report should simply set the EOF flag when returning a zero-length Data so the workstation does not loop forever trying to read nonexistent output.



### 6.5 Lost-credit recovery and query reads

A printer that interoperates with the Macintosh drivers follows these rules:

* **Do not issue SendData in the same instant as another frame.** A SendData sent in the same instant as the OpenConnReply, the previous SendData's TRel or a Data reply reaches the LaserWriter driver before its write completion has propagated, and the driver answers the new sequence number with the buffer it already sent. A SendData is ATP-retried (§6.1) until it is answered; nothing re-issues it on a timer.
* **Never answer SendData with status strings.** SendData is workstation-issued read credit, not a status poll. Holding the request open until there is output or an intentional EOF prevents a `SendData → Data (EOF)` spin that the Chooser and LaserWriter 8 cannot get out of.
* **Hold reads during a job.** The workstation may open a short-lived connection to ask PostScript capability questions; the answer is the query job's output, followed by EOF at the job's end. A read that arrives mid-job is held as a credit until there is output or the job ends, never answered with an empty Data.
* **Finish the job as soon as EOF is observed.** Once PAPWrite delivers a packet with the EOF flag and the ATP bitmap has been satisfied, the job ends: its captured PostScript (held in memory) and, with the interpreter, its document go to the platform's sinks, the status string returns to `idle`, and the session is kept for the driver's next job on the same connection; the driver closes it.


---

## 7. Duplicate Filtration

ATP XO mode guarantees duplicate-free **responses**, but not duplicate-free **requests** in internets. PAP handles this using a sequence number:

* **SendData** requests include a 16-bit sequence number (1–65535, wraps to 1).
* Sequence 0 means “unsequenced” (legacy compatibility) and is rarely emitted by LaserWriter-era stacks.
* Receiver accepts a request only if `sequence == last_sequence + 1`; duplicates are ignored even though ATP will faithfully retry.
* Otherwise the request is ignored as a duplicate.



Each side independently maintains:

* Its own outbound SendData sequence
* The last accepted sequence from peer

ATP responses still require additional guardrails:

* **Treat `atp->bitmap` in Data responses as a *sequence number*, not a mask.** Convert it to a mask via `(1u << seq)` before touching the outstanding bitmap. This keeps retransmitted packets (or packets resent after a retry) from being misinterpreted as new data.
* **Check the bitmap before keeping the data.** Always confirm that the corresponding bit in `pending_bitmap` is still set before appending payload bytes to the job; duplicates must be ignored to keep the job byte-accurate. ATP hands the packets of one response up in sequence order, so a packet retransmitted after its successors is still appended in place.
* **Honor the ATP EOM bit.** When the responder sets `ATP_CONTROL_EOM`, it is explicitly saying “no more fragments for this transaction,” even if your bitmap still advertises free slots. Force `pending_bitmap = 0` in that case so the transaction can complete and release credit quickly.
* **EOF ends the job.** When the PAP EOF flag arrives in the final packet of the transaction and the bitmap has been drained (possibly via EOM), end the job at once so the workstation sees it complete; the connection stays open for the next job until the driver closes it.

---

## 8. Connection Termination

A PAPClose call:

1. Sends ATP **CloseConn** request.
2. Receiver replies with **CloseConnReply** (courtesy only).
3. Both sides cancel all pending ATP transactions, including Tickle.

Server may continue processing the job internally after receiving CloseConn, issuing new GetNextJob when ready for next job.
Server may force-close all jobs via **SLClose**.


---

## 9. Status Gathering

* PAPStatus is sent to a server’s SLS at any time—no connection required.
* Server’s PAP replies with **Status** response containing Pascal-style status string (1 length byte + ≤255 bytes).
* Status strings are supplied by SLInit or HeresStatus.
* Not every server sends a string. The ImageWriter II's LocalTalk Option
  card answers OpenConn and SendStatus with a binary **statusBits** word in
  place of the string: the status data at offset 4 is a length byte of 2 and
  the word, high byte first (bit 14 SheetFeeder installed, bit 13 paper out,
  bit 10 paper jam) — Apple Technical Note NW20, "PAP Status Buffer"; see
  [imagewriter.md](../hardware/imagewriter.md) §8.


---

## 10. PAP Packet Formats

PAP uses ATP user bytes for the PAP header:

| User Byte | Meaning                                                              |
| --------: | -------------------------------------------------------------------- |
|         1 | ConnID (0 for SendStatus/Status)                                      |
|         2 | PAP Function                                                          |
|         3 | Data packets: EOF flag \| SendData: sequence high byte \| Tickle: 0   |
|         4 | SendData: sequence low byte \| All other packets: 0                  |

*(Code typically indexes these bytes as user[0..3]; the table preserves the spec’s 1-based numbering.)*

Additional header notes:

* **Tickle** packets require User Bytes 3 and 4 to be zero.
* **SendStatus/Status** packets must use ConnID = 0.
* **SendData** requests propagate their ATP bitmap to represent the available buffers (i.e., the local flow quantum).

Packet formats include:

* **OpenConn / OpenConnReply** (includes socket numbers, flow quantum, WaitTime/result, status string)
* **SendData** (includes seq number; no payload — represents reader-issued credit)
* **Data** (includes EOF flag + payload ≤512 bytes — emitted when servicing a SendData credit)
* **Tickle**
* **CloseConn / CloseConnReply**
* **SendStatus / Status**

The list above refers to data fields located in the **ATP payload**. ConnID and PAP Function always reside in the user-byte header, separate from these payload structures.
---

## 11. PAP Function Codes

| Function       | Value |
| -------------- | ----- |
| OpenConn       | 1     |
| OpenConnReply  | 2     |
| SendData       | 3     |
| Data           | 4     |
| Tickle         | 5     |
| CloseConn      | 6     |
| CloseConnReply | 7     |
| SendStatus     | 8     |
| Status         | 9     |

**OpenConnReply Result Codes:**

* **0 — NoError**
* **$FFFF — PrinterBusy**


---

## 12. PAP Client Interface

Below is a concise summary of each call:

### 12.1 PAPOpen (workstation)

* Params: server name or SLS address, flow quantum, status buffer
* Returns: result code, connection refnum
* Status string may update multiple times as OpenConnReplies arrive.


### 12.2 PAPClose (workstation/server)

* Closes connection and cancels transactions.

### 12.3 PAPRead / PAPWrite (both ends)

* Read: returns data, length, EOF flag
* Write: sends data (≤ peer flow quantum), can send EOF

### 12.4 PAPStatus (workstation)

* Returns server status string; no connection required.

### 12.5 SLInit (server)

* Opens SLS, registers name, sets flow quantum, initial status
* Returns server refnum

### 12.6 GetNextJob (server)

* Announces readiness for next connection
* Returns connection refnum for accepted job

### 12.7 SLClose (server)

* Shuts down SLS & closes all open jobs

### 12.8 PAPRegName / PAPRemName (server)

* Add/remove server NBP names for an SLS

### 12.9 HeresStatus (server)

* Updates server status string


---

## 13. PAP Parameters for the LaserWriter

The Apple LaserWriter implements PAP with these constraints. (The printer
controller board on the far end of a real session — the LaserWriter II NT's
68000 board — is documented in
[laserwriter-iint.md](../hardware/laserwriter-iint.md), and its PostScript
session behaviour in [laserwriter-session.md](laserwriter-session.md).)

* **Flow quantum: 8**
* **Only one job at a time** (never unblocked state; only waiting, ARB, blocked)


Timers and limits:

* Max data unit: **512 bytes**
* Max status string: **255 bytes**
* Tickle timer: **60 sec**
* Connection timeout: **2 min**
* OpenConn retry: **5 attempts**, **2 sec interval**

## 14. Open questions

- The LaserWriter's own SendData retry interval and how long it waits
  between reads are not recorded here; §13's timers are the published
  ones.

## Appendix A. Granny Smith implementation notes

The model's printers are the LaserWriter
([laserwriter_job.md](../../internals/core/network/laserwriter_job.md)) and
the ImageWriter's LocalTalk Option card, both on `pap_server.c`.

### A.1 Issue gap and timers

Every SendData the printers issue is deferred by
`PAP_SENDDATA_GAP_NS` (10 ms of guest time) on the stack's scheduler, so it
never leaves in the same instant as the frame before it: the OpenConnReply,
the TRel of the previous SendData, or a Data reply to the workstation's own
read (§6.5). A real printer takes far longer between reads. The gap is
cancelled on session reset. The link
layer also reserves the wire for the workstation's own frames (see
[appletalk.md](appletalk.md), Appendix A), so no reply of the printer's is
lost to a driver that is still transmitting.

The printers retry their SendData without end every 8 s, measure the
connection timer in guest time from the scheduler (a slow host or heavy
logging cannot end a session), and tickle from the moment a connection
opens (`pap_submit_tickle`).

### A.2 Read credits and sequence numbers

The printers do this: every workstation-issued SendData credit is queued and left pending inside ATP until there is output for it (with the interpreter, what the job's program printed) or an intentional EOF to deliver; otherwise the request remains outstanding so PAPRead blocks instead of spinning. Status text goes in SendStatus replies, not on these reads (§6.3a). EOF is asserted only when the PostScript stream is complete or the job is torn down, which matches the LaserWriter flow-control model.

The printers do not compare sequence numbers: on one LocalTalk segment ATP's exactly-once cache already answers every retransmission of an accepted SendData from its cached reply until the release timer, and only a request the printer never accepted (a read past its credits, `atp_xo_forget`) reaches it again.

### A.3 The job path

The read-driven model below describes the transport, which is unchanged by
the job behind it. What differs is *what answers a read*, and *when the
printer reads*. Every EOF-delimited PAP job is one job of
`src/core/network/laserwriter_job.c`
([`laserwriter_job.md`](../../internals/core/network/laserwriter_job.md)): with
`PLATEN=1` a `platen` interpreter job, without it the spooler's job, which
answers the driver's queries from their DSC comments. Incoming Data
payloads are fed to it verbatim, and its own output (query replies, error
reports) is what the workstation's status-channel reads return. Both
raise the same events, so the session below is the same in both builds.
The reader→writer SendData that pulls PostScript is a separate
transaction and is never answered with status.

The job answers **asynchronously** (in the browser the interpreter runs in
a Web Worker; headless, and the spooler, defer through the scheduler so the
same bridge runs in all three), and the session follows its events:

- **OpenConn** is answered at once with OpenReply and the status `status:
  starting up`; the interpreter job is opened in the same instant, but the
  **first SendData is issued only when its OPENED arrives** (through the
  usual issue gap, §6.1). An OPEN_FAILED (a refused configuration, an interpreter
  that never started) aborts the session; the error stays in the status
  string until the next job.
- Each **SendData transaction's data is gathered** (at most one flow
  quantum) and fed as one piece when the transaction completes, with its
  sequence number. **The next SendData goes out after that feed's FED
  acknowledgement** (plus the issue gap) — never before.
- **A read credit waits for the program's own output**, as a LaserWriter's
  does (§6.4 read-driven model: the credit waits for real data). A feed's
  replies go out on the held credits when its FED arrives, and a finished
  job's output ends with EOF on the read channel. A credit is never
  answered with the status line: status is what SendStatus returns. The
  LaserWriter 8 driver reads its opening query's answers from this
  channel in order, and took a status line sent there for the first
  answer. It then assumed a Level 1 printer without resident fonts,
  and sent Level 1 procsets plus a ~300 KB TrueType download of Helvetica
  for a one-page Finder window. That took four times as long as the 20 KB
  job it sends once it reads the real answers (`appletalk-print-lw8`).
- **EOF** from the driver (with or after the last data) issues FINISH after
  the last FED; on **FINISHED** the document is counted (and, headless,
  written), the completion's output goes out on the credits followed by
  EOF on the read channel, status returns to idle, the session is primed
  for the next job on the connection, and a SendData reads for it. A
  later job on the same connection opens on its first data; that data
  waits for its OPENED.
- **Connection loss** mid-job (CloseConn before the EOF, the inactivity
  timer, a SendData failure) issues ABANDON: the interpreter job is freed
  without finishing and no document is produced.
- **A clean CloseConn after the EOF** does not end the job. The
  LaserWriter 7.0 driver closes the instant its last write (the one
  carrying EOF) is acknowledged, without waiting for the printer; a
  LaserWriter has the whole program by then and prints it. The job is
  *detached*: it stays with the bridge (FINISH outstanding, or a feed
  outstanding whose FED then issues the FINISH), its FINISHED counts the
  job and drops the completion's output (there is no reader), and the
  status returns to idle. An OpenConn meanwhile is answered busy. This
  matters in the browser, where the worker's FINISHED arrives in host
  time and a guest in turbo mode has long since closed; with the direct
  transport (headless) the FINISHED lands 1 ms of guest time after the
  FINISH and the race is normally won.

Two things stay as before: the SendData issue gap (§6.1) and the guest-time
inactivity timer (§6.3).

## References

1. Apple Computer, *Inside AppleTalk*, 2nd ed., Addison-Wesley, 1990,
   ch. 10 "Printer Access Protocol", ch. 9 (ATP).
