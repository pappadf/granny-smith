# Macintosh Parameter RAM (PRAM): detection, initialization, and format

This document describes how the Macintosh ROM and System software use the
256 bytes of battery-backed PRAM exposed by the 0042 RTC chip — specifically:

1. How a "blank" or corrupted PRAM is **detected**.
2. How the ROM **initializes** PRAM to known defaults when detection fails.
3. The exact **format** in which per-display settings (resolution, pixel
   depth, color/grayscale) are persisted across reboots.

For the chip-level serial protocol used to read and write PRAM bytes, see
[rtc.md](../hardware/rtc.md). This document is concerned with the **logical format**
that the ROM and Mac OS impose on top of those bytes.

The information below applies to the **SE/30** and **IIcx**, both of which
ship the same Universal ROM (checksum `0x97221136`) and therefore follow an
identical PRAM layout. Where machine-specific differences matter (mainly the
location of the built-in video device in the slot space) they are called
out explicitly.

> Throughout this document, **PRAM offset** means the 0..255 byte address
> visible on the chip's serial interface — i.e. the index into our
> `rtc_t::pram[256]` array in [rtc.c](../../../src/core/peripherals/rtc.c). The
> ROM/OS calls these "extended PRAM" or "XPRAM" addresses, since the
> original Macintosh 128K/512K/Plus only exposed 20 bytes through the
> non-extended commands.

## 1. Sources of truth

The format is not officially documented in a single place, but it can be
reconstructed precisely from these sources:

| Source                                                                               | What it covers                                                  |
| ------------------------------------------------------------------------------------ | --------------------------------------------------------------- |
| **Designing Cards and Drivers for the Macintosh Family, 3rd Edition (1992)**, ch. 8–9, pp. 5083, 5283, 5383 | Authoritative spec for slot PRAM and video-mode storage         |
| **SE/30 Universal ROM** — `INIT_PRAM` at `$40800478`, `SCSI_MGR_INIT` at `$40826636` | ROM-side validation hooks (`_InitUtil`, SCSI XPRAM word)        |
| **Inside Macintosh: Operating System Utilities** — Parameter RAM chapter            | Original 20-byte layout (Mac 128K..Plus); still used as the low region of XPRAM |

## 2. Two-region PRAM model

The 256-byte PRAM is partitioned into two logical regions, each protected by
its **own independent validity token**:

```
+----------------------------------------------------------------+
|  Offset      Region                                            |
+----------------------------------------------------------------+
|  $00..$13   "Old" / "low" 20-byte PRAM                         |
|              (Inside Macintosh I "Parameter RAM" — original    |
|              Mac 128K layout, still maintained for back-compat)|
|              Validity: byte at $00 must equal $A8              |
+----------------------------------------------------------------+
|  $14..$FF   "Extended PRAM" (XPRAM) — 236 bytes                |
|              Includes slot PRAM, Start Manager defaults,       |
|              system-config bytes                               |
|              Validity: 4 bytes at $0C..$0F must equal 'NuMc'   |
+----------------------------------------------------------------+
```

**Logical view vs. physical layout — there is NO overlap.** The `$00..$13`
addresses above are the **logical** offsets used by `_ReadParam` /
`_WriteParam` (the 20-byte SysParam record) and by the byte-addressed
`_ReadXPRam` / `_WriteXPRam` view. They are *not* the physical RTC PRAM
addresses. In the logical SysParam record the 'NuMc'-bearing bytes
(`$0C..$0F` = app-font / auto-key / printer) appear to sit "inside" the
20-byte region, which historically led to the belief that 'NuMc' overwrites
them. **It does not.** On the **extended RTC** (256-byte chip — Plus, SE,
SE/30 and the whole Mac II family) the legacy one-byte PRAM commands map the
20-byte block onto *non-contiguous* physical bytes:

| legacy group (cmd) | logical SysParam bytes | physical PRAM bytes |
|---|---|---|
| group "B" (`z1aaaa01`, 16 bytes) | `$00..$0F` | **`$10..$1F`** |
| group "A" (`z010aa01`, 4 bytes)  | `$10..$13` | **`$08..$0B`** |

The XPRAM 'NuMc' signature lives at **physical** `$0C..$0F`, which the legacy
20-byte path never reaches — it falls in the gap between the two groups. So
`SPClikCaret` (caret/double-click) lands at physical `$08..$09`, `SPKbd`
(auto-key) at physical `$1E`, the app font at physical `$1C..$1D`, and 'NuMc'
at physical `$0C..$0F` — all distinct. The validity signature and the
keyboard/caret/font settings coexist with no collision (matching real
hardware: a Mac keeps monitor depth *and* keyboard repeat at once).
Pre-Plus RTCs (128K/512K — not emulated here) have only the 20-byte chip and
pack group "B" at `$00..$0F` / group "A" at `$10..$13`, with no XPRAM and no
'NuMc'. See `rtc.c` `legacy_pram_addr()` and `rtc_init(..., extended)`.

> **Emulator note.** Granny Smith originally modelled the legacy block at the
> *pre-Plus* contiguous physical layout (`$00..$13`) for every machine, so
> 'NuMc' at physical `$0C..$0F` did collide with `SPKbd`/`SPFont`/`SPClikCaret`.
> On the IIcx/IIfx (which stamp 'NuMc' to seed the boot video mode) that
> corrupted the SysParam bytes — strobing caret, impossible double-click,
> wrong key-repeat, wrong app font. Fixed by mapping the extended-RTC legacy
> groups to `$10..$1F` / `$08..$0B`.

Both validity tokens are **literal byte patterns**, not checksums. The ROM
makes no attempt to checksum or CRC the PRAM — bit rot or a partial write
will simply leave the validity byte/word intact and the rest may be junk.
This is by design; the per-slot PRAM has its own change-detection mechanism
described in §6.

## 3. Validity-byte detection on cold boot

The full detection-and-repair logic lives in `_InitUtil` (A-trap `$A03F`),
implemented in the OS's `_InitUtil`. The ROM dispatches into it
from the post-PMMU init sequence at `$40800478`.

The relevant excerpt, with offsets annotated:

