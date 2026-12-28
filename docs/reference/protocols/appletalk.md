# AppleTalk Phase 2 over LocalTalk and EtherTalk

This page specifies the AppleTalk protocol stack from the wire up to the
session layer, for one LocalTalk or EtherTalk network with no router on it:
the LocalTalk physical layer and LLAP, EtherTalk's ELAP and AARP, DDP and
AEP, NBP, the part of ZIP a node without a router meets, ATP, ASP and ADSP.
The application protocols that ride on it have their own pages: AFP in
[afp.md](afp.md), PAP in [pap.md](pap.md), and the LaserWriter's
PostScript session in [laserwriter-session.md](laserwriter-session.md).
The serial controller that carries LocalTalk is in
[scc.md](../hardware/scc.md); the Ethernet controllers are in
[mace.md](../hardware/mace.md) and [sonic.md](../hardware/sonic.md).

Unless a section says otherwise, page numbers (`11-24`) refer to
*Inside AppleTalk* [1].

## Contents

1. Scope and layering
2. LocalTalk: physical layer and LLAP
3. EtherTalk: ELAP and AARP
4. DDP and AEP
5. NBP — Name Binding Protocol
6. ZIP on a network without a router
7. ATP — AppleTalk Transaction Protocol
8. ASP — AppleTalk Session Protocol
9. ADSP — AppleTalk Data Stream Protocol
10. Open questions
- Appendix A. Granny Smith implementation notes
- References

## 1. Scope and layering

| Layer | LocalTalk | EtherTalk | Section |
| ----- | --------- | --------- | ------- |
| Link | LLAP over RS-422, FM0 | ELAP (802.3 + 802.2 SNAP), AARP | §2, §3 |
| Network | DDP, short (5-byte) header | DDP, extended (13-byte) header | §4 |
| Transport and naming | ATP, NBP, AEP, ZIP | the same | §4–§7 |
| Session | ASP, ADSP | the same | §8, §9 |
| Application | AFP, PAP | the same | [afp.md](afp.md), [pap.md](pap.md) |

DDP types and statically assigned sockets ([1] Appendix C):

