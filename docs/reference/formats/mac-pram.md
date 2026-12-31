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
> visible on the chip's serial interface. The
> ROM/OS calls these "extended PRAM" or "XPRAM" addresses, since the
> original Macintosh 128K/512K/Plus only exposed 20 bytes through the
> non-extended commands.

## 1. Sources of truth

The format is not officially documented in a single place, but it can be
reconstructed precisely from these sources:

| Source                                                                               | What it covers                                                  |
| ------------------------------------------------------------------------------------ | --------------------------------------------------------------- |
| **Designing Cards and Drivers for the Macintosh Family, 3rd Edition (1992)**, ch. 8–9, pp. 194, 200, 206, 210, 216 | Authoritative spec for slot PRAM and video-mode storage         |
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
Pre-Plus RTCs (128K/512K) have only the 20-byte chip and pack group "B" at
`$00..$0F` / group "A" at `$10..$13`, with no XPRAM and no 'NuMc'.


Both validity tokens are **literal byte patterns**, not checksums. The ROM
makes no attempt to checksum or CRC the PRAM — bit rot or a partial write
will simply leave the validity byte/word intact and the rest may be junk.
This is by design; the per-slot PRAM has its own change-detection mechanism
described in §6.

## 3. Validity-byte detection on cold boot

The full detection-and-repair logic lives in `_InitUtil` (A-trap `$A03F`),
implemented in the OS's `_InitUtil`. The ROM dispatches into it
from the post-PMMU init sequence at `$40800478`.

The routine, in order:

1. Reads the 20 SysParam bytes into the low-memory copy at `$0308` and
   reads the time.
2. **Low-PRAM check.** If the SysParam validity byte is not `$A8`, it
   records "had to reset", copies the 20-byte low-PRAM default table
   (§4.1) over SysParam and writes it back to the clock chip.
3. If `HWCfgFlags` bit 6 (new clock chip) is clear — the Plus and
   earlier — it stops here.
4. **XPRAM check.** It reads XPRAM `$0C..$0F`. If the four bytes are not
   `'NuMc'` (`$4E754D63`), it records "had to reset", writes `'NuMc'`,
   zeroes XPRAM from `$20` upward in 4-byte stripes (the loop counter
   wraps at 256), copies the 20-byte Start Manager default table (§4.2)
   into `$76..$89`, and writes the Memory Manager flags byte at `$8A`
   (§4.3).
