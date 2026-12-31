# SCSI CD-ROM Device Emulation

This document specifies the SCSI CD-ROM device emulation for the Granny Smith emulator. It covers the device identity, SCSI command set, mode pages, sense data, block addressing, Apple-specific protocol quirks, and A/UX compatibility requirements. It is the reference for the CD-ROM device in `src/core/peripherals/scsi_cdrom.c`.

For the NCR 5380 host controller, bus phases, register model, and hard disk command handling, see `docs/internals/core/peripherals/scsi.md`.

---

## 1. Responsibilities & design

A CD-ROM is one more device kind on the shared SCSI bus: the bus runs the
phases and dispatches commands, and `scsi_cdrom.c` answers the commands a
CD-ROM drive answers differently from a hard disk — identity, mode pages,
the TOC and sub-channel, sense, the block-size switch. The medium is an
image of kind `IMAGE_KIND_CD`, always read-only. The model answers as the
drive models Apple shipped do (§3.1.1), with the vendor quirks Apple's
drivers rely on (§3.5), so the stock CD-ROM drivers and A/UX run
unmodified.

## 2. Key types & files

| File | Contents |
|------|----------|
| `src/core/peripherals/scsi.h` | Public SCSI API |
| `src/core/peripherals/scsi_internal.h` | Shared types, constants, struct definitions |
| `src/core/peripherals/scsi.c` | NCR 5380 controller |
| `src/core/peripherals/scsi_bus.c` | The shared bus: phase machine, target/device models, command dispatch, HD handling |
| `src/core/peripherals/scsi_cdrom.c` | CD-ROM device: INQUIRY, MODE pages, READ TOC, sense, Apple quirks |
| `src/core/storage/media.c` | Typed attach helper (`system_attach_scsi_cdrom`) behind `machine.scsi.bus.attach_cdrom`; the bay insert (`system_bay_insert`) behind `machine.attach_cdrom` |
| `src/core/storage/image_kind.h` | Medium kinds, including `IMAGE_KIND_CD` (always read-only) |

## 3. Behaviour

### 3.1 Device Identity

#### 3.1.1 Drive models

A machine presents the CD-ROM drive it shipped with. Apple's drives ran Apple
firmware on Sony and Matsushita mechanisms and report an Apple product name, not
the OEM's (a Sony CDU-75S answers `CD-ROM CDU-8005`, a Matsushita CR-504
`CD-ROM CR-8005A`). Each drive is a descriptor in `scsi_cdrom.c`
(`scsi_cd_drive_t`): its configuration id, INQUIRY strings, block size, and a
pointer to its **firmware family** (`scsi_cd_family_t`). The strings and the
INQUIRY header bytes are read from each drive's Apple firmware ROM.

| Id | Apple drive | Mechanism | INQUIRY vendor / product / revision | Family | Default on |
|----|-------------|-----------|-------------------------------------|--------|------------|
| `applecd` | AppleCD SC Plus | Sony CDU-541 | `SONY` / `CD-ROM CDU-8002` / `1.8g` | SONY SCSI-1 | Plus, SE/30, II family, IIci, IIsi, IIfx, LC family, Quadra 700/900/950, beige G3 (external) |
| `applecd300i` | AppleCD 300i | Sony CDU-561 | `SONY` / `CD-ROM CDU-8003A` / `1.9a` | SONY SCSI-2 caddy | Quadra 660AV, 840AV; Centris/Quadra 610, 650, Quadra 800; LC 475, 575, Quadra 605 |
| `applecd300iplus` | AppleCD 300i Plus | Matsushita CR-503-K | `MATSHITA` / `CD-ROM CR-8004A` / `2.0a` | SCSI-2 tray | Power Macintosh 6100, 7100, 8100 |
| `applecd600i` | AppleCD 600i | Matsushita CR-504-K | `MATSHITA` / `CD-ROM CR-8005A` / `4.0i` | SCSI-2 tray | Power Macintosh 7200, 7500, 8500, 9500; Network Server 500, 700 |
| `applecd600i-sony` | AppleCD 600i | Sony CDU-75S-25 | `SONY` / `CD-ROM CDU-8005` / `1.0j` | SCSI-2 tray | — |
| `applecd1200i` | AppleCD 1200i | Matsushita CR-506-C | `MATSHITA` / `CD-ROM CR-8008` / `8.0h` | SCSI-2 tray | — |
| `applecd1600i` | AppleCD 1600i ("12X") | Matsushita CR-507-C | `MATSHITA` / `CD-ROM CR-8012` / `1.0g` | SCSI-2 tray | Power Macintosh 7300, 7600, 8600, 9600 |
| `applecd24x` | AppleCD 24X | Matsushita CR-508-C | `MATSHITA` / `CD-ROM CR-8024` / `2.0e` | SCSI-2 tray | — |

The 24X's Apple firmware has not been read; its identity comes from an owner's
System Profiler report and its family is assumed. The beige G3's internal drive
is ATAPI and is not one of these.

**Families.** Every drive runs the same command handlers. A family supplies only
the answers that differ between firmware generations:

| Field | SONY SCSI-1 | SONY SCSI-2 caddy | SCSI-2 tray |
|-------|-------------|-------------------|-------------|
| INQUIRY bytes 2, 3 (ANSI version, response format) | `01 01` | `02 01` | `02 02` |
| INQUIRY byte 7 | `00` | `18` (Sync, Linked) | `18` |
| Empty bay: NOT READY ASC/ASCQ | `B0/00` | `B0/00` (unverified) | `3A/00` (unverified) |
| Eject refused by PREVENT: ILLEGAL REQUEST ASC/ASCQ | `80/00` | `80/00` | `53/02` |

The SCSI-2 tray codes are X3.131-1994's (table 74 for an empty drive, table 71
for MEDIUM REMOVAL PREVENTED). No manual for those mechanisms is known and no
sense capture of an empty one has been published, so the empty-bay codes of the
two SCSI-2 families are marked unverified in the source. The Sony and the
Matsushita 600i present identical INQUIRY headers and share one family.

The medium-change UNIT ATTENTION, `28/00`, is the same in every family (the
CDU-541's "caddy inserted" and SCSI-2's NOT READY TO READY TRANSITION), as are
the command set, the mode pages and Apple's page `30h`, whose
`APPLE COMPUTER, INC` string every Apple firmware ROM carries.

**Choosing a drive.** A profile's `cdrom_drive` names its default. A storage
entry of type `cd` on a SCSI bus may name another by id:
`{"bay": "machine.scsi.bus.device[3]", "type": "cd", "model": "applecd600i"}`, or
`drive=machine.scsi.bus.device[3]:cd@applecd600i` on the headless command line. The drive's bay
(`machine.scsi.bus.device[3]`) reports its `model` and `model_name`.

