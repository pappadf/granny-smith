# AFP server

The AFP file server is `src/core/network/appletalk_server.c` (the command
handlers and dispatch), with `afp_volume.c` (the volume table), `afp_params.c`
(the parameter-area codec), `afp_enum.c` (FPEnumerate and its snapshots),
`afp_fork.c` (fork backing, deny modes and byte-range locks), `afp_meta.c`
(AppleDouble sidecar metadata), `afp_catalog.c` (the CNID catalog),
`afp_desktop.c` (the desktop database) and `afp_applog.c` (the append log both
stores share). ASP, which carries it, is `appletalk_asp.c`. The protocol
itself, AFP 2.0 and the AFP 2.1 additions, is specified in
[afp.md](../../../reference/protocols/afp.md); this page covers how the server
implements it.

## 1. Responsibilities and design

The server publishes host directories as AFP volumes on the emulated
AppleTalk network, so an unmodified Macintosh client (AppleShare in System 6,
the AFP 2.1 client in System 7.5) mounts them. It is guest-only (§7.1). Each
volume is a host directory; Macintosh metadata that the host filesystem cannot
hold lives in AppleDouble sidecars and in per-volume stores in a `.gs-afp`
control directory (§3.10). The server negotiates AFP 2.0 or 2.1 per session and
dispatches the 2.1 calls only for a 2.1 session.

## 2. Key types and files

| File | Holds |
| ---- | ----- |
| `appletalk_server.c` | command dispatch and the per-call handlers |
| `afp_volume.c` | the server and its volumes: publishing, withdrawing, space reporting |
| `afp_params.c` | host paths from volume-relative ones, CNID glue, the parameter area |
| `afp_enum.c` | FPEnumerate and the snapshots that keep its paging consistent |
| `afp_fork.c` | shared fork backing store, deny modes, byte-range locks |
| `afp_meta.c` | AppleDouble sidecar metadata |
| `afp_catalog.c` | the per-volume CNID catalog (§3.10.1) |
| `afp_desktop.c` | the per-volume desktop database (§3.10.2, §3.10.3) |
| `afp_applog.c` | the append log the two stores share |
| `appletalk_asp.c` | ASP: sessions, tickling, the session sweep |

## 3. Behaviour: per call, and what persists

The wire layout and the protocol semantics of each call are in
[afp.md](../../../reference/protocols/afp.md) §4. This section records what the
server does beyond them: what it does on the host, and the choices the
protocol leaves to a server.

### 3.1 FPCopyFile ([afp.md](../../../reference/protocols/afp.md) §4.5)

- The copy (data file, then sidecar) is synced before `NoErr`; a failed sidecar copy removes the data copy. A host filesystem that cannot sync at all (`fsync` answers `EINVAL` or `ENOTSUP`) does not fail the copy.

### 3.2 FPCreateFile ([afp.md](../../../reference/protocols/afp.md) §4.7)

- The data file is opened first (a soft create with `O_EXCL`, a hard create without truncating it); only once that succeeds is the AppleDouble sidecar removed and the data truncated. A hard create that cannot open the file (a read-only host file) answers `AccessDenied` with the old file, resource fork and Finder Info intact. A sidecar left behind by a deletion is cleared, not inherited.

### 3.3 FPGetSrvrInfo ([afp.md](../../../reference/protocols/afp.md) §4.13)

The server sets bit 0 (FPCopyFile is dispatched), bit 2 (there is no password
worth saving) and bit 3 (FPGetSrvrMsg and the ASP attention that announces a
message both exist); bit 1 stays clear because `FPChangePassword` correctly
answers `CallNotSupported`. Unlike the per-volume capability bits, the Flags
word is read out of band via ASP `GetStatus`, before any version has been
negotiated, so it cannot be gated on the session's version — which is why only
bits a 2.0 client already understands or safely ignores are set.

