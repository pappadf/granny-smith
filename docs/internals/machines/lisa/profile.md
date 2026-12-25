# Lisa parallel hard disk (ProFile / Widget) — implementation notes

Status: **device implemented + verified** (Step 7). The read/write/device-info
handshake is done (`src/machines/lisa/lisa_profile.{c,h}`), wired on VIA2 in
`src/machines/lisa/lisa.c`, and verified end-to-end through Apple's own boot-ROM driver
(see "Implemented & verified" below). COPS input, the Lisa-2 machine-type
detection and the whole LOS 3.1 Office-System install onto the ProFile are
done too (see "Remaining" below — kept as the session log). This doc
captures the protocol (from the rev-H boot ROM and the OS driver
`SOURCE-PROFILEASM`) and the implementation. The hardware reference is the
dedicated device page
[docs/reference/machines/lisa/profile.md](../../../reference/machines/lisa/profile.md)
(§2 for the connector and 6522 wiring, §3 for the handshake and block I/O, §3.3
for the device-info block), with
[docs/reference/machines/lisa/lisa.md](../../../reference/machines/lisa/lisa.md)
§10/§14 for the VIA2 and the parallel-connector context.

## Implemented & verified

- **`lisa_profile.{c,h}`** — behavioural ProFile controller. State machine driven
  only by the real VIA2 pins: CMD/ (PB4) edges sequence the phases; the device
  presents the state byte on the no-handshake port-A register and clocks
  command/status/data bytes on the handshaked register; BSY (PB1 + CA1) follows.
  During a handshake both registers read the state byte and take the reply,
  since both drive the same port-A pins: the boot ROM and the OS use the
  no-handshake register, but MacWorks XL's boot block uses the handshaked one
  (issue #210: before this, it read $FF and stopped with boot error 23).
  Commands: read (0), write (1/2). On-wire block = **532 bytes (20-byte tag + 512
  data)**; a read streams 4 status bytes + the block, a write streams the block
  then (after a handshake) 4 status bytes. Block **$FFFFFF** returns the
  controller's synthesized **device-info block** (name "PROFILE", drive type 0,
  9728 blocks = 5 MB, 532 bytes/block) — the OS reads drive type at offset 14 and
  the 24-bit block count at offsets 18..20 (`PROF_INIT`). Backed by the shared
  **base+delta image subsystem** opened with a **532-byte block** (the whole
  on-wire block — data + inline tag — is one opaque storage block): the source
  file is an immutable read-only base, all writes land in a per-instance delta,
  and each block read/written is one aligned `disk_read_units`/`disk_write_units`
  call. The base is never mutated, so booting a ProFile no longer dirties the
  user's image (the boot-time `mountinfo`/MDDF write goes to the delta) — every
  cold boot starts from the pristine base, fixing the spurious "startup disk was
  in use" scavenge prompt. A blank attach (no path) is an all-zero ephemeral
  image (`image_create_blank_kind`); `machine.disk.image.export` consolidates base+delta into a new
  single-file image via `image_export_to`. See `docs/internals/core/storage/image.md`.
- **`via.c` strobed port** — `via_strobed_port()` is port A as a strobed
  parallel port (`via_strobed_port_t`): a read/write interface on the ORA/IRA
  (handshaked, CA2/PSTRB-strobed) and ORA-no-handshake registers, the one
  infrastructure gap. Unconnected on every other VIA, so no other machine changes.
- **`lisa.c` wiring** — VIA2 port-B output → CMD//DRW (computed from the true line
  levels, so an undriven open-collector CMD/ reads high, not a spurious assert);
  the strobed port → the device; BSY → PB1 + CA1; OCD/ (PB0) driven low when a disk is
  attached; VIA1 PB7 (CRES/) falling edge → controller reset. A `machine.disk`
  node (class `lisa_profile`, labelled "ProFile": `disk.insert [path] [writable]` /
  `disk.eject` / `disk.present` and the `disk.image` node (`image_class.c`, whose `export`
  saves the disk), plus the `pram_init`/`pram_save`/`pram_load`
  PRAM snapshot methods)
  inserts an image (a blank 5 MB disk if no path).  The image is the
  `disk.image` object's like every bay's: the description's entry
  `machine.disk.image` names it (a blank disk included), a restore builds
  it from that entry, and its storage is that object's block; `disk.eject`
  releases it (`ejected_release`), and the object and its entry go.