```asm
InitUtil    CLR.W   -(SP)               ; assume PRAM was OK
            BSR     InitCPHardware      ; clock-chip-specific init
            LEA     SysParam,A1         ; A1 = $0308 (low-mem mirror of $00..$13)
            BSR     ReadPram            ; read all 20 low PRAM bytes
            BSR     ReadTime
            MOVEQ   #0,D0
            CMP.B   #$A8,(A1)           ; *** STEP 1: validity byte at $00 ***
            BEQ.S   CkNewPram           ; valid → skip low-PRAM rewrite
            MOVE.W  #PRInitErr,(SP)     ; remember "had to reset"
            ; rewrite all 20 bytes from PRAMInit table
            MOVEQ   #4,D1
            LEA     PramInit,A0
@1          MOVE.L  (A0)+,(A1)+
            DBRA    D1,@1
            BSR     WritePram           ; flush back to clock chip
CkNewPram   BTST    #6,HWCfgFlags       ; new clock chip present?
            BEQ.S   ClkXit              ; no → done (Mac Plus etc.)
            LEA     GetParam,A0
            MOVE.L  #$4000C,D0          ; offset $0C, count 4
            _ReadXPRam
            MOVE.L  #'NuMc',D1          ; $4E754D63
            CMP.L   (A0),D1             ; *** STEP 2: XPRAM signature at $0C..$0F ***
            BEQ.S   ClkXit              ; valid → skip XPRAM rewrite
            MOVE.W  #PRInitErr,(SP)
            MOVE.L  D1,(A0)             ; write 'NuMc' validator
            MOVE.L  #$4000C,D0
            _WriteXPRam
            ; zero XPRAM[$20..$24..$28..$2C..$30..$34..$38..$3C] in 4-byte stripes
            ; (the actual loop walks D1=32..28 with ADDQ.B #4 — wraps at 256)
            ; copy 20 bytes of PRAMInitTbl into XPRAM[$76..$89]
            MOVE.L  #$00140076,D0
            _WriteXPRam
            ; write Memory-Manager flags default ($80) at $8A
            LEA     MMFlags,A0
            MOVE.B  #MMFlagsDefault,(A0)
            MOVE.L  #MMPRAMloc,D0
            _WriteXPRam
ClkXit      MOVE.W  (SP)+,D0
            BNE.S   @1                  ; non-zero → "had to reset"
            BSET    #5,HWCfgFlags       ; bit 5 = "PRAM was already valid"
@1          EXT.L   D0
            RTS
```

Two points worth stressing:

1. **The two checks are independent.** The low-PRAM rewrite happens iff
   `[$00] != $A8`; the XPRAM rewrite happens iff `[$0C..$0F] != 'NuMc'`.
   Either can trigger without the other.
2. **`HWCfgFlags` bit 5** is set by the ROM at boot to record "PRAM was
   already valid when we found it." Drivers and the Start Manager check
   this bit to decide whether to trust other PRAM-derived state (e.g.
   whether the saved video mode is reliable or should fall back to
   defaults).

Beyond `_InitUtil`, the SE/30 ROM also performs a third, narrower
validation on the SCSI configuration word at XPRAM `$02..$03`, run from
`scsi_mgr_init` at ROM `$40826636`:

```asm
MOVE.W (A7),D0          ; D0 = XPRAM[$02..$03] read by _ReadXPRam
ANDI.W #$7878,D0        ; mask reserved bits
CMPI.W #$4848,D0        ; expected pattern
BEQ.S  valid
MOVE.W #$4F48,(A7)      ; default: host ID 7, no-reset bit set
_WriteXPRam
```

This is a **field-level** sanity check rather than a region-level
validator — it protects the SCSI host-ID byte against a partial write,
even when the surrounding PRAM passes the `$A8` / 'NuMc' tests.

### Empirical confirmation

We verified the validity-byte mechanism against our emulator. Starting
the SE/30 from a cold-zeroed PRAM (an `rtc_init` with no defaults, as the
machine was built before §8; [rtc.c](../../../src/core/peripherals/rtc.c)) and running the ROM through
`_InitUtil`:

```
$ rtc.pram_read 0x10       → 0xA8        ; SysParam validity byte (physical $10, §2)
$ rtc.pram_read 0x0c..0x0f → 4E 75 4D 63 ; 'NuMc' XPRAM signature
$ rtc.pram_read 0x76..0x7b → 00 01 FF FF FF DF
$ rtc.pram_read 0x8a       → 0x00        ; MMFlags as this ROM writes it
```

The values match `PRAMInit[$00]`, `'NuMc'` and the first six bytes of
`PRAMInitTbl`.  MMFlags is **not** the `$80` the System source's
`MMFlagsDefault` names: every 68k ROM measured writes `$00` (the AV and PDM
ROMs `$05`, §4.3).  (This section used to say `$00` for the validity byte and
`$80` for MMFlags; the first was the logical offset read as physical, the
second the source constant rather than the measurement.)

### Measured per ROM family

Each ROM booted from all-zero PRAM with no media, and the bytes its own cold
init wrote read back (2026-09):

| ROM family | XPRAM token | `$76..$89` (PRAMInitTbl) | `$8A` MMFlags |
|---|---|---|---|
| Plus | `'Bugs'` | not written | `$00` |
| II / IIx / IIcx / SE/30, IIfx, Q700 / Q900, Q950 | `'NuMc'` | `00 01 FF FF FF DF`, rest 0 | `$00` |
| IIci, IIsi | `'NuMc'` | the same, plus `$81 = $80` (default video device = built-in) | `$00` |
| Q840AV / Q660AV | `'NuMc'` | standard | `$05` |
| 6100 / 7100 / 8100 (PDM) | `'NuMc'` | standard | `$05` |

`$01` stays `$00` through the init; the Start Manager sets bit 6 later, during
its startup-drive wait.  These tables are what a machine is built with (§8).

## 4. Default values written when validity fails

### 4.1 Low PRAM defaults (`PRAMInit`, 20 bytes, written into `$00..$13`)

The default values:

| Offset | Bytes      | Field                           | Default value                       |
| ------ | ---------- | ------------------------------- | ----------------------------------- |
| $00    | 1          | Old-PRAM validity byte          | `$A8`                               |
| $01    | 1          | AppleTalk node hint, modem port | `$00`                               |
| $02    | 1          | AppleTalk node hint, printer port | `$00`                             |
| $03    | 1          | Serial port use flags           | `(0<<4) | (0<<0)` = neither port in use |
| $04..$05 | 2 (word) | Port A config                   | 2 stop, no parity, 8 data, 9600 baud |
| $06..$07 | 2 (word) | Port B config                   | 2 stop, no parity, 8 data, 9600 baud |
| $08..$0B | 4 (long) | Alarm time                      | `$00000000` (midnight, 1 Jan 1904)   |
| $0C..$0D | 2 (word) | Application font number − 1     | `Geneva − 1` = 2                     |
| $0E    | 1          | Auto-key threshold / rate       | high nibble = 24/4, low = 6/2        |
| $0F    | 1          | Printer connection              | `$00` (printer port)                 |
| $10    | 1          | Alarm enable / mouse track / volume | bit 7 = 0, bits 5..3 = 3, bits 2..0 = 3 |
| $11    | 1          | Double-click / caret blink ticks | high nibble = 32/4, low = 32/4      |
| $12    | 1          | Disk-cache size in 32 KB blocks | `3` (= 96 KB)                        |
| $13    | 1          | Misc bits (color desktop, mouse scaling, cache active, preferred boot, menu blink) | `(1<<7)|(1<<6)|(0<<5)|(0<<4)|(3<<2)` |