The reply carries a volume icon and mask of the server's own
(`k_server_icon`), which the Finder draws the mounted volume with. The
protocol allows an offset of 0 for none, but the AppleShare client of System
7.0.1 mishandles that: it copies its default icon into the volume record, goes
on with the icon's address in place of the record's, and writes a string over
its own code and the block after it. The system heap then grows without end,
and the Finder reports too little memory for everything
(`tests/integration/appletalk-afp-701`).

### 3.4 FPGetVolParms ([afp.md](../../../reference/protocols/afp.md) §4.15)

Bytes Free and Bytes Total come from the host filesystem (`statvfs`), clamped
to 65535 × 16 KB (just under 1 GB, `AFP_VOL_SIZE_CEILING`): a client builds an
HFS volume record of at most 65535 allocation blocks, so a larger volume gets
32 KB blocks, and the Finders of System 6 and 7.1 then report every file as 1
or 2 GB on disk ("16 bytes used, 2,097,600K on disk"). At 16 KB blocks they
report "16K on disk". System 7.5 handles 32 KB blocks, but negotiates AFP 2.1
as 7.1 does, so the server cannot tell the two apart and holds every session
to the same size. A file itself may still grow to 2 GB − 1 KB.

A host volume larger than the ceiling is scaled down whole
(`afp_volume_space_fit`): Bytes Total is the ceiling and Bytes Free the same
fraction of it as on the host, so the share keeps its used part. (Clamping
the two separately would make both the ceiling on any host with that much
free space, and the Finder would read the share as "0K in disk".)

The Volume Attributes capability bits (SupportsFileIDs, SupportsCatSearch)
are set **only for a session that negotiated 2.1**, as [afp.md](../../../reference/protocols/afp.md) §4.15 requires
of a server; HasVolumePassword and SupportsBlankAccessPrivileges are always
clear.

### 3.5 FPRename ([afp.md](../../../reference/protocols/afp.md) §4.26)

- The object and its sidecar are renamed together (the sidecar's failure puts the object back). A directory the host filesystem will not rename -- WasmFS's OPFS backend renames files only -- is recreated under the new name and its entries moved into it one by one, subdirectories the same way; a failure part-way moves them back. `FPMoveAndRename` does the same.

### 3.6 FPGetSrvrMsg ([afp.md](../../../reference/protocols/afp.md) §4.48)

- Both message types are served from the same string: the server keeps one
  message, settable through `appletalk.afp.message`. An unset message is
  returned as a zero-length string.

### 3.7 FPCreateID ([afp.md](../../../reference/protocols/afp.md) §4.49)

- The server's file IDs *are* its CNIDs, so the value FPCreateID returns is
  the File Number `FPGetFileDirParms` reports. The call therefore does not allocate an
  ID so much as record that a thread exists for one.
- IDs are unique per volume, stable across rename and move, and never reused —
  see §3.10.1.

### 3.8 FPExchangeFiles ([afp.md](../../../reference/protocols/afp.md) §4.52)

- Only names, parent IDs, file IDs and creation dates are exchanged. On a
  path-addressed host filesystem that means the server physically swaps
  the two data files and their AppleDouble sidecars, leaves each name's
  catalog entry — and therefore its ID — in place, restores each name's own
  creation date afterwards, and re-points any open fork at wherever its bytes
  moved. A `FPRead` on a refnum opened before the exchange therefore still
  returns the same bytes.

### 3.9 FPCatSearch ([afp.md](../../../reference/protocols/afp.md) §4.53)

- Searchable criteria are the fields FPGetFileDirParms serves from the catalog
  or the sidecar: Attributes (masked), Parent Directory ID, the three dates
  (as ranges), Finder Info (masked), Long Name (full or partial), and the
  data-fork length / offspring count and resource-fork length (as ranges).
- The cursor is `{valid word, generation, last CNID}`: the walk is in
  ascending CNID order, so resuming means "continue after this ID", and a
  generation change (a removal or a tombstone sweep -- §3.10.1; a compaction
  leaves it alone) invalidates it.
- A search that starts fresh first reconciles the catalog against the host
  tree, so files deleted behind the server's back cannot surface as matches,
  then adopts every visible entry of the share (in FPEnumerate's name order,
  so the CNIDs are the ones a listing would hand out). The walk follows the
  catalog, so without this a folder the client never opened was never
  searched.

### 3.10 Persistence formats

Everything a real AppleShare server keeps in its own catalog, this server
keeps on the host filesystem, inside the share it is publishing. Two kinds of
state, two homes:

- **Per-file truth** — resource fork, Finder Info, the create/modify/backup
  dates, the locked and inhibit bits, and the Finder comment — lives in the
  file's AppleDouble sidecar (§3.10.4). It moves and copies with the file, and it
  interoperates with the shell's `cp`, with macOS and with Netatalk.
- **Volume-scoped truth** with no per-file home lives in a control directory
  the server owns:

```
<share root>/
  .gs-afp/                     control directory, invisible to AFP clients
    catalog.gsc                CNID catalog (§3.10.1)
    desktop.icons              desktop-database icon store (§3.10.2)
    desktop.appl               desktop-database APPL mappings (§3.10.3)
    volume                     volume record: backup and creation dates (§3.10.5)
  <dir>/._<name>               AppleDouble sidecars (§3.10.4)
  <dir>/<name>                 plain data forks, unchanged
```

`.gs-afp` and every `._*` sidecar are filtered out of FPEnumerate and of the
offspring count, and a client pathname that names either is rejected with
`ParamErr` before it can resolve. The host's other dotfiles (`.git`,
`.DS_Store`) are ordinary files to the server: they are listed, counted as
offspring and found by FPCatSearch, and a folder holding one is not empty.