**Where the model lives.** `scsi_add_cd_drive` seats the drive and records its
descriptor per target (`scsi_t.cd_drive[]`, outside the saved block, since it is
a pointer). The build seats every CD bay the description configures on the bus,
disc or no disc (`machine_scsi_bus_init`, the model the bay's entry names or the
profile's default), so a restore's drive is the model the description built; the
load re-derives nothing. A disc inserted later goes into the drive that is
there, so it keeps the drive's identity. A drive added at run time by its
INQUIRY identity (`scsi_add_device`) takes the descriptor that identity names
(`scsi_cd_drive_by_identity`); a CD-ROM target whose identity matches no
descriptor answers as the SONY SCSI-1 family.

#### 3.1.2 SCSI INQUIRY Response

The model returns the 36-byte standard response; the allocation length is a
ceiling. The table shows the AppleCD SC Plus; the other drives differ in the
strings and in bytes 2, 3 and 7, per §3.1.1. (The real CDU-8002's ROM reports an
additional length of `0x31`, a 54-byte response; the model keeps 36.) The
device type, removable media bit, SCSI version, and vendor/product strings must
be exact — the Apple CD-ROM driver checks them against an internal whitelist.

| Byte(s) | Field | Value | Notes |
|---------|-------|-------|-------|
| 0 | Peripheral Device Type | `0x05` | CD-ROM |
| 1 | RMB / Device-Type Qualifier | `0x80` | Removable media |
| 2 | ISO/ECMA/ANSI Version | `0x01` | SCSI-1 (ANSI X3.131-1986); family field |
| 3 | Response Data Format | `0x01` | CCS (Common Command Set); family field |
| 4 | Additional Length | `0x1F` | 31 additional bytes (total 36) |
| 5-6 | Reserved | `0x00` | |
| 7 | Flags | `0x00` | Family field |
| 8-15 | Vendor Identification | `"SONY    "` | 8 bytes, space-padded right |
| 16-31 | Product Identification | `"CD-ROM CDU-8002 "` | 16 bytes, space-padded right |
| 32-35 | Product Revision Level | `"1.8g"` | See below |

**Firmware revision format:** The revision string encodes production status in byte 32 (3 = production, 2 = beta, 1 = engineering), a period in byte 33, and major/minor revision in bytes 34-35. The CDU-8001 (AppleCD SC) carried `"3.2i"`. Linux kernel `scsi_devinfo.c` references `"1.8g"` for the CDU-8002; a preserved AppleCD 150 firmware dump (also CDU-8002 mechanism) shows `"v1.89"`. Different production runs and Apple product variants may carry different revision strings.

**Whitelist strings recognized by the Apple CD-ROM extension:**

- `CD-ROM CDU-8001` (AppleCD SC)
- `CD-ROM CDU-8002` (AppleCD SC Plus / 150)
- `CD-ROM CDU-8003` (AppleCD 300)
- `CD-ROM CDU-8004` (transitional)
- `CD-ROM CDR-8004` (alternate)
- `CD-ROM CR-8004` (Matsushita, AppleCD 300i/300e Plus)
- `CD-ROM CDU-8005` (AppleCD 600e/600i, Sony)
- `CD-ROM CR-8005` (AppleCD 600e/600i, Matsushita; matched as a prefix, so
  `CR-8005A` passes)

That list is Apple CD-ROM Software 5.1.1's. The 1200i, 1600i and 24X product
names (`CR-8008`, `CR-8012`, `CR-8024`) are not on it, so the drivers that
shipped with those drives must recognise them another way.

#### 3.1.3 Default SCSI ID

CD-ROM drives default to **SCSI ID 3** (matching real Apple hardware convention). Hard disks default to SCSI ID 0. The user can override both via shell commands.

---

### 3.2 SCSI Command Set

The CDU-8002 implements 36 SCSI commands: 20 mandatory, 6 optional SCSI-2, and 10 Sony vendor-specific. For emulation purposes, the commands are prioritized into tiers based on what Mac OS and A/UX actually issue.

#### 3.2.1 Complete Command Table

| Opcode | Command | CDB Size | Type | Tier |
|--------|---------|----------|------|------|
| `0x00` | TEST UNIT READY | 6 | Mandatory | 1 |
| `0x01` | REZERO UNIT | 6 | Mandatory | 2 |
| `0x03` | REQUEST SENSE | 6 | Mandatory | 1 |
| `0x08` | READ(6) | 6 | Mandatory | 1 |
| `0x0B` | SEEK(6) | 6 | Mandatory | 3 |
| `0x12` | INQUIRY | 6 | Mandatory | 1 |
| `0x15` | MODE SELECT(6) | 6 | Mandatory | 1 |
| `0x16` | RESERVE | 6 | Mandatory | 4 |
| `0x17` | RELEASE | 6 | Mandatory | 4 |
| `0x1A` | MODE SENSE(6) | 6 | Mandatory | 1 |
| `0x1B` | START/STOP UNIT | 6 | Mandatory | 1 |
| `0x1C` | RECEIVE DIAGNOSTIC | 6 | Optional | 4 |
| `0x1D` | SEND DIAGNOSTIC | 6 | Mandatory | 4 |
| `0x1E` | PREVENT/ALLOW MEDIUM REMOVAL | 6 | Mandatory | 1 |
| `0x25` | READ CAPACITY | 10 | Mandatory | 1 |
| `0x28` | READ(10) | 10 | Mandatory | 1 |
| `0x2B` | SEEK(10) | 10 | Mandatory | 3 |
| `0x2F` | VERIFY | 10 | Optional | 3 |
| `0x3B` | WRITE BUFFER | 10 | Optional | 4 |
| `0x3C` | READ BUFFER | 10 | Optional | 4 |
| `0x42` | READ SUB-CHANNEL | 10 | SCSI-2 | 1 |
| `0x43` | READ TOC | 10 | SCSI-2 | 1 |
| `0x44` | READ HEADER | 10 | SCSI-2 | 2 |
| `0x45` | PLAY AUDIO(10) | 10 | SCSI-2 | 3 |
| `0x47` | PLAY AUDIO MSF | 10 | SCSI-2 | 3 |
| `0x48` | PLAY AUDIO TRACK/INDEX | 10 | SCSI-2 | 3 |
| `0x4B` | PAUSE/RESUME | 10 | SCSI-2 | 3 |
| `0xC0` | EJECT DISC (Sony) | 10 | Vendor | 1 |
| `0xC1` | READ TOC (Sony) | 10 | Vendor | 3 |
| `0xC2` | READ SUB-CHANNEL (Sony) | 10 | Vendor | 3 |
| `0xC3` | READ HEADER (Sony) | 10 | Vendor | 3 |
| `0xC4` | PLAYBACK STATUS (Sony) | 10 | Vendor | 3 |
| `0xC5` | PAUSE (Sony) | 10 | Vendor | 3 |
| `0xC6` | PLAY TRACK (Sony) | 10 | Vendor | 3 |
| `0xC7` | PLAY MSF (Sony) | 10 | Vendor | 3 |
| `0xC8` | PLAY AUDIO (Sony) | 10 | Vendor | 3 |
| `0xC9` | PLAYBACK CONTROL (Sony) | 10 | Vendor | 3 |

**Tier definitions:**
- **Tier 1:** Required for Mac OS to recognize and mount a data CD.
- **Tier 2:** Required for A/UX or for specific driver versions.
- **Tier 3:** Audio playback and seek commands. Stub with ILLEGAL REQUEST for data-only discs.
- **Tier 4:** Diagnostic/reservation commands. Minimal stubs or no-ops.

#### 3.2.2 Sony Vendor Commands (0xC0-0xC9)

The CDU-8002 implements Sony proprietary audio commands alongside their SCSI-2 equivalents. Early Apple CD-ROM drivers (System 6, early System 7) and the Apple CD Remote DA use **only** the Sony vendor commands for audio playback. Later drivers (AppleCD 300 series onward) switched to SCSI-2 standard commands.

For data-only disc emulation (no audio CD playback), these commands should return CHECK CONDITION with ILLEGAL REQUEST sense key and ASC `0x64` "ILLEGAL MODE FOR THIS TRACK" or `0x30` "INCOMPATIBLE MEDIUM INSTALLED".

**`0xC0` EJECT DISC is answered** (`scsi_cdrom_eject_sony`). Apple's CD-ROM
driver ejects the disc of an AppleCD SC or SC Plus with it, after an ALLOW
MEDIUM REMOVAL, where it sends a later drive STOP UNIT with LoEj set. It is the
same operation: refused while removal is prevented, and carried out with a UNIT
ATTENTION pending. Refused as an unknown command, it would leave the Finder
with error -50 and the disc in the drive.

**`0xC1` READ TOC is answered** (`scsi_cdrom_read_toc_sony`). It is the
command System 7's Apple CD-ROM driver reads the disc's TOC with, and it is
not laid out like `0x43`. Bits 7-6 of CDB byte 9 (the control byte) select
the request, bytes 7-8 hold the allocation length, and every field is a
4-byte BCD record:

| Byte 9 bits 7-6 | Answer |
|---|---|
| `00` | first and last track number: `01 01 00 00` |
| `01` | the lead-out's start: `M S F 00` (absolute time, +150 frames) |
| `10` | from the track in byte 5, one `ADR/control M S F` entry per 4 bytes requested (`14 00 02 00` for track 1); entries past the last track repeat it |
| `11` | reserved: CHECK CONDITION / ILLEGAL REQUEST / INVALID FIELD IN CDB |

The driver asks `00`, `01`, and then `10` with an allocation of `0x3C`, as
the traces show.
Answering every request with a header followed by 6-byte descriptors, the
CDU-541's layout, would not do: the driver reads the header as the track
range and a zero as track 1's control nibble, which marks an audio track, so
a plain ISO 9660 disc would mount as "Audio CD 1".

---

### 3.3 Command Specifications

#### 3.3.1 TEST UNIT READY — `0x00` (6 bytes)

**CDB:** `00 (lun<<5) 00 00 00 00`

**Behavior:**
- UNIT ATTENTION pending → CHECK CONDITION (see section 6)
- No media → CHECK CONDITION, sense key NOT READY (`0x02`), with the drive
  family's code (§3.1.1): ASC `0xB0` **Caddy not inserted in drive** (the Sony
  vendor code) on the SONY SCSI-1 family, `0x3A` MEDIUM NOT PRESENT on the
  SCSI-2 tray drives (§3.6.3).