- **VIA cycles are E-synchronized** (`lisa_board_desc_t.via_esync`, Lisa 2/5
  board only).  Every CPU access to either VIA charges
  `memory_io_esync_penalty()` against the 68000's E (CPU/10,
  `scheduler_set_esync_divider`), as the Macintosh boards do for theirs.  The
  OS driver depends on it: its interrupt entry kills Timer 2 by loading 0 and
  then clearing IFR bit 5 "after it expires" (reference page §5, quirk 13).
  With untimed accesses the clearing write landed one E after the load,
  before the one-shot's 1.5-E expiry, so the flag stood: the driver's 0.1 s
  poll kept re-arming after every request, and when its 100-tick timeout ran
  out (12.8 s after the last disk request) the level-1 handler re-entered the
  driver ~33,000 times until the word counter wrapped -- a 3-4 s freeze of
  the screen and pointer.  `suite-lisa`'s `lisa-los31-idle` row guards it.
- **Verification.** `tests/unit/suites/lisa_profile` drives the device API
  directly (detection, device-info read, write→read round-trip, decline/abort).
  `tests/integration/lisa-profile` boots the rev-H ROM, attaches a blank ProFile,
  and calls Apple's own **`PROREAD`** ($FE1F70) to read block $FFFFFF over the real
  VIA handshake — `PROREAD` returns D0=0 and the buffer holds "PROFILE"/9728/532.
  This exercises the ROM driver → VIA hooks → device → BSY/OCD path with no
  synthetic shortcuts. xl-boot (MacWorks→Finder) still passes — no regression.

## Remaining (for the OS install test)

- **COPS mouse + keyboard injection** — *done* (machine input hook → COPS;
  `keyboard.press` / `mouse.move` / `mouse.click`). Bytes flow end-to-end.
- **Machine-type detection** — *done* (the big one). LisaOS would not boot because
  the disk-controller ROM id (`$FCC031`) was zero → read as a Lisa 1 → the OS
  installed the **Twiggy** floppy driver on our **Sony** drive and startup
  stranded (the "scheduler hang"). `machine_lisa` now sets `$FCC031 = $A0`
  (`iob_sony`, Lisa 2/5) so the OS uses the Sony driver. See [reference lisa.md](../../../reference/machines/lisa/lisa.md) §16.2.
- **Three boot fixes landed (sessions 8–9) — boot now runs the full OS.** The old
  "scheduler hang" was **not** the machine type alone; it was masked by two CPU/IO
  bugs. (1) **FDC completion is now interrupt-driven (IPL 1) + deferred** — the OS
  Sony driver blocks on the completion interrupt, which our FDC previously only
  exposed as the pollable PB4 level *and* raised synchronously (racing the block).
  (2) **`STOP` now halts the CPU** — the OS scheduler's idle `Pause` (`STOP #$2000`)
  was a no-op that spun forever. (3) **The vertical-retrace status bit is now
  cycle-accurate + active-low** (VTIRDIS-cleared) — VIDTST passes and the OS clock
  runs real-time. With these, LOS 3.1 **loads the entire OS, passes the ROM video
  self-test, runs the OS scheduler healthily, and reads to the volume catalog
  (lba 28).** See [reference lisa.md](../../../reference/machines/lisa/lisa.md) §7.1/§7.4/§13 and `docs/internals/machines/lisa/fdc.md`.