| Protocol | DDP type | Well-known socket |
| -------- | -------: | ----------------- |
| RTMP (response or data) | 1 | 1 (RTMP socket) |
| NBP | 2 | 2 (Names Information Socket, NIS) |
| ATP | 3 | — (a client's own socket) |
| AEP | 4 | 4 (Echoer) |
| RTMP (request) | 5 | 1 |
| ZIP | 6 | 6 (Zone Information Socket) |
| ADSP | 7 | — (a client's own socket) |

ASP's server listening socket (SLS), PAP's listening socket and AFP's
socket are not statically assigned: a server opens one and advertises it
through NBP (§5), and a client learns it from the lookup.

## 2. LocalTalk: physical layer and LLAP

### 2.1 Electrical characteristics

LocalTalk uses the Macintosh RS-422 serial interface at **230.4 kb/s**,
half-duplex, with differential signalling. The line is transformer-coupled
and shared as a bus.

| Signal | Description                | Notes                                    |
| ------ | -------------------------- | ---------------------------------------- |
| TXD ±  | Differential transmit pair | FM0-encoded data from the SCC            |
| RXD ±  | Differential receive pair  | Monitors bus activity                    |
| GND    | Shield reference           | Connected through transformer center tap |

### 2.2 Encoding: FM0

Each bit time (1 / 230 400 ≈ 4.34 µs) has a transition at its start. A 0
bit has a second transition in the middle of the cell; a 1 bit has none.
LLAP frames are SDLC frames: delimited by flag bytes (`$7E`), followed by a
2-byte frame check sequence (CRC-CCITT, polynomial `$1021`), and aborted by
12 to 18 consecutive ones ([1] ch. 1).

### 2.3 Node IDs

| Node ID | Meaning |
| :------ | :------ |
| 0 (`$00`) | not allowed (unknown) |
| 1–127 (`$01`–`$7F`) | user (workstation) node IDs |
| 128–254 (`$80`–`$FE`) | server node IDs |
| 255 (`$FF`) | broadcast |

A destination of 0 is never valid ([1] ch. 1, "Node addressing").

### 2.4 Frame format and LLAP types

```
+------------+------------+------------+---------------------------+------------+
| DestNodeID | SrcNodeID  | LLAP type  | Data                      | FCS (2 B)  |
|   (1 B)    |   (1 B)    |   (1 B)    | 0–600 B                   | CRC-CCITT  |
+------------+------------+------------+---------------------------+------------+
```

The 3-byte header and up to 600 data bytes make an LLAP packet of at most
603 bytes; the FCS brings the frame to 605. Types `$01`–`$7F` are data
packets whose type names the LLAP client; `$80`–`$FF` are control packets,
which carry no data ([1] ch. 1, "LLAP packet").

| LLAP type | Name | Meaning |
| --------: | ---- | ------- |
| `$01` | — | DDP, short header (§4.2) |
| `$02` | — | DDP, extended header (§4.3) |
| `$81` | lapENQ | enquiry, used to acquire a node ID (§2.6) |
| `$82` | lapACK | acknowledgment of a lapENQ |
| `$84` | lapRTS | request to send |
| `$85` | lapCTS | clear to send |

A control packet with any other type is discarded. In a data packet, the
low 10 bits of the first two data bytes are the length of the data field,
counting those two bytes; DDP's header begins there.

### 2.5 Medium access: CSMA/CA

Every exchange on the line is a **dialog**. Dialogs are separated by at
least the interdialog gap (**IDG, 400 µs**); the frames of one dialog follow
each other within the maximum interframe gap (**IFG, 200 µs**) ([1] ch. 1,
"Link access control").

A directed dialog ([1] Appendix B, `TransmitLinkMgmt`):

1. The sender waits until the line has been idle for the IDG.
2. It then waits a random number of 100 µs slots, the number drawn and
   masked by its local backoff mask (and the global mask), and defers again
   if the line becomes busy meanwhile.
3. It sends lapRTS to the destination.
4. The destination answers lapCTS within the IFG.
5. The sender starts the data frame within the IFG of the lapCTS.

If no lapCTS arrives within the IFG, a collision is presumed: the sender
records it in its collision history, widens its local backoff mask and
starts again. A broadcast dialog sends lapRTS to 255 and, with no lapCTS to
wait for, follows it with the data frame within the IFG provided the line
stays idle.

| Parameter | Value | Source |
| --------- | ----- | ------ |
| Minimum interdialog gap (IDG) | 400 µs | [1] B, `minIDGtime` |
| Maximum interframe gap (IFG) | 200 µs | [1] B, `maxIFGtime` |
| Backoff slot | 100 µs | [1] B, `IDGslottime` |
| Defers or collisions before a packet is dropped | 32 each | [1] B, `maxDefers`, `maxCollsns` |
| Largest frame, FCS included | 605 B | [1] B, `maxFrameSize` |

### 2.6 Dynamic node ID acquisition

([1] ch. 1 and Appendix B, `AcquireAddress`.)

1. The node picks a tentative ID at random: 1–127 for a workstation,
   128–254 for a server (or uses a hint, typically the ID it had last).
2. It sends a lapENQ whose destination and source are both the tentative
   ID.
3. A node already holding that ID answers with a lapACK. If one arrives,
   the node picks a new tentative ID and restarts the count.
4. After a run of unanswered lapENQs — `wksTries` = 20 for a workstation,
   six times that for a server — the ID is the node's.

A node that later receives a lapENQ for its own ID answers it with lapACK.

### 2.7 Broadcast delivery

A frame with DestNodeID 255 is accepted by every node. DDP then delivers it
to the destination socket if that socket is open in the node, and discards
it otherwise.

### 2.8 Error handling

A frame with a bad FCS, a bad size or an invalid type is discarded. LLAP
does not retransmit; reliability comes from ATP, ASP and ADSP above.

## 3. EtherTalk: ELAP and AARP

([1] ch. 2, "AppleTalk Address Resolution Protocol"; ch. 3, "EtherTalk and
TokenTalk Link Access Protocols"; ch. 4 for extended networks and the
startup range.)

### 3.1 Framing

ELAP rides IEEE 802.3 with an 802.2 LLC header (DSAP = SSAP = `$AA`,
control `$03`) and a SNAP protocol discriminator:

| Protocol | SNAP (OUI + type) | Carries |
|---|---|---|
| DDP | `08 00 07` `80 9B` | an extended DDP datagram |
| AARP | `00 00 00` `80 F3` | an AARP packet |

The 802.3 length field counts the 8 LLC/SNAP bytes and the data; a frame
shorter than 60 bytes is padded, and the padding is outside that length.
AppleTalk broadcasts and AARP requests and probes go to the multicast
address `09:00:07:FF:FF:FF`. (Phase 1 EtherTalk used Ethernet II type
`$809B` instead.)

### 3.2 AARP packet (28 bytes on Ethernet)

| Offset | Size | Field |
|---|---|---|
| 0 | 2 | hardware type, `$0001` (Ethernet) |
| 2 | 2 | protocol type, `$809B` (AppleTalk) |
| 4 | 1 | hardware address length, 6 |
| 5 | 1 | protocol address length, 4 |
| 6 | 2 | function: 1 request, 2 response, 3 probe |
| 8 | 6 | source hardware address |
| 14 | 4 | source AppleTalk address: 0, network (2), node |
| 18 | 6 | destination hardware address (zero in a request or probe) |
| 24 | 4 | destination AppleTalk address |

A node acquiring an address probes its tentative (network, node) ten times
at 1/5-second intervals; any node owning that address answers with a
response, and the prober picks another. Requests resolve a known address to
its station; every packet heard refreshes the mapping.

### 3.3 Addressing without a router

A node starting on an extended network takes a provisional address with
its network number in the **startup range** `$FF00`–`$FFFE` and asks for
the network's range with a ZIP GetNetInfo (§6). With no router, no reply
comes, and the provisional address becomes final; only zone `*` is valid in
NBP lookups. Datagrams to a network in the startup range are delivered on
the local network.

## 4. DDP and AEP

([1] ch. 4, "Datagram Delivery Protocol"; ch. 6, "AppleTalk Echo
Protocol".)

### 4.1 Addressing

DDP delivers datagrams, best effort, between sockets. An internet socket
address is (network number, node ID, socket number). On a LocalTalk network
with no router the network number is 0, "this network", and the short
header (§4.2) does not carry it. Sockets 1–254 are valid: 1–127 are statically
assigned (1–63 reserved by Apple, §1; 64–127 experimental) and 128–254 are
assigned dynamically to clients (4-11). A broadcast is a link-level broadcast (LLAP destination 255, or
the AppleTalk multicast on EtherTalk) delivered to the destination socket of
every node that has it open.

### 4.2 Short header (LocalTalk, LLAP type 1)

```
byte 0     reserved (bits 7..2) | length[9:8] (bits 1..0)
byte 1     length[7:0]           -- header + data
byte 2     destination socket
byte 3     source socket
byte 4     DDP type
```

The length counts the 5-byte header and the data (at most 586 bytes). The
short header has no checksum and no network numbers; the node IDs are the
LLAP header's.

### 4.3 Extended header (LLAP type 2, and every EtherTalk datagram)

```
byte 0     hop count (bits 5..2) | length[9:8] (bits 1..0)
byte 1     length[7:0]           -- header + data
bytes 2-3  checksum (0 = none)
bytes 4-5  destination network
bytes 6-7  source network
byte 8     destination node      -- $FF = broadcast
byte 9     source node
byte 10    destination socket
byte 11    source socket
byte 12    DDP type
```

### 4.4 AEP

The Echoer listens on socket 4. It discards a packet whose DDP type is not 4
or whose data is empty. Otherwise the first data byte is the Echo function:
1 is an Echo Request, which the Echoer turns into an Echo Reply by setting
the byte to 2 and sends back to the requester's socket, data otherwise
unchanged ([1] 6-1). A client may put any pattern in the rest of the data
to match replies to requests.

## 5. NBP — Name Binding Protocol

([1] ch. 7.)

### 5.1 Entity names

An entity name is three strings, `object:type@zone`, each at most 32
characters. On a network with no router there is one zone, written `*`; a
null zone in a request means the same. In a lookup, `=` as the object or
type matches anything, and `≈` (`$C5`) within a string matches any run of
characters.

| Service           | Object (example)     | Type          | Zone |
| :---------------- | :------------------- | :------------ | :--- |
| AppleShare server | `Shared Folders`     | `AFPServer`   | `*`  |
| LaserWriter       | `LaserWriter 12/640` | `LaserWriter` | `*`  |

### 5.2 Packet format

NBP packets go to the Names Information Socket (NIS, socket 2) with DDP
type 2.

```
byte 0     function (bits 7..4) | tuple count (bits 3..0)
byte 1     NBP ID
byte 2...  tuples
```

Each tuple is the entity's internet socket address (network, 2 bytes;
node; socket), a 1-byte enumerator, and the object, type and zone strings,
each a length byte followed by at most 32 bytes, concatenated without
padding. BrRq, LkUp and FwdReq carry one tuple, whose address is the
requester's, so the answer can be addressed to it; the enumerator is not
significant there. A LkUp-Reply carries the matching tuples with their
enumerators, which the requester uses with the address to filter
duplicates.

### 5.3 Functions

| Code | Name | Sent by | Meaning |
| ---: | ---- | ------- | ------- |
| 1 | BrRq | a node, to a router's NIS | broadcast request (internet only) |
| 2 | LkUp | a node, broadcast or directed | look up a name |
| 3 | LkUp-Reply | the node holding the name | the matching tuples |
| 4 | FwdReq | a router, to a router | forwarded request (internet only) |

The NBP ID lets a node have several lookups outstanding: a LkUp-Reply
carries the ID of the LkUp or BrRq it answers.

### 5.4 Registration, lookup and confirmation on one network

NBP has no registration or deletion packets: each node keeps a **names
table** of the entities registered on its own sockets, and answers LkUp
packets from it.

- **Lookup.** The requester checks its own names table, then broadcasts a
  LkUp to the NIS of every node several times (DDP is best effort), and
  collects the LkUp-Replies, dropping duplicates by address and
  enumerator.
- **Registration.** A node first looks the name up exactly as above. If
  any node answers, the name is taken and registration fails; if none does,
  the name goes into the node's own names table. A restarted node
  re-registers its names; nothing ages them.
- **Deletion** removes the name from the node's own table; no packet is
  sent.
- **Confirmation** checks an earlier binding: a LkUp is sent directly to
  the NIS of the node the name is expected on, rather than broadcast.

### 5.5 Example: finding a LaserWriter

```text
LkUp, broadcast to socket 2:
  byte 0  = $21           -- function 2 (LkUp), 1 tuple
  NBP ID  = $A1
  tuple   = requester's net 0, node $12, socket $FD, enumerator 0,
            "=" "LaserWriter" "*"
LkUp-Reply, to node $12 socket $FD:
  byte 0  = $31           -- function 3 (LkUp-Reply), 1 tuple
  NBP ID  = $A1
  tuple   = net 0, node $0E, socket $06, enumerator 0,
            "LaserWriter 12/640" "LaserWriter" "*"
```

## 6. ZIP on a network without a router

([1] ch. 8.) Zone names originate in routers. A node on a network without a
router sees ZIP only at startup on an extended network: it sends a
GetNetInfo request to the ZIS (socket 6) to learn the network range and
zone, and, with no router to answer, keeps its startup-range address (§3.3)
and uses zone `*`. On a nonextended LocalTalk network without a router
there is no ZIP traffic at all. Router-side ZIP (zone lists, queries,
notifies) does not occur on such a network.

## 7. ATP — AppleTalk Transaction Protocol

([1] ch. 9.)

### 7.1 Overview

ATP provides reliable request/response **transactions** over DDP (type 3).
A transaction is a request (TReq) answered by up to eight response packets
(TResp), identified by a 16-bit transaction ID (TID) chosen by the
requester. ATP offers **at-least-once** (ALO) and **exactly-once** (XO)
service; XO adds a release packet (TRel) that ends the transaction at the
responder. ASP, PAP and ZIP's GetZoneList run on ATP.

### 7.2 Header

```
byte 0     control information (CI)
byte 1     bitmap (TReq) or sequence number (TResp)
bytes 2-3  transaction ID
bytes 4-7  user bytes
byte 8...  data, 0–578 bytes
```

| Bits | Mask | Meaning |
| :--- | :--- | :------ |
| 7..6 | `$C0` | function: 01 TReq, 10 TResp, 11 TRel |
| 5    | `$20` | XO: set in every TReq of an XO transaction |
| 4    | `$10` | EOM: set in the TResp that ends the response message |
| 3    | `$08` | STS: set in a TResp to make the requester retransmit its TReq now |
| 2..0 | `$07` | TRel timer indicator in an XO TReq; zero otherwise |

TRel timer indicator: 0 = 30 s, 1 = 1 min, 2 = 2 min, 3 = 4 min,
4 = 8 min; other values are reserved. Phase 1 nodes ignore it and use 30 s.

Common control bytes: `$40` TReq (ALO), `$60` TReq (XO, 30 s release
timer), `$80` TResp, `$90` TResp + EOM, `$C0` TRel. The XO bit is not set in
responses.

### 7.3 Bitmap and sequence numbers

In a TReq the second byte is a bitmap of the responses the requester still
wants: bit *n* asks for response *n*, and a request for a one-packet
response carries `$01`. In a TResp it is the packet's sequence number,
0–7. The responder sets EOM on the last packet of its response; the
requester clears from its bitmap the bits above the EOM packet's number.

### 7.4 Requester

1. Pick a TID and send the TReq with the bitmap of the buffers it has.
2. Start the **retry timer**. Its duration and the maximum retry count are
   parameters of the requester's call, and the retry count may be infinite.
3. On expiry with bits still set, resend the TReq, same TID, with the
   current bitmap, so only missing responses are sent again. A TReq sent in
   answer to an STS does not use up a retry.
4. When the bitmap is empty, the transaction is complete; for XO, send a
   TRel to the responder.

### 7.5 Responder

- **ALO:** each TReq is handed to the client, which builds the response;
  nothing is kept.
- **XO:** the responder keeps a transactions list, keyed by the
  requester's address and the TID. A new TReq creates an entry, starts its
  **release timer** (the TRel indicator's value) and goes to the client. A
  duplicate TReq for an entry whose response has been sent is answered from
  the saved response, packets selected by the bitmap, without involving the
  client; a duplicate for an entry still being worked on is ignored. A TRel,
  or the release timer's expiry, deletes the entry.
- Nothing answers a TRel.

### 7.6 Example: one-packet ALO transaction

```text
TReq:  CI=$40  bitmap=$01  TID=$1234  user=00 00 00 00  data="Hello"
TResp: CI=$90  seq=$00     TID=$1234  user=00 00 00 00  data="OK"
```

## 8. ASP — AppleTalk Session Protocol

([1] ch. 11.)

### 8.1 Overview

ASP runs on ATP and provides sessions between a workstation and a server:
opening, commands with replies, writes, status queries, attentions from
the server, tickling and closing. It is asymmetric: only the workstation
opens sessions and sends commands. AFP ([afp.md](afp.md)) is its client.

The server opens a **server listening socket** (SLS) and advertises it
through NBP; each session also has a **workstation session socket** (WSS)
and a **server session socket** (SSS).

### 8.2 Session identification

The server gives each session a one-byte session ID in the OpenSessReply,
"a unique (per SLS) 1-byte session ID" (11-24). Every later packet on the
session carries it in ATP user byte 1.

### 8.3 Packet structure

ASP puts no header of its own in the ATP data (Figure 11-10). Everything
ASP needs travels in the four ATP user bytes:

| Packet            | User bytes (request)                   | ATP data (request) | User bytes (reply)              | ATP data (reply)      |
| :---------------- | :------------------------------------- | :----------------- | :------------------------------ | :-------------------- |
| OpenSess          | 4, WSS, version (`$0100`)              | none               | SSS, session ID, error (16-bit) | none                  |
| CloseSess         | 1, session ID, 0, 0                    | none               | 0, 0, 0, 0                      | none                  |
| Command           | 2, session ID, sequence (16-bit)       | the command block  | CmdResult (32-bit)              | the command reply     |
| Write             | 6, session ID, sequence (16-bit)       | the command block  | CmdResult (32-bit)              | the command reply     |
| WriteContinue     | 7, session ID, sequence (16-bit)       | buffer size        | (from the workstation)          | the write data        |
| GetStatus         | 3, 0, 0, 0                             | none               | 0, 0, 0, 0                      | the status block      |
| Tickle            | 5, session ID, 0, 0                    | none               | (no reply)                      |                       |
| Attention         | 8, session ID, code (16-bit)           | none               | (from the workstation)          |                       |

OpenSess errors are ASP codes: `aspBadVersNum` (`$FBD6`, −1066) for a
version other than 1.0, `aspServerBusy` (`$FBD1`, −1071) when the server
cannot take another session.

| Code | SPFunction | Sent by |
| ---: | ---------- | ------- |
| 1 | CloseSess | either end |
| 2 | Command | workstation |
| 3 | GetStatus | workstation |
| 4 | OpenSess | workstation |
| 5 | Tickle | either end |
| 6 | Write | workstation |
| 7 | WriteContinue | server |
| 8 | Attention | server |

### 8.4 Opening a session

1. The workstation finds the server's SLS through NBP (type `AFPServer`
   for AFP).
2. It sends OpenSess to the SLS: user bytes 4, its WSS, the ASP version.
3. The server answers OpenSessReply: user bytes SSS, session ID, error.
4. Both ends start tickling (§8.5). Commands go to the SSS.

```text
TReq to SLS:   user = 04 <WSS> 01 00          data = none
TResp:         user = <SSS> <session ID> 00 00  data = none
```

### 8.5 Tickling and session maintenance

Each end sends Tickle packets while the session is open: the workstation to
the SLS, the server to the WSS. A tickle is an ATP-ALO TReq with infinite
retries and a 30-second retry timeout, so it repeats every 30 s and is never
answered. Each end runs a **session maintenance timer** of 2 minutes,
restarted by any packet received on the session; on expiry the session is
closed (11-9, 11-35).

| Parameter | Value |
| --------- | ----- |
| Tickle interval | 30 s |
| Session maintenance timeout | 2 min |

Other transaction timeouts are left to the implementation (11-38).

### 8.6 Commands and writes

Commands are delivered in the order issued, and each gets one reply. An
SPCommand is an ATP-XO TReq to the SSS:

```
user byte 0  = 2 (Command)
user byte 1  = session ID
user bytes 2-3 = sequence number (16-bit)
ATP data     = the command block (for AFP: opcode, then parameters)
```

The reply is up to eight TResp packets, EOM on the last. The **CmdResult**,
32 bits, travels in the user bytes of the response; the ATP data holds only
the command reply (Figure 11-10). An SPWrite adds a WriteContinue
transaction from the server to the WSS, through which the server pulls the
write data in buffers of the size it names.

### 8.7 Attention

The server can push a notification with SPAttention: an ATP TReq from the
SSS to the WSS with user bytes 8, session ID and a 16-bit attention code,
and no data. Attention codes are the ASP client's: AFP's are in
[afp.md](afp.md) §4.48 and [2].

### 8.8 GetStatus

SPGetStatus fetches the server's status block without a session: an ATP
TReq to the SLS with user bytes 3, 0, 0, 0 and no data. The response's user
bytes are zero and its data is the status block, in up to eight packets.
ASP treats the block as opaque; AFP defines its contents (FPGetSrvrInfo,
[afp.md](afp.md) §4.13), and a Chooser reads it before opening a session.

```text
TReq to SLS:  CI=$40  bitmap=$01  TID=$4A12  user=03 00 00 00  data = none
TResp:        CI=$90  seq=$00     TID=$4A12  user=00 00 00 00  data = status block
```

### 8.9 Closing

Either end may send CloseSess to the other's session socket; the other end
answers CloseSessReply and closes at once, cancelling tickles and pending
work. CloseSess carries no sequence number and is accepted without a
sequence check. A lost CloseSess leaves a half-open session that the session
maintenance timer closes (11-36).

```
CLOSED --OpenSess--> OPEN
OPEN   --Command / Write / Tickle--> OPEN
OPEN   --CloseSess--> CLOSED
OPEN   --2 min without a packet--> CLOSED
```

## 9. ADSP — AppleTalk Data Stream Protocol

([1] ch. 12; page references in this section are that chapter's,
`12-nn`.)

### 9.1 Overview

ADSP is a symmetric, connection-oriented protocol carrying **full-duplex
streams of bytes** between two sockets. Delivery is reliable, in order and
free of duplicates; a window mechanism lets the receiver throttle the sender.
Unlike ASP (§8), neither end is privileged: either may open the connection,
either may send at any time.

Services (12-4):

* connection opening, including a listening-socket variant for servers;
* sequenced, acknowledged, flow-controlled byte delivery;
* an **attention** sub-channel that bypasses the data stream;
* **forward reset**, which abandons undelivered data and resynchronises;
* half-open detection via a connection timer.

A connection is identified by both ends' internet socket addresses *and* both
ConnIDs, so packets stranded in routers from an earlier connection between
the same sockets cannot be mistaken for current traffic (12-6). Only one
connection may exist between a given pair of sockets, but a socket may hold
several connections to different peers.

### 9.2 Packet format (12-12)

DDP header (type **7**), then a 13-byte ADSP header, then at most **572**
bytes of ADSP data.

| Offset | Size | Field             | Meaning                                                     |
| -----: | ---: | ----------------- | ----------------------------------------------------------- |
|      0 |    2 | `SrcConnID`       | sender's ConnID; 0 means "unknown" and is never a valid end   |
|      2 |    4 | `PktFirstByteSeq` | sequence number of the packet's first data byte              |
|      6 |    4 | `PktNextRecvSeq`  | next byte the sender expects — an implicit acknowledgment    |
|     10 |    2 | `PktRecvWdw`      | bytes the sender currently has room to receive               |
|     12 |    1 | `Descriptor`      | flags plus control code (below)                              |

Descriptor bits:

| Bit    | Name        | Meaning                                                        |
| ------ | ----------- | -------------------------------------------------------------- |
| `0x80` | Control     | control packet: no client data, consumes no sequence numbers     |
| `0x40` | Ack Request | the receiver must acknowledge immediately, even if it discards   |
| `0x20` | EOM         | last data byte of a client message (data packets only)           |
| `0x10` | Attention   | attention packet; the control code must be 0                     |
| `0x0F` | Code        | control code, meaningful when the Control bit is set             |

Control codes (12-14); `$9`–`$F` are reserved and **rejected**:

| Code | Packet                              |
| ---: | ----------------------------------- |
|    0 | Probe (with Ack Request) or Acknowledgment |
|    1 | Open Connection Request             |
|    2 | Open Connection Acknowledgment      |
|    3 | Open Connection Request + Ack       |
|    4 | Open Connection Denial              |
|    5 | Close Connection Advice             |
|    6 | Forward Reset                       |
|    7 | Forward Reset Acknowledgment        |
|    8 | Retransmit Advice                   |

An **attention packet** reinterprets three header fields: `PktFirstByteSeq`
is `PktAttnSendSeq`, `PktNextRecvSeq` is `PktAttnRecvSeq`, and `PktRecvWdw`
is unused and must be 0 (12-21). Its data is a 2-byte attention code
(`$0000`–`$EFFF` are the client's; `$F000`–`$FFFF` are reserved) followed by
up to 570 bytes.

### 9.3 Sequencing variables (12-10)

Each end keeps:

| Variable         | Meaning                                                    |
| ---------------- | ---------------------------------------------------------- |
| `SendSeq`        | number to assign to the next new byte we send               |
| `FirstRtmtSeq`   | oldest byte still in our send queue                         |
| `SendWdwSeq`     | last byte the remote end has room for; never decreases      |
| `RecvSeq`        | next byte we expect; starts at 0                            |
| `RecvWdw`        | bytes we currently have room for                            |
| `AttnSendSeq`    | next attention packet we will send                          |
| `AttnRecvSeq`    | next attention packet we expect; starts at 0                |

Numbers are unsigned 32-bit and wrap, so all comparisons are signed
differences. **EOM consumes one sequence number** beyond the last byte of the
message, which is why an EOM packet may legitimately carry no data at all
(12-9).

### 9.4 Connection-opening dialog (12-22 … 12-33)

The open packets carry 8 further bytes after the header — the
open-connection parameters (12-27):

| Offset | Size | Field            |
| -----: | ---: | ---------------- |
|      0 |    2 | ADSP version, `$0100`; anything else must be denied |
|      2 |    2 | destination ConnID (0 in a plain request)           |
|      4 |    4 | `PktAttnRecvSeq` — first attention packet accepted  |

| Packet     | Descriptor | Source ConnID | Destination ConnID |
| ---------- | ---------: | ------------- | ------------------ |
| Request    |      `$81` | ours          | 0                  |
| Ack        |      `$82` | ours          | theirs             |
| Request+Ack|      `$83` | ours          | theirs             |
| Denial     |      `$84` | **0**         | theirs             |

One-sided open (Figure 12-8): A sends a Request; B adopts A's ConnID,
`SendSeq = PktNextRecvSeq`, `SendWdwSeq = PktNextRecvSeq + PktRecvWdw − 1`
and `AttnSendSeq = PktAttnRecvSeq`, becoming *established*, and answers
Request+Ack; A establishes symmetrically, considers the connection open and
sends an Ack, which opens it at B.

Simultaneous open (Figure 12-9): each end matches the incoming Request
against its own outstanding Request to the same address and replies with a
plain Ack, so exactly one connection results.

Error recovery (12-30 ff.): Requests are retransmitted a client-chosen number
of times; a **duplicate** Request is answered again rather than creating a
second end; a Request arriving at an already-open end is a retransmission
only if `PktFirstByteSeq == RecvSeq` (otherwise it is a late duplicate and is
discarded, Figure 12-16). A server publishes a **connection-listening
socket** (12-35) and may apply an address filter, denying what it will not
talk to (12-36).

### 9.5 Data flow, acknowledgment and flow control (12-6 … 12-9)

A receiver accepts a data packet only when `PktFirstByteSeq == RecvSeq`
(**in-order acceptance**); the in-window variant that buffers early arrivals
is optional. Every packet from the peer
carries an acknowledgment: `PktNextRecvSeq` retires everything below it from
our send queue, provided it lies in `[FirstRtmtSeq, SendSeq]`. `SendWdwSeq`
is recomputed as `PktNextRecvSeq + PktRecvWdw − 1` and is never allowed to go
backwards. Data beyond the advertised window is discarded by the receiver.
Several consecutive out-of-sequence packets draw a Retransmit Advice, telling
the sender to resume from `PktNextRecvSeq`.

### 9.6 Attention, forward reset and closing

**Attention** (12-19): one message may be outstanding at a time. The sender
sets Attention + Ack Request and retransmits on a timer until the peer's
`PktAttnRecvSeq` reaches `AttnSendSeq + 1`. The receiver accepts a message
only when `PktAttnSendSeq == AttnRecvSeq`, then acknowledges with an
attention-control packet (Attention + Control, no Ack Request).

**Forward reset** (12-9): the sender drops its unsent queue, sets
`FirstRtmtSeq = SendSeq` and sends Forward Reset with
`PktFirstByteSeq = SendSeq`, retransmitting until acknowledged. A receiver
accepts it when the value lies in `[RecvSeq, RecvSeq + RecvWdw]`,
resynchronises `RecvSeq`, and acknowledges — the acknowledgment goes back
even when the request was out of range.

**Closing** (12-38): Close Connection Advice is advisory and unacknowledged;
an end that never receives it times out instead. The connection timer (12-5)
fires every 30 s without traffic; each expiry sends a Probe, and the fourth
(two minutes) tears the end down as half-open.

## 10. Open questions

- The LocalTalk cabling limits (total length and node count per segment)
  are commonly quoted as 300 m and 32 nodes; no primary source for either
  figure is cited here.
- How long a Macintosh workstation waits for each lapENQ answer during node
  ID acquisition (§2.6) is not given by [1] as a constant; Appendix B's model
  waits for one dialog.

## Appendix A. Granny Smith implementation notes

The model of this stack is `src/core/network/` (`appletalk.c` for the link
and DDP layers, `appletalk_atp.c`, `appletalk_nbp.c`, `appletalk_asp.c`,
`appletalk_adsp.c`); its object surface is `appletalk_object.c`. The
emulator's host is one more node on the guest's network:

- **Addresses.** The host is node 33. On EtherTalk it takes the guest's own
  network number, learned from the guest's first frame; until then it
  defends a probe for node 33 on any network. Its station address is
  `02:00:00:47:53:21`. NBP tuples on EtherTalk carry that network number (a
  LocalTalk tuple's 0, "this network", is not usable on an extended
  network).
- **Sockets.** The AFP server's SLS is socket 8, and 54 is accepted as well;
  the LaserWriter's PAP socket is 6 and the ImageWriter's is 9. All are
  advertised through NBP.
- **Ports.** A reply leaves on the port its request came in on; traffic the
  host originates follows the port the guest last sent DDP on. No router
  functions (RTMP, ZIP) are provided, so an EtherTalk guest stays in the
  startup range; AARP requests and probes for the host's address are
  answered, everything else in AARP only refreshes the address map.
- **The LocalTalk wire.** The host keeps one "wire busy until" time on the
  scheduler and holds its own lapRTS until then. Its data frames advance it
  (wire time plus IFG), and so does every frame received from the guest,
  because the SCC completes the guest's transmission the instant the driver
  finishes writing; answering the guest's lapRTS with lapCTS reserves the
  wire until its data frame arrives (ceiling: one maximal frame).
- **Timers are emulated time.** ATP retries and release timers, ASP session
  maintenance (a sweep every 15 s of guest time closes a session silent for
  120 s) and every ADSP timer run on the scheduler, so a run is
  reproducible byte for byte. Closing an ASP session, by CloseSess or by
  expiry, returns its forks, locks and desktop references to the AFP layer.
- **ASP.** The session ID is unique among live sessions, and a packet must
  come from the node that opened the session. A Command or Write for a
  session that is not open is answered with `afpSessClosed` and not run.
  The AFP layer raises two attention codes: `$8000` (server going down) when
  `appletalk.afp.enabled` is set false, and `$2000` (server message) when
  `appletalk.afp.message` is set.
- **ADSP.** Both roles of the open dialog, in-order data with EOM framing,
  windowed flow control, the attention channel, forward reset, close advice
  and the connection timer. `LastConnID` counts up from 1; `RecvWdw` is a
  fixed 4 KB; an acknowledgment follows every accepted data packet. Not
  implemented: in-window buffering, more than one outstanding attention,
  half-open scavenging beyond the connection timer. Intervals: probe 30 s
  ×4, open-request retry 2 s ×4, data, attention and forward-reset
  retransmit 1 s. Its only client is the PPC Toolbox endpoint
  ([ppc_appleevents.md](../../internals/core/network/ppc_appleevents.md)),
  which also lists the `appletalk.adsp` object surface.

## References

1. Apple Computer, *Inside AppleTalk*, 2nd ed., Addison-Wesley, 1990.
   Ch. 1 (LLAP), 2 (AARP), 3 (ELAP), 4 (DDP), 6 (AEP), 7 (NBP), 8 (ZIP),
   9 (ATP), 11 (ASP), 12 (ADSP); Appendix B (LLAP access control
   algorithms); Appendix C (assigned numbers).
2. Apple Computer, *AppleTalk Filing Protocol Version 2.1 and 2.2*,
   AppleShare IP 6.3 Developer's Kit, 1999.
3. Apple Computer, *Inside Macintosh: Networking*, Addison-Wesley, 1994.