The last four bytes are the ones the ROMs disagree on.  Measured by booting
each ROM from a blank store and reading SysParam back after its `PRAMInit`
(`$00..$0F` came back identical everywhere, the table above):

| ROMs | `$10` | `$11` | `$12` | `$13` |
| ---- | ----- | ----- | ----- | ----- |
| Plus, SE/30, IIx, IIcx | `$03` | `$88` | `$00` | `$4C` |
| IIci, IIsi, IIfx, Quadra 700 / 900 | `$13` | `$88` | `$00` | `$4C` |
| Quadra 950, Quadra 840AV / Centris 660AV | `$13` | `$88` | `$00` | `$CC` |
| Power Macintosh 6100/7100/8100, 7500/8500/9500 (NVRAM XPRAM) | `$1B` | `$88` | `$03` | `$CC` |
| Power Macintosh G3 (NVRAM XPRAM) | `$1B` | `$88` | `$08` | `$CC` |

The Network Server ROM runs no Mac OS and writes no SysParam.  The emulator
keeps these per ROM (`pram_defaults_t.sysparam`) and the seeding step
writes them, valid, around the bytes it chooses (§8) — the serial-port use
byte `$03` (AppleTalk) and the mouse tracking: written into an invalid block
they would be overwritten by the ROM's own `PRAMInit`.

Note that `$0C..$0F` here are *logical* SysParam offsets (app-font /
auto-key / printer). They are **not** overwritten by the 'NuMc' signature:
on the extended RTC the legacy block maps to *physical* `$08..$0B` / `$10..$1F`,
while 'NuMc' occupies *physical* `$0C..$0F` (see §2). The two never collide.

### 4.2 Start Manager defaults (`PRAMInitTbl`, 20 bytes, written into `$76..$89`)

The default values:

| Offset    | Bytes | Field                                 | Default value           |
| --------- | ----- | ------------------------------------- | ----------------------- |
| $76       | 1     | Reserved                              | `$00`                   |
| $77       | 1     | Default OS                            | `$01`                   |
| $78..$7B  | 4     | Default boot device                   | `$FFFFFFDF`             |
| $7C..$7D  | 2     | Sound alert ID                        | `$0000`                 |
| $7E       | 1     | Hierarchical menu display flag        | `$00`                   |
| $7F       | 1     | Hierarchical menu drag flag           | `$00`                   |
| **$80..$81** | **2** | **Default video device (slot/sRsrc)** | `$0000`             |
| $82..$87  | 6     | Default highlight color (RGB16×3)     | `$00 × 6` (black)       |
| $88..$89  | 2     | Reserved                              | `$0000`                 |

The remaining XPRAM region is **stripe-zeroed** by the same routine: the
loop walks an 8-byte address window from $20
upward in 4-byte writes, ensuring there is no stale junk left over from a
previously-installed card configuration. The slot PRAM region (`$46..$75`,
see §5) is included in this zero pass — slot PRAM is then re-populated by
the Slot Manager later during boot, when each card's `BoardID` is matched
against PRAM.

### 4.3 Memory Manager flags (1 byte at `$8A`)

Written explicitly after the table copy, because it is the only XPRAM
default that is non-zero outside the `$76..$89` range:

```asm
LEA     MMFlags,A0
MOVE.B  #MMFlagsDefault,(A0)   ; default = $80
MOVE.L  #MMPRAMloc,D0          ; offset $8A, length 1
_WriteXPRam
```

The System source names `MMFlagsDefault = $80`, but that is not what the ROMs
write: measured, every 68k ROM writes `$00` and the AV and PDM ROMs `$05` (the
table in §3).  On a Power Macintosh **bit 5** is the Memory control panel's
Modern Memory Manager switch; on blank MMFlags Mac OS 8.1 sets it itself and
soft-restarts (the "double boot"), and 7.5 and 8.1 both leave it set once
booted (7.5: `$65`), which is why the PDM construction default carries it
(§8).

**Bit 0 selects 24- vs 32-bit addressing** (measured 2026-07-28 on the IIfx and
the IIci). Seed it *before* the boot and the System comes up in that mode:

| `$8A` seeded | `MMU32bit` after boot |
| ------------ | --------------------- |
| `$01`        | `1` — 32-bit          |
| `$04`        | `0` — 24-bit          |
| not seeded   | `0` — 24-bit          |

System 7.6 writes `$05` once booted (bit 0 plus bit 2), so `$01` is the minimal
value that selects the mode rather than a guess.

**7.6 and later need 32-bit addressing.**  Booted from a store whose bit 0 is
clear, 7.6 (IIci) and 8.1 (IIfx) write `$05` and restart: the second startup
chime of a first boot, with valid PRAM throughout (measured 2026-10-05).  From a
store already holding `$05` they boot once.

The seed only takes while the **XPRAM token is present** (§3): without it the
ROM's `PRAMInit` rewrites `$8A` during boot — a poked value reads back `$00`
afterwards — so the byte looks inert and a real selector can be mistakenly
ruled out. That is exactly what happened during the integration-test rework,
where MMFlags was written up as "ruled out by measurement" on the strength of
an unstamped poke.  A machine is now built with the token (§8), so a poke
after `machine.boot` takes.

(Stamping the token by hand used to suppress the ROM's default startup-device
init too, which broke a SCSI boot — the machine parked on the blinking "?"
floppy.  The construction defaults carry the Start Manager table with the
token, so that trap is gone.)

Selecting the mode is not the same as the System tolerating it: forcing 32-bit
under System 7.0.1 (the Disk Tools media) sets `MMU32bit = 1` and then Sad Macs
with `$0000000F / $00000001`, identically on the IIfx and the IIci, while 7.6
boots 32-bit normally on the same IIci.

## 5. Full PRAM memory map after a successful boot

Combining the low-PRAM defaults, the XPRAM signature, the StartMgr block,
the slot PRAM area (§6), and the SCSI XPRAM bytes:

```
Offset    Bytes  Region / Field
-------   -----  -------------------------------------------------------------
$00       1      Old-PRAM validity byte ($A8)
$01..$02  2      AppleTalk node hints (modem, printer)
$03       1      Serial port use flags
$04..$07  4      Serial Port A and B config words
$08..$0B  4      Alarm time (Mac-epoch seconds)
$0C..$0F  4      XPRAM validity signature 'NuMc' ($4E754D63)
                 (overlays bytes that the original 20-byte map called
                 application-font / auto-key / printer / misc)
$10..$13  4      Misc low-PRAM bits (alarm, mouse, volume, blink, cache, ...)
$14..$1F  12     Reserved / extended low-PRAM continuation
$02..$03  2      *** Note: SCSI XPRAM word lives at offsets $02..$03 in
                     XPRAM coordinates per Designing Cards & Drivers; on the
                     SE30 ROM this is read with offset=$0002, count=2
                     and validated separately. See §3 last block. ***
$20..$45  38     Reserved / general XPRAM
$46..$75  48     Slot PRAM area (six 8-byte sPRAMRec slots) — see §6
$76..$89  20     Start Manager / Sound / Menu / Default-video / Hilite block
$8A       1      Memory Manager flags ($80)
$8B..$FF  117    Reserved / cdev-private / app-defined
```

