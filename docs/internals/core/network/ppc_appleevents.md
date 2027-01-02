# PPC Toolbox and Apple events on the wire

*In-house reference for `src/core/network/appletalk_ppc.c` and
`src/core/network/appletalk_aevt.c`. This document is the **sole coding
reference** for the two layers, the role
[appletalk_server.md](appletalk_server.md) plays for AFP: implementation code
cites section numbers here, not outside sources. What the published
documentation covers, and what it does not, is summarised in
[Appendix A](#appendix-a-provenance).*

*The transport below this document is ADSP, specified in
[appletalk.md §9](../../../reference/protocols/appletalk.md#9-adsp--appletalk-data-stream-protocol).*

---

## 1. Responsibilities & design

System 7's **program linking** lets an application on one Macintosh send
**Apple events** to an application on another, over AppleTalk. Three layers
sit on top of DDP:

```
  Apple event            AETF byte stream                     §3.3
  high-level event       36-byte HighLevelEventMsg header      §3.2.4
  PPC session            'SREQ'/'SAPT' dialog, message blocks   §3.2
  ADSP                   reliable byte stream, DDP type 7      appletalk.md §9
```

We implement the host side of all three, so the emulator can pose as a peer
Macintosh: send verbs to guest applications and read structured replies.

Two conventions hold everywhere below:

* **Byte order is big-endian**, and every multi-byte field is naturally
  aligned to an even offset. Structures are laid out as the 68K compiler of
  the era laid them out: 2-byte member alignment, and a trailing pad byte
  where the total would otherwise be odd.
* **`Str32` is 33 bytes**: a length byte followed by 32 bytes of storage, all
  of it transmitted whether used or not. Likewise `Str63` is 64 bytes.

## 2. Key types & files

| File | Holds |
|---|---|
| `src/core/network/appletalk_ppc.c`, `appletalk_ppc.h` | the PPC Toolbox session layer: ports, discovery, the session state machine, message blocks |
| `src/core/network/appletalk_aevt.c`, `appletalk_aevt.h` | high-level events and the Apple event stream, the object surface |
| `src/core/network/appletalk_aevt_codec.c` | the AETF codec and the in-tree representations |
| `src/core/network/appletalk_adsp.c`, `appletalk_adsp.h` | ADSP, the transport underneath |

These three records appear inside session messages, so their byte sizes are
load-bearing.

### 2.1 `PPCPortRec` — 72 bytes

The name of one program-linking port: what a user sees in the guest's PPC
browser, plus a type discriminator.

| Offset | Size | Field | Notes |
| -----: | ---: | ----- | ----- |
| 0 | 2 | `nameScript` | Mac script code; 0 (Roman) for everything we send |
| 2 | 33 | `name` | `Str32`, the port name |
| 35 | 1 | — | pad |
| 36 | 2 | `portKindSelector` | 1 = by creator and type, 2 = by string |
| 38 | 33 | `portTypeStr` | `Str32`, when the selector is 2 |
| 38 | 4 | `creator` | overlays `portTypeStr` when the selector is 1 |
| 42 | 4 | `type` | " |
| 71 | 1 | — | pad |

Applications registered by the Process Manager use selector 2 with an
**8-character type string**: the application's four-byte signature followed
by the literal `ep01`. When a name collides, the trailing digits count up
(`ep02` … `ep99`). So the Finder's port is typically `Finder` /
`MACSep01`.

### 2.2 `LocationNameRec` — 104 bytes

Where a port lives, from the caller's point of view.

| Offset | Size | Field |
| -----: | ---: | ----- |
| 0 | 2 | `locationKindSelector`: 0 none, 1 NBP entity, 2 NBP type only |
| 2 | 33+1 | NBP object string (`Str32` + pad) |
| 36 | 33+1 | NBP type string |
| 70 | 33+1 | NBP zone string |

The three strings together are the era's `EntityName`, 102 bytes with its
explicit pads; the selector in front rounds the record to 104.

> An assembly-language equate in the same era's interfaces declares the
> embedded entity as 100 bytes, which would make this record 102. That equate
> is wrong: the C and Pascal interfaces agree on 102 + 2, and the shipping
> Toolbox is compiled from C. **104 is the wire truth.**

### 2.3 `PortInfoRec` — 74 bytes

One entry of a list-ports reply (§3.2.6).

| Offset | Size | Field |
| -----: | ---: | ----- |
| 0 | 1 | filler |
| 1 | 1 | `authRequired` — non-zero if the port refuses guest sessions |
| 2 | 72 | `PPCPortRec` |

## 3. Behaviour

### 3.1 Discovery: NBP and the browse

A Macintosh with program linking switched on registers **one** NBP entity:

```
<machine name> : PPCToolBox @ <zone>
```

The object is the machine's Sharing Setup name, the type is the literal
`PPCToolBox`, and the socket is the one ADSP assigned to that machine's
connection-listening socket. *Every* port on the machine is reached through
that single entity and socket — individual applications are **not** separate
NBP names.

Enumerating a machine's ports is therefore a two-step browse:

1. NBP `LkUp` for `=:PPCToolBox@*` yields one tuple per program-linking
   machine on the network (node, socket, name).
2. For each machine, open an ADSP connection to that socket and run the
   list-ports exchange of §3.2.6.

Our own host port advertises the same way: object = `appletalk.aevt.port_name`
(default `gs-host`), type `PPCToolBox`, zone `*`, socket = our ADSP
connection-listening socket (§3.5).

### 3.2 The PPC session layer

#### 3.2.1 Framing rule

There is **no length prefix anywhere in this layer**. Every session message
is exactly one ADSP client message: the sender writes the block and marks the
last byte end-of-message; the receiver reads until EOM and takes the byte
count from the stream. A receiver posts a read large enough for the biggest
block it could get (290 bytes, §3.2.3) and lets EOM cut it short.

A message longer than 32767 bytes is split into several ADSP writes with EOM
set only on the last, so one logical block can span chunks.

#### 3.2.2 Message types

Every block begins with a four-byte type code:

| Code | Direction | Meaning |
| ---- | --------- | ------- |
| `SREQ` | initiator → responder | session request (§3.2.3) |
| `SAPT` | responder → initiator | session accepted |
| `SREJ` | responder → initiator | session rejected by the PPC Toolbox |
| `UREJ` | responder → initiator | session rejected by the user or the application |
| `ACNT` | responder → initiator | continue with authentication (challenge) |
| `ARSP` | initiator → responder | authentication response |
| `LPRT` | initiator → responder | list port names (§3.2.6) |
| `LRSP` | responder → initiator | list-ports response trailer |

Rejection reasons, carried as the second longword of `SREJ`:

| Value | Meaning |
| ----: | ------- |
| 1 | the port exists but is not network-visible |
| 2 | no such port |
| 3 | no user record for the supplied name |
| 4 | authentication failed |
| 5 | no outstanding `PPCInform` — nobody is listening for a session |
| 6 | guest linking is not enabled on that machine |
| 7 | program linking is switched off |

A `UREJ` carries an application-defined value in the same slot.

#### 3.2.3 The session-request block — 290 bytes

| Offset | Size | Field |
| -----: | ---: | ----- |
| 0 | 4 | `SREQ` |
| 4 | 4 | user data — handed to the responder's `PPCInform` client |
| 8 | 72 | requester's `PPCPortRec` |
| 80 | 72 | destination `PPCPortRec` |
| 152 | 104 | requester's `LocationNameRec` |
| 256 | 33 | `Str32` user name; **length 0 means a guest session** |
| 289 | 1 | pad |

Accept and reject blocks are 8 bytes: the type code, then a longword that
carries the rejection reason (`SREJ`/`UREJ`) or is unused (`SAPT`).

> The unused longword of `SAPT` is **not zeroed** by System 7 — it is whatever
> the sender's shared write buffer held. A conforming receiver ignores it, and
> so do we.

#### 3.2.4 Session state machine

**Initiator** (what `appletalk.aevt.send` drives):

1. Find the target port in the port table a prior `ppc.browse()` filled
   (the NBP lookup of `PPCToolBox` entities and their port lists happened
   then); a port not discovered yet cannot be opened, nor one whose name
   several machines offer unless the send says which (`machine`).
2. Open an ADSP connection to it (`ADSP` open dialog, appletalk.md §9.4).
3. Write the session-request block, EOM.
4. Read one block and dispatch on its first longword:
   * `SAPT` → the session is live; move to data transfer.
   * `ACNT` → authenticated flow (§3.2.5) — we do not implement it and fail the
     session with a readable reason.
   * `SREJ` → map the reason code of §3.2.2 to a message and tear down.
   * `UREJ` → the far side's client refused; report its value.
   * anything else → the peer is not speaking PPC; tear down.

**Responder** (what a guest talks to):

1. Accept the ADSP open request on the connection-listening socket.
2. Read one block. `SREQ` → with program linking switched off, `SREJ`
   reason 7; a destination port other than the host port → `SREJ` reason 2.
3. Check the user name: length 0 is a guest session and is accepted; a
   non-empty name means authenticated linking, which we decline with `SREJ`
   reason 3.
4. `SAPT`, then data transfer.

Teardown has no message of its own: **closing the ADSP connection ends the
session**. A session also ends when the connection times out.

#### 3.2.5 Authentication (not implemented; extension point)

Authenticated linking is a challenge/response over the same connection: the
responder sends `ACNT` plus eight challenge bytes, the initiator DES-encrypts
them with the user's password and echoes them in a 12-byte `ARSP` (type code
plus two longwords), and the responder compares against its own encryption of
the same challenge. Two facts matter if this is ever built: the era's
challenge generator is the clock, so both longwords are usually identical and
carry almost no entropy; and the stored password is obfuscated in the
Users & Groups file with a trivial keyed XOR, not hashed. We implement
guest-only linking, matching the AFP server's guest-only stance.

#### 3.2.6 Listing a machine's ports

| Block | Size | Layout |
| ----- | ---: | ------ |
| request | 114 | `LPRT`(4), start index(2), requested count(2), `PPCPortRec` filter(72), `Str32` user name(33), pad(1) |
| entries | ≤ 518 | up to **7** `PortInfoRec` (§2.3) per ADSP write, EOM only on the last |
| trailer | 6 | `LRSP`(4), actual count(2) |

The start index makes the enumeration resumable: a caller asks again from
the index after the last port it got, and stops when fewer come back than it
asked for. The filter's name and type are Pascal strings in which `=`
matches anything; names compare case-insensitively. The host port answers
with its one port only for a start index of 0, a count of at least 1 and a
filter that matches it (by string; a creator-and-type filter does not),
and otherwise with a trailer counting 0. Port names, here and in session
requests, are MacRoman on the wire and UTF-8 in the tree. A port whose
`authRequired` byte is set will not take our guest session.

#### 3.2.7 Data transfer: message blocks

Once a session is live, each logical message is:

| Offset | Size | Field |
| -----: | ---: | ----- |
| 0 | 4 | block creator |
| 4 | 4 | block type |
| 8 | 4 | user data |
| 12 | … | payload |

terminated by EOM. For a high-level event the creator is the **event class**
and the type is the **event ID** — the same two codes that appear again
inside the event header, which is what lets a receiver route the message
before parsing anything.

### 3.3 High-level events and the Apple event stream

#### 3.3.1 `HighLevelEventMsg` — 36 bytes

The payload of a high-level-event message block starts with:

| Offset | Size | Field | What we send |
| -----: | ---: | ----- | ------------ |
| 0 | 2 | header length | 36 |
| 2 | 2 | version | **3** |
| 4 | 4 | reserved | 0 |
| 8 | 16 | `EventRecord` | see below |
| 24 | 4 | user refcon | the Apple event **return ID**, which correlates a reply |
| 28 | 4 | posting options | 0 for a plain event |
| 32 | 4 | message length | length of the AETF stream that follows |

The embedded 16-byte `EventRecord` is reused as a header rather than as an
event:

| Offset | Size | Field | Value |
| -----: | ---: | ----- | ----- |
| 0 | 2 | `what` | 23 (`kHighLevelEvent`) |
| 2 | 4 | `message` | the **event class** (`aevt`, `core`, …) |
| 6 | 4 | `when` | tick stamp; the receiver overwrites it |
| 10 | 4 | `where` | the **event ID**, an OSType overlaid on a `Point` |
| 14 | 2 | `modifiers` | bit 0 set means "this message is a reply" |

`jaym` is the message class of a **return receipt**, not of an Apple event;
an Apple event's class field carries the event's own class.

#### 3.3.2 AETF — the flattened Apple event

The bytes counted by "message length" are an *AppleEvent Transport Format*
stream: a fixed header, then any number of attributes, then a four-byte
marker that ends the attribute section, then any number of parameters.
Attributes and parameters share one entry layout, so a reader that does not
care about the distinction can walk the whole stream with a single loop.

| Offset | Size | Field |
| -----: | ---: | ----- |
| 0 | 4 | signature, always `aevt` |
| 4 | 2 | major version, 1 |
| 6 | 2 | minor version, 1 |
| 8 | … | zero or more **meta parameters** (attributes) |
| … | 4 | `';;;;'` — end of the meta section |
| … | … | zero or more **parameters** |

Every parameter, in either section, is:

| Size | Field |
| ---: | ----- |
| 4 | keyword |
| 4 | descriptor type |
| 4 | data length, **not** counting padding |
| n | data |
| 0–1 | pad to an even offset |

so an entry advances the cursor by `round_up_even(12 + length)`. The
`';;;;'` marker is the one exception: it advances by 4. A stream must end
exactly at the end of its last parameter; anything else is corrupt. An empty
event is the 12-byte header-plus-marker, and a sender may legitimately
shorten that to a message length of 0.

#### 3.3.3 What is *not* in the stream

Several Apple event attributes travel out of band and must be reconstructed
on receipt:

| Attribute | Actually carried in |
| --------- | ------------------- |
| event class `evcl` | `EventRecord.message` (and the block creator) |
| event ID `evid` | `EventRecord.where` (and the block type) |
| return ID `rtid` | `HighLevelEventMsg.userRefcon` |
| address `addr` | the session's identity — who sent it |
| event source `esrc`, missed keyword `miss`, refcon `refc` | local only, never transmitted |

Attributes that *do* appear in the meta section, when set: transaction ID
`tran` (`long`, omitted when zero), timeout `timo` (`long`), reply-requested
`repq` (type `true`, zero length), and interaction level `inte` (`enum`).

#### 3.3.4 Lists and records

A `list` or `reco` descriptor's data is itself structured:

| Size | Field |
| ---: | ----- |
| 4 | item count |
| 4 | prefix size ("factoring") |
| n | prefix, padded to even |
| … | items |

The prefix is a compression device, and only four sizes are legal:

| Prefix size | Meaning | Bytes per item |
| ----------: | ------- | -------------- |
| 0 | unfactored | `[key] type length data` |
| 4 | all items share a type, held in the prefix | `[key] length data` |
| ≥ 8 | shared type **and** shared length, both in the prefix | `[key] data` |
| ≥ 8, item length 1 | packed bytes | one byte per item |

`[key]` is present for records and absent for lists. Anything else is a
malformed descriptor.

An object specifier (`obj `) is a record with the four keywords `form`,
`want`, `seld` and `from`.

#### 3.3.5 Replies

A reply is an ordinary high-level event travelling the other way, with
`modifiers` bit 0 set and the **same return ID** in `userRefcon` — that pair
is what correlates it to the request. Its class/ID are `aevt`/`ansr`, and by
convention it carries `errn` (`long`, sign-extended `OSErr`) when something
went wrong, `errs` (`TEXT`) for the message, and `----` for the result.
`errn == 0`, or the absence of `errn`, means success.

#### 3.3.6 Descriptor types we decode

| Code | Decoded as |
| ---- | ---------- |
| `TEXT`, `cstr` | string: MacRoman on the wire, UTF-8 here (a `TEXT` with a NUL inside, or a `cstr` without its terminator, stays opaque) |
| `long`, `shor`, `comp` | signed integer |
| `magn` | unsigned integer |
| `bool` | boolean, from the first data byte |
| `true`, `fals` | boolean, zero-length data |
| `type`, `enum`, `sign`, `prop`, `keyw` | four-character code as a string |
| `null`, `msng` | null / missing, zero-length |
| `list` | list of descriptors |
| `reco`, `obj `, `rang`, `insl` records | keyed map |
| `utxt` | opaque (UTF-16 is not a string here); a `utxt` built from a string is encoded as UTF-16 |
| anything else | opaque: kept as raw bytes |

An unknown type is never an error — it round-trips as raw bytes. Lists and
records are always re-encoded unfactored (§3.3.4), so a captured event comes
back byte for byte unless it holds a factored list, whose content is the
same but longer.

A four-character code (a keyword, a type, a `type` or `enum` value) that is
not four printable ASCII characters is written `$` and eight hex digits
(`'$69640000'` in the text form), so a code holding a NUL or a byte past
0x7F is neither cut short nor invalid UTF-8. One event decodes to at most
16,384 descriptors.

### 3.4 In-tree representations

#### 3.4.1 `VK_MAP` form

An event decodes to an ordered map:

```json
{
  "class": "aevt",
  "id":    "odoc",
  "attrs": { "timo": { "type": "long", "data": 3600 } },
  "----":  { "type": "list", "data": [ { "type": "alis", "hex": "0200..." } ] }
}
```

* `class` and `id` are four-character strings.
* `attrs` holds the meta section, keyword → leaf.
* Parameters are top-level entries keyed by their four-character keyword, so
  `$e.reply["----"]["data"]` reads the direct object without a helper. Use
  the bracket form throughout: after a bracket index, a dotted key does not
  resolve in a chained path expression.
* A **leaf** always carries `type`. It then carries exactly one of `data`
  (a decoded string, integer, boolean, list or map) or `hex` (uppercase hex
  of the raw bytes, for types §3.3.6 leaves opaque). Zero-length types such as
  `true` and `null` carry neither.
* On a reply the event object also surfaces `errn` as an integer attribute of
  its own, so a script asserts `e.errn == 0` without descending.

#### 3.4.2 Text form

The authoring grammar. It is our own definition — inspired by the notation
Apple's developer tools used, but neither ported from nor bug-compatible with
it.

```
event   := class '/' id [ '{' [ param { ',' param } ] '}' ]
param   := key ':' desc
key     := fourcc                       # '----' is the direct object
class,
id      := fourcc
fourcc  := IDENT | "'" 4-chars "'"      # quote anything not identifier-safe
         | "'$" 8-hex-digits "'"        # a code by value (§3.3.6)

desc    := STRING                       -> TEXT
         | INTEGER                      -> long
         | true | false                 -> true / fals  (zero length)
         | null()                       -> null         (zero length)
         | type(fourcc)                 -> type
         | enum(fourcc)                 -> enum
         | '[' [ desc { ',' desc } ] ']'         -> list
         | rec  '{' [ param { ',' param } ] '}'  -> reco
         | obj  '{' form: …, want: …, seld: …, from: … '}'   -> 'obj '
         | fss(vref, dirid, "name")     -> fss   (an FSSpec)
         | hex(fourcc, "0011AABB")      -> a descriptor of that type, verbatim
```

Strings are double-quoted with `\"` and `\\` escapes. Integers are decimal
or `0x`-prefixed (a leading zero is not octal); one too large for 64 bits is
a syntax error, and one that does not fit its descriptor (a `long` is 32
bits) fails the encode rather than being cut. Whitespace between tokens is
insignificant.

A type with no literal of its own (`cstr`, `utxt`, `shor`, `magn`, `comp`,
`bool`, `msng`, `sign`, `prop`, `keyw`, `rang`, `insl`, …) is rendered as
`hex(type, "…")` with its encoded bytes, so the text an inbox or event
entry shows parses back to the same descriptor.

`alis(...)` — building a real alias record from a guest volume path — is
**not implemented**: an alias record embeds volume creation dates and
directory IDs that the host cannot synthesise honestly. Use `fss(...)`, which
the Apple Event Manager coerces to an alias, or `hex('alis', …)` with bytes
captured from the guest.

### 3.5 What this stack implements

* **Both session roles.** We answer guest-initiated sessions on our host port
  and we open sessions to guest applications.
* **Guest linking only** (§3.2.5).
* **One host port**, named by `appletalk.aevt.port_name`, registered when
  `appletalk.aevt.enabled` is true.
* **Deterministic identifiers.** Return IDs count up from 1 per machine
  connection (a `machine.boot` starts them again) and the
  ADSP layer's ConnIDs likewise, so two runs of one script produce identical
  bytes.
* **Timeouts are instruction budgets**, not wall time: a pending event expires
  when the guest has retired the requested number of instructions without
  replying.
* **Untrusted input.** Everything arriving from the guest is bounds-checked
  before use; a malformed stream produces a `VK_ERROR` with a reason, never a
  crash and never a partial write into the tree.
* **Not implemented:** authenticated sessions, store-and-forward (the IPM
  variant of the session layer), alias-record construction, and any host-side
  AppleScript/OSA runtime.

#### 3.5.1 What has been verified against a real guest

`tests/integration/appletalk-ppc` (System 7.1 on a Plus), `aevt-finder`,
`aevt-stress` and `aevt-inbox` (System 7.5 on a IIci) drive the whole stack
against System 7's own `.MPP`/`.DSP` drivers, PPC Toolbox and Apple Event
Manager. Confirmed end to end: NBP discovery, the ADSP open dialog, the
list-ports browse, the session request/accept dialog with a guest user name,
message-block framing, the high-level event header, and **the AETF payload in
both directions** — the Scriptable Finder parses what we send, dispatches it,
and replies with a stream our decoder reads.

The browse independently corroborates §2.1 from the other side: the Finder's
port comes back typed `MACSep01`, the `<signature>ep01` convention.

Worked example, against the 7.5 Finder:

```
appletalk.aevt.send("Finder",
  "core/getd{'----':obj{form:enum(prop), want:type(prop), seld:type(pnam),
                        from:obj{form:enum(prop), want:type(prop),
                                 seld:type(sdsk), from:null()}}}")
→ errn 0, reply["----"]["data"] == "Macintosh HD" 
```

#### 3.5.2 Two things a guest taught us

**A session carries one transaction.** An application services the session
its `PPCInform` accepted, and once it has answered it stops reading — without
closing anything. The ADSP connection underneath stays up, so a second event
written to that session is accepted by the transport and then silently
ignored: the send never gets a reply and eventually times out. Reusing an
open session therefore looks like an obvious optimisation and is a trap. We
open a session per event and close it when the event settles -- for a
`no_reply` event, as soon as the guest has acknowledged the block, since
nothing will answer it. A reply is taken only from the event's own session.

**The reply bit in `modifiers` is not reliable.** §3.3.1 documents bit 0 as
"this message is a reply", and the 7.5 Finder answers with it clear. What
actually identifies a reply is its **return ID** matching an event we are
waiting on — the same correlation the Apple Event Manager uses. We treat the
bit and the `aevt`/`ansr` class as corroboration only; matching on them alone
misfiles genuine replies into the inbox.

#### 3.5.3 What the guest asks us

An application that links to our port does not necessarily start by sending
the event its script says. AppleScript asks a port for its **event
dictionary** first — `ascr/gdte`, "get AETE" — before it will compile a tell
block, and it arrives with `timo` and `inte` attributes attached. We publish
no terminology, so the answer `auto_reply` sends carries none and the guest
reports that it cannot get the dictionary. Publishing a real `aete` would let
a guest script us by name; nothing else needs it.

#### 3.5.4 Remaining rough edges

* **`aevt/oapp` to a running Finder draws no reply**, on either system. The
  event is delivered and the session is accepted; the Open Application
  handler simply does not answer when the application is already running.
  Use a query when a test needs a round trip.
* **No reply has been observed from the System 7.1 guest at all**, including
  for an event no handler can claim — the same event the 7.5 Finder answers
  with `errAEEventNotHandled` within tens of millions of instructions. Since
  the session-reuse bug is fixed and 7.5 answers over the identical code
  path, something differs in that older system (or it simply needs far more
  guest time on a 7.8 MHz Plus). Unresolved; `tests/integration/appletalk-ppc`
  therefore asserts delivery only, and `aevt-finder` owns the round trip.
* **Alias records** are still not constructible host-side (§3.4.2), so `odoc`
  needs `fss(...)` or captured bytes.
* **Authenticated linking** remains unimplemented (§3.2.5).

#### 3.5.5 What is scriptable on the System 7.5 test image

Two resources decide whether an application is a usable target, and they are
independent:

* an **`aete`** (terminology) resource means it understands more than the
  required suite;
* **bit 5 of its `SIZE` flags** (`localAndRemoteHLEvents`) means it will
  accept high-level events *from the network* at all. Without it the
  application is invisible to a browse no matter what it can do.

Ports exist only while an application is running, so a browse lists what is
open, not what is installed.

| Application | `aete` | Remote-linkable | Use |
| ----------- | :----: | :-------------: | --- |
| Finder | yes | yes | the full target: core suite + Finder suite, returns real data |
| Find File | yes | yes | required suite plus one custom verb, `misc/fndf`; **no core suite**, so `core/getd` answers `errAEEventNotHandled` |
| AppleCD Audio Player | no | yes | required suite only (`oapp`, `odoc`, `pdoc`, `quit`) |
| SimpleText | no | **no** | event-aware but local only — unreachable over program linking, which surprises people trying to `odoc` a document into it |
| Script Editor | no (`aedt` only) | no | not a target, but it is the obvious way to make a guest send events *to* our host port and exercise the inbox |
| Note Pad, Stickies, Scrapbook, Jigsaw Puzzle, Calculator, Key Caps | no | — | desk accessories; nothing to script |

A port's application must be running, so no event can start an application by
being sent to it; the Finder starts one, and opens a document or a folder, when
it is sent `aevt/odoc` with the item's object specifier. The 7.5 Finder also
takes `core/setd` (a disk's or a file's name, comment and label, a window's
position), `core/clos`, and `fndr/rest` and `fndr/shut`, its Restart and Shut
Down. The 'FNDR' suite its own terminology lists is ignored.

So a test that wants structured data from the guest wants the Finder. A test
that wants a *second* peer — to prove more than one session, say — can launch
Find File and speak the required suite to it.

**Concurrent events to one application serialise.** Several sessions to the
same application can be open at once — the transport is happy — but the
application services one linked transaction at a time, so events queued
behind another can exhaust a generous instruction budget and time out. Send
sequentially when a test needs every answer; use a burst only to prove that
sessions overlap and are given back.

## 4. Object-model / shell surface

```
appletalk
  ppc
    ports        collection  name, type, machine, node, socket, auth_required
    sessions     collection  role, state, peer_node, port, bytes_in/out
    browse()                 refresh `ports` (NBP lookup + list-ports)
    stats                    sessions_opened, sessions_rejected, blocks_in/out
  aevt
    enabled      rw bool     register the host port and accept sessions
    port_name    rw string   the host port's NBP object name
    send(target, event, timeout:, tag:, mode:, machine:)  -> the event object
    send_raw(target, stream, class, id, machine:)         -> the event object
    events       collection  state, text, class, id, reply, errn, tag, machine
      forget()               on a finished event: free its place
    inbox        collection  received events: class, id, sender, event, text, error
      clear()                forget them all, making room for more
    auto_reply   rw string   text-form template answering inbox events
    stats                    sent, replied, errors, received, timeouts,
                             auto_replies, malformed, dropped
```

The ADSP layer under the sessions has its own branch:

| Path | Contents |
| ---- | -------- |
| `appletalk.adsp.connections[i]` | `state` (`closed`/`listening`/`opening`/`established`/`open`), `role`, `local_socket`, `remote_node`, `remote_socket`, `local_cid`, `remote_cid`, the five sequencing variables, `unacked`, `bytes_in`/`bytes_out`, `retransmits`, and `close()` |
| `appletalk.adsp.stats` | `packets_in`/`packets_out`, `bytes_in`/`bytes_out`, `opens`, `open_denials`, `retransmits`, `out_of_sequence`, `forward_resets`, `attentions_in`/`attentions_out`, `timeouts` |

Scripts normally use the library over this surface, `gs.aevt`
([lua.md](../lua/lua.md) §3.7.1), which writes the events, waits and decodes.

`send` is **non-blocking**: replies only arrive while the guest runs, and the
script owns the scheduler. The idiom is

```lua
local e = appletalk.aevt.send("Finder", "core/getd{'----':obj{…}}", {tag = "version"})
while e.state == "queued" or e.state == "sent" do machine.scheduler.run(2000000) end
assert(e.state == "replied" and e.errn == 0)
```

Named arguments go in a trailing table from Lua (`{timeout = …, tag = …,
mode = …}`) and as `name=value` words on a terminal command line — not a
`name:` spelling.

The budget (`timeout`) runs from the send, the wait for a session included.

An event keeps its place for the life of the machine's connection to the
network, so the object a `send` returns stays valid in a `local`, until the
script calls its `forget()`. Places are used in turn, round the table, so
events stay in the order they were sent until the 256th; `return_id` gives the
order always. A forgotten event's name may later mean another event.

**Limits.** A connection holds **256 events** and an inbox of **32**.

- The 257th event not forgotten is an error: "no room for another event
  on this connection (limit 256): forget() a finished one". `forget()` refuses
  an event that still waits for its reply, and a `no_reply` one the guest has
  not acknowledged. With no machine plugged into the network
  a `send` is the error "no machine is connected to the network". A
  call that produces an error raises it, which stops the
  script at that line ([lua.md](../lua/lua.md), "The tree from Lua"), so a
  script that wants to carry on writes
  `local e = gs.try(function() return appletalk.aevt.send(…) end, nil)` and
  tests `e`.
  There is no `events.clear()`: it would invalidate — or silently re-point —
  the event objects other scripts hold.
- An event a guest sends to a full inbox is still **answered** — its
  `AESend` completes — but not kept, and counts in `stats.dropped`.
  `inbox.clear()` makes room; inbox entries are never handed out as
  bindings, so nothing is left holding one.

**Lifetime.** The host port -- `enabled`, `port_name`, `auto_reply` -- is the
network's: it outlives machines and is never written into a checkpoint
(`appletalk.h`, "Lifecycle").  The sessions, ADSP connections, the events
collection, the inbox and the counters belong to the machine's connection:
a machine that goes takes them with it, and a restored machine starts with
none of them -- to the guest, the peer has restarted.

---

## 5. Checkpointing

Nothing. PPC sessions and the ADSP connections under them are the
machine's connection state, which a checkpoint does not carry: a restored
connection has none, as for AFP ([appletalk_server.md](appletalk_server.md)
§5), and the guest sees its sessions closed.

## 6. Testing

- `tests/unit/suites/aevt`, `aevt_inbox`, `ppc_ports` and `adsp` cover the
  codec, the inbox and the sent events, the ports of several machines, and the
  transport.
- `appletalk-ppc`, `aevt-finder`, `aevt-inbox`, `aevt-stress` and
  `aevt-objects` (`gs.aevt`) run the stack against a guest (§3.5.1).
  `aevt-finder` turns program linking on by hand; the others but
  `appletalk-ppc` start from an image where it is on.

## 7. Known debts

- **No authentication**: only guest sessions (§3.2.5).
- The rough edges of §3.5.4.

## 8. See also

- [appletalk.md](../../../reference/protocols/appletalk.md) (reference): ADSP and the AppleTalk stack.
- [appletalk_server.md](appletalk_server.md): the AFP server on the same network.

## Appendix A. Provenance

*Inside Macintosh: Interapplication Communication* (1993), the published
specification, is the semantic reference for chapters 3, 5, 6 and 11 (event
anatomy, sending, object specifiers, the PPC Toolbox API), and its chapter 11
gives the same NBP form as §3.1. It contains **no** byte-level description of
either the session protocol or the flattened event. The layouts and state
machines of §1–§3.3 are stated here as facts about System 7's implementation;
the record sizes of
§2.1–§2.3 follow from the public interface declarations under 68K MPW
alignment rules. §3.4, §3.5 and §4 are our own design.

## Appendix B. Constants

| Name | Value | Meaning |
| ---- | ----- | ------- |
| PPC NBP type | `PPCToolBox` | the entity type every linking machine registers |
| `SREQ`/`SAPT`/`SREJ`/`UREJ`/`ACNT`/`ARSP`/`LPRT`/`LRSP` | — | session message types (§3.2.2) |
| session-request block | 290 | |
| accept / reject block | 8 | |
| authentication response | 12 | |
| list request | 114 | |
| list trailer | 6 | |
| `PortInfoRec` | 74 | one browse entry |
| entries per list write | 7 | |
| high-level event header | 36 | with version 3 |
| `kHighLevelEvent` | 23 | `EventRecord.what` |
| AETF signature | `aevt` | |
| AETF version | `0x00010001` | major 1, minor 1 |
| meta terminator | `;;;;` | |
| direct object | `----` | |
| reply class / ID | `aevt` / `ansr` | |
| error keywords | `errn`, `errs` | |