- Media present and ready → STATUS GOOD

#### 3.3.2 REQUEST SENSE — `0x03` (6 bytes)

**CDB:** `03 (lun<<5) 00 00 <alloc_len> 00`

**Response:** Fixed-format sense data (18 bytes minimum):

| Byte | Field | Value |
|------|-------|-------|
| 0 | Response Code | `0x70` (current errors) |
| 1 | Obsolete | `0x00` |
| 2 | Sense Key | 4-bit key (see section 6) |
| 3-6 | Information | Context-dependent (e.g., LBA of error) |
| 7 | Additional Sense Length | `0x0A` (10 additional bytes) |
| 8-11 | Command-specific | `0x00` |
| 12 | ASC | Additional Sense Code |
| 13 | ASCQ | Additional Sense Code Qualifier |
| 14-17 | Reserved | `0x00` |

**Behavior:**
- Always returns STATUS GOOD (never CHECK CONDITION)
- Returns and clears the pending sense data for the requesting initiator
- If UNIT ATTENTION is pending, returns it and clears the condition
- If no error is pending, returns sense key NO SENSE (`0x00`)

#### 3.3.3 INQUIRY — `0x12` (6 bytes)

**CDB:** `12 (lun<<5|evpd) <page_code> 00 <alloc_len> 00`

**Behavior:**
- EVPD=0: Return standard INQUIRY data per section 1.2
- EVPD=1: Not supported — return CHECK CONDITION with ILLEGAL REQUEST
- Does **not** clear UNIT ATTENTION (per SCSI spec: INQUIRY is exempt)
- Transfer length capped to allocation length

#### 3.3.4 MODE SENSE(6) — `0x1A` (6 bytes)

**CDB:** `1A (dbd<<3|lun<<5) <pc_page> 00 <alloc_len> 00`

Where `pc_page` byte encodes: bits 7-6 = Page Control (PC), bits 5-0 = Page Code.

**Response structure:**

```
[Mode Parameter Header — 4 bytes]
  Byte 0: Mode Data Length (total response length minus 1)
  Byte 1: Medium Type (0x00)
  Byte 2: Device-Specific Parameter (0x00)
  Byte 3: Block Descriptor Length (0x08)

[Block Descriptor — 8 bytes, ALWAYS PRESENT]
  Bytes 0:    Density Code (0x00)
  Bytes 1-3:  Number of Blocks (image_size / block_size, 24-bit big-endian)
  Byte 4:     Reserved (0x00)
  Bytes 5-7:  Block Length (current block_size, 24-bit big-endian)

[Mode Page(s) — variable]
```

**The block descriptor must always be present**, regardless of the DBD bit in the CDB. A/UX does not set DBD and expects the descriptor. Omitting it causes A/UX to fail during SCSI bus enumeration.

**Page Control (PC) values**, from the CDU-541 manual Table 5-5 — *not* the
generic SCSI-2 table, which differs on the last row:

| DB(7) | DB(6) | PC | Type of Parameter Values |
| --- | --- | --- | --- |
| 0 | 0 | `0x00` | Current values |
| 0 | 1 | `0x01` | Changeable values |
| 1 | 0 | `0x02` | Default values |
| 1 | 1 | `0x03` | **Default values** |

Page control `1 1` returns default values: Sony, *CDU-541 CD-ROM Drive
SCSI Interface Manual* (March 1990), Table 5-5. Saved values are not
rejected. ANSI X3.131-1986 (SCSI-1) has no page control field at all; ANSI
X3.131-1994 (SCSI-2) §8.2.10.4 requires a rejection when saved values are
unimplemented (SAVING PARAMETERS NOT SUPPORTED), but that does not apply to
the SONY SCSI-1 family this drive belongs to, whose INQUIRY reports ANSI
version `0x01` (the SCSI-2 families report `0x02`, §3.1.1).

**Changeable values (PC=1)**, §5.2.3.2 verbatim: "The page requested will be
returned with the bits that are allowed to be changed set to one. Parameters
that are not changeable will be set to zero. If any part of a field is
changeable all bits in that field are set to one. The page descriptor as
defined in this document will always be returned even if none of parameters are
changeable within the page."

So a page with nothing changeable is **returned with a zero body**, not omitted.

**Block descriptor and PC**, §5.2.3: "The default block length is 2048 and is
returned if default values are requested. The current block length is returned
if current values are requested. A block length of `FFh FFh FFh` is returned if
changeable values are requested." Block length *is* changeable on this drive
(Table 5-4: 256, 512, 1024, 2048, 2336, 2340), which is why the changeable answer sets
every bit rather than none. The hard-disk path answers zero there instead — its
MODE SELECT discards the block descriptor, so its block size genuinely cannot
be changed.

**Supported mode pages:** See section 4.

#### 3.3.5 MODE SELECT(6) — `0x15` (6 bytes)

**CDB:** `15 (pf<<4|sp<<0|lun<<5) 00 00 <param_list_len> 00`

**Behavior:**
- Accept the parameter list header (4 bytes) and optional block descriptor (8 bytes)
- Parse block descriptor to detect **block size change** (see section 5.2)
- Parse mode pages if present
- **Accept PF=0** (see section 5.3)
- **Accept truncated parameter lists** (see section 5.5)
- SP (Save Pages) bit is ignored — the drive cannot save parameters

#### 3.3.6 READ(6) — `0x08` (6 bytes)

**CDB layout:**

| Byte | Bits | Field |
|------|------|-------|
| 0 | 7-0 | Opcode `0x08` |
| 1 | 7-5 | LUN |
| 1 | 4-0 | LBA bits 20-16 |
| 2 | 7-0 | LBA bits 15-8 |
| 3 | 7-0 | LBA bits 7-0 |
| 4 | 7-0 | Transfer Length (0 = 256 blocks) |
| 5 | 7-0 | Control |

**Byte offset calculation:**
```c
byte_offset = lba * device->block_size;
byte_count  = transfer_length * device->block_size;
```

The `block_size` is the SCSI logical block size (default 2048, switchable to 512). The storage layer always reads in 512-byte physical blocks; this works because both 2048 and 512 are multiples of 512.

**Error conditions:**
- LBA + transfer_length exceeds capacity → CHECK CONDITION, ILLEGAL REQUEST, ASC `0x21` LBA OUT OF RANGE
- LBA falls in a non-data track → CHECK CONDITION, ILLEGAL REQUEST, ASC `0x64` ILLEGAL MODE FOR THIS TRACK
- Write command to CD-ROM → CHECK CONDITION, DATA PROTECT (`0x07`), ASC `0x27` WRITE PROTECTED

#### 3.3.7 READ(10) — `0x28` (10 bytes)

**CDB layout:**

| Byte | Field |
|------|-------|
| 0 | Opcode `0x28` |
| 1 | Flags (LUN obsolete) |
| 2-5 | LBA (32-bit big-endian) |
| 6 | Reserved |
| 7-8 | Transfer Length (16-bit big-endian) |
| 9 | Control |

Transfer length of 0 means no data transfer (seek only). The Apple CD-ROM driver uses READ(10) rather than READ(6) for CD-ROM access.

#### 3.3.8 READ CAPACITY — `0x25` (10 bytes)