- **FS-mount FIXED + boot now mounts the volume (sessions 11–12).** The FS-reader
  was never woken because `$00C05F` (DISKSTAT) must encode *which drive* completed:
  `INT_STAT |= (drive_id & $88)>>1` + summary bit 7, so the lower Sony drive yields
  `$C05F = $C0` (bit 6 = `bot_done`), which the OS `DISK_INT` reads to wake the
  reader. (The earlier note that "`$C0` resets our early boot / ruled out" was
  **WRONG** — `$C0` is the fix; the legacy `$0C` left `bot_done` clear → no wake.
  See `docs/internals/machines/lisa/fdc.md`.) Three further fixes then took the boot through mounting:
  **RAM is based high at `[$80000,$200000)`** (not at 0 — kernel stack was landing
  on a non-existent page; [reference lisa.md](../../../reference/machines/lisa/lisa.md) §3.1`, now the `model=lisa` default); the **68000
  bus-error exception frame** (must be the 14-byte group-0 frame, not the 68030
  92-byte Format-$B — the wrong frame mis-classified a user demand-segment fault as
  `e_hardsyscode` and stormed; [reference lisa.md](../../../reference/machines/lisa/lisa.md) §6.1`); and the **VBL interrupt must be
  edge-latched** (not a 458-cycle pulse — else it's lost while the kernel is masked;
  [reference lisa.md](../../../reference/machines/lisa/lisa.md) §8`). With these the boot reads/loads the whole OS, **mounts the
  boot volume** (writes back the MDDF/catalog), and launches the install shell.
- **BOOTS TO THE INSTALL MENU (sessions 13–14).** `SYSTEM.SHELL` (the
  Install/Repair/Restore **menu**) now demand-loads its code and runs to the menu —
  the documented Office-System Install screen. This took **six MC68000 fixes** in the
  demand-segment / segment-MMU path: the saved `instruction_pc`, the group-0 frame's
  instruction-register + per-opcode PC advance, the `write_sr` context switch, the
  24-bit PC mask (sessions 13, C1–C4); plus (session 14) **delivering DATA bus
  errors** (not just fetch faults — a dropped data fault left the bus-error-pending
  flag stuck and corrupted the supervisor stack) and **saving the RTS instruction's
  PC** on an RTS-into-absent-segment fault (the OS recovers RTS by re-executing it).
  See [reference lisa.md](../../../reference/machines/lisa/lisa.md) §2 / §4.5 / §4.8 for the contract. Covered by the
  `tests/integration/lisa-los-profile` integration test (boots LOS 3.1 and
  pixel-matches
  the menu on the way to the full install).
- **MOUSE-DRIVEN BUTTON CLICKS WORK (session 15).** `mouse.move x y "global"` now
  warps the cursor to an exact screen pixel and `mouse.click` activates the button
  under it: clicking **Install** drives the installer to its disk-selection step
  (covered by the `tests/integration/lisa-los-profile` install test). The fix was the
  cursor-globals address + the OS's mouse scaling: the live on-screen cursor is at
  OS globals **`$CC00F0` = X, `$CC00F2` = Y** (supervisor context, re-asserted every
  VBL — *not* the `$486`/`$488` globals some references cite, which are a stale copy
  in our model and never move), and the OS scales COPS mouse deltas to pixels by a fixed **X ×3/2**
  (the 720×364 pixel aspect), **Y ×1**. The COPS "warp" is a closed loop: each mouse
  report it reads `$CC00F0/$CC00F2` and injects a scale-corrected delta (`dx = errX×2/3`,
  `dy = errY`) toward the target, converging to the exact pixel in a few reports. See
  [reference lisa.md](../../../reference/machines/lisa/lisa.md) §11.4 and `src/machines/lisa/cops.c` (`cops_set_warp` /
  `cops_mouse_tick`). NB: the OS does **not** draw the cursor sprite on the idle menu,
  so a menu screenshot looks cursor-less; the click still hit-tests against the tracked
  position, and the cursor becomes visible once a dialog appears.
  Under MacWorks the loop reads the Macintosh cursor instead, the low-memory
  global `Mouse` (`$830`, v then h, context 0), since the LOS globals mean
  nothing there (`lisa_mmu_get_cursor`, which asks `lisa_mmu_runs_macworks`);
  the same corrective deltas converge on it.
- **INSTALLER NOW DETECTS THE ProFile (session 16) — root-caused from the LisaOS
  source + floppy-I/O analysis.** Clicking Install with a ProFile attached now
  reaches *"Do you want to use the disk attached to the parallel connector?"*
  (Cancel / OK / More) instead of *"no usable
  disks"*. Covered by `tests/integration/lisa-los-profile`. **Root cause = the VIA2
  I/O decode was too narrow.** The chain: the installer (`APIN-OFFICE.SetDevices`)
  *does* build the slot-11 ProFile entry, `CDMake`s it, and `MountDisk`→`Mount`
  **loads `SYSTEM.CD_PROFILE` and runs its `PROF_INIT`** — but `PROF_INIT`'s first
  hardware writes never reached the VIA2. PROF_INIT addresses VIA2 off base **`$D801`**
  (`MOVE.B #$3B,IER(A3)` → `$D871`), but the parallel VIA2 was mapped only at
  `$D901` (size `0x80`), so every `$D8xx` register write fell below the window and
  was silently dropped (the boot ROM `VIA2BASE=$00FCD901` and the OS clock use the
  `$D9xx` alias, so they worked — masking the bug). On real hardware the VIA2
  chip-select ignores address bit 8, so `$D800-$D9FF` all decode to VIA2
  (register `= (addr>>3)&15`). **Fix:** `lisa.c` maps VIA2 over the full
  `$D800-$D9FF` window for `model=lisa` (macxl keeps the narrow `$D901` — MacWorks XL
  uses its own Mac-side driver and depends on `$D8xx` staying unmapped). The `&15`
  decode makes the two halves aliases, so existing `$D9xx` accesses are unchanged;
  see [reference lisa.md](../../../reference/machines/lisa/lisa.md) §10.2. (How it was found: the install-scan floppy I/O showed an
  11-block re-read of `SYSTEM.CD_PROFILE` (blocks 218-228; PROF_INIT's `0011 00A0` is
  at block 224) — proving the OS loaded the driver, so the failure had to be in the
  driver's hardware init silently missing the VIA2.)
- **The full install is done.** `tests/integration/lisa-los-profile` drives the
  whole Office-System install: click **OK** to select the ProFile, run the
  initialize/format step, copy the OS (install disks 2–5 via the disk-swap path),
  write the OS to the ProFile, and reboot from it — the write path is now
  OS-exercised end to end, and `tests/integration/suite-lisa`'s `lisa-los31-profile`
  row cold-boots LOS 3.1 from the installed ProFile.

## Media reality (important)

- **Lisa Office System (1984)** — `Lisa Office System (1984)(Apple)(Disk {1..5} of 5).image`
  is **DiskCopy-4.2 with tags** (419284 B = 84 header + 409600 data + 9600 tags;
  block-0 tag FILEID `$AAAA`) and **boots** on `model=lisa` + rev-H ROM (disk 1: 323
  reads to track 58, runs loaded OS code at `$2Exxxx`). **This is the install OS to
  target** — the real Office System.
- **Pascal Workshop 3.0** (`688-00xx*.dc42`, tagged DC42) also boots — a fallback install OS.
- Tagless trap: some distributed "Lisa Off Sys 30-31" images are **raw
  409600 = 800×512, no tag section** → they hit the boot-failure recovery menu. The Lisa OS *requires* tags
  (real FS data, not synthesisable). Always use a 419284-byte DC42 image, not a
  409600-byte raw one.
- The rev-H ROM is two byte-wide parts, 341-0175-H (even bytes) and
  341-0176-H (odd bytes); interleaved, they give version `$0248` at offset `$3FFC`.

## Image files

`machine.disk.insert` takes a ProFile image in either shape, and the image
layer decides which by content, never by name:

- **Raw** — 532-byte blocks, 20-byte tag first, in drive order. This is the
  model's own storage format (`image_open_kind` as `IMAGE_KIND_PROFILE`, 532-byte blocks).
- **LisaEm ProFile image** — the format LisaEm writes: a DiskCopy 4.2 <!-- lint-allow: LisaEm -->
  file with 20 tag bytes per block, data and tags in separate regions,
  blocks in the Lisa OS's logical order
  ([diskcopy42.md](../../../reference/formats/diskcopy42.md), "ProFile
  Hard-Disk Images"). It is read for compatibility only, so that the many
  existing images made with LisaEm attach as they are; nothing in the model <!-- lint-allow: LisaEm -->
  follows LisaEm's emulation. The format registry's `lisaem` wrapper <!-- lint-allow: LisaEm -->
  (`src/core/storage/format_registry.c`) serves it as the raw shape: drive
  block `k` is logical block `16(k/16) + (13k mod 16)`
  (`lisaem_logical_block()`), the inverse of the OS driver's 5:1 <!-- lint-allow: LisaEm -->
  interleave. It is a read-only view; writes go to the image's delta, as
  for any attached image.

Detection is a valid DiskCopy 4.2 header with `tagSize` exactly 20 bytes
per block and a whole number of 16-block groups. Floppy images (12-byte
tags or none) and every near miss stay plain `dc42`; the header's name and
format byte are not consulted. Over a corpus of 1,700 local disk images (58
DiskCopy 4.2 files), exactly the five LisaEm ProFile images matched. A <!-- lint-allow: LisaEm -->
ProFile image whose block count is not a multiple of 16 is not recognised.
`tests/integration/suite-lisa` row `lisa-los31-lisaem` boots Office System 3.1 <!-- lint-allow: LisaEm -->
from such an image; `tests/unit/suites/source` covers the mapping and the
detection edges.

## Detection is trivial — it's the OCD line

`CHKPROFILE` → `PROINIT` → the entire "attached?" test is one bit:
`BTST #OCD,IRB2(A0)` (VIA2 **PB0**). OCD=0 ⇒ connected ⇒ attached. Driving
`via_input(via2, 1, /*PB0*/0, false)` (and BSY idle, below) makes the ROM list the
ProFile as a boot device and try to boot block 0 from it. So *detection* is a
two-line stub; the real work is the read/write **handshake + block I/O**.

## Deferred read completion

After a read command's handshake (the host's `$55` reply to the
read-accepted state `$02`) the controller does not raise BSY at once: it
holds BSY low while it "fetches" the block and raises it on a scheduler event
`PRO_READ_CYCLES` (24 000 CPU cycles, a few ms) later (`lisa_profile_portb`).
A host that polls the BSY level — the boot ROM — just waits a little longer.
A host that waits for the CA1 edge and clears CA1 right after the handshake —
the SCO Xenix on-disk loader — then sees a fresh data-ready transition; with
BSY raised synchronously the edge fires during the handshake, is cleared,
and the loader spins forever.  Every other handshake (the state-`$01` ready,
write command and write done) raises BSY synchronously, which the unit
suite, run without a scheduler, relies on.

## VIA2 pin map ([reference lisa.md](../../../reference/machines/lisa/lisa.md) §14)

| Line | Signal | Dir | Polarity / notes |
| --- | --- | --- | --- |
| VIA2 PA0–7 | data | bidir | byte; `IRA2` read / `ORA2` write |
| VIA2 CA2 | PSTRB/ | out | **pulse mode** (PROINIT sets PCR2 CA2 pulse/+edge); pulses once per port-A access — this is the per-byte strobe |
| VIA2 PB1 / CA1 | BSY | in | **active-low**: 0 = busy, 1 = not-busy |
| VIA2 PB0 | OCD | in | 1 = disconnected, **0 = connected** |
| VIA2 PB3 | DRW | out | 1 = read, 0 = write |
| VIA2 PB4 | CMD/ | out | **0 = command asserted**, 1 = deasserted |
| VIA2 CB2 | PARITY/ | in | latched |
| VIA1 PB7 | CRES/ | out | controller reset (active low) |
| VIA1 PB5 | PRES/ | out | parity reset (`DIAGPAR` is VIA2 PB5) |

## Protocol (from the rev-H boot ROM)

**Handshake / command-completion (`FINDD2`)** — assumes A0 = VIA2:
1. `ANDI #$EF,ORB2` → CMD/ = 0 (assert); `DDRA2 = 0` (port A input).
2. `WFBSY`: wait BSY → 0 (busy). **Device drives BSY low to acknowledge CMD/.**
3. `GETRSP`: read `PORTA2` (no handshake) → compare to **D2 = expected state byte**.
   The device presents this on port-A input. (For the read path the expected
   sync byte is `$01` — see `STAT01` in `STRTRD`.)
4. Reply: `SENDRSP` — `DDRA2=$FF`, `MOVE.B D3,PORTA2` (`$55` = OK, `$00` = error),
   `ORI #$10,ORB2` (toggle CMD/).
5. `WFNBSY`: wait BSY → 1 (not busy). **Device raises BSY when done.**

**Read (`STRTRD`/`READIT`)**:
- Build `CMDBUFR` = 6 bytes: `cmd`($00 read), `block`(24-bit BE), `retry`, `threshold`.
- `STAT01`: sync (`FINDD2` with expected `$01`) and send the 6-byte command (each
  byte via `SENDRSP`-style port-A write while CMD/ asserted).
- Status phase, then `READIT`: `MOVE.B IRA2(A0),(A1)+` per byte (×N). Each `IRA2`
  read pulses CA2/PSTRB — the device must present the **next byte** on each read.

**Write** is the mirror (host drives port A out per byte). **Reset**: pulse VIA1
PB7 (CRES/) low (`DOCRES`). **Block size**: 512 data + tag (532–536 on the wire);
back the image with 512+tag per block (BLU-style) since the Lisa FS is tag-bearing.

## The one infrastructure gap (since resolved: `via_strobed_port`)

`via.c`'s `ORA_IRA` (reg 1) read has **no device callback** — so the ProFile can't
advance to the next byte on each data-read. Add a read hook (now the
VIA's strobed port, `via_strobed_port`, whose read the `ORA_IRA` case calls) so the
device supplies bytes during the read data-phase. The command/response phases
work through the port-B output and the port-A writes.

## Implementation steps (all landed)

1. `via.c`: add a port-A-read (IRA) hook; wire it on the Lisa VIA2.
2. `lisa_profile.{c,h}`: behavioural device — state machine (IDLE → CMD → status →
   data-read / data-write), backed by an `image_t` (5 MB ProFile = 9728 × (512+tag)).
   Drive BSY (PB1/CA1) and port-A input; consume the 6-byte command; service block
   read/write. Detection = OCD already-connected.
3. `lisa.c`: wire VIA2 PB0/PB1/CA1/CA2 + the read hook to the device; add it to the
   `floppy`-style object surface or a `hd` object so a test/UI can attach an image.
   Create a blank 5 MB ProFile image (now `files.create(path, "profile", 4980736)`).
4. Bring-up milestones: (a) ROM lists the ProFile in "STARTUP FROM…"; (b) ROM reads
   block 0; (c) Workshop boots from floppy and *sees* the ProFile.
5. **COPS keyboard injection** (separate, also needed): the Workshop install is
   keyboard-driven; today the COPS only does autonomous polling. Add host→COPS key
   events (present scancodes on VIA1 port A + pulse CA1, like the mouse path).
6. The install test (this landed as `tests/integration/lisa-los-profile`): boot the install floppy,
   attach a blank 5 MB ProFile, drive the install (keyboard + disk swaps), then
   verify the HD is bootable / `screen.match` the installed desktop.

## References

- Protocol routines in the rev-H boot ROM:
  `PROINIT`, `FINDD2`, `WFBSY`/`WFNBSY`, `SENDRSP`, `READIT`, `STRTRD`/`STAT01`, `DOCRES`.
- docs/reference/machines/lisa/profile.md (the ProFile/Widget device page: §2 wiring, §3 protocol, §4 programming).
- [reference lisa.md](../../../reference/machines/lisa/lisa.md) §14 (parallel HD), §10 (VIA2).
