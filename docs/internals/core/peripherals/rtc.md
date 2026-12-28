# RTC — the clock and parameter-RAM model (`rtc.c`)

`src/core/peripherals/rtc.c` models the Macintosh real-time clock: a
32-bit seconds counter and 256 bytes of battery-backed parameter RAM
(20 bytes on the 128K and 512K chip, which has no extended commands), reached either through the three-wire
serial interface on VIA1 port B (the classic chip on the Plus and the II
family) or as plain storage behind Egret or Cuda, which carry the same
clock and PRAM in their own firmware. The chip itself — its command set,
the write-protect register and the PRAM layout — is documented in the
hardware reference, [rtc.md](../../../reference/hardware/rtc.md); this page
covers how the emulator seeds, keeps and resets it.

## 1. Responsibilities & design

The clock is a **simulated-time counter**. It advances once per second of
emulated time (the `one_second` scheduler event), never by host time.

1. **Created → the host wall clock, in local time.** The clock's power-on
   value is the description's `clock`, which `machine.boot` reads from the
   host — `rtc_host_local_seconds`: `time(NULL)` plus the host's current
   UTC offset (`localtime_r`'s `tm_gmtoff`, DST included) plus the 1904
   epoch offset — and nowhere in the build; the RTC's construct takes it as
   its `seconds` parameter (`rtc_init`).
   The Mac RTC counts *local* seconds — the OS displays the counter as-is
   and keeps the zone separately — so a UTC seed showed a clock hours off
   (#351). A machine nobody gives a time boots at the real current local
   time, which is what the web UI wants. In the browser `localtime_r` is
   Emscripten's, which reads JS `Date` in the calling thread, so the zone is
   the browser's even on the worker; headless honours `TZ`.
2. **Set → it sticks.** `machine.rtc.time = N` writes the live counter.
   A test that wants a deterministic clock writes it **on the line after
   the boot**: `machine.boot` leaves the guest at zero instructions
   executed, so the write lands before the ROM has read anything and is
   exactly equivalent to seeding at construction.

```lua
machine.boot{model = "se30", ram = 8192, rom = vars.ROM}
machine.rtc.time = 3000000000        -- the device, directly
machine.scheduler.run(...)
```

There is **no staged seed**. Device state is written to the device, never kept in a
special place across a construction. A pin written *before* a
`machine.boot` therefore does nothing to the new machine, which reads the
wall clock (`tests/integration/rtc-seed`, the negative control).

Mode3Clock guests (Copland on the PDM family) read the clock through the
Cuda tick and render it, so their goldens depend on the pin. One caveat is
the guest's, not ours: a pin *earlier* than the file dates on an installed
volume makes Copland's File Manager reject the catalog at volume mount, so
`pm7100-copland-boot` pins a time after its installation.

## 2. Key types & files

| File | Holds |
|---|---|
| `src/core/peripherals/rtc.c`, `rtc.h` | `rtc_t`: the seconds counter, the serial command state, the write-protect bit, the 256-byte PRAM; the chip variant (`rtc_params_t.extended`); the `rtc` and `rtc.pram` objects; `rtc_store_ops` and `rtc_store_none`, the store Egret and Cuda reach |
| `src/core/peripherals/egret.c`, `cuda.c` | the microcontrollers that carry the clock and PRAM as plain storage |

## 3. Behaviour

### 3.1 Across resets and new machines

| Operation | Clock | PRAM | Serial interface |
|---|---|---|---|
| `machine.reset` (level 2) | keeps counting | kept | idle (see below) |
| `machine.restart` (level 3) | keeps counting | kept | idle |
| `machine.boot` (a new machine) | a new chip: the wall clock | the family's defaults | idle |
| `checkpoint.load` | the saved value | the saved bytes | the saved state |

The RTC is battery-backed and is not on any board's `/RESET` net, so no
reset or power cycle touches the counter or the PRAM: they survive for the
hardware's own reason, because nothing destroys the chip. What a reset does
reach is the **serial interface**: when VIA1 is reset it stops driving
port B, the RTC's `/CE` line floats to its pull-up, and the chip abandons
any transfer the guest left half-done. `rtc_deselect` models that edge
(it is the RTC's `reset` operation, which the /RESET walk,
`object_reset_tree`, reaches): the
command and shift state go back to waiting for a command byte, the data
line is released, and the chip's idea of the clock line goes to high: the
clock line floats to its pull-up like `/CE` and the data line, and the board
publishes undriven port-B pins as high (pull `0xFF`). That last part matters
— `rtc_input` acts only on a rising clock edge, so the chip must hold the
level the pin really shows. A chip holding LOW while the pin floats HIGH
takes the first port-B write after the reset as a rising edge: the ROM
drives `/CE` low with the clock still undriven, the chip clocks in a bit
nobody sent, and the ROM's first transaction is framed one place off (a
Quadra 610 read command `$DF` instead of the ROM's own on every warm
restart; before the `/CE` abort, that left the 7.6 hard-disk boot at the
blinking question mark).

### 3.2 The PRAM store

PRAM is initialised at construction from the family's `pram_defaults_t`
(`src/machines/runtime/pram_defaults.c`): the XPRAM validity token, the
Start Manager table, the measured cold MMFlags.  SysParam is left invalid by
that table, so the ROM would run its own `PRAMInit`; the configuration's
records then go over it in the same construct: they are the RTC's
construction parameters (`rtc_params_t.seed`, built by `mac_pram_seed` in
`src/machines/runtime/config_seed.c` from the profile and the
description), and they write SysParam whole and valid -- the ROM's own
values (`pram_defaults_t.sysparam`, measured per ROM) with AppleTalk's
on/off state in `$03` -- and the default startup device. A load replaces
them; a reset or power cycle never sees them. The Open Firmware machines
(TNT, the beige G3) are the exception: Mac OS keeps its PRAM in their 8 KB
NVRAM, not in Cuda, so the same defaults are applied to the NVRAM's PRAM
partition instead (`of_nvram.c`) and the RTC's own PRAM starts zero. `rtc_pram_reset` clears
the store and applies the family's defaults only (not the configuration
seed), ignoring write-protect, for a hardware
reset of the store: the Network Server's fail-safe red button
(`machine.board.pci_bridge[0].gc.gbus.reset_button()` on the Network Server), which resets parameter RAM but not
NVRAM.