**CDB:** `25 00 00 00 00 00 00 00 00 00`

**Response (8 bytes):**

| Bytes | Field | Value |
|-------|-------|-------|
| 0-3 | Last LBA | `(image_size / block_size) - 1` (big-endian) |
| 4-7 | Block Length | `block_size` (big-endian) |

The block size reflects the current logical block size (2048 default, or 512 after MODE SELECT switch). The capacity in blocks changes accordingly — a 650 MB (681,574,400-byte) image has 332,800 blocks at 2048 bytes or 1,331,200 blocks at 512 bytes.

#### 3.3.9 START/STOP UNIT — `0x1B` (6 bytes)

**CDB:** `1B 00 00 00 <start_loej> 00`

Where byte 4: bit 1 = LoEj (Load/Eject), bit 0 = Start.

| Start | LoEj | Action |
|-------|------|--------|
| 1 | 0 | Spin up (no-op — always ready) |
| 0 | 0 | Spin down (no-op) |
| 0 | 1 | Eject disc |
| 1 | 1 | Load disc (no-op for emulator) |

**Eject:** If medium removal is prevented (via PREVENT/ALLOW MEDIUM REMOVAL), return CHECK CONDITION with ILLEGAL REQUEST and the drive family's code: ASC `0x80` PREVENT BIT SET on the SONY SCSI-1 family, `0x53/0x02` MEDIUM REMOVAL PREVENTED on the SCSI-2 tray drives. Otherwise, detach the image. Removal raises **no** UNIT ATTENTION — the CDU-541 manual §4.1.3 lists four causes and removal is not among them, and its UNIT ATTENTION table has no code for it. An empty bay is a persistent NOT READY state instead (`0xB0` or `0x3A` by family), which is the point: a UNIT ATTENTION is a one-shot cleared by the first CHECK CONDITION. (Corrected 2026-09-14; this said `0x3A` and a unit attention, and both were wrong.)

**Note:** The physical eject button on real AppleCD SC Plus hardware only works with Apple II computers. On Macintosh, ejection is exclusively software-controlled.

#### 3.3.10 PREVENT/ALLOW MEDIUM REMOVAL — `0x1E` (6 bytes)

**CDB:** `1E 00 00 00 <prevent> 00`

Where byte 4 bit 0: 1 = prevent removal, 0 = allow removal.

Store the prevent state per-device. When prevent=1, eject operations (START/STOP UNIT with LoEj=1) are refused with ILLEGAL REQUEST. The prevention terminates on ALLOW MEDIUM REMOVAL, BUS DEVICE RESET, or bus reset.

#### 3.3.11 READ TOC — `0x43` (10 bytes)

**CDB layout:**

| Byte | Field |
|------|-------|
| 0 | Opcode `0x43` |
| 1 | MSF bit (bit 1): 0 = LBA format, 1 = MSF format |
| 2 | Format (bits 3-0; MMC) — Reserved under SCSI-2 |
| 3-5 | Reserved |
| 6 | Starting Track |
| 7-8 | Allocation Length (big-endian) |
| 9 | Control; bits 7-6 the format when byte 2's is zero (SFF-8020i) |

On the SCSI path there is no format field in this command: ANSI
X3.131-1994 Table 260 makes bytes 2-5 Reserved and byte 9 the Control byte,
and the Sony CDU-541 manual §5.2.24 agrees. Format codes are **MMC**, a later
standard than either authority for this drive, which reports ANSI version
`0x01` (SCSI-1) in INQUIRY. The same model is the ATAPI CD-ROM's back end
([ata.md](ata.md)), and SFF-8020i r2.6 §10.8.19 Table 125 does define a
format: byte 2 bits 3-0, else byte 9 bits 7-6. Both are zero from every
SCSI-2 driver, so the SCSI path gets format 0; a non-zero one selects
formats 1 and 2 below, and 3 is refused (ILLEGAL REQUEST / INVALID FIELD IN
CDB). Mac OS X's CD driver asks for format 2 (`43 02 … 14 80`); answered in
format 0's layout it would publish no medium.

**Format 0 — TOC (default):**

Response for a single-track data disc:

```
[TOC Header — 4 bytes]
  Bytes 0-1: TOC Data Length (big-endian, excludes these 2 bytes)
  Byte 2:    First Track Number (0x01)
  Byte 3:    Last Track Number (0x01)

[Track Descriptor — Track 1, 8 bytes]
  Byte 0:    Reserved (0x00)
  Byte 1:    ADR (bits 7-4) | Control (bits 3-0) = 0x14 (data track, digital copy prohibited)
  Byte 2:    Track Number (0x01)
  Byte 3:    Reserved (0x00)
  Bytes 4-7: Track Start Address (LBA 0 or MSF 00:02:00)

[Lead-out Descriptor — Track 0xAA, 8 bytes]
  Byte 0:    Reserved (0x00)
  Byte 1:    ADR/Control = 0x14
  Byte 2:    Track Number (0xAA = lead-out)
  Byte 3:    Reserved (0x00)
  Bytes 4-7: Lead-out Start Address (= total user blocks)
```

**Control field bits for track descriptors:**

| Bit | =1 | =0 |
|-----|----|----|
| 0 | Pre-emphasis | No pre-emphasis |
| 1 | Digital copy permitted | Copy prohibited |
| 2 | Data track | Audio track |
| 3 | Four-channel | Two-channel |

For data tracks: Control = `0x04` (data, no pre-emphasis, two-channel, copy prohibited). ADR = `0x01` (Q sub-channel encodes current position). Combined: `0x14`.

**Format 1 — Session Info** (SFF-8020i Table 127): the 4-byte header (data
length 10, first and last session 1) and one 8-byte descriptor, session 1's
first track (1) at LBA 0 / MSF 00:02:00. Reached only through the format field
above, so a SCSI-2 driver never sees it.

**Format 2 — Full TOC** (SFF-8020i Table 128): the header (data length
2 + 11 × 4, sessions 1 and 1) and four 11-byte lead-in Q sub-channel
descriptors in MSF, whatever the MSF bit: point `A0h` (PMin = first track 1,
PSec = disc type `00h`, CD-ROM), `A1h` (PMin = last track 1), `A2h`
(PMin/PSec/PFrame = the lead-out's start, the same address as format 0's `AAh`
entry) and track `01h` (00:02:00); each with session 1, ADR/Control `0x14`,
TNO 0.

**Starting track:** only `0x01` and `0xAA` (lead-out) can be satisfied by a
single-session data disc; anything else is refused with CHECK CONDITION /
ILLEGAL REQUEST / INVALID FIELD IN CDB, which both authorities require. They
differ on **zero**: the CDU-541 manual lists it as invalid, X3.131-1994
§14.2.11 says "if this value is zero, the table of contents data shall begin
with the first track on the medium". We take the lenient reading: a starting track of zero means the first track,
as it does in an Apple `0xC1` request.

**TOC data length** is the length *available*, not the length transferred
(X3.131-1994 Table 261; CDU-541 §5.2.24). It does not shrink when the allocation
length truncates the response — that is how the initiator learns there is more
to ask for — but it does follow the request: `0xAA` yields one descriptor, so 10
rather than 18.

**MSF conversion:** When MSF bit = 1, LBA addresses are converted to Minutes:Seconds:Frames format. The conversion from LBA to MSF (with the standard 2-second / 150-frame offset for lead-in):

```
lba += 150;
frames  = lba % 75;
seconds = (lba / 75) % 60;
minutes = lba / (75 * 60);
```

#### 3.3.12 READ SUB-CHANNEL — `0x42` (10 bytes)

**CDB layout:**

| Byte | Field |
|------|-------|
| 0 | Opcode `0x42` |
| 1 | MSF bit (bit 1) |
| 2 | SubQ bit (bit 6): 1 = return sub-channel data, 0 = header only |
| 3 | Data Format: `0x01` = CD current position, `0x02` = Media catalog number, `0x03` = ISRC |
| 4-5 | Reserved |
| 6 | Track Number |
| 7-8 | Allocation Length |
| 9 | Control |

**Response for Data Format 0x01 (Current Position), data-only disc:**

