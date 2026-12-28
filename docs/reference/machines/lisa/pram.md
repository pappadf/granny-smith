# Apple Lisa Parameter Memory (PRAM) — byte format

This documents the exact layout of the Lisa's 64-byte **parameter memory** (PRAM):
where it lives, what each byte means, how the device-configuration table is
packed, and how the validity checksum is computed — enough to **synthesize** a
PRAM image by hand (e.g. to make the OS boot from a ProFile hard disk).

The layout is the Lisa Office System's [1] and the boot ROM's [2]; §6 decodes
two observed images [3]. See [lisa.md](lisa.md) §13.4 for the surrounding
controller-RAM context and [profile.md](profile.md) for the ProFile device.

> **Why this matters.** On a cold boot the OS reads the PRAM to find the boot
> volume and its driver. If no configured device matches the boot device,
> `FIND_PM_IDS` fails and the OS assumes a floppy boot: it computes
> `bootdev = BootVol + 1`, which for a ProFile (`BootVol` 2) is `3 > 2`, and
> stops with `stup_find_boot` (error 10738, "can't find boot cd") [1]. A PRAM
> that lists the ProFile is what lets a cold boot find it (§7).

## 1. Location and access

The PRAM is **64 bytes = 32 big-endian 16-bit words**, version `4` [1]. It lives
in the floppy-disk controller's shared RAM at **`$FCC181`** [2], which has
battery backup, so its contents survive power-off [4] §2.5.1 p. 2-11
([fdc.md](fdc.md) §1.2, §2.6). The 68000 reads it with `MOVEP`, which moves
every other byte: logical byte *i* is at `$FCC181 + 2·i`, and logical word *i*
at `$FCC181 + 4·i` [2]. The boot ROM's `DVCCODE = $FCC189`, the boot device
code, is therefore **byte 4**, whose high nibble holds it; `MEMCODE = $FCC18D`
is byte 6 [2].

## 2. Field layout (the `pmem` record)

The OS's `pmem` packed record [1]; the parameter-memory library LibPM declares the
same layout as `TPM` [1]. `cd_pm_version = 4`.