**Names and paths.** A pathname from the client is CNode names separated by
NUL bytes (Inside AppleTalk 13-10). Each name is MacRoman on the wire and
UTF-8 on the host, and a Mac `/` is a host `:` -- the convention the
disk-image side and macOS use. Host names stored decomposed (NFD) are composed
first. A host name that is not UTF-8 is read as raw MacRoman, the form older
versions of this server wrote. A host name MacRoman cannot hold (CJK, emoji)
is not listed at all: under a lossy name it could never be addressed again. A
Mac name is at most 31 characters (HFS's `Str31`; AFP 2.x has no longer
one): a host name whose MacRoman form is longer goes out as its first bytes
and `#` plus its CNID in hex, 31 in all, and that name is mapped back through
the catalog -- unless a file of exactly that name exists. The rule was chosen
by measurement (`appletalk-afp-longname`): sent whole, a 40-character name
listed on System 6, but copying the file to the Mac's disk failed.

**Case.** AFP names are case-insensitive and diacritical-sensitive (Inside
AppleTalk 13-9), compared after Appendix D's Table D-2 maps lowercase to
uppercase: a-z, and 13 MacRoman letters (é is É, but é is not e). The host is
case-sensitive, so an element that names no host entry exactly is the one
entry whose Mac name folds equal. When the host holds names differing in case
alone, each is reached by its exact name and a third spelling finds nothing.
A new name -- FPCreateFile, FPCreateDir, FPRename, FPMoveAndRename,
FPCopyFile -- that folds onto a sibling is `ObjectExists`, as on HFS, unless
the sibling is the object being renamed: changing only the case of a name is a
rename. FPCatSearch compares, and FPEnumerate orders, by the same fold.

**Directory ID 1** is the root's parent. A path from it starts with the
volume's name, compared like any name, and continues from the root (Inside
AppleTalk 13-26). System 7.5's AppleShare 3.5 asks for the root this way just
after mounting; System 6 never does.

Every host path the server touches is built in one place, `afp_host_join`,
from the share root and names that are each a real element -- never empty,
`.` or `..`. A client's name is decoded as exactly one element, so the result
is inside the share. The one exception is a **symlink** in a published folder:
it is followed, whether it points to a file or a directory. That only arises
in headless builds, where a developer publishes a host folder. In the browser
the filesystem is emscripten's sandbox, and the guest reaches nothing outside
it. A developer who links a folder into a share lets the guest read and write
through that link.

All three control-directory logs -- the catalog and the two desktop stores --
share one append-log format (`afp_applog.c`), big-endian throughout:

```
file:    u32 magic | record*
record:  u8 op | u16 len | payload[len] | u32 crc32 (over op, len, payload)
```

- A store changes its in-memory state, then appends a record, flushed before
  the call returns: a crash loses at most the record in flight.
- Load replays the records in order. Every record carries its length, so an
  op the store does not know is skipped whole. The first record that is cut
  short or fails its CRC ends the replay, and the file is cut there, so the
  next append does not land behind the garbage.
- A log that holds more than four records per live entry is compacted --
  rewritten from the live state through a temporary file and a rename --
  checked on every append and at close.
- A missing log, or one with another magic, starts afresh.

#### 3.10.1 catalog.gsc — the CNID catalog

AFP requires catalog node IDs that are unique per volume, stable across
rename, move and server restart, never reused, and defined for files as well
as directories (AFP_21_22 p. 25 Q&A). The catalog is the volume's identity
map; each entry is `(cnid, parent cnid, leaf name, is_dir, has file-ID
thread)`, so a directory rename keeps every descendant's ID for free and a
relative path is a walk of the parent chain.

Magic `'GSC2'`. Ops 1–6 carry `u32 cnid | u32 parent | u8 is_dir | name`, the
name running to the end of the payload; op 7 carries the catalog's state.

| op | Meaning                                                   |
| -: | :-------------------------------------------------------- |
|  1 | ADD — a new entry                                         |
|  2 | RENAME — same parent, new leaf name                       |
|  3 | MOVE — new parent, and possibly a new leaf name           |
|  4 | DELETE — tombstone; the CNID is never handed out again    |
|  5 | SET_ID — an FPCreateID thread now exists                  |
|  6 | CLR_ID — FPDeleteID dropped the thread                    |
|  7 | STATE — `u32 generation \| u32 next_cnid`                  |

- The root is always CNID 2 with parent 1; allocation starts at 17, because
  HFS reserves everything below 16 and clients expect that.
- `next_cnid` is recovered from the ADD records as well as from STATE, which
  is written when the generation changes and first in every compaction.
- **Lazy adoption**: anything the server touches — an FPEnumerate, an
  FPGetFileDirParms, an FPOpenFork — that has no entry gets one. Files that
  appear behind the server's back (the shell's `cp`, the host, a restored
  page) therefore acquire stable IDs on first use, and a file renamed
  *outside* AFP is correctly a new object. FPEnumerate adopts a directory's
  new entries in name order, not the host's readdir order (which differs
  between filesystems), so a share gets the same CNIDs on every host.
- A compaction writes STATE and pure ADDs, and leaves `generation` alone: no
  CNID changes, so a client's FPCatSearch cursor and a live FPEnumerate
  snapshot stay good across it. A deletion and a tombstone sweep bump it.
- An unreadable log is not fatal: the catalog starts empty with the generation
  bumped, and rebuilds by adoption. Aliases break; files do not.

#### 3.10.2 desktop.icons — the icon store

Magic `'GSI2'`; each record's payload is

```
u32 creator | u32 file_type | u8 icon_type | u32 tag | bitmap (to the end)
```

`op` is 1 (put) or 2 (delete). Records are replayed in order, so the last put
for a `(creator, type, icon type)` triple wins. The 1 KB bitmap ceiling is
`kLarge8BitIcon`, the largest icon AFP defines (`Files.p`); the store holds at
most 4096 icons (`AFP_MAX_ICONS`).

#### 3.10.3 desktop.appl — the APPL mappings

Magic `'GSA2'`; each record's payload is

```
u32 creator | u32 cnid | u32 tag
```

Mappings are keyed by the application's **CNID**, not its path, so renaming an
application through AFP does not orphan its mapping. A delete record with a
zero CNID removes every mapping for that creator. `FPGetAPPL` resolves the
CNID through the catalog at call time and reports `ItemNotFound` when the
application has since gone away.

#### 3.10.4 The AppleDouble sidecar entry map