| Byte | Field | Value |
|------|-------|-------|
| 0 | Reserved | `0x00` |
| 1 | Audio Status | `0x15` (no current audio status) |
| 2-3 | Sub-channel Data Length | `0x000C` (12 bytes) if SubQ=1 |
| 4 | Data Format Code | `0x01` |
| 5 | ADR/Control | `0x14` (data track) |
| 6 | Track Number | `0x01` |
| 7 | Index Number | `0x01` |
| 8-11 | Absolute CD Address | `0x00000000` |
| 12-15 | Track Relative Address | `0x00000000` |

Mac OS polls READ SUB-CHANNEL periodically to check audio playback status. For a data-only disc, return "no current audio status" (`0x15`) consistently.

#### 3.3.13 READ HEADER — `0x44` (10 bytes)

**CDB layout:**

| Byte | Field |
|------|-------|
| 0 | Opcode `0x44` |
| 1 | MSF bit (bit 1) |
| 2-5 | LBA (big-endian) |
| 6 | Reserved |
| 7-8 | Allocation Length |
| 9 | Control |

**Response (8 bytes):**

| Byte | Field | Value |
|------|-------|-------|
| 0 | CD-ROM Data Mode | `0x01` (Mode 1) |
| 1-3 | Reserved | `0x00` |
| 4-7 | Absolute CD-ROM Address | Requested LBA (or MSF if MSF bit set) |

For a data-only ISO 9660 image, all blocks are Mode 1. The mode field indicates whether the sector contains Mode 1 data (2048 user bytes + ECC) or Mode 2 data (2336 user bytes, no ECC).

#### 3.3.14 REZERO UNIT — `0x01` (6 bytes)

Seek to LBA 0. Return STATUS GOOD.

#### 3.3.15 SEEK(6) — `0x0B` / SEEK(10) — `0x2B`

Seek to the specified LBA. Return STATUS GOOD. No actual seek latency is emulated.

---

### 3.4 Mode Pages

The CDU-8002 supports five standard mode pages plus the Apple vendor page. All pages follow the standard format: `[page_code] [page_length] [page_data...]`.

#### 3.4.1 Page 0x01 — Read Error Recovery Parameters (6 bytes)

| Byte | Field | Default |
|------|-------|---------|
| 0 | Page Code | `0x01` |
| 1 | Page Length | `0x06` |
| 2 | Error Recovery Parameter | `0x00` (max recovery, report L-EC uncorrectable only) |
| 3 | Read Retry Count | `0x00` |
| 4-7 | Reserved | `0x00` |

The read retry count is the drive's default, zero: §5.3.1.1, in prose
because Table 5-33 is a scanned image: "The read retry count field
specifies the number of times that the controller will attempt its read
recovery algorithm. **The default value is zero.**"

The error recovery parameter byte encodes a combination of TB, RC, PER, DTE, and DCR bits per the Sony CDU-541 manual. For emulation, the default (`0x00`) means maximum error recovery with only uncorrectable errors reported.

**Changeable mask:** Byte 2 bits (error recovery parameter) and byte 3 (retry count) are changeable.

#### 3.4.2 Page 0x02 — Disconnect-Reconnect Parameters (14 bytes)

| Byte | Field | Default |
|------|-------|---------|
| 0 | Page Code | `0x02` |
| 1 | Page Length | `0x0E` |
| 2 | Buffer Full Ratio | `0x00` |
| 3 | Buffer Empty Ratio | `0x00` |
| 4-5 | Bus Inactivity Limit | `0x0000` |
| 6-7 | Disconnect Time Limit | `0x0000` |
| 8-9 | Connect Time Limit | `0x0000` |
| 10-11 | Maximum Burst Size | `0x0000` |
| 12 | DTDC | `0x00` |
| 13-15 | Reserved | `0x00` |

Return all zeros — the emulator does not disconnect/reconnect.

**Changeable mask:** All fields changeable (accept MODE SELECT but ignore values).

#### 3.4.3 Page 0x07 — Verify Error Recovery Parameters (6 bytes)

| Byte | Field | Default |
|------|-------|---------|
| 0 | Page Code | `0x07` |
| 1 | Page Length | `0x06` |
| 2 | Error Recovery Parameter | `0x00` |
| 3 | Verify Retry Count | `0x00` |
| 4-7 | Reserved | `0x00` |

Same structure as page 0x01 but for VERIFY command error handling — §5.3.1.3:
"The implementation of error recovery procedures for verification operations is
the same as for read operations on CD-ROM devices."

> **Inferred, not read.** Table 5-41 is a scanned image in the OCR, so the field
> layout above comes from that sentence plus page 0x01's table, not from the
> page 0x07 table itself. ANSI X3.131-1994 (SCSI-2) §9.3.3.8 gives page 07h a
> parameter length of `0Ah` rather than the `06h` used here; this drive declares
> ANSI version `0x01` (SCSI-1) in INQUIRY and predates that standard by four
> years, so the manual's structure is followed.

#### 3.4.4 Page 0x08 — CD-ROM Parameters (6 bytes)

| Byte | Field | Default |
|------|-------|---------|
| 0 | Page Code | `0x08` |
| 1 | Page Length | `0x06` |
| 2 | Reserved | `0x00` |
| 3 | Inactivity Timer Multiplier | `0x00` (vendor-specific default) |
| 4-5 | S-Units per M-Unit / F-Units per S-Unit | `0x0000` |
| 6 | Reserved | `0x00` |
| 7 | LBAMSF bit (bit 0) | `0x00` (LBA format) |

The LBAMSF bit controls the default address format for audio playback status reporting. When 0, addresses are in LBA format; when 1, in MSF format.

**Changeable mask:** Byte 3 (inactivity timer) and byte 7 bit 0 (LBAMSF) are changeable.

#### 3.4.5 Page 0x09 — CD-ROM Audio Control Parameters (14 bytes)

| Byte | Field | Default |
|------|-------|---------|
| 0 | Page Code | `0x09` |
| 1 | Page Length | `0x0E` |
| 2 | Immd (bit 2), SOTC (bit 1) | `0x00` |
| 3-5 | Reserved | `0x00` |
| 6 | Channel 0 Output Selection | `0x01` (output to port 0) |
| 7 | Channel 0 Volume | `0xFF` (max) |
| 8 | Channel 1 Output Selection | `0x02` (output to port 1) |
| 9 | Channel 1 Volume | `0xFF` (max) |
| 10 | Channel 2 Output Selection | `0x00` (muted) |
| 11 | Channel 2 Volume | `0x00` |
| 12 | Channel 3 Output Selection | `0x00` (muted) |
| 13 | Channel 3 Volume | `0x00` |
| 14-15 | Reserved | `0x00` |

Channel output selection nibble values: `0x00` = muted, `0x01` = port 0, `0x02` = port 1, `0x04` = port 2 (not supported), `0x08` = port 3 (not supported).

The Immd bit controls whether audio play commands return status immediately (Immd=1) or wait for completion (Immd=0). SOTC (Stop On Track Crossing) controls whether audio playback stops when crossing a track boundary.

**Changeable mask:** Immd, SOTC, all channel selection and volume fields.

#### 3.4.6 Page 0x30 — Apple Vendor Identification (32 bytes)

| Byte | Field | Value |
|------|-------|-------|
| 0 | Page Code | `0x30` |
| 1 | Page Length | `0x1E` (30 bytes) |
| 2-23 | Identification String | `"APPLE COMPUTER, INC   "` (22 bytes ASCII) |
| 24-31 | Zero Padding | `0x00` x 8 |

ASCII hex of the identification string: `41 50 50 4C 45 20 43 4F 4D 50 55 54 45 52 2C 20 49 4E 43 20 20 20`.

**Page Control behavior:**
- PC=0 (current): Return the string as above
- PC=1 (changeable): Return all zeros (nothing is changeable)
- PC=2 (default): Return the string as above

This page is the **primary authentication gate** for the Apple CD-ROM driver. Beyond the INQUIRY whitelist, the driver sends MODE SENSE for page 0x30 and verifies the Apple identification string. Drives that fail this check are rejected by the driver.