The defaults and the seed are written in the 256-byte chip's layout. The
128K and 512K build the 20-byte chip (`rtc_params_t.extended` false, from
the compact board's `rtc_20byte`): it keeps only the SysParam block of that
image, at its own physical addresses (the 16-byte group at `$00`, the
4-byte group at `$10`), its extended commands are unknown one-byte commands,
and `rtc.pram.validate` refuses, as there is no XPRAM token to stamp.

### 3.3 PRAM at construction

**A machine is built with PRAM that has booted before** (`rtc.h`
`pram_defaults_t`; the tables are
[`pram_defaults.c`](../../../../src/machines/runtime/pram_defaults.c)).  A real
Mac's PRAM is battery-backed and almost never blank; the model's is created with the
machine, so at construction the RTC writes:

- the ROM family's **XPRAM token** at `$0C..$0F` (`'NuMc'`; the Plus's is
  `'Bugs'`), so `_InitUtil` keeps the rest of XPRAM;
- its **Start Manager table** at `$76..$89` ([mac-pram.md](../../../reference/formats/mac-pram.md) §3, "Measured per ROM family"):
  default OS Macintosh, startup device SCSI id 0;
- its **MMFlags** at `$8A` as the ROM writes it, plus what a booted System
  leaves set (bit 5 on the PDM family, [mac-pram.md](../../../reference/formats/mac-pram.md) §4.3);  the configuration's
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
the family's own measured defaults ([mac-pram.md](../../../reference/formats/mac-pram.md) §4.1).  A checkpoint restores over all of it; the Open
Firmware machines start from zero until their NVRAM partition format is
modelled.

The startup device is a core setter, `machine.rtc.pram.boot_device = <SCSI
id>` (`$77` and the `$78..$7B` driver refnum `-(33 + id)`); the web page
sets it to the disk it attached.  `machine.rtc.pram.validate` re-stamps the
family's XPRAM token and nothing else.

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
#    repairs this field itself; see mac-pram.md §3)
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

#### 3.3.1 PRAM and integration tests