`._<name>` is an AppleDouble v2 header file (`src/peeler/include/appledouble.h`).
Metadata entries are written first and the fork last, so the server can read
any file's metadata without touching a fork that may be megabytes long.

| Entry | ID | Carries                                  | Written by                     | Read by                              |
| :---- | -: | :--------------------------------------- | :----------------------------- | :----------------------------------- |
| Comment | 4 | Finder comment (Str199)                  | FPAddComment                   | FPGetComment                         |
| Dates | 8 | create/modify/backup/access, signed seconds from 2000-01-01 GMT | FPSet\*Parms bits 2–4, FPCreateFile | FPGet\*Parms bits 2/4                |
| Finder Info | 9 | 16 B FInfo + 16 B FXInfo              | FPSet\*Parms bit 5; `cp` copy-out | FPGet\*Parms bit 5; FPEnumerate      |
| Macintosh info | 10 | AFP attribute word (locked / inhibit bits) | FPSet\*Parms bit 0          | attribute bits and the mutation guards |
| Resource fork | 2 | the fork itself                        | fork flush/close; `cp` copy-out | FPOpenFork(resource); image copy-in  |

Notes:

- AFP timestamps and AppleDouble's DATES entry both count signed seconds from
  2000-01-01 ([afp.md](../../../reference/protocols/afp.md) §2.3), so the dates are stored as they arrive; the AFP "never"
  sentinel `0x80000000` is AppleDouble's `INT32_MIN`, the same bits.
- Entry 10's leading two bytes hold the AFP attribute word this server
  persists; its trailing byte keeps the classic "protected" flag so foreign
  readers see something sensible.
- The **modification** date is not stored here: the host file's `st_mtime` is
  authoritative, and `FPSetFileParms` writes a new modification date through to
  the host so the two never disagree.
- A file with no metadata and no resource fork has **no sidecar at all**; one
  is created on the first metadata write and removed again when the last piece
  of metadata goes away, so plain data files stay clean single streams.

#### 3.10.5 volume — the volume record

A twelve-byte file: `'GSV2'` magic, the volume's backup date and its
creation date, both AFP timestamps. The backup date is the one volume
parameter `FPSetVolParms` may set; the creation date is recorded the first
time the server sees the volume and never changes, because a Mac knows a
volume by its name and creation date (aliases, the desktop database), and the
root folder's own change time moves with every file added to it. Neither has
a per-file home.

An older eight-byte `'GSV1'` record holds only the backup date, counted from
1904; it is converted (0 and `$80000000` stay "never") and rewritten as
`'GSV2'` when the volume is next added.

## 4. Object-model surface

Everything the server holds is reachable — and, where it is state rather than
an operation, settable — through the object tree.  `appletalk` is the
network, one per process: created at startup, never torn down or
checkpointed by a machine (`appletalk.h`, "Lifecycle").  Only `enabled`,
`node_id` and `stats` describe the plugged-in machine's link (detached,
zero and zero while none is plugged in); with the session numbering they
are all a checkpoint keeps.  The rest is the network's nodes: the shares,
the server's identity and the printer's configuration outlive machines,
while their sessions -- `afp.sessions`, and ADSP's, PPC's and the Apple-event
layer's -- are the servers' own and never checkpointed.  A change of machine
(`machine.boot`, a checkpoint load) is a restart of every node to the Mac
that is plugged in: the servers have no sessions with it, and the LaserWriter
restarts, so no print job runs on from one machine into the next.