> **Unverified, and unexercised.** Nothing in this tree requests this page.
> Instrumenting the emitter across `se30-cdrom` and `iici-cdrom-boot` counts
> **zero** calls, which is consistent with the historical note below: our
> CD-ROM images predate the mechanism. The byte string above therefore rests on
> the same footing as the rest of this section — reconstruction, not a cited
> source — and no test would notice if it were wrong.
>
> The hard-disk path emits a **different** string: `"APPLE COMPUTER, INC."`,
> 20 bytes with a trailing period, in a 20-byte page. That one *is* exercised —
> HD SC Setup requests it four times during `se30-format-hd`. The two are not
> known to be the same string and are deliberately not forced to agree; see
> `scsi_build_apple_page_30()` in `scsi_bus.c`.

**Historical note:** The real CDU-8002 (SCSI-1 era, 1991) may predate this mechanism — the Sony CDU-541 manual does not document page 0x30, and early Apple drivers relied solely on INQUIRY product strings. However, later Apple drivers (System 7.5+) request page 0x30 from all drives, and we implement it for broad compatibility. This rationale should be noted in a code comment.

#### 3.4.7 Page 0x3F — Return All Pages

When page code `0x3F` is requested, concatenate all supported pages (0x01, 0x02,
0x07, 0x08, 0x09, 0x30) in ascending order after the mode parameter header and
block descriptor. §5.2.3: "If the page code is 3Fh, all implemented pages are
requested to be returned by the controller. The pages are returned in ascending
order."

The drive's own list is **Table 5-47**: `01h, 02h, 07h, 08h, 09h, 3Fh`. Page
0x30 is not in it, being Apple's vendor page rather than Sony's — but it is
implemented here (see §3.5.1), and "all implemented pages" includes it. Ascending
order puts it last.

**An unimplemented page code is an error, not an empty answer.** §5.2.3: "If the
page code specified is not implemented the command will be terminated with a
CHECK CONDITION status. The sense key will be set to ILLEGAL REQUEST and the
additional sense code set to ILLEGAL VALUE IN CDB." Page code `0x00` is the
exception the code keeps: SCSI-2 defines `00h` as the vendor-specific page, and
it is answered with the header and block descriptor alone.

---

### 3.5 Apple-Specific Protocol Quirks

These five behaviors deviate from strict SCSI-2 compliance. They are required for compatibility with Apple CD-ROM drivers and A/UX. All five are validated against real hardware behavior.

#### 3.5.1 MODE PAGE 0x30 — Apple Vendor Identification

See section 4.6. The driver requests this page during device enumeration and rejects drives that do not return the `"APPLE COMPUTER, INC   "` string.

**Exception:** Apple CD-ROM extension version 5.3.1 (bundled with Mac OS 7.6) removes all vendor checks entirely and works with any SCSI CD-ROM. Version 5.4.2 (Mac OS 8.1) re-enabled them.

#### 3.5.2 Block Size Switching via MODE SELECT

A/UX sends MODE SELECT to change the CD-ROM logical block size from 2048 to 512 bytes. The A/UX installation CD uses an HFS filesystem with 512-byte logical blocks, and A/UX's SCSI subsystem addresses all sectors in 512-byte units.

**Implementation:** Parse the block descriptor in the MODE SELECT parameter list. If the Block Length field (bytes 5-7) specifies 512, set `devices[target].block_size = 512`. All subsequent READ, READ CAPACITY, and MODE SENSE commands use this block size. If the field specifies 2048, restore the default.

**Without this, A/UX fails with `panic: no root file system` during installation.**

This is the same requirement as contemporaneous Sun workstations and is the primary cause of A/UX CD-ROM incompatibility with non-Apple drives.

#### 3.5.3 PF=0 MODE SELECT for Page 0x00

A/UX sends MODE SELECT with the Page Format bit cleared (byte 1 bit 4 = 0) during SCSI bus enumeration. Per SCSI-2, PF=1 is required for page-formatted parameters, but A/UX sends PF=0 with vendor-specific page 0x00 content.

**Implementation:** Do not reject MODE SELECT when PF=0. Accept the data and parse the block descriptor normally. Ignore any page content (or treat it as vendor-specific page 0x00).

**Without this, A/UX enters an infinite loop during SCSI bus enumeration.**

#### 3.5.4 Block Descriptor Always Present in MODE SENSE

A/UX does not set the DBD (Disable Block Descriptors) bit in MODE SENSE requests and expects the 8-byte block descriptor to be present in the response. The SCSI-2 spec allows targets to omit the block descriptor when DBD=1, but A/UX never sets it.

**Implementation:** MODE SENSE honours DBD (SCSI-2 §8.2.10), so A/UX, which never sets it, always gets the descriptor.

#### 3.5.5 Truncated MODE SELECT Accepted

Both Mac OS and A/UX send MODE SELECT commands where the parameter list is shorter than the full page length. For example, a MODE SELECT intended for page 0x00 may send only the 4-byte header and 8-byte block descriptor without any page data, or a page may be cut short.

**Implementation:** Accept the parameter list as-is. Do not validate that the data length matches the expected page length. Process whatever bytes are provided and ignore missing trailing bytes. Do not return CHECK CONDITION for truncated pages.

---

### 3.6 Sense Data and Error Reporting

#### 3.6.1 Per-Device Sense State

Each SCSI device maintains a sense data buffer:

```c
struct {
    uint8_t key;    // sense key (4-bit)
    uint8_t asc;    // additional sense code
    uint8_t ascq;   // additional sense code qualifier
} sense;
```

The sense buffer is populated when a command terminates with CHECK CONDITION status. It is returned by the next REQUEST SENSE command and then cleared.

#### 3.6.2 Sense Keys

| Code | Name | Usage |
|------|------|-------|
| `0x00` | NO SENSE | No error (returned when no pending sense data) |
| `0x02` | NOT READY | No disc, drive not ready, TOC read in progress |
| `0x03` | MEDIUM ERROR | Unrecoverable read error |
| `0x04` | HARDWARE ERROR | Mechanical failure |
| `0x05` | ILLEGAL REQUEST | Invalid command, parameter, or field |
| `0x06` | UNIT ATTENTION | Media change, power-on, or MODE SELECT from another initiator |
| `0x07` | DATA PROTECT | Write attempt to read-only device |

#### 3.6.3 Additional Sense Codes (ASC/ASCQ)

The table below is the SONY families' vocabulary (§3.1.1): the AppleCD SC Plus,
a `SONY CD-ROM CDU-8002`, and the AppleCD 300i. The SCSI-2 tray drives differ
in the two codes §3.1.1's family table lists — an empty bay is `3A/00` and a
refused eject `53/02` — and otherwise emit the same codes. The codes are the
CDU-541 manual's (§5.4, Tables 5-48 and 5-49), reproduced by sense key. They are
**not** the SCSI-2 set. Where the two differ the drive's own value is what a
period driver expects, because Apple's CD-ROM driver was written against these
drives.

Codes at `0x80` and above are Sony vendor codes. Several conditions that SCSI-2
gives a standard number live only in that vendor range here — an empty bay is
`0xB0`, not `0x3A`; a refused eject is `0x80`, not `0x53/0x02`.

