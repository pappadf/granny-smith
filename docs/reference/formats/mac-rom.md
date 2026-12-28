# CPU ROMs: layout, checksums and identity

## 1. Overview

A Macintosh or Lisa CPU ROM carries its own checksum, and the ROM's startup
code verifies it before anything else. This document describes three
layouts — the 68k Macintosh ROM, the 4 MiB Old World
PowerPC ROM, and the Lisa / Macintosh XL boot ROM — how each checksum is
computed, and why a ROM's identity is the checksum it carries.

A ROM does not always determine the machine: one image often serves several
models, which tell themselves apart at run time from hardware straps (§6).

## 2. The header

68k Macintosh ROMs and the Old World PowerPC ROMs start the same way. There
is no ASCII magic number.

| Offset | Size | Contents |
|---|---|---|
| `$00` | 4 | The **checksum** (§3). On a 68k machine the ROM is mapped at address 0 at reset, so the processor also loads this longword as its initial stack pointer; the startup code sets its own stack at once. |
| `$04` | 4 | The **reset PC** (e.g. `$0040002A` on a Plus, `$4080002A` on the IIci). |
| `$08` | 2 | The **ROM version**, one value per ROM family (below). |
| `$0A` | 2 | The start of code — a `BRA` (`$6000`) on the Plus, a `JMP` (`$4EFA`) from the Universal ROM on — not a data field. |
| `$12` | 2 | The **release** within the family, on `$067C` and `$077D` ROMs (`$10F1` for the IIci, `$28F1`/`$28F2` for the two TNT ROMs). |

| Version | ROMs |
|---|---|
| `$0069` | Macintosh 128K / 512K (64 KB) |
| `$0075` | Macintosh Plus and 512Ke (128 KB) |
| `$0178` | Macintosh II and the Universal IIx/IIcx/SE/30 ROM (256 KB) |
| `$0276` | Macintosh SE, SE FDHD and Classic |
| `$037A` | Macintosh Portable and PowerBook 100 |
| `$067C` | The 32-bit clean 68k ROMs of 1989–1995: IIci, IIfx, IIsi, LC, Quadra 700/900 and 950, and later |
| `$077D` | The Quadra 840AV/660AV ROM, the PowerBook 190 ROM, and every Old World PowerPC ROM |

The version and release name a *build*, not a unique image: the production
Apple Network Server ROM carries the same version and release (`$077D`,
`$28F2`) as the Power Macintosh 9500 v2 ROM. A ROM is never identified by
its version.

The Lisa boot ROM does not follow this layout (§5; the machine's own page is
[lisa.md](../machines/lisa/lisa.md) §15).

## 3. The 68k checksum

The checksum is a 32-bit sum of the ROM's 16-bit big-endian words, from
offset 4 to the end of the image, wrapping on overflow. The stored value at
`$00` is left out; an intact ROM's sum equals it.

```c
uint32_t sum = 0;
for (size_t i = 4; i + 1 < size; i += 2)
    sum += (data[i] << 8) | data[i + 1];   // intact: sum == BE32(data + 0)
```

The startup code runs the same sum over the ROM as one of its first
diagnostics, and a mismatch stops the boot with a Sad Mac (a ROM test
failure).

The sum covers the whole image on every 68k ROM we know except one: the
Macintosh Classic's sum stops at 256 KB, where its built-in ROM disk (§8)
starts. The ROM table records that as a per-row span.

A word sum is blind to the order of the words it adds, so two dumps whose
words are merely rearranged — the result of crossed address lines in a
reader — carry the same, verifying sum.

## 4. The Old World PowerPC checksums

The 4 MiB ROMs of the NuBus and PCI Power Macintoshes, the Network Server
and their relatives are a 3 MiB 68k half — the Toolbox, with the header and
checksum of §3 — followed by a 1 MiB PowerPC section (hardware
initialisation, the nanokernel, the 68k emulator). The header sum covers
only `[4, $300000)`, the 68k half.