The slot PRAM region exactly fills `$46..$75` (48 bytes = 6 slots × 8 bytes),
abutting the StartMgr block at `$76`. The 12 bytes between $14 and $1F and
the 38 bytes between $20 and $45 are scratch space used by various OS
components (network drivers, AppleTalk extended state, etc.) and are not
part of the validated layout.

## 6. Per-slot video PRAM — resolution and pixel depth

This is where the per-display state lives. **All** persistent video mode
information (resolution, pixel depth, which card holds the boot screen) is
written through the **Slot Manager**, not the bare RTC PRAM traps, and
follows the layout defined in *Designing Cards and Drivers*, ch. 8 §
"sPRAMInit" and ch. 9 § "Saving the Default Mode".

### 6.1 Slot PRAM region

The slot PRAM record (`sPRAMRec`):

```asm
sizeSPRAMRec    EQU     8       ; size of an sPRAM record
smPRAMTop       EQU     $46     ; PRAM offset of the start of slot PRAM
FirstPRAMSlot   EQU     $9      ; lowest slot that has its own PRAM record
sFirstSlot      EQU     $9      ; lowest slot supported
sLastSlot       EQU     $E      ; highest slot supported
```

Six 8-byte records are allocated contiguously from PRAM offset `$46`,
covering slots `$9..$E`:

| PRAM offset | Slot | Notes                                                        |
| ----------- | ---- | ------------------------------------------------------------ |
| `$46..$4D`  | `$9` | First slot. On SE/30: built-in 1-bit video pseudo-slot. On IIcx: physical NuBus slot $9. |
| `$4E..$55`  | `$A` | NuBus slot $A (also PDS on SE/30)                            |
| `$56..$5D`  | `$B` | NuBus slot $B                                                |
| `$5E..$65`  | `$C` | NuBus slot $C                                                |
| `$66..$6D`  | `$D` | NuBus slot $D                                                |
| `$6E..$75`  | `$E` | NuBus slot $E                                                |

#### SE/30 specifics

The SE/30 has **no programmable video device**: the built-in 9″ display is
a fixed 512×342 1-bit framebuffer scanned out of main RAM by the GLUE
ASIC. There is no CLUT, no depth control, and no real video driver in
the System file. To make the Slot Manager and `_InitGraf` happy, however,
the SE/30 ROM (and our `tests/data/roms/builtin-se30-video-4f71ff1a.vrom` declaration ROM)
exposes the built-in display as a **pseudo-slot at slot $9** with a
single mode-list entry (`spID = $80`, 1 bpp, 512×342). The 8-byte
sPRAMRec at `$46..$4D` is therefore real and is maintained by the Slot
Manager exactly like any other slot's PRAM, but on a stock SE/30 only
two of the six user bytes ever vary in practice:

- byte 2 (depth): always `$80` (the only depth this card advertises)
- byte 3 (mode):  always `$80` (the only resolution)

Bit-rot or a card-swap will still trigger the BoardID re-init in §6.5,
which simply rewrites both back to `$80`.

A SE/30 PDS card with a real video controller (e.g. SuperMac Spectrum/24
PDQ) lives in slot $A or higher and exercises the full PRAM mechanism
described below.

#### IIcx specifics