| Sense key | ASC | Meaning |
|-----------|-----|---------|
| NO SENSE (0h) | `0x00` | No additional sense information |
| RECOVERED ERROR (1h) | `0x17` | CIRC recovered data error |
| | `0x18` | L-EC recovered data error |
| NOT READY (2h) | `0x04` | Unit off line |
| | `0xB0` | Caddy not inserted in drive |
| | `0xB1` | Unable to recover TOC |
| | `0xB2` | Caddy load/eject failed |
| | `0xB7` | TOC read in progress |
| MEDIUM ERROR (3h) | `0x02` | Error occurred during seek operation |
| | `0x11` | L-EC uncorrectable data error (L-EC on) |
| | `0xB3` | CIRC unrecovered data error (L-EC off) |
| HARDWARE ERROR (4h) | `0x08` | Logical unit communication failure |
| | `0x09` | Tracking servo failure |
| | `0x10` | Controller data buffer failure |
| | `0x11` | Data path failure (Sony bus data error) |
| | `0x12` | Power on failure |
| | `0x13` | Internal controller failure |
| | `0x14` | Interface parity error |
| | `0xB4` | Focus servo failure |
| | `0xB5` | Spindle servo failure |
| | `0xB6` | Caddy load mechanism failed |
| ILLEGAL REQUEST (5h) | `0x20` | Invalid command operation code |
| | `0x21` | Logical block address not valid |
| | `0x22` | Illegal function for CD-ROM |
| | `0x24` | Illegal value in CDB (other than opcode or LBA) |
| | `0x25` | Invalid logical unit number |
| | `0x26` | Invalid field in parameter list |
| | `0x80` | Prevent bit is set |
| | `0x81` | Logical unit is reserved |
| | `0x82` | End of user area encountered on this track |
| | `0x84` | Illegal mode for this track |
| | `0x85` | Audio address not valid |
| UNIT ATTENTION (6h) | `0x28` | Not ready to ready transition (caddy inserted) |
| | `0x29` | Power on, reset or BUS DEVICE RESET occurred |
| | `0x2A` | Mode select parameters changed |
| ABORTED COMMAND (Bh) | `0x43` | Unsuccessful message retry |
| | `0x45` | Reselect failure |
| | `0x48` | Initiator detected error |
| | `0x49` | Message out error |
| | `0x83` | Overlapped commands attempted |

ASCQ is `0x00` throughout — the CDU-541 reports only byte 12 of the sense data
and does not qualify these with byte 13.

Codes we do not currently emit (`0x22`, `0x81`, `0x82`, `0x84`, `0x85`,
the servo and hardware-failure set, and the whole ABORTED COMMAND group) are
listed for completeness; they belong to conditions this model does not simulate.

> **History.** This table previously reproduced the SCSI-2 set, including
> `0x53/0x02` MEDIUM REMOVAL PREVENTED and `0x3A` MEDIUM NOT PRESENT, and
> carried a block of five "CDU-8002-specific" codes (`0x04` TOC read in
> progress, `0x57`, `0x63`, `0xB9`, `0x4E`) attributed to the CDU-541 manual.
> None of the five is that manual's value for the condition named. The wrong
> table was not merely inert: it is where the code's `0x3A`-on-refused-eject
> and `0x3A`-on-empty-bay once came from.

#### 3.6.4 UNIT ATTENTION

UNIT ATTENTION is a per-initiator condition. For the SONY drives the authority
is the Sony CDU-541 SCSI manual §4.1.3, which names exactly four causes (the
SCSI-2 tray drives report the same codes; a disc arriving is `0x28/0x00` NOT
READY TO READY TRANSITION in X3.131-1994 as well):

1. **Power-on:** ASC/ASCQ `0x29/0x00`
2. **Reset (or BUS DEVICE RESET):** ASC/ASCQ `0x29/0x00`
3. **Media change (insertion of a caddy with successful TOC recovery):**
   ASC/ASCQ `0x28/0x00`
4. **MODE SELECT from another initiator:** ASC/ASCQ `0x2A/0x00`

**Media removal is NOT a unit attention condition.** It appears in neither
§4.1.3's list of causes nor the drive's UNIT ATTENTION (6h) sense-code table,
which holds only `0x28`, `0x29` and `0x2A`. An empty bay is a *persistent*
NOT READY (2h) state — the CDU-541 reports vendor code `0xB0`, "Caddy not
inserted in drive"; `0x3A` MEDIUM NOT PRESENT does not appear anywhere in this
drive's tables. The distinction matters beyond the code: a unit attention is a
one-shot cleared by the first CHECK CONDITION, so modelling removal as one
lets the *second* command after an eject succeed against an empty drive.

**Clearing behavior:**
- The condition persists until the initiator sends a command that receives CHECK CONDITION
- If the next command from that initiator is REQUEST SENSE, the UNIT ATTENTION sense key is returned and the condition is cleared
- If any other command is received, CHECK CONDITION is returned and the condition is cleared
- **INQUIRY does not clear UNIT ATTENTION** — it executes normally with the condition still pending
- **START/STOP UNIT with LoEj=1** does not clear UNIT ATTENTION — it executes
  normally (§4.1.3). This is a Sony extension: ANSI X3.131-1986 §6.1.3 exempts
  only INQUIRY and REQUEST SENSE, and says any other command "shall not be
  performed". Without the carve-out, ejecting a disc that was only just
  inserted fails, swallowed by the insert's own pending attention.

**Priority (when multiple conditions pending):**
1. Power on / reset (highest)
2. Not ready to ready transition (medium change)
3. MODE SELECT from another initiator (lowest)

---

### 3.7 Block Addressing and Disc Geometry

#### 3.7.1 Logical Block Addressing

All disc addressing uses LBA (Logical Block Address). The first user-accessible block is LBA 0. The total number of blocks is reported by READ CAPACITY.

For a raw ISO 9660 image:
- Total blocks = `image_size / block_size`
- Last LBA = total blocks - 1

#### 3.7.2 SCSI Logical Block Size vs. Storage Physical Block Size

The per-device `block_size` field is a **SCSI logical block size**. It defaults to 2048 for CD-ROM and is switchable to 512 via MODE SELECT.

The storage layer always operates in 512-byte physical blocks (`STORAGE_BLOCK_SIZE`). This does not change. A single 2048-byte logical read translates to four 512-byte physical reads internally. The caller computes byte offsets and byte counts as multiples of the logical block size; the storage layer requires only that these be multiples of 512 (which they always are, since 2048 = 4 x 512).

#### 3.7.3 MSF Addressing

Some commands support MSF (Minutes:Seconds:Frames) addressing as an alternative to LBA. The MSF format encodes absolute disc position with 75 frames per second:

**LBA to MSF (with 150-frame / 2-second lead-in offset):**
```
adjusted = lba + 150;
M = adjusted / (60 * 75);
S = (adjusted / 75) % 60;
F = adjusted % 75;
```

**MSF to LBA:**
```
lba = (M * 60 * 75) + (S * 75) + F - 150;
```

The first user data on a disc starts at MSF 00:02:00 (LBA 0).

An MSF address counts 2048-byte frames whatever logical block size MODE
SELECT has set: with the drive in 512-byte mode, a logical address is divided
by four before it becomes MSF (READ TOC, READ HEADER, the Sony C1h lead-out),
while the LBA forms count the 512-byte blocks.

#### 3.7.4 Supported Block Lengths

| Block Length | Description |
|-------------|-------------|
| 2048 bytes | CD-ROM Mode 1 user data (default) |
| 2336 bytes | CD-ROM Mode 2 user data |
| 2340 bytes | CD-ROM Mode 2 with sub-header |
| 2352 bytes | Raw block data (all 98 frames, used for audio) |
| 512 bytes | A/UX compatibility mode (via MODE SELECT) |

The emulator implements 2048 (default) and 512 (A/UX mode). Mode 2 and raw block lengths are not implemented but could be added for audio CD or Mode 2 disc support.

#### 3.7.5 Table of Contents Generation

Raw ISO images do not contain TOC metadata. The emulator synthesizes a minimal single-session, single-track data TOC:

- First track: 1
- Last track: 1
- Track 1: data track (Control = 0x04), starts at LBA 0
- Lead-out: starts at LBA = `image_size / block_size`

If bin/cue format support is added later, the TOC would be parsed from the cue sheet instead of synthesized.

---

### 3.8 CD-ROM Image Formats

#### 3.8.1 Raw ISO 9660

The primary supported format. A raw sector dump with 2048 bytes per sector. File extension: `.iso`. The image size must be a multiple of 512 bytes (enforced by `image_open()`; in practice all ISO images are 2048-aligned which satisfies this).

#### 3.8.2 Raw HFS

A raw HFS volume image. Identified by the Master Directory Block (MDB) signature `0x4244` at byte offset 1024. May also be a hybrid ISO 9660 + HFS disc (both signatures present).

#### 3.8.3 Image Validation

`files.identify(path)` lists `cd` among the drives that take a file
(`fits`) when it finds:

1. **ISO 9660 signature:** Bytes at offset 32769 (sector 16, byte 1) = `"CD001"` (5 bytes). This is the Primary Volume Descriptor identifier defined by ISO 9660.

2. **HFS signature:** Big-endian uint16 at byte offset 1024 = `0x4244`. This is the drSigWord field of the HFS Master Directory Block.

3. **Floppy rejection:** Images matching floppy sizes (400K, 800K, 720K, 1440K) are rejected — a floppy drive takes them (`fits` lists `floppy`).

4. **Size range:** Typical CD-ROM images are 100 MB to 700 MB. Images outside this range produce a warning but are not rejected.

#### 3.8.4 Unsupported Disc Formats

The real CDU-8002 does **not** support Photo CD, CD-ROM XA, multisession, or CD-i — these features arrived with the later AppleCD 300 series. The emulator does not need to handle these formats. 

#### 3.8.5 Read-Only Enforcement

CD-ROM images are always opened read-only (`image_open_kind` with `IMAGE_KIND_CD` ignores a writable request). The storage engine creates delta and journal file paths but never writes to them. SCSI WRITE commands to the CD-ROM device return CHECK CONDITION with DATA PROTECT sense key.

---

### 3.9 Software Compatibility

#### 3.9.1 Apple CD-ROM Driver Versions

| Version | Era | Vendor Check | Notes |
|---------|-----|-------------|-------|
| AppleCD SC Setup 2.0.1 | System 6 | INQUIRY whitelist only | Added Foreign File Access for ISO 9660, High Sierra, CD-Audio |
| AppleCD SC Setup 3.0.1 | System 6 | INQUIRY whitelist only | **Required** for Mac IIci, IIfx, Portable (IOP architecture) |
| AppleCD SC Setup 3.2 | System 6 | INQUIRY whitelist only | Shipped with SC Plus; supports System 6.0.7, 6.0.8, 7.0 |
| CD-ROM Setup 4.0-4.0.5 | System 7.0+ | INQUIRY whitelist | Added AppleCD 300 support |
| Apple CD-ROM 5.0-5.0.4 | System 7.1+ | INQUIRY whitelist + page 0x30 | Added 4x support |
| Apple CD-ROM 5.3.1 | Mac OS 7.6 | **No vendor check** | Universal driver, works with any SCSI CD-ROM |
| Apple CD-ROM 5.4.2 | Mac OS 8.1 | INQUIRY whitelist + page 0x30 | Re-enabled vendor checks |
| Apple CD/DVD Driver 1.0.1+ | Mac OS 8.5+ | INQUIRY whitelist + page 0x30 | ATAPI + SCSI |

The CDU-8002 identity passes all whitelist checks across all driver versions. The
later drives' identities are the ones their own Apple firmware reports (§3.1.1).

#### 3.9.2 Required Extension Suite

A complete Mac OS CD-ROM installation requires multiple cooperating extensions:

- **Apple CD-ROM** (or equivalent version) — SCSI driver
- **Foreign File Access** — framework for non-HFS filesystem plugins
- **ISO 9660 File Access** — ISO 9660/High Sierra filesystem support
- **High Sierra File Access** — older CD-ROM filesystem standard
- **Audio CD Access** — audio disc recognition and playback

Without Foreign File Access, only HFS-formatted CDs are readable.

#### 3.9.3 A/UX Compatibility

A/UX (Apple's UNIX for 68K Macs) bypasses the Macintosh Toolbox and uses kernel-level SCSI drivers. CD-ROMs appear as block devices at `/dev/dsk/cXdYsZ`.

**Requirements beyond standard Mac OS:**
- 512-byte sector mode switching (section 5.2) — **critical**
- PF=0 MODE SELECT (section 5.3)
- Block descriptor always present (section 5.4)
- Truncated MODE SELECT (section 5.5)

A/UX versions 2.0 through 3.1.1 support CD-ROM. A/UX 3.0+ boots into System 7.0.1 for installation and includes a modified Apple CD-ROM driver on the boot floppy. The CD-ROM is typically at SCSI ID 3.

#### 3.9.4 CD Boot Support

The CDU-8002 supports CD boot on 68030/68040 Macs (Quadra series, LC III, etc.). The following Macs **cannot** boot from CD: Mac Plus, SE, Classic, Mac II, IIx, IIcx, SE/30, Portable.

Requirements for a bootable CD: HFS filesystem, Apple boot driver on disc, compatible System Folder, single-session closed disc. Boot is triggered by holding the C key at startup (or Cmd-Opt-Shift-Delete to skip the internal drive).

**Driver hazard for 68000 Macs:** Apple CD/DVD Driver 1.4+ causes Sad Mac errors on 68000-based machines. Boot CDs targeting the Mac Plus, SE, or Classic should include Apple CD-ROM extension 5.3.1 or 5.3.2 instead.

---

## 4. Object-model / shell surface

The CD-ROM's operations are on `files` and on the SCSI bus's device nodes:

### 4.1 `files.identify(path)`

Validate a CD-ROM image file: `cd` is in its `fits` when the file looks like
a CD-ROM image (ISO 9660, HFS, or Apple Partition Map).  It is the one
identify for every kind of drive, not a SCSI method, and it answers before a
machine exists (`files` is a root service).

Its `kind` is the narrower test an upload of no stated kind (a drop, Home's
Load ROM) files a CD-ROM by: `cd` only when the image holds an ISO 9660
volume (alone or beside a partition map), so a bare HFS or partitioned image
dropped is a hard disk.  The Images panel's CD-ROM section validates with
`fits`.

### 4.2 `machine.scsi.bus.attach_cdrom(path, id)`

Attach a CD-ROM image to the SCSI bus (default SCSI ID 3; the top-level
`machine.attach_cdrom(path)` form attaches to the machine's CD bay on
models that have one). The image is opened read-only. A disc goes into the
drive already at that ID and keeps its model (§3.1.1); a new drive there is the
machine's default model.

### 4.3 `machine.scsi.bus.device[id].eject()`

Eject the medium at the given SCSI ID. Fails if medium removal is
prevented. Raises no UNIT ATTENTION — see §3.3.9. The method takes any SCSI
ID, not only a CD-ROM's, so it doubles as "detach this disk"; the emptied
device then answers NOT READY in its own vocabulary (its family's code for a
CD-ROM, §3.1.1; `0x3A` for anything else).

### 4.4 `machine.scsi.bus.device[id].info`

Display information about the attached device: image path, filesystem
type, image size, current block size, and SCSI ID.

### 4.5 Comparison with the HD path

| Aspect | HD | CD-ROM |
|--------|----|--------|
| Attach | `machine.scsi.bus.attach_hd(path, id)` | `machine.scsi.bus.attach_cdrom(path, id)` |
| Default ID | 0 | 3 |
| Validate | `"hd"` in `files.identify(path).fits` | `"cd"` in `files.identify(path).fits` |
| Read-only | No | Yes |
| Eject | `machine.scsi.bus.device[id].eject()` | `machine.scsi.bus.device[id].eject()` |
| Info | `machine.scsi.bus.device[id].info` | `machine.scsi.bus.device[id].info` |

---

## 5. Checkpointing

A CD-ROM's device record is part of the SCSI bus's block, which is plain
data written whole (`scsi_checkpoint`): its sense state included, so a
save taken between a CHECK CONDITION and the driver's REQUEST SENSE
restores the sense. The disc is its bay's `image` object, saved and
handed back to the slot by the description before the bus loads.

## 6. Testing

- `tests/unit/suites/scsi_cdrom` covers the command set, mode pages, the
  TOC and sense.
- `se30-cdrom`, `iici-cdrom-boot`, `iici-cd-as-hd`, `g3-cd-boot` and
  `image-iso9660` run discs under the Mac OS drivers, A/UX and Open
  Firmware.

## 7. Known debts

None recorded. The disc formats of §3.8.4 are ones the modelled drive
does not read either.

## 8. See also

- [scsi.md](scsi.md): the bus, the 5380 and the hard disk.
- [image_kind.md](../storage/image_kind.md): the CD-ROM medium kind.
- [target-filesystems.md](../vfs/target-filesystems.md): reading ISO 9660 and HFS discs host-side.