5. If neither region needed a reset, it sets `HWCfgFlags` bit 5 ("PRAM
   was already valid"). It returns the result code in D0.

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

### 3.1 Empirical confirmation

Starting an SE/30 ROM from a cold-zeroed PRAM and running it through
`_InitUtil` leaves (*observed* under emulation; addresses are PRAM offsets):

```
> machine.rtc.pram.peek 0x10      → 0xA8        ; SysParam validity byte (physical $10, §2)
> machine.rtc.pram.dump 0x0c 4    → 4E 75 4D 63 ; 'NuMc' XPRAM signature
> machine.rtc.pram.dump 0x76 6    → 00 01 FF FF FF DF
> machine.rtc.pram.peek 0x8a      → 0x00        ; MMFlags as this ROM writes it
```

The values match the low-PRAM default validity byte, `'NuMc'` and the first
six bytes of the Start Manager default table.  MMFlags is **not** `$80`:
every 68k ROM measured writes `$00` (the AV and PDM ROMs `$05`, §4.3).

### 3.2 Measured per ROM family

Each ROM booted from all-zero PRAM with no media, and the bytes its own cold
init wrote read back (2026-09):

| ROM family | XPRAM token | `$76..$89` (Start Manager table) | `$8A` MMFlags |
|---|---|---|---|
| Plus | `'Bugs'` | not written | `$00` |
| II / IIx / IIcx / SE/30, IIfx, Q700 / Q900, Q950 | `'NuMc'` | `00 01 FF FF FF DF`, rest 0 | `$00` |
| IIci, IIsi | `'NuMc'` | the same, plus `$81 = $80` (default video device = built-in) | `$00` |
| Q840AV / Q660AV | `'NuMc'` | standard | `$05` |
| 6100 / 7100 / 8100 (PDM) | `'NuMc'` | standard | `$05` |

`$01` stays `$00` through the init; the Start Manager sets bit 6 later, during
its startup-drive wait.

## 4. Default values written when validity fails

### 4.1 Low PRAM defaults (20 bytes, written into `$00..$13`)

The default values:

| Offset | Bytes      | Low-memory global | Field                           | Default value                       |
| ------ | ---------- | ----------------- | ------------------------------- | ----------------------------------- |
| $00    | 1          | SPValid `$1F8`    | Old-PRAM validity byte          | `$A8`                               |
| $01    | 1          | SPATalkA `$1F9`   | AppleTalk node hint, modem port | `$00`                               |
| $02    | 1          | SPATalkB `$1FA`   | AppleTalk node hint, printer port | `$00`                             |
| $03    | 1          | SPConfig `$1FB`   | Serial port use flags           | `(0<<4) | (0<<0)` = neither port in use |
| $04..$05 | 2 (word) | SPPortA `$1FC`    | Port A config                   | 2 stop, no parity, 8 data, 9600 baud |
| $06..$07 | 2 (word) | SPPortB `$1FE`    | Port B config                   | 2 stop, no parity, 8 data, 9600 baud |
| $08..$0B | 4 (long) | SPAlarm `$200`    | Alarm time                      | `$00000000` (midnight, 1 Jan 1904)   |
| $0C..$0D | 2 (word) | SPFont `$204`     | Application font number − 1     | `Geneva − 1` = 2                     |
| $0E    | 1          | SPKbd `$206`      | Auto-key threshold / rate       | high nibble = 24/4, low = 6/2        |
| $0F    | 1          | SPPrint `$207`    | Printer connection              | `$00` (printer port)                 |
| $10    | 1          | SPVolCtl `$208`   | Alarm enable / mouse track / volume | bit 7 = 0, bits 5..3 = 3, bits 2..0 = 3 |
| $11    | 1          | SPClikCaret `$209` | Double-click / caret blink ticks | high nibble = 32/4, low = 32/4      |
| $12    | 1          | SPMisc1 `$20A`    | Disk-cache size in 32 KB blocks | `3` (= 96 KB)                        |
| $13    | 1          | SPMisc2 `$20B`    | Misc bits (color desktop, mouse scaling, cache active, preferred boot, menu blink) | `(1<<7)|(1<<6)|(0<<5)|(0<<4)|(3<<2)` |

The system copies the 20 bytes to the low-memory record SysParam at `$1F8`, so logical offset n is
the global at `$1F8` + n; the global names are *Inside Macintosh*'s [4] Appendix D.

A nibble of SPConfig is 0 for a port nobody uses, 1 for AppleTalk, 2 for a
serial driver (async). Port B at 0 does not keep AppleTalk off: System 7.1 opens it at
startup and writes 1. The Chooser's **Inactive** writes `$22`, and with port B
at 2 AppleTalk stays closed. System 7.5's Assistant Toolbox also saves the byte
in its preferences file and puts it back at the next startup, after AppleTalk
would have been opened, so the Chooser then says "Active on restart".

The last four bytes are the ones the ROMs disagree on.  Measured by booting
each ROM from a blank store and reading SysParam back after its low-PRAM reset
(`$00..$0F` came back identical everywhere, the table above):

| ROMs | `$10` | `$11` | `$12` | `$13` |
| ---- | ----- | ----- | ----- | ----- |
| Plus, SE/30, IIx, IIcx | `$03` | `$88` | `$00` | `$4C` |
| IIci, IIsi, IIfx, Quadra 700 / 900 | `$13` | `$88` | `$00` | `$4C` |
| Quadra 950, Quadra 840AV / Centris 660AV | `$13` | `$88` | `$00` | `$CC` |
| Power Macintosh 6100/7100/8100, 7500/8500/9500 (NVRAM XPRAM) | `$1B` | `$88` | `$03` | `$CC` |
| Power Macintosh G3 (NVRAM XPRAM) | `$1B` | `$88` | `$08` | `$CC` |

The Network Server ROM runs no Mac OS and writes no SysParam. Bytes written
into an invalid block are overwritten by the ROM's own low-PRAM reset.

Note that `$0C..$0F` here are *logical* SysParam offsets (app-font /
auto-key / printer). They are **not** overwritten by the 'NuMc' signature:
on the extended RTC the legacy block maps to *physical* `$08..$0B` / `$10..$1F`,
while 'NuMc' occupies *physical* `$0C..$0F` (see §2). The two never collide.

### 4.2 Start Manager defaults (20 bytes, written into `$76..$89`)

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

Written explicitly after the table copy, as a one-byte XPRAM write at `$8A`.  Measured, every 68k ROM writes `$00`
and the AV and PDM ROMs `$05` (the table in §3).  On a Power Macintosh **bit 5** is the Memory control panel's
Modern Memory Manager switch; on blank MMFlags Mac OS 8.1 sets it itself and
soft-restarts (the "double boot"), and 7.5 and 8.1 both leave it set once
booted (7.5: `$65`).

**Bit 0 selects 24- vs 32-bit addressing** (*observed* on the IIfx and
the IIci). Seed it *before* the boot and the System comes up in that mode:

| `$8A` seeded | `MMU32Bit` after boot |
| ------------ | --------------------- |
| `$01`        | `1` — 32-bit          |
| `$04`        | `0` — 24-bit          |
| not seeded   | `0` — 24-bit          |

System 7.6 writes `$05` once booted (bit 0 plus bit 2), so `$01` is the minimal
value that selects the mode rather than a guess.

**7.6 and later need 32-bit addressing.**  Booted from a store whose bit 0 is
clear, 7.6 (IIci) and 8.1 (IIfx) write `$05` and restart: the second startup
chime of a first boot, with valid PRAM throughout (*observed*).  From a
store already holding `$05` they boot once.

The seed only takes while the **XPRAM token is present** (§3): without it the
ROM's XPRAM reset rewrites `$8A` during boot — a poked value reads back `$00`
afterwards — so the byte looks inert and a real selector can be mistakenly
ruled out. The token alone, without the Start Manager table, also suppresses
the ROM's default startup-device init, and a SCSI boot then parks on the
blinking "?" floppy.

Selecting the mode is not the same as the System tolerating it: forcing 32-bit
under System 7.0.1 (the Disk Tools media) sets `MMU32Bit = 1` and then Sad Macs
with `$0000000F / $00000001`, identically on the IIfx and the IIci, while 7.6
boots 32-bit normally on the same IIci.

## 5. Full PRAM memory map after a successful boot

Combining the low-PRAM defaults, the XPRAM signature, the StartMgr block,
the slot PRAM area (§6), and the SCSI XPRAM bytes, in **physical** PRAM
offsets on the extended (256-byte) RTC (§2):

```
Offset    Bytes  Region / Field
-------   -----  -------------------------------------------------------------
$00..$01  2      XPRAM, general
$02..$03  2      SCSI configuration word (host ID, no-reset bit; validated
                 separately by the SCSI Manager, §3)
$04..$07  4      XPRAM, general
$08..$0B  4      Legacy group "A": SysParam logical $10..$13 (volume, mouse
                 tracking, double-click/caret, disk cache, misc bits)
$0C..$0F  4      XPRAM validity signature 'NuMc' ($4E754D63)
$10..$1F  16     Legacy group "B": SysParam logical $00..$0F (validity byte
                 $A8 at $10, AppleTalk hints, serial use and configs, alarm,
                 application font, auto-key, printer)
$20..$45  38     Reserved / general XPRAM
$46..$75  48     Slot PRAM area (six 8-byte sPRAMRec slots) — see §6
$76..$89  20     Start Manager / Sound / Menu / Default-video / Hilite block
$8A       1      Memory Manager flags ($00 from the 68k ROMs, $05 from AV/PDM)
$8B..$FF  117    Reserved / cdev-private / app-defined
```

The slot PRAM region exactly fills `$46..$75` (48 bytes = 6 slots × 8 bytes),
abutting the StartMgr block at `$76`. The 38 bytes between $20 and $45 are
scratch space used by various OS components (network drivers, AppleTalk
extended state, etc.) and are not part of the validated layout.

## 6. Per-slot video PRAM — resolution and pixel depth

This is where the per-display state lives. **All** persistent video mode
information (resolution, pixel depth, which card holds the boot screen) is
written through the **Slot Manager**, not the bare RTC PRAM traps, and
follows the layout defined in *Designing Cards and Drivers*, ch. 8 §
"sPRAMInit" and ch. 9 § "Saving the Default Mode".

### 6.1 Slot PRAM region

Each slot PRAM record (`sPRAMRec`) is 8 bytes. Slots `$9` through `$E`
each have one; slot PRAM starts at PRAM offset `$46`. Six 8-byte records are allocated contiguously from PRAM offset `$46`,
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

Control selector 9 (`SetDefaultMode`) builds an `spBlock` for the
driver's slot, reads the slot's 8-byte record with `_sReadPRAMRec`, stores
the new mode's spID in **byte 3**, and writes the record back with
`_SPutPRAMRec`. Status selector 9 (`GetDefaultMode`) reads the record and
returns byte 3.

The Monitors cdev calls these selectors. The corresponding update of byte
2 (pixel depth) goes through the OS-level `SetEntries` path: when Monitors
changes pixel depth, it calls the driver's `SetMode` (control selector 2)
to switch the hardware, which writes byte 2 of the slot's sPRAMRec via the
Slot Manager `_SPutPRAMRec` trap as part of confirming the new mode.

> Single-mode drivers (the SE/30 built-in pseudo-slot, the original
> Apple Macintosh II Video Card / TFB / Tim) deliberately *don't*
> implement selector 9: they dispatch `SetDefaultMode` to a "control bad" stub, because the card
> has only one video sResource and it is already set. Their
> `GetDefaultMode` simply returns the slot ID as the mode.
> The slot's sPRAMRec still exists and still has byte 2 set to the
> single supported depth, but byte 3 is never touched by the driver
> itself — only by the Slot Manager during BoardID-mismatch re-init.

### 6.4 Color vs. grayscale is **not** stored in PRAM

This surprised us during research, so it is worth being explicit:

The `SetGray` driver call (control selector 6, `csMode = 0` color /
`csMode = 1` luminance-mapped grayscale) flips an in-RAM driver flag —
typically a single bit in the driver's private `GFlags` storage — and
nothing else. The pattern is identical across every multi-mode driver
(the IIci's RBV driver, for example, forces the flag on for a mono-only
monitor and otherwise sets or clears its gray bit).

The V8 driver, the JMFB / Apple Display Card 8•24 driver running on
the IIcx in our integration tests, and every other multi-mode driver
all do the same thing — it's the universal Mac video-driver convention.

The persistence of color-vs-grayscale across reboots is instead handled
by the **'scrn' resource in the System file**, which the Start Manager
reads at `_InitGraf` time. *Designing Cards & Drivers* p. 216:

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

This is what *Designing Cards & Drivers* p. 194 means by "connecting to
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
sResource ID).