The IIcx has **no built-in video at all**. All video on a IIcx comes
from an Apple-supplied or third-party NuBus card installed in one of
slots `$9..$E`. The IIcx model's slot default, which every IIcx
integration test gets unless it picks another card (asserted in
[tests/integration/boot-config](../../../tests/integration/boot-config/test.lua)),
is the **Apple Macintosh Display Card 8•24** (Apple
codename "JMFB", declaration ROM `mdc-8-24-revb-d1629664.vrom`,
[src/core/peripherals/nubus/cards/jmfb.c](../../../src/core/peripherals/nubus/cards/jmfb.c)).
That card is multi-mode and multi-depth (1/2/4/8/16/24 bpp, multiple
resolutions selected by the connected monitor's sense lines), so its
sPRAMRec exercises both byte 2 (depth) and byte 3 (resolution) — this
is the case the V8/DAFB/CSC/Sonora driver excerpt in §6.3 illustrates.

Both machines run the same Slot Manager code path
and the same `_InitUtil` low-PRAM / XPRAM validators (§3) — the PRAM
mechanism does not vary between the two. Only the *contents* of the
slot $9 sPRAMRec differ in their typical range of values.

### 6.2 sPRAMRec layout (8 bytes per slot)

From *Designing Cards and Drivers*, p. 5083, and confirmed by the
RBV / Tim / V8 / DAFB / CSC / Sonora video drivers:

```
+------+------+----------+----------+----------+----------+----------+----------+
| byte |  0   |    1     |    2     |    3     |    4     |    5     |    6     | 7
| name |  BoardID (word) | VendorUse1| VendorUse2| VendorUse3..6 (driver-private) |
+------+------+----------+----------+----------+----------+----------+----------+
        \_______ ______/  \____ ___/ \____ ___/ \________________ ________________/
                V              V          V                      V
        Slot Manager       For video  For video        Driver-private 4 bytes:
        BoardID match      cards: spID cards: spID    typically gamma directory
        (cannot be         of the     of the active    selection, sense-line
        modified by app)   pixel-     mode (=video      latch state, luminance
                           depth      timing or         flag, etc. Layout is
                           sResource  resolution        per-driver. NOT
                           (1/2/4/8/  family)           validated by the OS.
                           16/32 bpp)
```

| Byte | Width | Name        | Authoritative writer                  | Meaning                                                      |
| ---- | ----- | ----------- | ------------------------------------- | ------------------------------------------------------------ |
| 0..1 | word  | `BoardID`   | Slot Manager (`InitsPRAM`)            | Copy of the card's board sResource `BoardId` field. Used as a "card has been swapped / PRAM is for a different card" detector. The Slot Manager — never an application — is the only thing that writes this. |
| 2    | byte  | `VendorUse1`| **System (Monitors cdev)** — reserved by the OS for video sResources | spID of the **pixel-depth** sResource currently in effect on this card. Standard mode-list values: `$80` = 1 bpp, `$81` = 2 bpp, `$82` = 4 bpp, `$83` = 8 bpp, `$84` = 16 bpp direct, `$85` = 24/32 bpp direct. |
| 3    | byte  | `VendorUse2`| Video driver (via control selector 9, `SetDefaultMode`) | spID of the **mode-list** sResource currently in effect — this picks the timing / resolution on multi-resolution cards. `$80` is always the default mode for the card; `$81`+ are alternates (different resolutions, different sense-line monitors, etc.). |
| 4..7 | 4     | `VendorUse3..6` | Video driver — driver-private  | Layout is per-card. Common uses: gamma table directory entry, sense-line latch state, page-mode persistence, accelerated-cursor state. **Not** color/grayscale (see §6.4). |

The reservation of byte 2 for the system is explicit in the *Designing
Cards & Drivers* spec (p. 5083, emphasis from the original):

> "Each NuBus slot has 8 bytes of dedicated PRAM. The first 2 bytes
> cannot be modified and always contain the card's BoardID. Normally,
> the other 6 bytes are reserved for the use of the device; but with
> video devices, the **VendorUse1 field (byte 2) of the slot's PRAM is
> reserved by the system to hold the spID of the slot resource
> describing the last screen pixel depth that this card was set to**.
> The InitGDevice call passes this value to the driver's SetMode
> routine to set the proper hardware pixel depth and uses this value to
> determine the default color table for this depth. The Monitors
> Control Panel device sets byte 2."

### 6.3 How a video driver reads and writes the mode bytes

The exact sequence is identical across every in-tree multi-mode video
driver (V8, DAFB, CSC, Sonora, RBV) — `_sReadPRAMRec` to fetch the
8-byte record, mutate byte 2 or byte 3, `_SPutPRAMRec` to write it
back. We use the **V8 driver** as the canonical example because it is
the simplest multi-mode driver pattern and its implementation maps
directly onto how the Apple Display Card 8•24 (JMFB, the IIcx's video
card in our integration test) and any third-party
SE/30 PDS video card behave.

Control selector 9 (`SetDefaultMode`) is implemented as:

```asm
V8SetDefaultMode
            WITH    spBlock
            SUBA    #spBlockSize,SP             ; allocate spBlock on stack
            MOVE.L  SP,A0
            MOVE.B  dCtlSlot(A1),spSlot(A0)     ; slot number from the DCE
            CLR.B   spExtDev(A0)
            SUBA    #SizesPRAMRec,SP            ; allocate 8-byte sPRAMRec
            MOVE.L  SP,spResult(A0)             ; spResult points to it
            _sReadPRAMRec                       ; read the 8 bytes
            MOVE.B  csMode(A2),3(SP)            ; *** byte 3 = new mode spID ***
            MOVE.L  SP,spsPointer(A0)
            _SPutPRAMRec                        ; write the 8 bytes back
            ADDA    #SizesPRAMRec+spBlockSize,SP
            BRA     V8CtlGood
```

`V8GetDefaultMode` (status selector 9) is the symmetric read:

```asm
V8GetDefaultMode
            ; ... allocate spBlock + sPRAMRec ...
            _sReadPRAMRec
            MOVE.B  3(SP),csMode(A2)            ; return byte 3 to caller
```

The Monitors cdev calls these selectors. The corresponding update of byte
2 (pixel depth) goes through the OS-level `SetEntries` path: when Monitors
changes pixel depth, it calls the driver's `SetMode` (control selector 2)
to switch the hardware, which writes byte 2 of the slot's sPRAMRec via the
Slot Manager `_SPutPRAMRec` trap as part of confirming the new mode.

> Single-mode drivers (the SE/30 built-in pseudo-slot, the original
> Apple Macintosh II Video Card / TFB / Tim) deliberately *don't*
> implement selector 9: they dispatch `SetDefaultMode` to a "control bad" stub on the grounds
> that "TIM only has one video sRsrc and it's already set." Their
> `GetDefaultMode` simply returns the slot ID as the mode.
> The slot's sPRAMRec still exists and still has byte 2 set to the
> single supported depth, but byte 3 is never touched by the driver
> itself — only by the Slot Manager during BoardID-mismatch re-init.

### 6.4 Color vs. grayscale is **not** stored in PRAM

This surprised us during research, so it is worth being explicit:

The `SetGray` driver call (control selector 6, `csMode = 0` color /
`csMode = 1` luminance-mapped grayscale) flips an in-RAM driver flag —
typically a single bit in the driver's private `GFlags` storage — and
nothing else. The pattern is identical across every multi-mode driver;
this excerpt happens to be from the IIci's RBV driver (used here only
because it has the most readable `GFlags` example — neither SE/30 nor
IIcx uses RBV):

```asm
SetGray     BTST    #IsMono,GFlags(A3)       ; mono-only monitor?
            BEQ.S   @1
            MOVE.B  #1,csMode(A2)            ; force on for mono devices
@1          MOVEQ   #0,D1                    ; bit-field offset for GrayFlag
            BSR.S   SetIntCom                ; sets the bit in GFlags(A3)
            BRA     CtlGood
```

The V8 driver, the JMFB / Apple Display Card 8•24 driver running on
the IIcx in our integration tests, and every other multi-mode driver
all do the same thing — it's the universal Mac video-driver convention.

The persistence of color-vs-grayscale across reboots is instead handled
by the **'scrn' resource in the System file**, which the Start Manager
reads at `_InitGraf` time. *Designing Cards & Drivers* p. 5536:

> "An `_InitGraf` call then causes the 'scrn' screen configuration
> resource to be read from the System file. This resource includes
> information about the size and orientation of the different monitors
> configured into the system, including their last video mode (pixel
> size), color table, and gamma table."

Practical consequence for this emulator: erasing PRAM (clearing $A8 / 'NuMc')
will reset resolution and pixel depth, but the Mac OS's *color/grayscale*
preference and the explicit color-table contents will survive in 'scrn' as
long as the System file does. Conversely, replacing the System file or
booting a different system will reset color/grayscale even if PRAM is
intact.

### 6.5 Card-change detection (the per-slot validity mechanism)

The slot PRAM has no `$A8`-style validity byte. Instead, the Slot Manager
treats the **first word (BoardID) as the validity token**: it must equal
the value advertised by the card currently in the slot.

`InitsPRAM` runs once per slot during boot:

```
1.  Read the 8-byte sPRAMRec from PRAM.
2.  Read the BoardId field from the slot's actual board sResource
    (in the card's declaration ROM).
3.  If BoardID-in-PRAM == BoardID-in-ROM → leave PRAM alone.
    Saved depth (byte 2) and mode (byte 3) are now considered valid
    and will be honored by the StartMgr / driver.
4.  Otherwise (slot is empty, card has changed, or PRAM is blank):
    a.  If the card declares a PRAMInitData sResource:
            read 6 bytes of card-specific defaults from the ROM;
            prepend the new BoardID; write all 8 bytes back.
    b.  Otherwise:
            write [new_BoardID, 0, 0, 0, 0, 0, 0, 0] —
            i.e. force depth/mode back to "card default".
5.  Update the sInfoRecord state to statePRAMInit ($02).
```

This is what *Designing Cards & Drivers* p. 4896 means by "connecting to
a different monitor or changing the amount of frame buffer RAM on a card
may cause PRAM to become invalid. If you physically move the card to a
different slot, this will cause the PRAM to become invalid as well": each
of those changes alters the card's effective BoardID (e.g. by changing
the sense-line response or the card's chip-IDs that feed BoardID), and
the per-slot match in step 3 then fails.