```
appletalk                        the network
  enabled          rw  bool      attach/detach from the SCC link and the
                                 Ethernet port (default true)
  node_id          ro  uint      current LLAP node ID (0 while detached)
  capture(path)                  record the cable's frames (LocalTalk,
                                 EtherTalk) to a pcapng file; no path stops
  capturing        ro  bool      a capture is running
  llap, atp, asp                 the protocol layers' objects, the sources
                                 of their structured-log events
  stats            ro  child     llap_rx/tx, elap_rx/tx (EtherTalk frames,
                                 DDP and AARP), malformed, unhandled,
                                 tx_dropped, ddp_in/out,
                                 atp_requests/retries, nbp_packets
  nbp              ro  collection every advertised entity: object / type /
                                 zone / socket / node; `nbp["name"]` resolves.
                                 Names are UTF-8 here and MacRoman on the
                                 wire (at most 32 MacRoman characters); a
                                 name MacRoman cannot hold is refused by the
                                 setter (atalk_nbp_name_check), and lookups
                                 fold case by Inside AppleTalk Table D-2
  afp                            the file server
    enabled        rw  bool      serve + advertise (default true)
    name           rw  string    NBP object name; the setter re-registers
    message        rw  string    FPGetSrvrMsg text; setting it raises the
                                 "server message available" attention
    versions       ro  list      the AFP versions actually implemented
    volumes                      collection; `volumes["name"]` resolves
      add(name, path) -> object  returns the volume it created
      remove(name)
      [i].name / .path / .vol_id            ro
      [i].open_forks / .sessions_using      ro  live usage
      [i].catalog_generation / .cnid_count  ro  §3.10.1
      [i].remove()
    sessions       ro  collection session_ref, client_node, afp_version,
                                 open_forks, idle_ns, server_socket (the
                                 server the session is with)
    stats          ro  child     commands_served, bytes_read, bytes_written,
                                 errors, open_forks, errors_by_code (a map
                                 keyed by result code), ok_by_command (a map
                                 keyed by command name: its NoErr results)
  remote                         further file servers and their
                                 read-only remote volumes:
                                 afp_remote.md §4
  printer
    enabled        rw  bool
    name           rw  string    NBP entity name; the setter re-registers
    status         ro  string    the status string SendStatus answers with
    interpreter    ro  bool      the PostScript interpreter is linked in
    capture        rw  bool      hand each job's PostScript to the platform
    documents / last_pages / last_outcome           ro  the last jobs
    interpreter_jobs / interpreter_permanent_jobs   ro  the interpreter's
    restart()                    switch the printer off and on
    stats          ro  child     jobs, aborts, bytes, captures, last_capture
```

Two conventions worth stating, because tests depend on them:

- **Constructive methods return the object they made**, so
  `appletalk.afp.volumes.add("Shared", "/opfs/shared").vol_id` is one
  statement rather than an add followed by a search of the collection.
- **Failures carry their reason.** `volumes.add` reports "volume name max 27
  chars", "path '…' is not a directory", "volume table full" and so on as the
  error value itself; nothing is hidden behind "failed (see log)".

The default volume is configuration, not server code: the platform layer
names its directory once, at startup (`system_set_default_share`), and the
network publishes it with the ordinary `volumes.add` then — `/opfs/shared`
under wasm, `--shared-dir` (or `$GS_SHARED_DIR`) on the headless build. Like
every share it stays for every machine that plugs in. No path literal lives
in `src/core`.

The network can carry further file servers beside this one, each its own
Chooser entry with its own volumes, and a volume can be a read-only cache of
a remote tree that commands wait on while it is filled in:
[afp_remote.md](afp_remote.md).

---

## 5. Checkpointing

ASP sessions, open forks, byte-range locks, desktop-database refnums and
FPEnumerate snapshots are client-session state: they belong to the machine's
connection to the network (`cfg->atalk`), and are meaningless once the
transport that owned them is gone. The server's configuration -- its shares,
name, enablement and message, the printer, the Apple event port -- belongs
to the network, which no machine checkpoints.

A machine checkpoint therefore carries the connection's block only: the
link's enabled flag and counters, the session numbering (the next
session reference and wire session id) and the ATP transaction-id cursor,
so a restored connection does not reuse a TID the guest's exactly-once
cache may still hold, and the address of an open LaserWriter connection, so
that the printer can close it ([laserwriter_job.md](laserwriter_job.md) §5). A restored connection has no
sessions, which to the guest is a **server restart**: its next request on
the session it held is answered `SessClosed` -- never dropped, which would
leave it waiting out a timeout -- the AppleShare client sees the connection
closed and drops the volume, and the user or an alias mounts it again. The
restored numbering keeps a new session from being given the old one's id,
so the stale session stays refused rather than aliased. Volume IDs are not
carried: they name a volume only inside the session that opened it, and a
reconnecting client opens the volume again. What must outlive a restart --
the CNIDs aliases store -- lives in each share's catalog on the host (§3.10.1).

