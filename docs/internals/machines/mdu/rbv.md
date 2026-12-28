# RBV — the RAM-Based Video chip

The **RBV** ("RAM-Based Video", Apple part 343S1019) is the combined
video-control + interrupt-aggregation ASIC used by the Macintosh IIci and
the IIsi (the LC family's V8 is a different part). In Granny Smith it is
implemented as a flat peripheral module:
[src/machines/runtime/rbv.c](../../../../src/machines/runtime/rbv.c) /
[rbv.h](../../../../src/machines/runtime/rbv.h). Hardware reference:
[rbv.md](../../../reference/machines/mdu/rbv.md) (register file §2,
the IIsi and the V8 §1.5).

On the IIci the RBV **replaces the VIA2** of the IIcx-family machines: it
lives at physical `$50F26000`, aggregates the slot / SCSI / sound
interrupts into a single 68030 **IPL 2** assertion, owns the
soft-power-off and external-cache control bits, and carries the built-in
video's monitor-sense + depth register. The framebuffer (the bottom of
Bank A in main RAM) is scanned out by the
[builtin_rbv_video](../../../../src/machines/mdu/builtin_rbv_video.c)
NuBus pseudo-card through a Bt478 VDAC at `$50F24000`; the RBV only holds the
depth/monitor register (`RvMonP`) and the slot-0 video VBL interrupt
(`RvIRQ0`).

## 1. Responsibilities & design