## 7. The "default video device" pointer

PRAM `$80..$81` (set in §4.2) is the global pointer that tells the Start
Manager which slot's video card holds the **boot screen** — the one that
draws the happy-Mac icon and runs `_InitGraf`. It is independent from the
per-slot mode bytes: byte 2/3 of slot N's sPRAMRec say "what mode card N
should boot in"; `$80..$81` says "which card N is the boot card."

When `$80..$81` is the default `$0000`, the Start Manager picks the first
video sResource it finds during slot scan. The Monitors cdev's "Identify
Monitors" / "Drag the menu bar" UI is what writes a non-zero value here,
encoding the chosen slot and sResource ID (high byte = slot, low byte =
sResource ID, per the Start Manager source).

> The Start Manager then validates that choice on every boot — if the
> card identified by `$80..$81` is missing or fails its BoardID check,
> the StartMgr falls back to scanning slots in numerical order. This is
> the second layer of the "PRAM became invalid because the card moved"
> behavior.

## 8. Summary — what this means for the emulator

**A machine is built with PRAM that has booted before** (`rtc.h`
`pram_defaults_t`; the tables are
[`pram_defaults.c`](../../../src/machines/runtime/pram_defaults.c)).  A real
Mac's PRAM is battery-backed and almost never blank; ours is created with the
machine, so at construction the RTC writes:

- the ROM family's **XPRAM token** at `$0C..$0F` (`'NuMc'`; the Plus's is
  `'Bugs'`), so `_InitUtil` keeps the rest of XPRAM;
- its **Start Manager table** at `$76..$89` (§3, "Measured per ROM family"):
  default OS Macintosh, startup device SCSI id 0;
- its **MMFlags** at `$8A` as the ROM writes it, plus what a booted System
  leaves set (bit 5 on the PDM family, §4.3);  the configuration's
  **addressing** option (below) then sets or clears its 32-bit bit;
- **`$01` bit 7**, the Start Manager's "no dynamic startup-drive wait" — a
  deliberate departure from a factory-fresh chip, whose first boot waits up
  to 20 s for drives to spin up (and on the single-Curio PDM machines always
  to the end, because its poll cannot succeed).  A row that wants the wait
  path clears the bit after construction and keeps the token.  On a 68k
  machine, a medium put in the configuration's startup bay before the first
  instruction clears it again (`machine_startup_medium_inserted`,
  `config_seed.c`): the IIx-family ROM (SE/30, IIx, IIcx) reads block 0 of
  each SCSI ID once, the power-on UNIT ATTENTION fails that read, and only
  the wait retries the internal disk — without it a bootable CD at a higher
  ID boots instead of the disk "Start up from" names.  With the disk there
  the wait ends as soon as its driver is in the drive queue.

The **SysParam block is left invalid** at construction (its validity byte,
physical `$10`, is not `$A8`); the seeding step below writes it valid, with
the family's own measured defaults (§4.1).  A checkpoint restores over all of it; the Open
Firmware machines start from zero until their NVRAM partition format is
modelled.

The startup device is a core setter, `machine.rtc.pram.boot_device = <SCSI
id>` (`$77` and the `$78..$7B` driver refnum `-(33 + id)`); the web page
sets it to the disk it attached.  `machine.rtc.pram.validate` re-stamps the
family's XPRAM token and nothing else — it used to write `$A8` to physical
`$00`, which is a reserved XPRAM byte, not the SysParam validity byte.

The **configuration** chooses some records, and the seeding step
(`config_seed.c`) writes them once, when the machine is built: the startup
device, AppleTalk, each display's startup video mode (its slot record), the
**mouse tracking** and the **addressing mode**.  The mouse tracking is not a
configuration option: the seed always writes SysParam `$10` bits 5..3 = 0
("Very Slow", the `'mcky'` table with no acceleration threshold) and clears
`$13` bit 6 (the older mouse scaling, the Plus ROM's `CrsrScale`).  The ROMs'
own tracking 0..3 with scaling on is far too fast behind a host pointer that
is already accelerated; the guest's Mouse control panel changes it as usual.  `options.addressing` (`24` / `32`) exists on every
Macintosh whose PRAM family runs both modes (`pram_defaults_t.addressing`):
the SE/30, IIx and IIcx (whose ROM is not 32-bit clean: 32-bit needs MODE32),
the IIci, IIsi, IIfx, Quadra 700/900/950 and the AV Quadras.  Its default is
the ROM's own mode — 24-bit, 32-bit on the AV.  `32` writes `$05` (as a System
booted 32-bit leaves it, so 7.6 and later boot once); `24` clears bit 0.

To **seed** anything else on top, poke it after `machine.boot`, before the
machine runs:

```python
# The token and the Start Manager table are already there.

# 3. SCSI XPRAM word at $02..$03 — host ID 7, no-reset bit set (the ROM
#    repairs this field itself; see §3)
pram[0x02:0x04]       = b'\x4F\x48'

# 4. Per-slot video — slot $9
#    On SE/30: built-in 1-bit pseudo-slot (only valid depth/mode is $80).
#    On IIcx:  first NuBus card; for the Apple Display Card 8•24 (JMFB)
#              the depth byte should match a depth advertised by
#              mdc-8-24-revb-d1629664.vrom (e.g. $80=1bpp, $81=2bpp, $82=4bpp,
#              $83=8bpp) and the mode byte should match a mode-list
#              entry advertised by the same vrom.
slot9 = 0x46
pram[slot9 + 0:2]     = card_board_id_word    # must match the card!
pram[slot9 + 2]       = 0x80                  # depth spID
pram[slot9 + 3]       = 0x80                  # default mode-list spID
pram[slot9 + 4:8]     = b'\x00\x00\x00\x00'

# 5. Default boot video — slot $9, sRsrc whatever-the-first-video-is
pram[0x80:0x82]       = b'\x09\x80'           # high byte=slot, low byte=sRsrc id
```