> The Start Manager then validates that choice on every boot — if the
> card identified by `$80..$81` is missing or fails its BoardID check,
> the StartMgr falls back to scanning slots in numerical order. This is
> the second layer of the "PRAM became invalid because the card moved"
> behavior.

## 8. Empirical findings — IIcx + Apple Display Card 8•24 (JMFB)

The PRAM model above is the System 7.1 / *Designing Cards & Drivers*
spec. Probing an IIcx + JMFB boot live (`machine.rtc.pram.restore` sets the
whole PRAM at once) showed where this Universal ROM (`$97221136`) and this
video driver need more than that spec says. Anyone planning to drive
boot-time video mode through PRAM needs to know about them. (§2–§4 give the
PRAM layout and the per-ROM defaults; earlier observations of a missing
'NuMc' token and of a SysParam/SCSI-word overlap were the pre-Plus layout
read as physical addresses and are superseded by §2.)

### 8.1 The JMFB BoardID is `$0027`, not the `$0001` typical of
   *Designing Cards & Drivers*' generic example

Confirmed empirically via `machine.rtc.pram.dump 0x46 2` after PrimaryInit:
slot 9's PRAM `BoardID` field is `$00 $27`. Tests that seed slot
9's record in expectation of preserving the saved depth must write
`pram[$46..$47] = $00 $27`, otherwise `InitsPRAM` sees BoardID
mismatch and rewrites the whole slot record from the card's
`PRAMInitData` (zeroing the carefully-prepared depth byte at `$48`).