The RBV is a flat peripheral module the MDU boards (and, as Sonora's pseudo-VIA2, the V8 family) build: a register file that composes its interrupt flags live from level inputs and drives one combined interrupt, the soft-power and video control bits, and the monitor-sense and depth register. Its source is in `runtime/` because two families use it (the internals README registers the placement).

## 2. Key types & files

```c
rbv_t *rbv_init(rbv_variant_t variant, uint8_t sense3); // RBV_VARIANT_IICI; sense3: the monitor strap (6 = 13" RGB, 7 = none)
extern const struct class_desc rbv_class;          // the engine's `rbv` node; parameters `variant`, `sense`
void rbv_load(rbv_t *rbv, checkpoint_t *cp);      // a saved RBV over one as built
extern const reg_port8_t rbv_reg_port; // registers by their offsets; the island decodes the window
line_t *rbv_irq(rbv_t *rbv);          // the combined interrupt -> IPL 2
pulse_t *rbv_power_off(rbv_t *rbv);   // RvPowerOff's 1 -> 0 edge
line_t *rbv_blank(rbv_t *rbv);        // RvVIDOff, on change
pulse_t *rbv_mode(rbv_t *rbv);        // the depth field, on change
pulse_t *rbv_exp_written(rbv_t *rbv);   // RvExp writes (the V8 family's bank sizes)
pulse_t *rbv_datab_written(rbv_t *rbv); // RvDataB writes (the LC's address-map bit)
void rbv_assert_slot_irq(rbv_t *rbv, int slot);  // slot 0 = built-in video
void rbv_clear_slot_irq(rbv_t *rbv, int slot);
void rbv_set_scsi_irq(rbv_t *rbv, bool active);  // RvSCSIRQ
void rbv_set_scsi_drq(rbv_t *rbv, bool active);  // RvSCSIDRQ
void rbv_set_snd_irq(rbv_t *rbv, bool active);   // RvSndIRQ
```

The outputs are connections (`line_t`, `pulse_t`) the board connects in
its family's connect (`rbv_board_connect`, `mdu_connect`).

The `RBV_VARIANT_V8_IISI` variant (the IIsi's RBV — Apple names the IIsi's part RBV, and the V8 is the LC's; the
register file is identical in size and layout and a few bit names differ)
is carried by the IIsi ([iisi.c](../../../../src/machines/mdu/iisi.c));
the variant gates naming/inspection and any V8-only side effects.

## 3. Behaviour/algorithms

### 3.1 Register file

Eight 8-bit registers at small byte offsets from `$50F26000`:

| Offset | Name      | Dir | Purpose |
|--------|-----------|-----|---------|
| `$000` | `RvDataB` | R/W | Control: cache-disable, bus-lock, soft-power-off, cache-flush, NuBus transfer-mode, sound-source, parity-test |
| `$001` | `RvExp`   | R/W | Expansion register (accept-and-log) |
| `$002` | `RvSInt`  | R   | Slot interrupt status (`RvIRQ1..6` = bits 0-5, `RvIRQ0` = bit 6); active-low |
| `$003` | `RvIFR`   | R/W | Interrupt flags: `RvSCSIDRQ` b0, `RvAnySlot` b1, `RvSCSIRQ` b3, `RvSndIRQ` b4, bit 7 = any-enabled-pending (read) / set-clr select (write) |
| `$010` | `RvMonP`  | R/W | Monitor parameters: depth `RvColor1..3` (bits 0-2), monitor-sense `RvMonID1..3` (bits 3-5, read-only), `RvVIDOff` b6, `RvVID3St` b7 |
| `$011` | `RvChpT`  | R/W | Chip-test register (accept-and-log) |
| `$012` | `RvSEnb`  | R/W | Slot-interrupt enable (bits 0-6; bit 7 = set-clr select on write) |
| `$013` | `RvIER`   | R/W | Interrupt enable (bits 0-6; bit 7 = set-clr select on write) |

**Byte-lane aliases**

Apple's *shared* VIA2/RBV OS code reaches the IFR and IER not at the
native offsets `$003`/`$013` but at the VIA-register-spaced aliases
`Rv2IFR = vIFR + RvIFR = $1A03` and `Rv2IER = vIER + RvIER = $1C13` (the
IER decode requires A4=1 — an RBV ASIC quirk documented in the mac68k
headers). A/UX 3.0.1's level-2 interrupt handler likewise reads the
slot-interrupt register at `vBufA + RvSInt = $1E02` (the 6522 VIA2's port
A carried the slot lines). The RBV memory interface decodes the native
small offsets and these three aliases, so code written either way reaches
the same register. A/UX's IIci kernel needs the `$1E02` alias: reading `$FF`
("no slot pending") there, its handler would spin on the built-in video's
VBL (`RvIRQ0`).

### 3.2 Behavioural model

1. **Interrupt aggregation.** RBV's SCSI / slot / sound interrupts are
   level inputs. `RvIFR` is composed live from the source state on every
   change; the chip asserts a single combined interrupt (→ IPL 2)
   whenever `(RvIFR & RvIER & $7F) != 0`. `RvAnySlot` reflects only the
   slots enabled in `RvSEnb`.
2. **Built-in video VBL.** The video card asserts `RvIRQ0` (slot 0) once
   per frame; the boot ROM polls `RvSInt` bit 6 for it during video init
   and the OS VBL manager runs off it. `RvSInt` reads clear the `RvIRQ0`
   bit (clear-on-read VBL flag — one pulse per frame); on the V8 variant a
   write of `$40` to the slot register also clears it ([v8.md](../v8/v8.md)); NuBus slot bits
   (0-5) are level and not cleared on read.
3. **Soft power-off.** Writing 0 to `RvPowerOff` (`RvDataB` bit 2) pulses
   `rbv_power_off`, which the board connects to the machine's power-off
   (`system_power_off`: the machine is off until a power cycle). An
   IIcx-style arm/debounce ignores the bit-low state the ROM leaves
   before the OS first drives it.
4. **Depth changes.** Writing the `RvMonP` depth field (bits 0-2) pulses
   `rbv_mode` so the video card reshapes `display_t`.
5. **Monitor sense.** The strap (the `rbv` node's `sense` parameter) that
   `rbv_init` latches into `RvMonP` bits 3-5 is the code the video card is
   built with, and the card's raster
   follows it (see "Monitor sense" below).

### 3.3 Monitor sense

The monitor on the built-in port is chosen in the boot document, as on
any display device: `displays.builtin.monitor` (`catalog.profile` lists
the choices under `displays.builtin.monitors`). The build resolves it to
the 3-bit sense code, which both the RBV (`RvMonP`) and the video card
read; the `video_sense=` debug override sets a raw code instead. The
codes modelled (hardware reference [rbv.md](../../../reference/machines/mdu/rbv.md), monitor sensing §3.5):

| Sense | Monitor id | Raster | IIci | IIsi |
|---|---|---|---|---|
| `110` (6) | `13in_rgb` (default) | 640×480, 1/2/4/8 bpp | yes | yes |
| `001` (1) | `15in_portrait` | 640×870, 1/2/4 bpp (no 8 bpp, Table 12-3) | yes | yes |
| `010` (2) | `12in_rgb` | 512×384, 1/2/4/8 bpp | reserved — halted | yes |
| `000` `011` `100` `101` | — | halted | halted | halted |
| `111` (7) | `none` | halted | halted | halted |

The decode is the card kind's monitor list: `builtin_rbv_video` (IIci)
lists the first two rows, `builtin_rbv_iisi_video` (IIsi) all three, and a code
with no row there halts video. The geometry comes from
`display_timing_for_sense` (`display_timing.h`); stride is width × depth.
The raster is a power-up strap, fixed for the life of the machine (a
checkpoint restore rebuilds with the same code). A halted RBV presents a black
640×480 stub (`display_set_scanout` with no buffer) and raises no `RvIRQ0`
VBL, since it drives no sync. Measured: the IIci ROM drives the Portrait
at 640×870 (`ScreenRow` 80 at 1 bpp) and the IIsi ROM the 12" RGB at
512×384 (`ScreenRow` 64), both to the no-disk "?" screen
(`suite-iici` row `iici-portrait`, `suite-iisi` row `iisi-12in-rgb`).
Not modelled: startup-mode (`displays.builtin.mode`) records for any
monitor but the 13" RGB.  (The printed sense quirks of ignoring monitor
ID bit 1 and reading `011` as VGA are the LC's V8, a different part from
the IIsi's RBV ([rbv.md](../../../reference/machines/mdu/rbv.md) §1.5), so they do not apply here.)

**A monochrome monitor shows the blue gun.** The 15" Portrait has one
video input, and the ROM's RBV driver loads its grays into the VDAC's blue
component only (measured: the 2 bpp table is `00 00 FF`, `00 00 C8`,
`00 00 89`, `00 00 00`). When the strapped monitor is one the monitor
catalog marks `grays`, the card scans its active CLUT window through a view
that shows blue as luminance (`builtin_rbv_video.c`, `mono_view`); the VDAC
read-back still returns the triple the driver wrote. Showing the triple
drew a Portrait desktop at 2 or 4 grays in blue (E2-10, as S1018-58 on the
PDM); row `iici-portrait-mono`.

The chip-test register, the genuine NuBus transfer-mode pins, the
parity-error generation, and the external-cache side effects are
accept-and-log.

## 4. Object-model / shell surface

The engine's `rbv` node, with parameters `variant` and `sense`, the interrupt controller's attributes, and `variant`, `slot_pending`, `slot_enable`, `monp`, `datab` (read-only); `log.set class=rbv`.

## 5. Checkpointing

The block is the RBV's plain-data register prefix (`rbv_checkpoint`), loaded over the RBV as built (`rbv_load`).

## 6. Testing

`suite-iici` and `suite-iisi` (every row reaches the desktop through the RBV's interrupts and video register); the V8 suites ([v8.md](../v8/v8.md)).

## 7. Known debts

None.

## 8. See also

- [docs/internals/machines/mdu/iici.md](iici.md) — the machine that uses the RBV.