| Byte(s) | Field | Meaning |
|---|---|---|
| 0–1 | **Version** | must equal `4` (`cd_pm_version`); checked by the OS at boot [1] |
| 2–3 | **TimeStamp** | compared with the boot volume's snapshot (§2.1) |
| 4 (bits 7–4) | **BootVol** | boot-device code — see §4. (The ROM's `DVCCODE $FCC189` [2].) |
| 4 (bits 3–0) | NormCont | normal screen contrast 0–15 |
| 5 (7–4 / 3–0) | DimCont / BeepVol | dim contrast 0–15 / beep volume |
| 6 | flags + DoubleClick | bit 7 MouseOn, bit 6 ExtendMem (the ROM's extended-memory-test flag `EXMEM` [2]), bit 5 ScaleMouse, bit 4 pad, bits 3–0 DoubleClick |
| 7 (7–4 / 3–0) | FadeDelay / BeginRepeat | screen fade delay / key auto-repeat start |
| 8 (7–4 / 3–0) | SubRepeat / pad | key auto-repeat rate |
| 9 | **CDcount** | number of configured-device entries packed into DevConfig |
| 10–59 | **DevConfig** | up to 50 bytes of variable-length device entries — see §3 |
| 60–61 | MemLoss | "number of bytes to remove when running"; declared values 0, 256, 512, 768 [1] |
| 62–63 | **Checksum** | 16-bit rotate-sum checksum word — see §5 |

Field names, positions and widths are the `pmem` record's [1]; the value ranges
not given are not documented (§8).

### 2.1 Validation at boot

The OS reads the PRAM and calls it good when the checksum (§5) sums to 0 and
Version is 4. It also reads a snapshot of the PRAM from block 0 of the boot
volume (the MDDF) and validates it the same way. If both are good, the snapshot
is accepted only when its TimeStamp equals the PRAM's and the volume's
`pmem_id` equals the machine's serial number; otherwise the OS marks the PRAM
for rewrite. If the PRAM is bad and the snapshot good, the OS writes the
snapshot into the PRAM [1] (`INIT_CONFIG`).

## 3. DevConfig entry encoding (`pack_pm` / `crak_pm`)

The device table (bytes 10–59) is a list of **variable-length** entries packed
back-to-back. The OS packs and unpacks them with `pack_pm`/`crak_pm`, driven by
`GetNxtConfig`/`PutNxtConfig` [1]. Each entry:
```
byte 0:  bits 7-4 = slot       (configurable-device position; 15 = END-OF-LIST sentinel)
         bits 3-1 = chan       (channel; 7 = emptychan)
         bit  0   = IDsize      (0 = 9-bit driver id [1 id byte]; 1 = 17-bit [2 id bytes])
byte 1:  bits 7-3 = dev        (device; 31 = emptydev)
         bits 2-1 = nExtWords   (count of trailing extension words, 0-3)
         bit  0   = idHi         (most-significant bit of the driver id)
byte 2:  low driver-id byte     → short id = (idHi<<8) | byte2
[byte 3: second id byte]        → long  id = (idHi<<16) | (byte2<<8) | byte3   (only if IDsize=1)
then nExtWords × 2 bytes        extension words (big-endian), driver-specific
```

**Entry length** = `3 + IDsize + 2·nExtWords` bytes. Parsing stops at the first
byte whose slot nibble (bits 7–4) is `15` (`GetNxtConfig` returns `e_nomore`);
`0xFF` filler therefore doubles as the terminator [1].

**Slot codes** (the slot nibble holds the *internal* configurable-device
position directly): `cd_slot1=0, cd_slot2=1, cd_slot3=2, cd_scc=9,
cd_paraport=10, cd_intdisk=11, cd_sony=12, cd_twiggy=13`. `emptychan = 7`,
`emptydev = 31` [1].

> Packing note: `PutNxtConfig` stores slot/chan/dev as *external−1*, and
> `GetNxtConfig`→`MAKE_INTERNAL` subtracts 1 again, so the **stored slot nibble
> equals the internal `cd_*` constant** (e.g. ProFile = 10). The driver id is
> matched against `SYSTEM.CDD` by `FIND_PM_IDS`/`FIND_CDDS` to locate
> `SYSTEM.CD_<drivername>`; it is **not** hard-coded in the OS — it depends on
> the installed system's `SYSTEM.CDD`.

**Worked example — the ProFile entry `AE F8 23`:**

```
b0 = 0xAE = 1010 1110 → slot = 0xA = 10 (cd_paraport), chan = (0xAE>>1)&7 = 7 (empty), IDsize = 0
b1 = 0xF8 = 1111 1000 → dev  = (0xF8>>3)&0x1F = 31 (empty), nExtWords = 0, idHi = 0
b2 = 0x23            → driver id = (0<<8) | 0x23 = 35
length = 3 + 0 + 0 = 3 bytes
⇒ ProFile (cd_paraport), empty chan/dev, driver id 35
```

## 4. BootVol codes (byte 4, high nibble)

When no boot key is pressed and the PRAM checksum is good, the boot ROM moves
the BootVol nibble to the low nibble and stores it, unchanged, as the boot
device code at `BOOTDVCE = $1B3`. With a bad checksum a Lisa 1 boots the
ProFile, and a later model boots the ProFile if one is attached, else the lower
drive [2]. The OS's `find_boot` dispatches on the same byte at
`adr_bootdev = $1B3` [1]:

| BootVol | Boot ROM [2] | OS `find_boot` [1] |
|---|---|---|
| 0 | upper Twiggy drive; on a Lisa 2, the ProFile | upper Twiggy (`cd_twiggy`, chan 0); on later I/O boards, `cd_intdisk` |
| 1 | lower drive | lower Twiggy (`cd_twiggy`, chan 1); on later I/O boards, the Sony (`cd_sony`) |
| **2** | **ProFile** | **parallel port** (`cd_paraport`) on the `iob_sony` and `iob_lisa` I/O boards; `cd_intdisk` on others |
| 3 / 4 | slot 1 (ports 1 / 2) | `cd_slot1`, devices 0 / 1 |
| 5 | slot 2 | `cd_slot1`, device 2 |
| 6 / 7 | slot 2 (ports 1 / 2) | `cd_slot2`, devices 0 / 1 |
| 8 | slot 3 | `cd_slot2`, device 2 |
| 9 / 10 | slot 3 (ports 1 / 2) | `cd_slot3`, devices 0 / 1 |
| 11 | — | `cd_slot3`, device 2 |
| 12 / 13 / 14 | — | `cd_slot1` / `cd_slot2` / `cd_slot3`, device 3 |
| 15 | power-cycle (burn-in) mode | — (`stup_find_boot`) |

The ROM picks the slot by range (≤ 4 slot 1, ≤ 7 slot 2, ≤ 10 slot 3); its
equates name only 3/4, 6/7 and 9/10 as ports 1/2 [2]. For 5 and 8 the ROM and
the OS disagree on the slot (§8).

So **`BootVol = 2`** is what makes the ROM and `find_boot` boot the ProFile.
The `PMCONFIG` utility's prompt [1] numbers the slot ports differently (slot 2
as 7/8/9, slot 3 as 11/12); the ROM and `find_boot` use the numbering above.
*Observed* [3]: the installer's "Finished → turn off" path writes the ProFile
*device entry* but leaves `BootVol = 0`; "Finished → Start Up from the disk"
sets `BootVol = 2`.

## 5. Checksum (bytes 62–63)

The boot ROM's `VFYCHKSM` is a 16-bit **add-then-rotate** sum over all 32 words.
The ROM's `CHKPM` calls it on the parameter memory, and the OS's
`VERIFY_CKSUM` calls it through the ROM jump-table entry at `$FE00BC`
(`prom_cksum`) [1] [2]:

```asm
        CLR  D3
loop:   MOVE (A0)+,D2        ; next big-endian word (MOVEP form when reading PRAM via the bus)
        ADD  D2,D3           ; 16-bit add
        ROL  #1,D3           ; plain rotate-left 1 (bit15 → bit0; NOT rotate-through-carry)
        DBF  D0,loop         ; D0 = #words-1 = 31 → 32 iterations
        TST  D3              ; VALID iff D3 == 0
```

The stored checksum word (word 31) is the **two's-complement negate** of the
rotate-sum of words 0–30: `WRTSUM` rotate-sums 31 words, then complements and
increments the result, so the full 32-word sum lands on 0 [2]. Neither `CHKPM`
nor `WRTSUM` looks at any other field; the version check of §2 is the OS's [1].

```python
def rotl16(v):
    v &= 0xFFFF
    return ((v << 1) | (v >> 15)) & 0xFFFF

def pram_checksum_valid(words):            # ROM CHKPM: True iff valid
    acc = 0
    for w in words:                        # all 32 words
        acc = rotl16((acc + (w & 0xFFFF)) & 0xFFFF)
    return acc == 0

def pram_compute_checksum(words31):        # ROM WRTSUM: word 31 for words 0..30
    acc = 0
    for w in words31:                      # 31 words
        acc = rotl16((acc + (w & 0xFFFF)) & 0xFFFF)
    return (-acc) & 0xFFFF
```

Applied to the floppy-only image of §6, `pram_checksum_valid` gives a full sum
of `0x0000` and `pram_compute_checksum` reproduces the stored `0x9798`.

## 6. Worked decode of two example images

Both images are *observed* [3]: PRAM read from a Lisa 2 with a ProFile before
and after installing the Lisa Office System to the ProFile and shutting down
with "Finished → turn off".

**Floppy-only system** (`CDcount=4`, checksum `0x9798`):

```
00 04 0F 20 05 F1 C3 34 10 04 92 F8 20 1E F8 22   Version=4 TS=0F20 BootVol=0 NormCont=5 … CDcount=4
10 F8 23 90 FA 20 C0 20 FF FF FF FF FF FF FF FF
FF … (0xFF filler) … FF 00 4C 97 98              bytes 60–61 = 004C, Checksum=9798
```

**After installing LOS to the ProFile + clean shutdown** (`CDcount=5`, checksum
`0x63CA`):

| # | bytes | slot | chan | dev | id | meaning |
|---|---|---|---|---|---|---|
| 0 | `92 f8 20` | 9 (cd_scc) | 1 | 31 | 32 | SCC channel |
| 1 | `1e f8 22` | 1 (cd_slot2) | 7 | 31 | 34 | slot device |
| 2 | `10 f8 23` | 1 (cd_slot2) | 0 | 31 | 35 | slot device |
| 3 | `90 fa 20 c0 20` | 9 (cd_scc) | 0 | 31 | 32 | SCC chan (1 ext word `C020`) |
| 4 | **`ae f8 23`** | **10 (cd_paraport)** | 7 | 31 | **35** | **the ProFile** |
| — | `ff…` | 15 | | | | end-of-list |

The install changed only these: entry 4 (the ProFile) was appended, `CDcount`
went from 4 to 5, and the timestamp and checksum changed. `BootVol` stayed `0`
[3]. Bytes 60–61 read `004C` in both images, which is not one of the
`MemLoss` values of §2 (§8).

## 7. Recipe — synthesize a PRAM that boots the ProFile

To make the OS find **and** auto-boot the ProFile you need *both* a `cd_paraport`
device entry (so `FIND_PM_IDS` resolves the driver and avoids the 10738 fallback)
**and** `BootVol = 2` (so the ROM selects it):

1. **Version**: bytes 0–1 = `00 04`.
2. **TimeStamp**: bytes 2–3 — set it equal to the boot volume's snapshot
   timestamp, or the OS rejects the snapshot and rewrites the PRAM (§2.1). The
   ROM does not read it (§5).
3. **BootVol**: byte 4 high nibble = `2`; low nibble = NormCont (e.g. `0x26`).
4. **ProFile device entry** in DevConfig (after any existing entries): append
   `AE F8 <id>` where `<id>` is the ProFile driver id from the installed
   `SYSTEM.CDD` (e.g. `0x23`=35 here ⇒ `AE F8 23`), and increment `CDcount`
   (byte 9). Leave the rest of bytes 10–59 as `0xFF` (the `slot=15` terminator).
5. **Checksum**: recompute bytes 62–63 with `pram_compute_checksum(words[0..30])`.

The simplest robust path is to **capture** a PRAM from a finished install and
reuse it, optionally flipping byte 4's high nibble to `2` and recomputing the
checksum. Driver ids are install-specific, so a captured
entry is consistent with that system's `SYSTEM.CDD`.

A correct PRAM decides which device the OS selects and resolves, which is what
error 10738 is about. Whatever the OS does after that is not covered here.

## 8. Open questions

1. **MemLoss.** Both observed images carry `004C` in bytes 60–61 (§6), which is
   not among the declared values 0/256/512/768 [1]. Whether something else
   writes those bytes, or the field means something different on this OS
   version, is not known.
2. **Value ranges** of NormCont, DimCont, BeepVol, DoubleClick, FadeDelay,
   BeginRepeat and SubRepeat, and their units, are not documented here.
3. **What `rewrite_pm` writes.** §2.1 says when the OS marks the PRAM for
   rewrite; what it writes back is not traced.
4. **Extension words.** Their meaning is per driver (the SCC entry in §6 carries
   `C020`); no driver's use of them is documented here.
5. **`PMCONFIG` numbering and codes 5, 8, 11–14.** The utility's prompt (§4)
   lists different slot codes from the ROM and `find_boot`, and for codes 5 and
   8 the ROM's range test and `find_boot` name different slots. Which a real
   slot card's boot path uses is not known.
6. **Image provenance.** The two images of §6 [3] are from one installation; the
   Lisa Office System release used is not recorded.

## References

1. Apple Computer, *Apple Lisa Office System source code*, version 3.1 — Lisa source
   release via the Computer History Museum: `OS/SOURCE-STARTUP.TEXT` (`pmem` record,
   `INIT_CONFIG`, `find_boot`, `FIND_PM_IDS`, `INIT_BOOT_CDS`, `cd_pm_version`,
   `adr_bootdev`), `OS/SOURCE-PMEM.TEXT` (`GetNxtConfig`/`PutNxtConfig`, `e_nomore`),
   `OS/SOURCE-CDCONFIGASM.TEXT` (`pack_pm`/`crak_pm`), `OS/SOURCE-CD.TEXT`
   (`MAKE_INTERNAL`, `emptychan`/`emptydev`, `stup_find_boot` = 10738),
   `OS/source-DRIVERDEFS.TEXT` (`cd_*` slot codes), `OS/source-STARASM2.TEXT`
   (`VERIFY_CKSUM`, `prom_cksum` = `$FE00BC`), `LIBS/LIBPM/LibPM-PMM.TEXT` (`TPM`,
   `pm_BootVol`), `LIBS/LIBPM/LibPM-PMDECL.TEXT` and `LibPM-PMdoc.TEXT` (`MEM_LOSS`),
   `APPS/APPW/apPW-PMCONFIG.text` (`setBootVol`).
2. Apple Lisa boot ROM, revision H (2.48) — `CHKPM`, `VFYCHKSM` (jump-table entry `$00BC`),
   `WRTSUM`, `SAV2PM`, `BOOTCHK`/`DVCECHK`, the boot-device id equates, `PMSTRT` =
   `$FCC181`, `DVCCODE` = `$FCC189`, `MEMCODE` = `$FCC18D` (`EXMEM` = bit 6), `PMWRDS` = 32,
   `BOOTDVCE` = `$01B3`; names used as names.
3. Observed: the PRAM of an emulated Lisa 2 with a ProFile, read before and after a Lisa
   Office System installation to the ProFile, and after each of the installer's two
   "Finished" choices.
4. Apple Computer, *Apple Lisa Computer: Hardware Manual*, April 1983 — §2.5.1 "Floppy Disk
   Control", p. 2-11.