A load first validates the checkpoint with the running machine untouched;
a load refused there changes nothing, and the running machine's sessions
carry on. Once it is valid, the running machine is destroyed -- its
connection leaves the cable and its sessions close -- and the saved machine
is built in its place, its connection off the cable until the machine
becomes the active one (`system_install`). A failure after the destroy (the
host out of memory, a file gone between the check and the open) leaves no
machine, and nothing on the cable.

## 6. Testing

- Unit: `tests/unit/suites/afp/` (with an ASan build, `afp_asan`) drives the
  handlers directly; `tests/unit/suites/atalk_link/` covers the link layer
  the server sits on.
- Integration: the `appletalk-afp*` rows mount a share from System 6 and
  System 7 guests and copy, rename and unmount through the Finder
  (`appletalk-afp-checkpoint` across a checkpoint, `appletalk-afp-remote` a
  remote volume); `av-appletalk-afp`, `av-ethertalk-afp`,
  `gossamer-appletalk-afp` and `iifx-appletalk-afp` repeat the mount on
  other machines and links.

## 7. Known debts

### 7.1 Deferred: authentication and access control

**Sessions and login.** Guest-only is not "no session": a command is served
only to a session ASP has opened and that has logged in with FPLogin
("No User Authent"). FPLogin and FPLoginCont need only the open session; the
AFP 2.1 calls also need the login to have negotiated "AFPVersion 2.1".
Anything else is refused -- `SessClosed` for a session that is not open,
`UserNotAuth` before login -- and FPLogout returns the session to "open, not
logged in". A disabled server refuses new sessions (ASP answers ServerBusy).
Handles belong to sessions: a Volume ID is served to the sessions that opened
the volume with FPOpenVol, and a fork refnum or DTRefNum to the session that
opened it. Another session's handle is `ParamErr`, and closing it there leaves
the owner's open. The DTRefNum is the volume's ID.

The server is guest-only by design, and says so consistently: `FPGetSrvrInfo`
advertises the single UAM "No User Authent", `FPLogin` accepts only that UAM,
`FPLoginCont` is unreachable, `FPChangePassword` returns `CallNotSupported`,
`FPGetUserInfo` reports user and group 0, and `FPMapID` / `FPMapName` answer
with a fixed "guest" / "staff" pair. Directory access rights are the constant
`0x87070707` — full Search/Read/Write in all four right bytes, and the caller
as the owner — which is what makes a guest mount writable, and what makes the
Finder keep the icon positions of the files in it. On a read-only volume the
owner bit is clear (`0x07070707`).

The extension points, should that stance ever change:

- **UAM dispatch** belongs in `afp_cmd_login`, which already parses the UAM
  string and would branch to a per-UAM handler; `FPLoginCont` becomes the
  continuation for the multi-step Randnum exchanges, returning `AuthContinue`.
- **A user database** replaces the fixed answers in `afp_cmd_map_id` /
  `afp_cmd_map_name` / `afp_cmd_get_user_info`, and gives each session an
  identity that `afp_ctx_t` would carry alongside its session reference.
- **Per-directory rights** replace `AFP_ACCESS_RIGHTS_ALL` in
  `afp_populate_param_area`, and would want a per-directory record in the
  `.gs-afp` control directory plus enforcement in the mutation paths that
  today only consult the locked/inhibit bits.
- **Volume passwords** would set the `HasPassword` bit in the FPGetSrvrParms
  volume flags and the `HasVolumePassword` bit in the Volume Attributes word,
  both of which are currently always clear.

## 8. See also

- [afp.md](../../../reference/protocols/afp.md) — the protocol.
- [appletalk.md](../../../reference/protocols/appletalk.md) — ASP, ATP and the
  link layers.
- [afp_remote.md](afp_remote.md) — remote volumes.