Skipping step 4's BoardID match means the Slot Manager will reset that slot's
mode bytes to the card defaults during boot.  (The video cards do this
themselves for a mode picked in the New Machine dialog: they write only the
slot record; the token and the table are the RTC's.)

## 9. Empirical findings — IIcx + Apple Display Card 8•24 (JMFB)

The PRAM model above is the System 7.1 / *Designing Cards & Drivers*
spec. Probing our IIcx + JMFB boot live (commit `170be46` adds an
`rtc.pram` whole-PRAM setter that makes this practical) revealed
several places where this Universal ROM (`$97221136`) and this video
driver diverge from that spec. Anyone planning to drive boot-time
video mode through PRAM needs to know about all four.

### 9.1 The 'NuMc' XPRAM signature is *not* present after a clean boot

Section 3's `_InitUtil` guards the XPRAM rewrite on a 4-byte
'NuMc' literal at `$0C..$0F`. After a known-good cold boot in our
emulator (IIcx, 8 MB, System 7.0.1 floppy, 250 M instructions to
Finder), `pram[$0C..$0F]` reads `00 02 63 00`, **not** `4E 75 4D 63`.
The bytes that are written look like the original 20-byte low-PRAM
defaults' application-font / autokey / printer fields rather than the
new clock chip's XPRAM signature.

Two non-exclusive explanations are consistent with this observation:

* The Universal ROM's `_InitUtil` predates the 'NuMc' validator
  documented for System 7.1 — the Mac II/IIcx/SE-30 family ROM
  was released earlier and the validator was added on later models
  with the new clock chip (the `BTST #6,HWCfgFlags` gate the spec
  describes).
* `HWCfgFlags` bit 6 is not set on the IIcx hardware-config word, so
  the gated XPRAM-rewrite path simply never runs and the bytes at
  `$0C..$0F` retain whatever the low-PRAM `PRAMInit` table writes.

The practical consequence: **do not seed `pram[$0C..$0F] = 'NuMc'`
when the test machine is an IIcx or SE/30**. Doing so doesn't break
boot (we verified end-to-end), but it bakes a signature into PRAM that
real hardware running this ROM never produces, which weakens any
"PRAM image matches expected baseline" assertion. Stick to seeding
the validity byte at `$00` (`$A8`) only, and let the ROM's own
`PRAMInit` populate `$01..$13` from its built-in defaults.

### 9.2 The PRAMInit defaults for `$01..$13` differ from the System 7.1 table

After the cold-boot path, our PRAM reads:

```
$00..$13:  a8 80 01 00 cc 0a cc 0a 00 00 00 00 00 02 63 00 03 88 00 6c
```

Compare against §4.1's PRAMInit table (System 7.1):

| Offset | Spec default | Observed | Notes                           |
| ------ | ------------ | -------- | ------------------------------- |
| `$00`  | `$A8`        | `$A8`    | Validity byte — matches         |
| `$01`  | `$00`        | `$80`    | Differs                         |
| `$02`  | `$00`        | `$01`    | Differs (and see §9.4 — SCSI overlay) |
| `$03`  | `$00`        | `$00`    | Matches                         |
| `$04..$07` | port-A/B configs | `cc 0a cc 0a` | Matches IM-VI baudrate equate, just not the System 7.1 default |
| `$08..$0B` | `$00 × 4`  | `$00 × 4` | Alarm time — matches            |
| `$0C..$0F` | `'NuMc'` (per spec) | `00 02 63 00` | See §9.1                |
| `$10..$13` | various      | `03 88 00 6c` | Differs                         |

The difference is consistent with this ROM carrying its own
`PRAMInit` table (one per ROM family) rather than the System
7.1 OS-side one. The Mac OS later overwrites some bytes from
the System file's preference resources, but the boot-ROM phase
predates that.

For seeding purposes: don't try to match the spec's exact 20-byte
PRAMInit content. Either let the ROM populate `$01..$13` itself
(only seed `$00 = $A8`), or capture a real cold-boot dump from this
ROM and replay it byte-for-byte.

### 9.3 The JMFB BoardID is `$0027`, not the `$0001` typical of
   *Designing Cards & Drivers*' generic example

Confirmed empirically via `rtc.pram_read 0x46/0x47` after PrimaryInit:
slot 9's PRAM `BoardID` field is `$00 $27`. Tests that seed slot
9's record in expectation of preserving the saved depth must write
`pram[$46..$47] = $00 $27`, otherwise `InitsPRAM` sees BoardID
mismatch and rewrites the whole slot record from the card's
`PRAMInitData` (zeroing the carefully-prepared depth byte at `$48`).

### 9.4 SCSI XPRAM word: also model-specific

The spec describes a SCSI XPRAM word at `$02..$03` validated by
`scsi_mgr_init` against `$4848` (host ID 7, no-reset). The IIcx
ROM's `scsi_mgr_init` at `$40826636` reads from XPRAM offset `$02`
length `2` and applies the same `ANDI #$7878 / CMPI #$4848` test
— but the *low byte* of `$02..$03` overlaps the system-defined
"AppleTalk node hint, printer port" field of the original 20-byte
PRAM (see §4.1). On a machine where AppleTalk has ever been
configured, the printer-port hint will be non-zero and may flip the
SCSI validator into "rewrite" mode on every boot. We saw `$02 = $01`
in our cold-boot dump — that's `(0<<4) | (1<<0)` for the AppleTalk
node-hint format, not a SCSI-mgr-style flag byte. The SCSI mgr
recovers by writing `$4F48` over the top, but it makes the field a
poor candidate for "set this to mark PRAM as freshly seeded" tests.

### 9.5 PRIMARY INIT FORCIBLY RESETS THE DEPTH BYTE — saved depth
   does *not* survive a cold boot of an IIcx without Mac OS running

This is the headline finding. The §6.2 spec says byte 2 of slot
PRAM (`VendorUse1` / `savedMode` in the JMFB driver's terminology)
holds the saved pixel-depth spID and that "the InitGDevice call
passes this value to the driver's SetMode routine to set the
proper hardware pixel depth". The JMFB *driver*'s `SetDefaultMode`
(control selector 9) does write byte 2, and `GetDefaultMode` does
read it back. But on the **boot path**, before the driver is ever
opened, JMFBPrimaryInit unconditionally resets byte 2 if its own
sense/clock checks fail — and for the typical "fresh machine, never
configured before" state those checks always fail.

The JMFB primary-init routine:

```asm
SUBA   #sizesPRAMRec,SP
MOVE.L SP,spResult(A0)
_sReadPRAMRec
MOVE.B savedSRsrcID(SP),D1   ; D1 = byte 3 of slot record
SF     D2                    ; D2 = invalidate flag, default false
...
BSR    pGetClockType
CMP.B  savedClockType(SP),D0 ; if PRAM clock-type byte differs from real chip:
BNE.s  @setInvalidate        ;   set invalidate flag
...
BFEXTU D1{29:3},D0           ; low 3 bits of byte 3 = saved monitor sense
CMP.B  D4,D0                 ; if saved sense differs from current sense:
BNE.s  @setInvalidate        ;   set invalidate flag
...
CheckInval
TST.B  D2                    ; invalidate?
BEQ.s  @done
MOVE.B D4,savedSRsrcID(SP)   ; *** rewrite byte 3 from current sense
MOVE.B D4,savedRawSRsrcID(SP); *** and byte 4
MOVE.B #FirstVidMode,savedMode(SP) ; *** AND FORCE BYTE 2 TO $80 (1 bpp)
MOVE.L SP,spsPointer(A0)
_SPutPRAMRec                  ; write back to PRAM
```

We verified this empirically. Capturing the slot-9 record after a
cold boot and replaying it across 6 fresh `machine.boot` cycles with
byte 2 mutated to `$80, $81, $82, $83, $84, $85` in turn:

| Seeded `$48` | Post-boot `$48` | Post-boot CLUTPBCR | Screen depth observed |
| ------------ | --------------- | ------------------ | --------------------- |
| `$80`        | `$80`           | `$0`               | 1 bpp                 |
| `$81`        | `$80`           | `$0`               | 1 bpp                 |
| `$82`        | `$80`           | `$0`               | 1 bpp                 |
| `$83`        | `$80`           | `$0`               | 1 bpp                 |
| `$84`        | `$80`           | `$0`               | 1 bpp                 |
| `$85`        | `$80`           | `$0`               | 1 bpp                 |

In every case PrimaryInit's `_SPutPRAMRec` from the `CheckInval`
path overwrote our seed back to `$80` *before* the driver opened
and *before* `_InitGDevice` had a chance to honour any saved depth.
The screen ran 1 bpp regardless.

### 9.6 What this implies for an integration test

The chain "set PRAM → cold boot → boot in saved depth" requires
*Mac OS* (specifically, the Monitors control panel, plus `_InitGraf`
running over a populated 'scrn' resource — see §6.4) to wire the
saved spID through to the driver. None of that is present at the
"reach the floppy/? icon" stage that our existing integration tests
use as an anchor. An IIcx booted from a cold ROM, regardless of
PRAM, will reach the boot-disk-prompt screen in 1 bpp — that is
real-hardware-correct behavior, not an emulator bug.

To cover the JMFB renderer at every depth in an integration test,
the realistic options (in increasing order of fidelity):

1. **Direct register programming** — write CLUTPBCR / JMFBRowWords
   from the test script via `memory.poke.l` against the slot $9
   register block.  Exercises the renderer at every depth but
   bypasses both PRAM and the OS's mode-switch flow; the captured
   framebuffer is "the boot ROM's 1bpp byte stream reinterpreted
   as N-bpp pixels," which is visually noise rather than the kind
   of image you'd ever see on real hardware.
2. **Driver `_Control(cscSetMode)` trap** — once the driver is open
   (i.e. after System 7 has reached `_InitGraf`), build a
   `cscSetMode` parameter block in RAM and trap into the driver.
   The driver writes JMFB hardware registers and pre-greys VRAM but
   does NOT update the GDevice's `gdPMap` or invalidate windows, so
   QuickDraw and Finder don't redraw — captured screenshots are
   uniform gray.
3. **Pascal Toolbox `SetDepth` trap (Recommended)** — call
   `SetDepth(MainDevice, depth, 0, 0)` (Palettes.h:
   `{0x303C, 0x0A13, 0xAAA2}`).  Internally this orchestrates
   `_Control(cscSetMode)` + the gdPMap pixelSize/rowBytes update
   that QuickDraw needs + the secondary update calls Mac OS
   requires; pair it with `_PaintBehind(NIL, GrayRgn)` to flush
   pending update events and the Window Manager redraws the
   desktop in the new format.  Captured screenshots are *real*
   Finder-at-N-bpp.  Implemented in our shell as
   [`screen.set_video_mode N`](../../../src/core/debug/debug.c) — injects
   a 36-byte 68k stub at scratch RAM ($00400000) that pushes
   SetDepth args, traps `_PaletteDispatch`, then traps
   `_PaintBehind`, then halts at a known PC sentinel.
4. **Full Monitors-cdev round trip** — boot to Finder, drive the
   Monitors control panel via simulated mouse events to change
   depth, watch the driver call `_SPutPRAMRec`, then reboot and
   verify the saved depth is honoured.  This exercises PRAM
   end-to-end but is slow (each iteration takes a full Finder boot
   plus a control-panel UI run) and brittle (depends on the exact
   pixel layout of the System 7.0.1 Monitors cdev's UI).  The only
   path that produces a "this saved value really survived a cold
   boot" assertion.

Our `iicx-video-modes` integration test uses **option 3**.  Boots
the IIcx with the System 7.0.1 floppy, reaches Finder, then calls
`screen.set_video_mode {1,2,4,8}` and asserts on the resulting
JMFB register state plus the rendered framebuffer's checksum.  The
boot-icon resolution sweep at non-default monitor senses still
uses cold-boot-per-resolution because no Mac OS is needed there —
sense lines drive the JMFB's mode-list selection at PrimaryInit,
which happens before `_InitGraf`.

### 9.7 Implementation gaps surfaced along the way

* **`savedClockType` (slot-PRAM byte 6)** is the flag that decides
  whether `JMFBPrimaryInit`'s `CheckInval` path resets the slot
  record on each boot.  The IIcx ROM's `pGetClockType` returns
  `$00` (Endeavor) on our default JMFB, and a fresh PRAM cell is
  also `$00`, so the comparison succeeds *by coincidence* — the
  `BNE.s @setInvalidate` doesn't fire on clock mismatch.  But the
  same code path's sense-line check (`BFEXTU D1{29:3} ≠ D4`)
  always fires when the saved low 3 bits don't match the current
  monitor sense, and that's why a hand-seeded
  `savedSRsrcID = $83` (8 bpp + sense `011`) gets rewritten back to
  `$80` + the actual sense.  Test scripts that want to prevent
  this would have to seed the low 3 bits of byte 3 with the
  current monitor's sense (`$6` for 13" RGB → byte 3 = `$A6`)
  *and* keep byte 6 matching `pGetClockType`'s return, *and* match
  BoardID — at which point you've recreated the cold-boot baseline
  PRAM exactly, with byte 2 being the only meaningful knob.
* **JMFB 24 bpp encoding (was a gap, now closed).** When the doc
  was first written, calling `SetDepth(32)` brought up the JMFB's
  "millions of colours" mode but Finder crashed with a system-error
  bomb because two pieces of decoding were wrong:
    1. `recompute_stride` derived `width = stride / 3` for the
       PIXEL_32BPP_XRGB path, giving 853 instead of 640 for the JMFB
       driver's `RowWords = 240` — the card *stores* 4 bytes/pixel
       (Mac OS sets PixMap.pixelSize = 32 and writes XRGB; the
       RAMDAC bypass mode discards the X byte during scan, so "24
       bpp" describes the visible colour depth, not storage).  Fix:
       `width = stride / 4`.
    2. `JMFBVideoBase` was always decoded as `value × 32` to get the
       byte offset, but the JMFB driver's `TFBM30Parms` encodes the
       24bpp framebuffer base as `(defmBaseOffset × 3/4) >> 5 >> 1`.
       Inverting: byte_offset = `value × 32 × 8 / 3` for 24 bpp.
       Without this, `display.bits` pointed ~1700 bytes before the
       framebuffer Mac OS painted into and each row showed content
       from a slightly-wrong VRAM region.
  Both fixes landed in commit `64263ef`; `iicx-video-modes` now
  covers depth = 32 (= 24 bpp packed) end-to-end with a Finder
  baseline at `finder-13in_rgb-640x480-24bpp.png`.
