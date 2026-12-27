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

## The two rules for the clock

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

There is **no staged seed**. An earlier design held a pre-boot
`rtc.time` in a module-scope static until the next `rtc_init` adopted it;
only the PDM family ever consumed it, so a pre-boot pin was silently
discarded everywhere else, and — because it was never cleared — a pin set
by one test row would have carried over to every machine built after it in
the same process. Device state is written to the device, never kept in a
special place across a construction. A pin written *before* a
`machine.boot` therefore does nothing to the new machine, which reads the
wall clock (`tests/integration/rtc-seed`, the negative control).

Mode3Clock guests (Copland on the PDM family) read the clock through the
Cuda tick and render it, so their goldens depend on the pin. One caveat is
the guest's, not ours: a pin *earlier* than the file dates on an installed
volume makes Copland's File Manager reject the catalog at volume mount, so
`pm7100-copland-boot` pins a time after its installation.

## Across resets and new machines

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

## The PRAM store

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

The object surface is `machine.rtc` (`time`, `read_only`) and
`machine.rtc.pram` (`peek`, `poke`, `dump`, `snapshot`, `restore`,
`validate`, `boot_device`) on the 68k machines; on the PowerPC ones the
RTC is a child of the I/O controller that carries it
(`machine.board.amic.rtc` on the PDM, `machine.board.pci_bridge[0].gc.rtc`
on TNT, `machine.board.grackle.heathrow.rtc` on the beige G3). A `poke` honours the guest's write-protect bit
the way the chip's command stream does; `rtc.pram.restore` on a running
machine is refused while the guest has protected the store.

## References

1. Apple Computer, *Guide to the Macintosh Family Hardware*, 2nd ed.
   (1990), chapter 3 ("The Real-Time Clock") and Table 14-2.
2. Apple Computer, *Network Server Hardware Developer Notes*, §2.7
   ("NVRAM").
