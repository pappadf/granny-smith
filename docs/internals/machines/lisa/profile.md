# The Lisa ProFile hard disk

`src/machines/lisa/lisa_profile.c` and `lisa_profile.h` model the ProFile
(and Widget) parallel hard disk on the Lisa's VIA2, wired in
`src/machines/lisa/lisa.c`; VIA2's port A acts as a strobed parallel port
through `via_strobed_port` (`src/core/peripherals/via.c`). Hardware
reference: [profile.md](../../../reference/machines/lisa/profile.md) (§2 the
connector and 6522 wiring, §3 the handshake and block I/O, §3.3 the
device-info block) and [lisa.md](../../../reference/machines/lisa/lisa.md)
§9 and §13. The protocol below is verified against the rev-H boot ROM's
driver (`PROINIT`, `FINDD2`, `WFBSY`/`WFNBSY`, `SENDRSP`, `STRTRD`/`STAT01`,
`READIT`, `DOCRES`) and the Lisa OS's ProFile driver.

## 1. Responsibilities & design

A behavioural controller driven only by the real VIA2 pins. CMD/ (PB4)
edges sequence the phases; the device presents the state byte on port A's
no-handshake register and clocks command, status and data bytes on the
handshaked one; BSY (PB1 and CA1) follows. During a handshake both port-A
registers read the state byte and take the reply, since both drive the same
pins: the boot ROM and the OS use the no-handshake register, MacWorks XL's
boot block the handshaked one.

The on-wire block is 532 bytes, a 20-byte tag and 512 data bytes, and the
image stores it as one opaque 532-byte block.

## 2. Key types & files

| Name | What it is |
|---|---|
| `lisa_profile.c` / `lisa_profile.h` | the controller's state machine and its image |
| `lisa_profile_portb` | VIA2 port-B output: CMD/ and DRW from the true line levels |
| `PRO_READ_CYCLES` | the read-completion delay (§3.3) |
| `via_strobed_port`, `via_strobed_port_t` (`via.c`) | port A as a strobed parallel port; unconnected on every other VIA |
| `lisa_board_desc_t.via_esync` (`lisa.c`) | E-synchronised VIA cycles (§3.4) |
| `IMAGE_KIND_PROFILE` | the raw image kind, 532-byte blocks |
| `lisaem_format`, `lisaem_logical_block` (`src/core/storage/image_dc42.c`) | the compatibility image shape (§3.5) | <!-- lint-allow: LisaEm -->

## 3. Behaviour/algorithms

### 3.1 Wiring

VIA2 port-B output drives CMD/ and DRW, computed from the true line levels,
so an undriven open-collector CMD/ reads high. The strobed port reaches the
device; BSY goes to PB1 and CA1; OCD/ (PB0) is driven low while a disk is
attached, which is the whole of the ROM's "attached?" test
(`BTST #OCD,IRB2(A0)`). A falling edge on VIA1 PB7 (CRES/) resets the
controller.

### 3.2 Commands

Read (0) and write (1/2). A read streams four status bytes and the block; a
write streams the block and then, after a handshake, four status bytes.
Block `$FFFFFF` returns the device-info block: name "PROFILE", drive type 0,
9728 blocks (5 MB), 532 bytes per block. The OS reads the drive type at
offset 14 and the 24-bit block count at offsets 18–20 (`PROF_INIT`).

### 3.3 Deferred read completion

After a read command's handshake (the host's `$55` reply to the
read-accepted state `$02`) the controller holds BSY low while it fetches the
block and raises it on a scheduler event `PRO_READ_CYCLES` (24 000 CPU
cycles) later. A host that polls the BSY level — the boot ROM — waits a
little longer. A host that clears CA1 right after the handshake and waits
for the edge — the SCO Xenix on-disk loader — needs that later transition:
an edge raised during the handshake is cleared with it and never seen. The
other handshakes (the state-`$01` ready, the write command, the write done)
raise BSY at once, which the unit suite, run without a scheduler, relies on.

### 3.4 E-synchronised VIA cycles

On the Lisa 2/5 board every CPU access to either VIA charges
`memory_io_esync_penalty()` against the 68000's E clock (CPU/10,
`scheduler_set_esync_divider`), as the Macintosh boards do. The OS driver
depends on it: its interrupt entry stops Timer 2 by loading 0 and then
clears IFR bit 5 after the one-shot's 1.5-E expiry ([reference
profile.md](../../../reference/machines/lisa/profile.md) §5); with untimed
accesses the flag would stand, and the driver's level-1 handler would
re-enter tens of thousands of times when its 100-tick timeout ran out.