The chain "set PRAM → cold boot → boot in saved depth" requires
*Mac OS* (specifically, the Monitors control panel, plus `_InitGraf`
running over a populated 'scrn' resource — see mac-pram.md §6.4) to wire the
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
   Finder-at-N-bpp.
4. **Full Monitors-cdev round trip** — boot to Finder, drive the
   Monitors control panel via simulated mouse events to change
   depth, watch the driver call `_SPutPRAMRec`, then reboot and
   verify the saved depth is honoured.  This exercises PRAM
   end-to-end but is slow (each iteration takes a full Finder boot
   plus a control-panel UI run) and brittle (depends on the exact
   pixel layout of the System 7.0.1 Monitors cdev's UI).  The only
   path that produces a "this saved value really survived a cold
   boot" assertion.

The `iicx-video-modes` integration test avoids all four: it cold-boots the
IIcx once per (monitor sense, depth) pair with the slot-9 record seeded to
match the card exactly — BoardID `$0027`, the wanted depth in byte 2, and
in bytes 3–4 the mode spID whose low 3 bits equal the current sense — so
PrimaryInit's invalidate path does not fire and the depth survives to the
"Welcome to Macintosh" screen, which the test compares with a reference
image.

#### 3.3.2 The slot record's clock-type and sense bytes

**The clock-type byte (slot-PRAM byte 6)** is the flag that decides
  whether PrimaryInit's invalidate path resets the slot
  record on each boot.  The card's clock-type probe returns
  `$00` (Endeavor) on the default JMFB, and a fresh PRAM cell is
  also `$00`, so the comparison succeeds *by coincidence* — the
  clock check doesn't fire.  But the
  same code path's sense-line check (low 3 bits of byte 3 against the
  current sense) always fires when the saved low 3 bits don't match the current
  monitor sense, and that's why a hand-seeded
  byte 3 = `$83` (8 bpp + sense `011`) gets rewritten back to
  `$80` + the actual sense.  Test scripts that want to prevent
  this would have to seed the low 3 bits of byte 3 with the
  current monitor's sense (`$6` for 13" RGB → byte 3 = `$A6`)
  *and* keep byte 6 matching the card's clock type, *and* match
  BoardID — at which point you've recreated the cold-boot baseline
  PRAM exactly, with byte 2 being the only meaningful knob.

## 4. Object-model / shell surface

The object surface is `machine.rtc` (`time`, `read_only`) and
`machine.rtc.pram` (`peek`, `poke`, `dump`, `snapshot`, `restore`,
`validate`, `boot_device`) on the 68k machines; on the PowerPC ones the
RTC is a child of the I/O controller that carries it
(`machine.board.amic.rtc` on the PDM, `machine.board.pci_bridge[0].gc.rtc`
on TNT, `machine.board.grackle.heathrow.rtc` on the beige G3). A `poke` honours the guest's write-protect bit
the way the chip's command stream does; `rtc.pram.restore` on a running
machine is refused while the guest has protected the store.

## 5. Checkpointing

`rtc_checkpoint`/`rtc_load` save the plain-data prefix of `rtc_t`: the
seconds, the serial command state, the write-protect bit and all 256 PRAM
bytes. The chip variant is a fixed machine property, set from the
constructor argument and not saved. The one-second tick is a saved
scheduler event, armed at power-on.

## 6. Testing

- `tests/unit/suites/rtc` covers the command set, the 20-byte variant and
  the write protect.
- `object-rtc` checks the object surface; `rtc-seed` the clock rules of
  §1 (with the negative control of a pre-boot pin); `pram-construction`
  the construction defaults; `tnt-nvram-lifetime` the TNT NVRAM's
  lifetime.

## 7. Known debts

None recorded.

## 8. See also

- [rtc.md](../../../reference/hardware/rtc.md) (reference): the chip, its command set and the PRAM layout.
- [cuda.md](cuda.md): Cuda, which carries the clock and PRAM.
- [checkpointing.md](../checkpointing.md): what a checkpoint keeps across machines.

## References

1. Apple Computer, *Guide to the Macintosh Family Hardware*, 2nd ed.
   (1990), chapter 3 ("The Real-Time Clock") and Table 14-2.
2. Apple Computer, *Network Server Hardware Developer Notes*, §3.1.7
   ("NVRAM").