The PowerPC section carries a second record. The longword at `$300080` is
the offset from `$300000` of a 40-byte checksum record (the start of the
nanokernel's configuration record); the offset is a multiple of 8 and the
record lies inside the PowerPC megabyte (*observed* on every dump whose sums
verify). Its first 40 bytes are

| Offset in the record | Size | Field |
|---|---|---|
| `$00` | 8 × 4 | byte-lane sums: for each byte lane 0–7 (the byte's offset within its doubleword, i.e. its ROM chip), the 32-bit sum of every byte in that lane |
| `$20` | 8 | 64-bit sum: the 64-bit sum of the image's big-endian doublewords |

Both cover the **entire** image except these 40 bytes, so they see what the
header sum cannot. No published Apple document describes the record; the
values below were recomputed from the dumps and verify.

| ROM | Header sum | Record at | 64-bit sum |
|---|---|---|---|
| Power Macintosh 6100/7100/8100 | `$9FEB69B3` | `$30C000` | `$DEDC602CFC3B9221` |
| Power Macintosh 7500/8500/9500 v1 | `$96CD923D` | `$30D000` | `$C241CD82BF90797A` |
| Apple Network Server, Open Firmware 1.1.22 | `$962F6C13` | `$30D000` | `$D540B3DD5BCF9CAA` |
| Apple Network Server, 2.0 prototype | `$49B2BE8F` | `$30D000` | `$5F2AEEB25507B2CB` |

The header sum alone is ambiguous here. Three Network Server ROMs (Open
Firmware 1.1.20.1, 1.1.22 and 2.26NT) share `$962F6C13`, and the 2.26B6 ROM
shares `$9630C68B` with the Power Macintosh 9500 v2 ROM: the ROMs differ
only in the PowerPC section. And damage in the last megabyte leaves the
header sum intact. The 64-bit sum resolves both, and when it fails the lane
sums say which chip is bad.

The same record is present in the "Mac OS ROM" file a New World Macintosh
loads from its System Folder. The Bandai Pippin ROMs have it too, but their
sums cover some other range; the ROM table verifies only their 68k half.

## 5. The Lisa and Macintosh XL boot ROM

The 16 KB boot ROM is two 8 KB byte-slice chips, one holding the high byte
of every word and one the low byte, interleaved into one image. It has no
Macintosh header:

| Offset | Contents |
|---|---|
| `$0000` | The reset SSP, `$00000480`, on every revision |
| `$3FFC` | The version: `$02` `'H'` for the Lisa 2 rev H ROM (`$0248`), `$0341` for the Macintosh XL "3A" ROM |
| `$3FFE` | The **check word** |

The ROM's first diagnostic, `ROMTST` in the Lisa Boot ROM source (rev 2H),
checks it. It adds each word from `$0000` up to `$3FFE` into a 16-bit
accumulator and rotates the accumulator left one bit after each addition
("to catch multiple bit errors"), then adds the check word; an intact ROM
leaves zero, and a failure hangs the machine before it can display
anything. The check word is chosen to make the sum zero, so it identifies
the ROM build. The check covers both chips, so a swapped high/low pair
fails it.

| ROM | Check word | Version |
|---|---|---|
| Lisa 2, rev H | `$3F7B` | `$0248` |
| Macintosh XL, "3A" | `$D905` | `$0341` |

## 6. One ROM, several machines

From the Macintosh II family on, Apple shipped one ROM image in several
models, and the ROM decides which machine it is running on from hardware
straps. The Universal 256 KB ROM (`$97221136`) serves the IIx, IIcx and
SE/30 and reads two port bits:

| Model | VIA1 PA6 | VIA2 PB3 | Gestalt machine ID |
|---|---|---|---|
| Macintosh IIx | 0 | 0 | 7 |
| Macintosh IIcx | 1 | 1 | 8 |
| Macintosh SE/30 | 1 | 0 | 9 |

The same holds later: the Power Macintosh 6100/7100/8100 share one ROM and are
told apart by a machine-ID register, and the 7500/8500/9500 by the Grand
Central BoxID register. A ROM's identity therefore names a set of machines,
not one.

The Universal ROM is also "32-bit dirty": it uses the top byte of
addresses for flags, so these machines need the MODE32 extension to run
the Memory Manager in 32-bit mode. The `$067C` ROMs, from the IIci on, are
32-bit clean.

## 7. The Macintosh Plus revisions

All three Plus ROMs are 128 KB, two 64 KB chips, with version `$0075`
([compact.md](../machines/compact/compact.md) §2.5), so
only the checksum tells them apart:

| Revision | Checksum | Name |
|---|---|---|
| 1 | `$4D1EEEE1` | "Lonely Hearts" |
| 2 | `$4D1EEAE1` | "Lonely Heifers" |
| 3 | `$4D1F8172` | "Loud Harmonicas" |

The later revisions fix SCSI problems of the first.

## 8. Inside the ROM

From the Macintosh Plus on, a ROM holds a resource map — `DRVR` drivers,
`CODE`, `FONT`, `CURS` and the rest — that the Resource Manager reads as the
ROM resource file. The Macintosh Classic's ROM also carries a bootable
System disk in its upper 256 KB (booted by holding Command-Option-X-O at
startup), which its header sum does not cover (§3).

## 9. Open questions

- The PowerPC checksum record's fields beyond the first 40 bytes are not
  described here.
- No published Apple document gives the checksum algorithms; they are
  established from the ROMs themselves (§3, §4, §5).

## Appendix A. Granny Smith implementation notes

How the emulator identifies, verifies, catalogues and provides ROMs — the
ROM table, `machine.rom.identify`, the offer registry for card ROMs and the
test fixtures — is [rom.md](../../internals/core/memory/rom.md).

## References

1. Macintosh, Lisa and Power Macintosh ROM images: the header fields,
   checksums and checksum records as read from dumps whose sums verify
   (*observed*).