### 3.5 Image files

`machine.disk.insert` takes a ProFile image in either shape; the image layer
decides by content, never by name:

- **Raw** — 532-byte blocks, tag first, in drive order: the model's own
  format (`IMAGE_KIND_PROFILE`).
- **LisaEm ProFile image** — a DiskCopy 4.2 file with 20 tag bytes per <!-- lint-allow: LisaEm -->
  block, data and tags in separate regions, blocks in the Lisa OS's
  logical order ([diskcopy42.md](../../../reference/formats/diskcopy42.md),
  "ProFile Hard-Disk Images"). It is read only for compatibility, so that
  existing images attach as they are. The format registry's `lisaem` <!-- lint-allow: LisaEm -->
  wrapper serves it as the raw shape: drive block *k* is logical block
  16(*k*/16) + (13*k* mod 16) (`lisaem_logical_block`), the inverse of the <!-- lint-allow: LisaEm -->
  OS driver's 5:1 interleave. It is a read-only view; writes go to the
  image's delta. Detection is a valid DiskCopy 4.2 header with `tagSize`
  exactly 20 bytes per block and a whole number of 16-block groups.

Every attached image is a read-only base with a per-instance delta: the
boot-time MDDF write goes to the delta, so each cold boot starts from the
same base. A blank attach (no path) is an all-zero 5 MB image
(`image_create_blank_kind`).

### 3.6 Steering the cursor

`gs.lisa.mouse_to(x, y)` (`src/core/lua/gs_lua_lib.lua`) places the cursor on
a screen pixel for the install rows. The COPS takes only relative motion,
so it is a closed loop: under the Lisa OS it reads the live cursor at
`$CC00F0` (X) and `$CC00F2` (Y) in the supervisor context, moves by the
error scaled for the OS's X ×3/2, Y ×1 mouse scaling, and reads
again. That scaling holds for a report of more than the OS's threshold (8
counts, |dx| + |dy|); a smaller one moves X ×1, Y ×5/8, rounded (Lisa OS
source, LIBHW `MOUSE.TEXT`, `MouseMovement`), so within 3 pixels the loop
sends lone counts, each worth one pixel, and ends on the target exactly;
under MacWorks it reads the Macintosh global `Mouse` (`$830`, context
0); under Xenix it refuses. The Lisa OS does not draw the cursor on its idle
menu, so a menu screenshot shows none.

## 4. Object-model / shell surface

`machine.disk` (class `lisa_profile`, labelled "ProFile"):
`insert [path] [writable]`, `eject`, `present`, the `image` child (whose
`export` consolidates base and delta into a new file), and the parameter
memory methods `pram_init`, `pram_save`, `pram_load`
([fdc.md](fdc.md) §3.9). `files.create(path, "profile", 4980736)` makes a
blank 5 MB image file.

## 5. Checkpointing

The controller's block holds its state machine. The disk is the
`machine.disk.image` object's, as every bay's: the description's entry
names it, a restore builds it from that entry, and its storage is that
object's block. `disk.eject` releases it (`ejected_release`).

## 6. Testing

- Unit `lisa_profile`: detection, the device-info read, a write→read round
  trip, decline and abort. Unit `source`: the LisaEm mapping and the <!-- lint-allow: LisaEm -->
  detection edges.
- `lisa-profile`: the rev-H ROM's own `PROREAD` ($FE1F70) reads block
  `$FFFFFF` over the real VIA handshake.
- `lisa-los-profile`: the whole Lisa Office System install onto a blank
  ProFile, driven by the mouse (`gs.lisa.mouse_to`), and the installer's
  own **Start Up** from it.
- `suite-lisa`: `lisa-los31-profile` (LOS 3.1 cold-booted from the
  installed ProFile), `lisa-los31-lisaem` (from a LisaEm image), <!-- lint-allow: LisaEm -->
  `lisa-los31-idle` (the E-synchronised VIA timing).

## 7. Known debts

- Only the 5 MB ProFile geometry is offered.

## 8. See also

- [lisa.md](lisa.md), [fdc.md](fdc.md), [cops.md](cops.md)
- [reference/formats/diskcopy42.md](../../../reference/formats/diskcopy42.md)