### 8.2 PrimaryInit resets the depth byte when the record does not match

This is the main finding. The §6.2 spec says byte 2 of slot
PRAM (`VendorUse1`)
holds the saved pixel-depth spID and that "the InitGDevice call
passes this value to the driver's SetMode routine to set the
proper hardware pixel depth". The JMFB *driver*'s `SetDefaultMode`
(control selector 9) does write byte 2, and `GetDefaultMode` does
read it back. But on the **boot path**, before the driver is ever
opened, the card's PrimaryInit unconditionally resets byte 2 if its own
sense/clock checks fail — and for the typical "fresh machine, never
configured before" state those checks always fail.

The JMFB primary-init routine reads the slot record and sets an
"invalidate" flag if the clock-type byte (byte 6) differs from the clock
chip the card actually has, or if the low 3 bits of byte 3 (the saved
monitor sense) differ from the current sense. If the flag is set, it
rewrites byte 3 and byte 4 from the current sense, forces byte 2 to `$80`
(1 bpp), and writes the record back with `_SPutPRAMRec`.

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

In every case PrimaryInit's invalidate path overwrote our seed back to `$80` *before* the driver opened
and *before* `_InitGDevice` had a chance to honour any saved depth.
The screen ran 1 bpp regardless.

## 9. Open questions

- The meaning of the Start Manager table's later bytes beyond those §4.2
  names is not established.
- PRAM of the pre-Plus 20-byte RTC is described only by its layout (§2); no
  128K or 512K ROM's use of it is recorded here.

## Appendix A. Granny Smith implementation notes

How the emulator builds a machine's PRAM, seeds it from the configuration
and what it leaves to the ROM is
[rtc.md](../../internals/core/peripherals/rtc.md), "PRAM at construction".

## References

1. Apple Computer, *Designing Cards and Drivers for the Macintosh Family*,
   3rd ed., Addison-Wesley, 1992, ch. 8–9 (slot PRAM and video-mode
   storage).
2. Apple Computer, *Inside Macintosh: Operating System Utilities*,
   Addison-Wesley, 1994, "Parameter RAM".
3. SE/30 ROM disassembly (checksum `$97221136`): `INIT_PRAM` at
   `$40800478`, `SCSI_MGR_INIT` at `$40826636`.
4. Apple Computer, Inc., *Inside Macintosh*, Volume III, Addison-Wesley, 1985, Appendix D
   "Global Variables" (SysParam and the SP* globals at `$1F8`–`$20B`).
