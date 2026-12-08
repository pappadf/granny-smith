# TNT family — Power Macintosh 7500/8500/9500

`src/machines/tnt/` implements the second-generation PCI Power Macintosh
platform ("TNT"): the repository's first PCI machine, its first
Open-Firmware machine, and its first machine with little-endian device
windows.  As on PDM, `config_t.cpu` is NULL — the classic 68k world
exists only as ROM bytes the PowerPC executes — but where PDM's HWInit
did the hardware bring-up, on TNT even that is guest code: the ROM's own
**Open Firmware 1.0.5** probes the chipset, sizes memory and builds the
device tree on our CPU core.

Models: `pm7500` (7500/100, 100 MHz 601, one Bandit), `pm8500` (8500/120,
120 MHz 604, two Bandits), `pm9500` (9500/132, 132 MHz 604, two Bandits);
all sharing the 1995-08 TNT ROM (stored checksums `96CD923D` v1 /
`9630C68B` v2, covering the image's 3 MB 68k half).  The 8500/9500 are
the first machines on the `CPU_MODEL_PPC604` core model
(docs/internals/core/cpu/ppc.md, "The 604 model").  The same ROM also runs
`pm7200` (7200/90, 90 MHz 601), the Catalyst board with Platinum in
Hammerhead's place (see "The Catalyst board" below).

One file per model holds its board descriptor and its profile; what the
Macintosh models share is written once in `tnt.h` — `TNT_MAC_PROFILE_COMMON`
(bus width, ROM size, LocalTalk, the SuperDrive, the family and its
NVRAM check), `TNT_CPU_601` / `TNT_CPU_604`, `TNT_MAC_BOARD_COMMON` (the
`$39` Hammerhead identifier, MESH, Chaos) and the strap macros
(`TNT_BOXID_7500` / `_8500` / `_9500`, `TNT_HH_R20_7500` / `_9500`) with the
reasoning behind each bit, which the 1997 boards take over from their
predecessors instead of retyping.

Sources: Apple, *Power Macintosh 7500 and 8500 Computers* Developer Note
(1995); Apple, *Power Macintosh 9500 Computer* Developer Note (1995);
Motorola, MPC604UM/AD; the shipping ROM itself (its Open Firmware device
tree, 68k DecoderInfo tables and ConfigInfo page are the primary
behavioral oracle), cross-checked against the OS driver corpus for these
exact machines (Linux powermac, NetBSD macppc, OSF/Apple MkLinux DR3).
Hardware reference: [tnt.md](../../../reference/machines/tnt/tnt.md)
(family), [pm7500.md](../../../reference/machines/tnt/pm7500.md) /
[pm8500.md](../../../reference/machines/tnt/pm8500.md) /
[pm9500.md](../../../reference/machines/tnt/pm9500.md) (machines) and the
device pages they link, cited by section below.

## Board model

The board model is the chipset skeleton plus the DMA architecture:

- **Hammerhead** (`hammerhead.c`) — the north bridge (system bus / DRAM /
  ROM / L2 controller) as a logged store-and-readback register file of
  128 x 32-bit registers on `$10` centres at `$F8000000`, big-endian (the
  one non-LE block).  Attested specials: the `$3001xxxx` part identifier
  POST gates on, the uniprocessor ArbConfig/WhoAmI/IntReg values, and the
  no-L2 presentation that makes POST skip its cache test.  The DRAM bank
  base registers (`+$1C0..+$4F0`, 26 banks) are modelled — fitted to
  POST's probe and pair-merging pass (the ANS diagnostic rows held the
  fit); everything else is store-and-readback, with every access logged.
  (Reference: [hammerhead.md](../../../reference/machines/tnt/hammerhead.md)
  §2.1 for the register window, §2.2–§2.8 for the specials, §2.10 for the
  bank base file.)
- **Bandit x2 + Chaos** (`bandit.c`) — the AR-to-PCI host bridges
  (`$F2000000`, `$F4000000` on two-bridge boards) and the display-bus
  variant (`$F0000000`).  This file is the family's **PCI bridge
  adapter**: it owns the chipset facts and delegates every config cycle
  to the generic bus controller in
  [core/peripherals/pci](../../core/peripherals/pci.md).  Config
  address/data ports at `+$800000` / `+$C00000` (little-endian; zero =
  idle; `data + (offset & 3)` carries the low offset bits), type-0
  one-hot IDSEL, and the bridge's own device-11 header (vendor `$106B`,
  device `$0001`, revision 3) registered as an ordinary device with
  `$48` address-select and `$50` mode-select (latching coherency bit) as
  its two quirk registers.  Mode-select byte 0 bit 0 is the **endian
  bit**: set at power-on for the straight byte lanes every Macintosh OS
  runs on, cleared by the firmware (`... cdata xb@ 0fe and cdata xb!`)
  when it enters a little-endian client, at which point the bridge
  reverses its eight byte lanes for everything it forwards — the
  pass-through Grand Central island, the PCI memory and I/O windows, and
  bus-master DMA on its way to host memory — and its own config address
  and data ports with them (the firmware's `set-caddr` stores a natural
  one-hot address with `xl!`, which is the byte-flipping variant only in
  big-endian mode, so in little-endian mode the flip has to come from the
  bridge; a reversed 32-bit access simply reads and writes the
  little-endian config dword as-is).  That
  hardware reversal is the counterpart to the 604's little-endian address
  munge: the two cancel, so a little-endian client reaches every PCI-side
  device with plain loads and stores.  It is what lets Apple's 2.26NT
  Open Firmware keep its serial console across the mandatory
  little-endian configuration reboot when booting Windows NT.  Devices
  0-10 and empty IDSELs read all-ones because nothing is registered there
  — not because of a literal.  Chaos
  config space is read-restricted (`$00-$0F`, `$14`, `$18`) and ignores
  writes outside its two BAR offsets; both quirks are applied in the
  adapter, around the generic dispatch, because they are facts about
  Chaos rather than about the device behind it.  The two 256 MB PCI
  memory spaces are handed to their buses as decode **windows**: an
  access there reaches whichever seated device's BAR decodes it, and
  takes a recoverable transfer error when none does (the BART pattern).

  Each Bandit also forwards an **8 MB PCI I/O window at its own base**
  (`$F2000000`, `$F4000000`), driving only the low 16 address bits, so
  the 64 KB I/O space aliases through it 128 times.  The bridge's own
  `ranges` property, dumped from a real 9500 under Open Firmware (Apple
  TN1062), is the specification:

  ```
  01000000 00000000 00000000  F2000000  00000000 00800000   I/O,  8 MB
  02000000 00000000 F3000000  F3000000  00000000 01000000   mem, 16 MB
  ```

  So the two 16 MB windows above a Bandit are **not** interchangeable:
  the bridge base carries PCI I/O, and the next 16 MB is pass-through
  MEMORY — which is how Grand Central is reached.  (Earlier text here and
  in `tnt.h` had this the other way round.)  Chaos claims no I/O window
  at all.

  `$90000000` has two claimants, and which one gets it is decided by what
  actually seated rather than by machine name.  TN1062 pins 256 MB there
  for **Bandit 2**; Chaos's VCI window is at the same address.  On real
  hardware they never collide — a 9500 has no Chaos, a 7500/8500 has no
  Bandit 2 — but our `pm9500` carries both, because Chaos is the stand-in
  host for the onboard video the real machine does not have, and that
  stand-in only materialises when no socket supplied a display card
  (`PCI_SLOT_BUILTIN_FALLBACK`).

  So `tnt_bandit_claim_memory()` runs once the buses hold their slots' cards: if the VCI
  bus has a device, Chaos keeps the window it needs to reach that device's
  apertures; if it is empty, Bandit 2 takes it.  The `$48` address-select
  register follows by construction — a bridge advertises the range only if
  it claimed it — because an OS derives the bridge's ranges from `$48` and
  the register must describe what the model actually decodes.  When Chaos
  leaves `pm9500` for good the condition collapses to "Bandit 2 always
  claims it" with no other change.  (Reference:
  [bandit.md](../../../reference/machines/tnt/bandit.md) §2.2–§2.3 for
  the config ports, §2.5–§2.6 for the address/mode-select registers, §3.4
  for the windows, §3.10 for Chaos.)
- **Grand Central** (`grand_central.c`) — the I/O controller: a 128 KB
  little-endian island at `$F3000000` (Bandit 1's pass-through MEMORY
  window — *not* its I/O window, which is at the bridge base).  The model populates the interrupt block (`+$20..$2C`), the
  VIA1/Cuda window (`+$16000`, 16 byte-wide registers on `$200` centres),
  both ESCC apertures (`+$12000` legacy / `+$13000` native, one shared
  Z8530 core; only `+$00`–`+$3F` of the native aperture reach the cell,
  the decode and the ESCC's DBDMA ports being the ones Heathrow uses,
  `runtime/escc_dbdma.c`), BoxID (`+$1A000`), the banked NVRAM (`+$1D000` bank
  port / `+$1F000` data window on `$10` centres, 8 KB), and the eleven
  DBDMA channel windows (`+$8000+n*$100`).  The byte-wide cells decode
  through a range table (`gc_io_ranges`) on the shared I/O engine
  (`machines/runtime/board_io.c`); the board deltas — MESH on the
  Macintosh boards only, MACE and the GBUS blocks on one side each — are
  row guards (`present`), so a block and its guard are written once for
  reads and writes.  The little-endian longword blocks keep their own
  32-bit path (`gc_access32`).  It also carries AWACS
  (`+$14000`; output on DBDMA channel 8, input on channel 9, which records
  silence at the codec rate — MacTest Pro's play/record test runs both)
  and the RaDACal RAMDAC (`+$1B000`, control.c); the SWIM3 aperture
  (`+$15000`, swim3.c) is the shared floppy controller on DBDMA channel 1;
  the internal MESH SCSI (`+$18000`, `scsi_mesh.c` — DATA OUT, programmed
  or DMA, ends in a phase mismatch when the target takes fewer bytes than
  the count; message-out, command, status and message-in also run over
  DMA, DMA data-out is paced by REQ, a STATUS/MSGIN phase mismatch also
  raises CMDDONE, and channel 10's s-bits carry s7 no-error, s6
  no-exception and s5 sequence-running for DBDMA conditions — Rhapsody
  DR2's driver uses all of these; absent on the Network Servers) and the
  external 53C94 chain (`+$10000`) are modelled.  The MACE Ethernet
  (`+$11000`; Mac boards only) is the shared Curio core
  ([mace.md](../../core/peripherals/mace.md)), wired by `tnt_mace.c` to
  DBDMA channels 2/3 and Grand Central source 14, with no wire behind it:
  a frame on channel 2 (its OUTPUT_LAST the FIFO's EOF) completes as a
  good transmission (XMTFS = XMTSV, XMTINT; s5 follows XMTSV) and goes
  nowhere, and nothing is ever received —
  enough for Rhapsody DR2, Open Firmware and MkLinux, whose drivers
  transmit as soon as the interface comes up and hung on a stalled
  channel.  (Reference:
  [grand-central.md](../../../reference/machines/tnt/grand-central.md)
  §2.1 for the window and its decode law, §2.2 for the interrupt block,
  §2.5 for the device apertures.)
- **DBDMA** (`dbdma.c`) — the descriptor-based DMA engine: one
  implementation, eleven channels (channel *n* raises Grand Central
  interrupt *n*), each a little-endian register file (`channelControl`
  mask/value writes, `channelStatus`, `commandPtrLo`, plus the three
  condition-select registers kept live) executing 16-byte little-endian
  descriptors fetched from guest physical memory against a per-channel
  injected device port `{out, in, s_bits}`.  Register truth is the
  shipping-silicon programming model Linux and OSF/NetBSD agree on
  (command nibble 31:28 with NOP=6/STOP=7; branches, waits and
  interrupts are the b/w/i modifier fields; status RUN/PAUSE/FLUSH/WAKE/
  DEAD/ACTIVE/BT at `$8000..$0100`) — Apple's pre-release 1993 `DBDMA.h`
  describes an earlier revision Grand Central does not implement.
  Design invariants, all unit-pinned (`tests/unit/suites/dbdma`): status
  transitions are synchronous with the control write (the canonical
  stop/reset poll loops terminate on the next read), descriptors are
  refetched rather than cached (the operation-word commit rule; STOP
  parks *on* its descriptor so the overwrite-and-WAKE ring idiom works),
  and `resCount`/`xferStatus` write-back is guest-visible *before* the
  channel interrupt.  The WAIT modifier is evaluated at command
  *completion*, after the command has done its work and before its
  branch, write-back and interrupt (CHRP I/O Device Reference
  §15.4.5–§15.4.7): a held command is not re-run when the wait clears,
  so a STORE_QUAD to MESH's sequence register issues the sequence once
  (Rhapsody DR2 stores with a wait on "sequence running").  A device
  kick raised from inside the channel's own command does not re-enter
  the channel.  Every completed command but STOP writes its result
  word, interrupt or not — the active bit in `xferStatus` is the done
  flag drivers poll (MacTest Pro's codec control test runs a STORE_QUAD
  with no interrupt and waits for it).  STORE_QUAD/LOAD_QUAD are one bus
  access of the command's width, not a byte stream: the board's port
  sends a device address through the bus's 16/32-bit path, so a codec
  command through the AWACS codec-control register reaches it whole.
  A port may supply a `stop` hook, called when software clears RUN, to
  drop what the device buffered for the abandoned program.  FLUSH on an
  executing INPUT command writes its result word even when nothing has
  arrived (xferStatus ACTIVE|FLUSH, full residual): the Mac OS 9 serial
  driver flushes its receive channel and polls that word, and froze the
  beige G3's startup without it (#212).  A channel whose device port is
  not attached yet
  stalls its data commands honestly — except audio-out (channel 8),
  which carries an interim instant-consume sink until the AWACS
  datapath: Open Firmware plays its boot beep through channel 8 and
  polls for completion, so a stalling channel would hang the boot in
  firmware.  Audio-in (channel 9) is attached to the DAVbus record
  path, which delivers silence at the codec rate: Mac OS 8.6 and 9 stop
  recording at startup by setting S0 and polling `channelStatus` until
  the program's conditional branch reaches STOP, so a stalled channel 9
  froze the splash screen (#211).  The codec status word reports
  revision 2 (AWACS): with revision 0, Mac OS 9's GC AWACs plug-in
  declined the part, the "GC AWACs Input" driver's open failed, and its
  failure path kept using freed globals, which corrupted the system
  heap and stopped 9.0.4 (v2 ROM, 64 MB) on the splash with a bus
  error.  A channel's interrupt command asserts a LEVEL on Grand
  Central source n that the host's Clear write acknowledges (see "The
  interrupt fabric").  (Reference:
  [dbdma.md](../../../reference/machines/tnt/dbdma.md) §2 for the channel
  register file, §3 for the command set and status transitions.)
- **Cuda / VIA1** — the third instantiation of the shared behavioral Cuda
  (core/peripherals/cuda.c, firmware 2.37) on one real 6522 behind the island
  decode.  TNT-driven additions to the shared model: the polled no-TIP
  response termination the ROM's early-boot driver uses, the sync-cycle
  abort of an unread response (the OF-to-68k handoff leaves its last ADB
  response untaken), the response-abandonment watchdog, and the re-presentation of a sync-aborted SOLICITED response once
  the sync completes — the abort resets the transport, not the firmware's
  output queue, and the TNT ROM's InitADB sends its ADB SendReset through
  the early polled driver then installs the interrupt driver with the
  reply still in flight.  The machine also feeds the 60.15 Hz reference
  into VIA1 CA1 each frame (the AMIC/AV line, third instance).
- **Control video** (`control.c`) — Control (343S1154) as
  PCI device 11 on the Chaos bus — a registered card kind
  (`tnt_control`, BUILTIN attach) that the machine's slot table names, so
  the runtime device and the configuration view come from one
  declaration.  Open Firmware sizes and assigns its two
  BARs through the Chaos config ports (`$14` = the 4 KB register block,
  `$18` = the 64 MB VRAM aperture, both landing in the `$90000000` VCI
  memory space, which this model now claims and dispatches — unclaimed
  addresses keep the recoverable-fault semantics).  32 little-endian
  registers on `$10` centres (the controlfb map), 4 MB VRAM as two 2 MB
  banks with the mode-dependent aperture views the sizing probe expects
  (bank 2 shows through at `+$600000`; the framebuffer lives in the
  `+$800000` half with pixel 0 at +16 as the Mac OS modes program it --
  see "Control's pixel 0" below), the RaDACal byte cells at GC
  `+$1B000` (index/cursor/misc/CLUT on `$10` centres; misc `$20` bits 3:2
  = 8/16/32 bpp; misc indices with no modelled function hold what is
  written — MacTest Pro walks a bit through `$22`; in the direct-colour modes the table stays in the DAC
  path, published as `display_t.dac_lut` and applied by the renderer and
  by capture alike — MkLinux's console draws palette indexes into 32 bpp
  pixels and relies on it, #147), monitor sense strapped from the boot
  document's `monitor=` (`hires`, the default: line C grounded — extended
  sense `$2B`, the head of the ROM's own mode table; `twopage` grounds all
  three and Open Firmware programs 1152x870; `portrait`, `rubik`, `none`;
  the pick survives `machine.restart` and a checkpoint, #146),
  and VBL as Grand Central interrupt **26** while `intr_ena` is
  set (an earlier map guessed 30; the shipping video driver toggles
  mask bit 26 as it writes `INTR_ENA`, and Apple's own 9500
  external-interrupt table gives 30 to the second-CPU doorbell).  The
  retrace period is the chip's own: pixel clock / (htotal × vtotal),
  with htotal = (hperiod + 2) × 2 and vtotal = vperiod / 2 from the
  timing registers and the pixel clock from the synthesiser the driver
  programs over Cuda I2C (device `$50`, three RdWrIIC packets per
  mode-set carrying {p0, p1, p2}; dot clock = 3.9064 MHz × p1 × 2^p2 /
  p0).  The ROM's 640x480 boot mode is {14, 27, 2} = 30.135 MHz over
  864 × 525 — Apple's 66.67 Hz 13"/14" raster, 66.43 Hz here — and its
  1152x870 mode {11, 35, 3} = 99.44 MHz over 1456 × 915 = 74.63 Hz.
  Until the synthesiser and both period registers are programmed (power
  on, the blanked window of a mode-set) the event runs at a nominal
  60 Hz.  This is Control's retrace and not the 60.15 Hz machine tick:
  `tnt_vbl()` (the frame tick) still feeds VIA1 CA1 once per scheduler frame-unit.
  Scanout presents through the shared `display_t`; geometry derives from
  the blank-pair timing registers (width = (hsblank − heblank) × 2,
  height = (vsblank − veblank) / 2) with the pitch as the scan-line
  stride only — the boot's own 640x480 32 bpp mode programs pitch 2592 =
  640×4 + a 32-byte pan margin, so pitch-derived width paints junk.
  The VBL is bit 2 of INTR_ENA/INTR_STAT (the ROM's ndrv enables `$4`
  then `$C` and spin-polls status bit 2 for the retrace during its
  mode-set).  Exercised end-to-end by the boot to the gray desktop: the ROM's own `mtej`
  control driver mode-sets the chip and QuickDraw paints the gray
  desktop into the BAR-assigned VRAM aperture (`ScrnBase $90800210`).
- **The shared video half** (`tnt_fb.c`) — what Control and Platinum
  have in common, because the RaDACal and the DACula are one RAMDAC
  design: the address / cursor-palette / CLUT ports at GC `+$1B000`
  (`tnt_dac_port_read`/`_write`; each chip decodes its own indexed
  register port at `+$20`), the palette they serve (`tnt_dac_pal_t`, the
  CLUT plus the eight-entry cursor palette, embedded byte-for-byte where
  both chips' state always carried those fields, so neither chip's
  checkpoint block layout moved), the depth code and the CLUT / DAC
  table it selects, the hardware-cursor composite, the retrace-period
  arithmetic and scan-line position, and the three host buffers plus the
  `machine.video` node (`tnt_fb_t.fb_node` / `video_node`).  Each chip
  keeps its CRTC, its clock, its register file, its VRAM decode and its
  VBL wiring.

### The interrupt fabric

(Reference: [grand-central.md](../../../reference/machines/tnt/grand-central.md)
§2.2 for the interrupt block; [tnt.md](../../../reference/machines/tnt/tnt.md)
§5.1 for the collector and its external numbering.)

Four little-endian registers at `+$20` Events (edge-latched) / `+$24`
Mask / `+$28` Clear / `+$2C` Levels (live), with **two clear modes**
selected by Clear-write bit 31 (`ifMode1Clear`):

- **Mode 0** (power-on; the MkLinux scheme): the CPU line follows the
  edge-latched Events, `events & mask`; Events clear by explicit W1C,
  which drops the line even while the source's level stays up.  Rhapsody
  DR2 acknowledges the 53C94's interrupt this way and services the chip
  later from its driver thread; a line that also followed Levels
  stormed (livelocked) there.  The source's next assertion is a new
  edge.
- **Mode 1** (the NanoKernel's scheme): the line is an **output latch**,
  and the scheme is **interrupt-on-CHANGE** (the AMIC INTMODE=1 law) —
  set by any change of an enabled level source (assertion OR
  deassertion), by an enabled event edge, or by unmasking a pending
  source; cleared by the `$80000000` acknowledge; re-asserted only by
  the next change.  The kernel classifies from Levels & Mask and never
  clears Events, so a combinational line would storm forever after the
  first latched edge.  The DEASSERT half is load-bearing: it is the only
  mechanism in the whole kernel/emulator contract that lowers the
  emulated 68k IPL — `ExtIntHandlerTNT` re-reads quiet Levels and stores
  IPL 0 through `EmuIntLevelPtr`; the 68k emulator's delivery path never
  touches the stored IplValue and never calls `PrioritizeInterrupts`
  (the TNT handler stores the value without the `$8000` reprioritize
  flag), so without deassert changes the emulator redelivers the stale
  level forever and the 68k base context starves at its first unmask —
  which was exactly an earlier boot wall.

The mode-1 latch semantics are emulator-derived (pinned by the boot
reaching a correct 60.15 Hz tick rate, and by the T11 desktop requiring
the deassert-change law); revisit if a later rung contradicts them.

**DBDMA channel completions are LEVELS, not pulses.**  A channel that
executes an interrupt command holds its request asserted — visible in
Levels — until the host acknowledges that bit through the Clear
register (`tnt_dbdma_irq` → `tnt_gc_set_source`; the Clear write
deasserts sources 0–10).  This is the only way Mac OS can see one:
`ExtIntHandlerTNT` classifies from Levels & Mask and never reads
Events, so a completion raised as a one-shot event (the model until
the sound fix) reached the 68k side never.  The shipping sound driver
states the contract from its end — it acknowledges channel 8
(`Clear = $100`) before starting a program, and its completion handler
acknowledges again.  With the pulse model the Sound Manager's first
two-buffer program parked on its STOP and its handler never ran: the
firmware beep played (Open Firmware polls), the 68k startup chime and
every later sound — alert beeps, the Sound control panel, Quake — were
silence.  With levels, all of them play (`tests/unit/suites/tnt_gc`
`test_mode1_dbdma_level_ack`; `suite-tnt`'s disk-boot rows assert the
chime on all three models).  For mode 0 (MkLinux/Linux, Rhapsody)
nothing changes: their handlers acknowledge by writing the event bits,
which deasserts the level too.

### PCI slot topology

(Reference: [tnt.md](../../../reference/machines/tnt/tnt.md) §5.1 for the
interrupt numbering; [bandit.md](../../../reference/machines/tnt/bandit.md)
§3.2 for the IDSEL map, §3.9 for the slot lines; the per-machine socket
lists in
[pm7500.md](../../../reference/machines/tnt/pm7500.md) §4,
[pm8500.md](../../../reference/machines/tnt/pm8500.md) §4 and
[pm9500.md](../../../reference/machines/tnt/pm9500.md) §4.)

Each model names a `pci_slot_decl_t` table that the profile encoder and
the build's slot planning (`pci_plan_slots`, `pci_emit_slots`) share, so `catalog.profile`'s `pci_slots` block and the runtime
cannot drift.  The tables more than one model uses live in `tnt.c`
(`tnt_pci_slots_1bandit`, `tnt_pci_slots_9500`, `ans_pci_slots`); every
Power Macintosh table opens with Bandit 1's three sockets
(`TNT_BANDIT1_SOCKETS`, `tnt.h`), the 7200's being nothing else.  Sockets are PCI devices
**13/14/15** on their bridge's bus — the ROM's own `slot-names` bitmask
(`$0000E000`) on the bandit node, corroborated by Apple's Network Server
developer note IDSEL table — and each socket's strapped INTA-D line
(`/INTA`-`/INTD` are tied together per slot on these machines, so there
is no swizzle and a multi-function card collapses onto one line) reaches
a Grand Central external:

| Model | Sockets | Devices | GC interrupts | Builtin |
|---|---|---|---|---|
| 7500 / 8500 | A1 B1 C1 (Bandit 1) | 13 14 15 | 23 24 25 | VCI: Control @ dev 11 |
| 9500 | A1 B1 C1 (Bandit 1) + D2 E2 F2 (Bandit 2) | 13 14 15 each bus | 23 24 25 / 27 28 29 | VCI: Control @ dev 11 |

The numbers are Apple's own 9500 external-interrupt table (External *N* =
GC interrupt 20 + *N*).  They also settle the old 26-vs-30 puzzle: on a
two-Bandit 9500, 26 is Bandit 2's error line and 30 is the second-CPU
doorbell, so on a one-Bandit TNT both are free — which is why Control's
VBL could take 26.  The slot lines are level-sensitive, which the
interrupt block's mode-1 change semantics already handle, deassert edge
included; `tnt_pci_slot_irq` is the whole delivery path.

Every socket ships empty.  A populated socket also sets its **BoxID
presence pin** (`+$1A000` bits 0-5, bit *n*-1 for slot *n*) — the pins
are live population, not a board constant, so an empty socket reads 0
exactly as the hardware does.

Which cards fit a socket is not declared here: it is computed from the
card registry (`pci_card_fits_socket`).  Control is a registered kind
with BUILTIN attachment, so it can never be offered on a socket, and the
9500's `VCI` builtin entry carries forward the documented no-onboard-video
deviation — it materialises only when no socket supplied a display card,
and a seated real PCI display card (the Mach64 GX of `suite-tnt`'s
`pm9500-76-mach64` row) boots the machine instead.

Control is one object, `machine.board.display_bridge.display`: the display
bridge's soldered function (its slot table entry names the function
`display`, as the Network Server's 54M30 and the G3's Rage Pro are their
bridges'), its node the PCI card's -- the generic header, its BARs and its
block -- and its device data the chip (`tnt_control_t`: the registers,
VRAM and RaDACal), started by the card's init (`tnt_control_start`) and
reset by its PCI RST#.  Where it stands down (a 9500 whose socket supplies
the display) or the board has none (the 7200, the Network Servers) there is
no such object, and the board keeps only Control's clock synthesiser behind
Cuda's I2C address $50, in its own block.

### Endianness

The memory map stays big-endian; each LE register block (interrupt block,
BoxID, the Bandit/Chaos config ports; later DBDMA/AWACS/Control) swaps at
its edge with `TNT_LE32` — the family's only sanctioned swap point.
Byte-wide cells on `$10`/`$200` centres need no swapping and are
byte-access only.

## Memory model

(Reference: [tnt.md](../../../reference/machines/tnt/tnt.md) §3.1 for the
physical map, §3.3 for the PCI memory spaces, §3.4 for the ROM decode.)

```
$00000000-RAM top   DRAM -- wherever the Hammerhead bank base registers
                    (+$1C0..+$4F0, hammerhead.c) put the DIMMs: POST
                    probes each bank in its power-on 64 MB window, sizes
                    it, re-bases the banks contiguously from 0 and
                    caches the sizes in NVRAM; OF publishes the result
                    and the tree is the contract afterwards
$80000000-$8FFFFFFF Bandit 1 PCI memory — empty: recoverable fault
$90000000-$9FFFFFFF Chaos/VCI memory — likewise
$F0000000-$F1FFFFFF Chaos bridge + display-bus device space
$F2000000-$F2FFFFFF Bandit 1: PCI I/O (8 MB) + config ports at +$800000/+$C00000
$F3000000-$F3FFFFFF Bandit 1 pass-through memory — Grand Central at the base
$F4000000-$F5FFFFFF Bandit 2 (8500/9500): PCI I/O + ports, then pass-through
$F8000000           Hammerhead register window
$FFC00000-$FFFFFFFF the 4 MB ROM (reset vector $FFF00100)
```

## Boot shape and verification

Cold boot: NanoKernel reset entry (`$FFF00100`) consumes ConfigInfo and
builds the MMU; the exception-table code programs the Cuda pixel-clock
I2C triple; **Open Firmware** probes Hammerhead/Bandit/Grand Central,
sizes memory, writes its environment into a blank NVRAM (`boot`, `ttya`,
`/AAPL,ROM` — observed, settling the seeded-vs-self-initialised
question), and hands off; POST logs to NVRAM; the 68k emulator dispatches
the SuperMario ROM through low-memory init, timer calibration and the <!-- lint-allow: SuperMario -->
live tick chain.

`tests/integration/tnt-rom-ladder` asserts the ladder markers up to
the committed high-water rung (currently **T11**: 68k dispatching as an
identified Power Macintosh 7500, low memory live, the 60.15 Hz tick at
rate, the DBDMA engine playing Open Firmware's beep — its descriptors
live in ROM at `$FFE00090` — through the AWACS datapath against a
sample-exact golden WAV, the interrupt fabric's mode-1 discipline
visible in the registers, and the ROM's native control driver painting
the 640x480 gray desktop into the Control VRAM aperture against a
screen golden).  The run parks hunting for boot media (the MESH disk
path and the floppy both came later — see "The floppy" below and
`suite-tnt`'s disk-boot rows).  The interrupt-fabric and engine semantics
are additionally unit-pinned in `tests/unit/suites/tnt_gc` (the MkLinux
initialisation sequence and events-driven acknowledge, the NanoKernel's
`$80000000` mode-1 latch semantics, NVRAM banking, BoxID, island DBDMA
routing) and `tests/unit/suites/dbdma` (the engine in isolation).

### Machine identity (solved — both halves)

(Reference: [hammerhead.md](../../../reference/machines/tnt/hammerhead.md)
§4.3 for the dispatch, [tnt.md](../../../reference/machines/tnt/tnt.md)
§2.6 for the identity values and the `compatible` strings.)

The shipping ROM identifies the machine TWICE, and neither half is the
community's "BoxID bits 11-12" reading:

- **The 68k routine** (`$FFC14844`): Hammerhead `+$00` first byte `$39`
  selects the TNT path (a `$3001xxxx` identifier is the 7200/Catalyst —
  the earlier reading that made every early boot a 7200), Hammerhead
  `+$20` bit 30 marks the 9500, and BoxID little-endian bit 11 marks
  the 8500.  All three profiles identify: `BoxFlag` `$3E`/`$3F`/`$3D` =
  gestalt 68/69/67.
- **Open Firmware's decode** (OpenFW image `$104db+`, solved by resolving the image's own token dictionary): the model
  selector is `m = (HH+$20 byte0 >> 5) | ((HH+$20 byte0 >> 1) & 8)` —
  `$80` (bit 31) reads as the 7500/8500 class, `$40` (bit 30) as the
  9500 — and the 7500-vs-8500 split is BoxID LE **bit 13** (set =
  7500).  An unrecognised box gets `compatible "AAPL,????"` and a
  device tree with **no `chaos`/`control` display nodes** — which was
  the entire "OF never probes the display" wall.  With the identity
  right, OF instantiates both nodes, probes the VCI bus and
  assigns Control's BARs; the 9500 correctly gets neither node (no
  onboard video on the real machine).

**BoxID bit 8 — the factory-test strap — idles HIGH, and POST tests it
on every boot but the first.** POST (`HWInit`, `$FFF20428`) keeps a log in
Grand Central's NVRAM at `$1040`–`$125F`: a `'RobG'` signature at `$117C`,
a boot counter at `$1180` it increments each boot, its saved return address
at `$1254`. On a boot that finds the signature already there — every boot
after the first on a formatted store, since nothing but Open Firmware's
virgin-store format ever clears the region — it reads BoxID (`lwbrx
$F301A000`, `andi. r6,r6,$100`, `$FFF201FC`) and a CLEAR bit 8 calls
`$FFF21650`: the ROM's **Serial Test Manager** (`*   Serial Test Manager
*` on ttya, `T0`..`T7`/`A`/`Q`/`X) Exit STM` menu, a `>` prompt, a `getc`
with no timeout). Open Firmware never runs, no device tree is built,
Control's BARs are never assigned, the screen stays black. The Macintosh
profiles kept the bit clear on an earlier reading of the strap as "set =
test monitor", which the ladder rows never contradicted because they boot
a virgin store, where POST takes the fresh-log path and never tests the
bit; the Network Server board found the law first (`ans500.c`). The
symptom was #115 — "256 colours leaves Control uninitialised" — which was
really "the second `machine.restart` on any store never boots"; the colour
depth was the innocent bystander that made the reporter restart.
`suite-tnt`'s `pm7500-76-8bpp-restart` holds it: a formatted store, the
depth pinned through `machine.board.pci_bridge[0].gc.control_depth` (Control's record in the NVRAM), a power-cycle, the Finder at 8 bpp.

Known open items:

- ~~The 68k startup chime STILL does not play by the T11 desktop~~ —
  solved: DBDMA completions were modelled as pulses the NanoKernel's
  Levels-classifying handler could not see ("The interrupt fabric"
  above).  The chime, alert beeps and Quake's audio all play now.
- The 7500's 601 RTC tick source keeps the PDM 7,833,600 Hz assumption
  until a ladder rung measures it.
- The `interruptableDeviceTable` / per-channel SCC interrupt split: the
  shared Z8530's single INT line currently fans to Grand Central
  interrupts 15 and 16 together (both 68k IPL 4); not yet split.

---

## The 1997 machines — 7300, 7600, 8600, 9600

`pm7300.c`, `pm7600.c`, `pm8600.c` and `pm9600.c` are the 7500/8500/9500
boards with the 1997 processor cards: a 200 MHz part on a 50 MHz bus and
the L2 cache the developer note fits (256 KB DIMM; 512 KB on the 9600),
reported through Hammerhead `+$E0` (`l2_kb`).  Apple's note keeps the
7600/8600/9600 on their predecessors' machine IDs, and the 1997 ROMs carry
the 1995 Open Firmware image and 68k identification routine byte for byte
([tnt.md](../../../reference/machines/tnt/tnt.md) §6.5), so each board uses
its predecessor's straps verbatim (the `tnt.h` strap macros): the 7300 and
7600 the 7500's, the 8600 the 8500's, the 9600 the 9500's (and the 9500's six-slot PCI table,
`tnt_pci_slots_9500`, kept in `tnt.c` beside the other shared tables).  BoxFlag reads `$3E` / `$3F` / `$3D`.

ROMs: the 1997 v1 image (`$960E4BE9`) serves all four; the later
`$960FC647` serves the 8600/9600; the 7600 also accepts the 1995 images,
which the 7600/120 and /132 shipped with.  The 1997 ROMs reject System 7.6
("This startup disk will not work on this Macintosh model"), so their
coverage boots Mac OS 8.1.

Deliberate simplifications:

- **The CPU is the 604 core with its default PVR (`$0004`), not a 604e
  (`$0009`).**  Under a 604e PVR, POST times the processor by reading HID1's
  PLL configuration (`mfspr hid1`), which the core implements only on the
  750; the read takes a program exception and POST hangs at its `$700`
  trap.  Under the 604 PVR the 1997 POST takes the 1995 path and everything
  above it boots.  Modelling the 604e means a 604e HID1 in the CPU core.
  (`TNT_CPU_604` in `tnt.h` carries the note for the four profiles.)
- **The 7300's machine ID is the System's.**  The note gives the 7300 "a
  new machine ID value: 109", and nothing in the ROM produces it (four
  product records, the 1995 ones).  The System does: System 7.6 and Mac OS
  8.1 patch BoxFlag `$3E` to `$67` (Gestalt 109) when BoxID's little-endian
  bit 15 reads clear on a TNT ROM with a `$39` Hammerhead
  ([pm7300.md](../../../reference/machines/tnt/pm7300.md) §1).  `pm7300`
  therefore straps BoxID bit 15 low — the one bit that differs from the
  7600 — and `suite-tnt-1997`'s 7300 row reads BoxFlag `$67` under Mac OS
  8.1.
- **No dual-processor card.**  The 9600/200MP is not modeled: the core runs
  one PowerPC and Hammerhead's ArbConfig reports TwoCPU clear.
- **No AV hardware** (Plan B video-in, Sixty6), as on the 7500/8500.

Verification: `suite-tnt-1997` (Mac OS 8.1 to the Finder and About This
Computer on all four models: the 7300 and 7600 under the 1997 v1 ROM, the
8600 under the later `$960FC647` ROM, the 9600 under both; System 7.6 from
disk and floppy on the 7600 under the 1995 ROM).  Hardware reference:
[pm7600.md](../../../reference/machines/tnt/pm7600.md),
[pm8600.md](../../../reference/machines/tnt/pm8600.md),
[pm9600.md](../../../reference/machines/tnt/pm9600.md) and the partial
[pm7300.md](../../../reference/machines/tnt/pm7300.md).

## The Catalyst board — the Power Macintosh 7200

`pm7200.c` is the family's one non-Hammerhead board: the 7500's Bandit and
Grand Central, but **Platinum** (`platinum.c`) at `$F8000000` as memory
controller *and* video, the DACula RAMDAC in Grand Central's `+$1B000`
cell, and the 53C94 as the only SCSI bus.  A board delta, not a family:
`tnt_board_desc_t.platinum` makes the family emit Platinum
(`machine.board.platinum`, memory controller and on-board video) where every
other board has Hammerhead and Control, and the board's RAMDAC port at GC
`+$1B000` is Platinum's DACula — plus two plain board facts,
`has_chaos` (clear) and `has_mesh` (clear: a Macintosh board without MESH
has the 53C94 on `machine.board.pci_bridge[0].gc.scsi[0]` and no `scsi[1]`), and `vram_kb`.  Everything
else — the island decode, DBDMA, Cuda, the interrupt fabric, NVRAM — is
shared unchanged.

| Where | Hammerhead boards | Catalyst board |
|---|---|---|
| `$F8000000` window (the controller object's own) | `hammerhead.c` (`hh_read8`/`hh_write8`) | `platinum.c` (`tnt_plat_read`/`tnt_plat_write`) |
| DRAM decode (the controller's RAM claim) | `hh_resolve` (26 bank pairs, interleave) | `plat_resolve`, `tnt_plat_remap` (8 bank bases, linear) |
| `$F0000000` / `$F1000000` (`bandit.c`, `tnt.c`; `has_chaos`) | the Chaos bridge and its window | no Chaos; `$F1000000` is Platinum's VRAM aperture |
| GC `+$1B000` (`grand_central.c` → `tnt_gc_t.dac`, `tnt_dac_ops_t`) | RaDACal (`control.c`, `tnt_control_dac`) | DACula (`platinum.c`, `tnt_platinum_dac`) |
| SCSI (`tnt.c`; `has_mesh`) | 53C94 on `gc.scsi[0]`, MESH on `gc.scsi[1]` | 53C94 on `gc.scsi[0]`; no `scsi[1]` |
| Display | Control, a PCI card on the Chaos bus | the platinum class's display (`display_role_ops_t`) → `tnt_plat_display` |

The memory controller is one object or the other, each with its own block:
`machine.board.hammerhead` (`tnt_hammerhead_class`) on the Hammerhead
boards, `machine.board.platinum` (`tnt_platinum_class`) on the Catalyst
board.  The board builds the one it has, so the `$F8000000` hot path and
the DRAM decode carry no per-access board test.

The model's facts, each from the ROM's own behaviour
([platinum.md](../../../reference/machines/tnt/platinum.md)):

- **The bank base registers hold addresses.**  POST probes bank k at
  k × 128 MB and re-bases the found banks as running sums; a bank shows its
  DRAM aliased up to the next base or 128 MB.  `plat_bank_inventory` carves
  the RAM size into power-of-two banks of at most 128 MB, one per bank.
- **The sense read is inverted** — the first boot came up in 640×870
  portrait on a 13" strap until it was.
- **The soldered 1 MB is a half bank.**  Under register 20's 64-bit
  organisation the VRAM pages route through the half-bank view (`vhalf_if`), which drops
  the odd longword of every doubleword; the ROM driver's probe then reads
  "1 MB" and programs the linear 32-bit organisation, which maps the VRAM
  straight onto the page table again (`plat_vram_map`, rerun on every
  register 20 write and on restore).  Linearly mapped, the driver took it
  for 2 MB and set an unscannable 32 bpp mode.
- **Pixel 0 is 16 bytes past the scan start**, and the 16 bytes before each
  line are the DACula's hardware-cursor plane: `plat_compose` runs the
  shared cursor composite (`tnt_fb.c`) over Platinum's registers.
- **The retrace is a level acknowledged by reading register 35.**  An edge
  pulse booted 7.5.3 but left 7.6 and 8.1 on a flat grey screen: the ROM
  driver applies its gamma load in the retrace service, the NanoKernel
  dispatches from live levels, and the service never ran.  The rate comes
  from the DACula's clock pair over the timing set (`plat_frame_ns`).
- **Width needs a unit.**  The horizontal timing registers count one, two
  or four dots by mode; `plat_hunit` takes the largest that fits the pitch.

Platinum's block (`machine.board.platinum`, `plat_life_save`) is its chip
state (`tnt_platinum_t` up to its construction data, the DIMM inventory and
the strap) and its VRAM.  Its load re-decodes the banks and the VRAM view
from the registers just read (`tnt_plat_remap`: the pages are marked
unresolved) and marks the display descriptor stale.

Verification: `suite-pm7200` — System 7.5.3 (with a checkpoint round trip),
System 7.6 and Mac OS 8.1 from the 53C94 disk to the Finder and About box,
and the System 7.6 "Install 1" floppy to the Installer, asserting BoxFlag
`$66`, the Platinum identifier and 640×480 at 16 bpp on 1 MB of VRAM.
Hardware reference: [pm7200.md](../../../reference/machines/tnt/pm7200.md),
[platinum.md](../../../reference/machines/tnt/platinum.md).

## The Apple Network Servers — a fourth board on this family

`src/machines/tnt/ans500.c` / `ans700.c` add two machines to `tnt` that are
**not Macintoshes**: the Apple Network Server 500/132 and 700/150
("Shiner"), Apple's only non-Macintosh computers, which boot Apple's
production **Open Firmware 1.1.22** ROM (`$962F6C13`) and run **AIX 4.1.5
for Apple Network Servers**. They carry no Mac OS Toolbox at all.

That the family name now covers two non-Macintoshes is the honest cost of
the right decision. The reasoning is Apple's own: the ANS's Grand Central
address is *"defined by the current OpenFirmware and Expansion Manager code
for the TNT ROM releases"*; its ROM is built from the 9500 v2 codebase and
carries the same version string; its entire internal I/O subtree is the
9500's. Apple's developer note opens by declining to re-document any of it —

> *"This specification is unfortunately not one-stop shopping, owing to the
> architectural origins of the Network Servers in the PowerMac 9500 family.
> Therefore much of the hardware detail which is fully documented in the
> PowerMac family is not repeated here. Instead, unique hardware interfaces
> are described."*

— so a separate `src/machines/shiner/` would either duplicate
`hammerhead.c` / `bandit.c` / `grand_central.c` / `dbdma.c` or export them
across a family boundary the hardware does not have.
`tnt_board_desc_t.kind` is the seam instead, exactly as it already
distinguishes a 7500 from a 9500.

Sources: Apple, *Network Server Hardware Developer Notes* (1996); Apple,
*Network Server Developer's Reference Guide* (1996), ch. 6 and 7; Apple,
*Network Server Theory of Operations*; the shipping ROM itself — which on
this machine is an unusually good oracle, because Open Firmware 1.1.22 has
**named Forth words** and `see <word>` decompiles them at the prompt.

### What differs from a 9500

Apple enumerates it, so this table is scope rather than survey. Four items
are boot-critical.

| Delta | Where |
|---|---|
| Three Grand Central external interrupt lines re-purposed; both Bandits ganged onto `Error_Int` | `tnt.h` `ANS_INT_*` |
| Slots 1-2 on Bandit 1, slots 3-6 on Bandit 2 — **six devices on Bandit 1**, no P2P bridge | the profiles' slot tables |
| Two 53C825A fast/wide SCSI controllers at IDSEL 17/18 | `pci/cards/sym53c825.c` |
| **MESH removed** | `tnt_board_desc_t.has_mesh` |
| Cirrus 54M30 PCI video at IDSEL 15, no interrupt | `pci/cards/cirrus54m30.c` |
| The GBUS island: front-panel LCD, keyswitch, board registers, Ethernet PROM | `gbus.c`, `lcd.c` |
| Parity DRAM, 8 DIMM slots, a 512 MB **ROM decode** ceiling | the profiles |
| An L2 cache DIMM that is actually present | `hammerhead.c` `+$E0` |

`ANS_INT_*` carries the one trap worth repeating: **a slot's interrupt line
does not follow its bridge.** Slot 3 sits on Bandit 2 but keeps EXT5 — the
line a 9500 gives Bandit 1's third slot — so a model that derives the line
from the bus is wrong for exactly one slot and right for the other five,
which is the worst failure shape available. The map is data in the profile.

### The GBUS island

Grand Central's Generic Bus provides *"six chip selects and write enable
which the Network Server uses for devices such as NVRAM, Ethernet PROM,
board registers, and the LCD."* On a Macintosh those chip selects are
mostly idle; here they are the server. See `gbus.h` for the address map and
the bit tables.

Three properties, all of them silent when wrong:

* **Every bit is ACTIVE LOW** unless its name ends in `H`. A healthy
  machine reads all-ones, not zero.
* **Board Register 2 is POLLED and never interrupts** — Apple is explicit —
  so a static healthy value satisfies both the ROM and AIX with no event
  plumbing at all. Its eight environmental bits are exposed as *writable*
  object attributes (`machine.board.pci_bridge[0].gc.gbus.temp_warn`, …) because injection is the
  only way to exercise the path, and POST prints a published string for
  each one.
* **There are two keyswitches.** The rear one gates power and the sliding
  logic-board drawer and is a power-on precondition; the front
  three-position one is what software reads, in Board Register 1 bits 13/14.
  Both default to LOCKED (`machine.board.pci_bridge[0].gc.gbus.keyswitch`, `.rear_key_locked`).

### The front-panel LCD, and why it is built first

`lcd.c` models a write-only HD44780-class panel behind two registers on
GBUS device 3. It is built before anything else because the *Theory of
Operations* puts it before memory — *"It is the job of POST to initialize
the hardware into a working state and establish a software path to the
LCD"* — so it is the machine's only output device during exactly the phase
most likely to break. Apple published the strings POST writes, so
`machine.board.pci_bridge[0].gc.lcd.text` turns POST into a self-describing test harness, asserted
both positively (the expected progress message appeared) and negatively (no
`MainLBU 825#1 Failed`, no `MainLBU Video Failed`).

Two facts the ROM settled that the documents left open:

* **The panel is 4 lines by 20 columns.** Apple documents only the two
  register addresses; its sample banner line is 23 characters and cannot be
  what the machine writes. The ROM's line-select commands are `$80` / `$C0`
  / `$94` / `$D4` — the canonical 4x20 DDRAM map, where `$94 - $80 = 20` is
  exactly where line 0 ends — and every POST string it writes is padded to
  exactly 20 characters.
* **The controller is an HD44780.** Its initialisation is the textbook
  power-on ritual (`$30 $30 $30 $38 $08 $0C $06 $38 $01`) and nothing else.

A healthy 700/150 settles on:

```
  ROM vers.1.1.22
0048 MB Parity RAM
075MHz 604, 50MHzBus
1024KB Level 2 Cache
```

The CPU figure is `075` rather than `150` because POST measures the clock
by timing an instruction loop against the timebase, and the family models
the 604 at CPI 2 — so the panel reports exactly half the profile's clock.
That is a readout of a deliberate modelling choice (see `tnt_children`), not a
defect, and the ladder asserts what the ROM actually prints so that changing
it would show up as a deliberate change.

### The L2 cache — and the size encoding, decoded

These are the first machines in the repository to report an L2 cache, so
they are the first to run the ROM's L2 test at all: every Macintosh TNT
board answers Hammerhead `+$E0` with `$00`, which makes POST skip it.

`hammerhead.c` had carried "bit `$80` = present, low 3 bits a size code
(encoding unattested)" since the TNT work. The Network Server ROM prints
the size it decoded on the LCD, so sweeping the register and reading line 3
gives the answer outright: `$80` → 512 KB, `$81` → 256 KB, `$82` → 1 MB,
`$83` → 4 MB, with bit 2 ignored. The size lives in bits 1:0, and 512 KB —
not 256 — is code zero.

The strapped bits also have to **survive a write**: the register is
config/status and the ROM drops `$70` into it mid-test and reads it
straight back, so plain store-and-readback would erase the cache the machine
has and the report would come out `0000KB`.

### SCSI — three buses, and a new device class

The machine has **three** SCSI buses: two fast/wide 53C825A channels and the
narrow 53C94 external chain the Macintosh boards already had. The 53C8xx is
a genuinely new device class for this repository — it executes an
instruction set out of host memory rather than being register-driven — and
it has its own document: **docs/internals/core/peripherals/pci/cards/scripts53c8xx.md**, which
also records the two board facts the ROM gave up (`GPIO0` is a presence
strap; the chip is strapped **little**-endian, not big).

The two channels are separate controllers in the object model, soldered
functions of Bandit 1 named by their role (`pci_slot_decl_t.function`):
`machine.board.pci_bridge[0].scsi[0]` is channel 0 (bays 0-3, Open
Firmware's `disk0`..`disk3`) and `scsi[1]` is channel 1 (bays 4-6, plus the
700's two rear drives); each controller's bus is its own `bus` child
(`scsi_init_bus`). This is the first machine here where a SCSI id does not
identify a device on its own.  Each bus's bays are named by their paths
(`machine.board.pci_bridge[0].scsi[1].bus.device[4]`), so the attach and
eject verbs reach a drive through its bay object whichever bus it is on, and
the board's /RESET reaches both buses as objects: a restart clears a
PREVENT lock on a CD-ROM drive.

The bays say where a drive physically sits, not which IDs a channel has:
either channel takes a drive at any ID 0-6 (7 is the 53C825A's own). An ID
with no bay of its own on that channel is a free address, as ID 0 on
channel 1 already was for the Windows NT boot disk, and OS/2 PPC's disk at
ID 6 on channel 0 is another.

### Where Open Firmware puts a built-in device's BARs

Each Bandit forwards 16 MB of PCI memory one-to-one at its base + 16 MB —
its own `ranges` property says so — and Grand Central decodes the 128 KB at
the bottom of Bandit 1's. On a Macintosh nothing else lands there. On a
Network Server it is where **every** built-in device's BARs land: Open
Firmware assigns the two 53C825As `$F3100000`/`$F3101000` and
`$F3103000`/`$F3104000`, and Apple's own worked device-tree node shows a
slot-6 card at `$F5100000` inside Bandit 2's. Without the window the
firmware prints `Can't clear C825 interrupt!` and stops.

`tnt_bandit_claim_memory` claims it for `TNT_BOARD_SHINER` only. It is
arguably a gap on the Macintosh boards too, but turning 16 MB of
previously-quiet address space into recoverable transfer errors on a
boot-critical bridge is not a change to make without a Macintosh ROM ladder
run to prove it.

### Control's pixel 0, and the 8500's Open Firmware on its own screen

Pixel 0 does not sit at a fixed place after Control's start address.  The
fetch runs ahead of the display by the pipe delay (register 8, `piped`),
and controlfb programs it as `heblank - D` with a per-depth, per-mode `D`
(`piped_diff`: 8 bpp mode 2/3 -> 9/13, 16 bpp mode 1/2 -> 3/5, 32 bpp mode
0/1 -> 1); with that `D` every mode puts pixel 0 `CTRLFB_OFF` = 16 bytes in,
behind the 16-byte RaDACal cursor plane of each row.  A smaller gap starts
the fetch later by the difference in 2-pixel units, and
`control_pixel0_off` (control.c) models exactly that: 16 bytes, less
`(D - (heblank - piped)) x 2 px` -- any pair controlfb does not use keeps 16.

The two drivers on this machine show both ends of it.  The Mac OS ROM
driver's 32 bpp boot mode (mode 0, `piped $48` against `heblank $49`, a gap
of 1 = `D`) keeps pixel 0 at +16, with a 32-byte row margin in its pitch.
Open Firmware 1.0.5's own console mode -- 8 bpp, mode 2, pitch 640 (no
margin), start address 0, the same `piped $48`/`heblank $49` -- has a gap
of 1 where controlfb has 9: eight units, 16 bytes later, so its pixel 0 is
the start address itself, which is where the firmware draws.  A model that
always added 16 showed the firmware's console shifted 16 pixels left, every
line's first glyph wrapped to the right-hand edge.

**Putting the 8500's Open Firmware on its screen.**  Open Firmware 1.0.5 on
the 8500 has no `screen` alias, so the factory `output-device screen` does
not open and `(install-console)` falls back to `ttya` (below) -- the
firmware's prompt is on the serial port out of the box.  The Control
display package is there, at `/chaos/control` (`open`, `write`,
`draw-logo`, `fill-rectangle`, ...), and naming it works:
`output-device /chaos/control` with `input-device kbd` puts the console on
the 8500's own display and keyboard.  The firmware never erases the whole
screen, so the area its text has not reached keeps what VRAM held at power
on.  `pm8500-of-screen` boots that way and pins pixel 0.

### The console is the screen

Open Firmware's own `(install-console)` opens whatever `input-device` and
`output-device` name and falls back to `ttya` only when one of them fails:

```forth
"input-device"  evaluate catch if 2drop ttya then  ['] input  catch …
"output-device" evaluate catch if 2drop ttya then  ['] output catch …
or if ttya io then
```

A Network Server ships with `input-device kbd` / `output-device screen`,
and both its 54M30 and its ADB keyboard work, so **out of the box the
console is the monitor** — the firmware's progress narration (`msg-write`)
goes to ttya regardless, which is why the boot chatter appears on the
serial port even when the console does not.

Apple documents the alternative and it is `setenv`. The integration rows do
exactly that, once, on the machine's own keyboard, and cold-boot with
`machine.restart`; the Grand Central NVRAM part is non-volatile and the
setting sticks for the same reason it does on the real machine.
`tests/integration/lib/ans.lua` wraps it.

**What the store survives.** The store follows the machine, not the
process: `machine.reset` and `machine.restart` (the power switch) never
destroy the machine, so the soldered part is simply never touched, while
`machine.boot` builds a *new* machine with a new part (a machine
inherits nothing it was not given). Nothing holds a store across a
teardown (#112).

**What a new part holds.** A new Macintosh board's part is not blank: it
holds the store its own firmware formats (`src/machines/runtime/of_nvram.c`).
The map is fixed, with no partition headers (Apple, *Designing PCI Cards and
Drivers for Power Macintosh Computers*, 1999, Table 12-1): POST's log at
`$1000`, Mac OS's parameter RAM at `$1300`, Name Registry properties at
`$1400`, Open Firmware's variables at `$1800`. Only the last carries a
check: a header (magic `$1275`, version 5, 8 pages) and a 16-bit
checksum stored as `~(sum mod $FFFF)` over the 2 KB -- the layout Apple's
own kernel reads on these machines (xnu, `iokit/Kernel/IONVRAM.cpp`). The
factory store has OF 1.0.5's defaults there, byte-identical to what the
firmware's own format pass writes on both TNT ROMs, and the ROM's parameter
RAM defaults at `$1300` (token `'NuMc'`, Default OS 1, startup device SCSI
0, MMFlags `$25`, `$B1` = `$30`; SysParam is left to the ROM, as on the 68k
machines). With it the firmware skips its format pass and the first boot
behaves like any later one. That is also what the hardware does on every
boot but the very first, and it moves a few early-boot observables
relative to the old first boot: `MemTop` is `$40000` lower (the same as
a blank machine's second boot), and a disk-less boot reaches the Start
Manager's blinking disk icon sooner. The Network Server still starts
blank: its firmware versions and defaults are not characterised. A run stopped part-way through Open
Firmware's format of a virgin store — a bounded `machine.scheduler.run`, a client
that walked away mid-run — leaves the store torn, and a machine built on a
torn store never reaches a boot: it sits in the ROM's serial-console read
loop behind a black screen. Carrying such a store into the next
`machine.boot` made that look like a broken model or an unbootable disk;
`tests/integration/tnt-nvram-lifetime` holds the rule. A row that wants
the same chip across two cold boots says so with `machine.restart` (the
DIMM table in `suite-ans`'s `ans500-diag-floppy`, `ans_boot_serial`'s
console setting); `machine.board.pci_bridge[0].gc.nvram.clear()` is the battery pull, back to
the store a new board carries (`machine.board.pci_bridge[0].gc.gbus.clear_nvram()` on the
Network Servers is a deprecated alias). The Network Server's fail-safe red button is
`machine.board.pci_bridge[0].gc.gbus.reset_button()`: the Power Monitor's parameter RAM back to
its defaults and a machine reset, NVRAM kept (Network Server Hardware
Developer Notes §2.7).

**The store is a test lever: `machine.board.pci_bridge[0].gc.nvram`.** Every TNT board exposes
the 8 KB store flat — `peek(addr)`, `poke(addr, bytes)`, `dump(addr, n)`,
`snapshot()`, `restore(bytes)`, `clear()` — the shape `machine.rtc.pram`
has on the 68k machines, so a row can pin what lives there instead of
driving a control panel: the Mac OS XPRAM image at `$1300` + PRAM address
(`$1377` = Default OS, `$1310` = the `$A8` signature), the Name Registry's
persistent properties above it (the Control driver's `gprf` record at
`$1409`, whose byte at `$1410` is the Monitors depth: 0 = 256 colours,
2 = millions), POST's log at `$1040`–`$125F` ("Machine identity" above),
and Open Firmware's environment in the top bank. Named fields write
the same bytes the firmware or Mac OS would: `getenv(name)` /
`setenv(name, value)` for the Open Firmware variables (strings repacked,
partition re-checksummed); `startup_disk`, Mac OS's default startup
device as a SCSI ID (XPRAM `$78`–`$7B`, `-1` = none), which the web UI
sets after `machine.boot`; and, on Grand Central itself,
`machine.board.pci_bridge[0].gc.control_depth` (8/16/32), Control's saved depth --
with no `'gprf'` record yet it writes the one the driver's first save
would for the monitor on the port, so a fresh 7500 comes up in 256
colours on its first boot. The store the object edits is the live chip, so a poke followed by `machine.restart` is what
the machine boots on; a poke followed by `machine.boot` is lost with the rest of the old
machine.

The 54M30 also answers the **legacy** VGA I/O block (`$3B0`-`$3DF`) rather
than its relocatable BAR, because this board installs no pull-down on MD51
and the Alpine's "Enable Offset" bit therefore reads zero. Open Firmware
still sizes and assigns the BAR — it lands at `$00010000`, above the 16 bits
a Bandit even drives — while every real access goes to the fixed addresses.
Without the fixed decode the firmware's write to `$3C4` takes a recoverable
transfer error and the machine check takes down the rest of device
installation with it.

### The framebuffer — a mode that is derived, not configured

Nothing tells the emulator what resolution to present. The part is a VGA, so
the mode lives in the CRTC, the sequencer and the Cirrus extension registers;
`cirrus54m30.c` reads one out of them. What Open Firmware 1.1.22 programs on
this machine, captured by logging every port write across a cold boot:

```
SR01 = $01   8 dots per character clock
SR07 = $F1   Cirrus extended mode, bits [3:1] = 000 = 8 bpp
CR01 = $4F   horizontal display end 79   -> (79 + 1) * 8 = 640 pixels
CR12 = $DF   vertical display end 223, with CR07 bit 1 as VDE bit 8
                                          -> 479 + 1  = 480 lines
CR13 = $50   offset 80, in eight-byte units in a 256-colour mode
                                          -> 640 bytes per scan line
GR05 = $40   256-colour shift mode
```

and 768 writes to the DAC data port — 256 entries of six-bit R, G, B, which
the model expands to eight bits by replicating the top two into the bottom
so `$3F` maps to `$FF` exactly.

8 bpp is not a shortcut. Apple: the part "implements only a little-endian
window into the packed-pixel frame buffer, hence Big Endian operating
systems are limited to 8 bits per pixel" — and at one byte per pixel byte
order does not matter, so the existing `PIXEL_8BPP` path is *correct* rather
than merely convenient. Deeper colour needs a little-endian framebuffer
window in `display_t`, which this repository does not have.

#### The registers that are not memory

Open Firmware and AIX both arrive knowing what the part is, so for a long
time a flat byte array per register block was enough. A driver that has to
*find* the chip needs three registers that do not behave like storage, and
Windows NT's `cirrus.sys` reads them, and `SR15`, before it will claim the
adapter:

| | behaviour | why a driver cares |
|---|---|---|
| `SR06` | writing `$12` unlocks the extensions and reads back `$12`; anything else locks them and reads back `$0F` | the round trip *is* the presence test |
| `CR27` | read-only `$A0`: bits 7:2 the device (CL-GD5430, agreeing with the `$00A0` PCI ID), 1:0 the revision | the chip ID, and which mode tables apply |
| `SR15` | plain storage, reset `0`: "Scratch Pad 3" (TRM §9.11), where a PC's video BIOS records the memory size in bits 3:0 (`2` = 1 MB) | the driver sizes its mode list from it and rejects every mode that will not fit, so with no PC BIOS it reads `0` and finds no modes — the OS has to write it (powermac-nt-hal's mode-set does). The model once answered `2` regardless, which hid that |
| `$3CC` | reads back what `$3C2` (Miscellaneous Output) was given | bit 0 says whether the CRTC pair is at `$3D4/$3D5` or `$3B4/$3B5` |

The monochrome CRTC pair `$3B4/$3B5` is folded onto the colour one whatever
`$3C2` bit 0 says. Software that never writes Miscellaneous Output reads
zero from `$3CC`, goes to the monochrome addresses, and would otherwise find
nothing there.

One VGA register is deliberately not store-and-readback: **Input Status
Register 1** (`$3BA`/`$3DA`). Software does not read it for a value, it
reads it for an *edge* — every VGA console waits on the vertical-retrace or
display-enable bit before touching the CRTC or the palette — so it is
derived from the scheduler's clock, which keeps a run deterministic and
keeps a waiting loop from becoming a hang.

The card's register decode, what it does with a mode it cannot present, and
its unit tests are on the card's own page,
[`cirrus54m30.md`](../../core/peripherals/pci/cards/cirrus54m30.md).

### The floppy

The SWIM3 at Grand Central `+$15000` is the same chip the 6100/7100/8100
carry, so it is the same model: `src/core/peripherals/swim3.c` /
`swim3_xfer.c` (documented in
[docs/internals/core/peripherals/swim3.md](../../core/peripherals/swim3.md)),
promoted out of the PDM tree for this board.  What this family adds is in
`tnt/swim3.c`: the registers on `$10` centres (index = offset >> 4), the
IRQ pin on Grand Central interrupt 19, and the data path on **DBDMA
channel 1**.  The engine and the DMA engine meet in the middle — the
SWIM3 engine *pushes* decoded bytes as a sector passes under the head,
a DBDMA INPUT command *pulls* up to N bytes from the device port — so a
4 KB byte ring (`swim3_dbdma_ring_t`, saved in the floppy controller's
block, `….gc.floppy.fdc`) sits
between them: reads fill the ring and kick the channel, writes drain it.
The ring and the DBDMA device port over it are shared with Gossamer's
Heathrow, which feeds its SWIM3 the same way:
`src/machines/runtime/swim3_dbdma.c`.
The ring is emptied when the driver stops the channel (the DBDMA port's
`stop` hook): a write's OUTPUT command is larger than the sector, so the
channel tops the ring up past the one stream the chip consumes, and that
tail used to become the start of the next write — every sector of
MacTest Pro's seek test carried the previous one's data.

The customer that drove the work is not Mac OS but Open Firmware's own
`swim3` package, which is what a Network Server boots a floppy with: the
Service position of the keyswitch makes the firmware's `diag-device`
(`cd disk6 fd:diags`) the boot path, and `boot fd:diags` does the same
by hand.  Apple's *Network Server Diagnostic Utility 1.1* (a bootable
1440 KB HFS floppy carrying an XCOFF `diags`) now loads and runs on the
emulated 500: its Level One menu, hardware configuration and POST-result
screens come up on the 54M30 and answer the ADB keyboard.  The package
drives the chip differently from the `.Sony` driver in four ways the
model had to learn, each a defect until it did:

| What the firmware does | What the model did | Fix |
|---|---|---|
| samples a sense read at Handshake **bit 3** (the ERS's "Sense — direct read of rddata input"; Linux does the same) | answered only on bit 2, the `.Sony` driver's bit — every sense read 0, `open` ended in `BAD DISK` | a sense read answers on both bits |
| selects the head by setting SEL/CA to address 4 or 12 and starting the transfer, never reading the sense there | routed the head only on a sense read — side 0 for every side-1 block, `can't OPEN` after the catalog | route on every Phase / HeadSelect write |
| reads a track's tail in one transfer: `FirstSector = n`, `SectorsToXfer = spt − n + 1` | matched every sector against `FirstSector`, so the second never came — `READ TIMEOUT` | "accessed continuously" (ERS reg `$E`): after the first match the rest are the next headers, no match required |
| — | a service slot a fraction of a nanosecond early re-delivered the header just served, and the continuous transfer handed the duplicate on as the next sector — a corrupted `diags` load, `DEFAULT CATCH!` | round the slot delay up; nudge the header index |

Mac OS on the 7500/8500/9500 sees the change too: with the chip present
the `.Sony` driver owns drive numbers 1–2 and the SCSI startup volume
lands at `$23` rather than `$03` — `suite-tnt`'s disk-boot rows assert
the new number.

### The diagnostic utility -- what it accepted, and what it found

Apple's *Network Server Diagnostic Utility 1.1* (the floppy
`suite-ans`'s `ans500-diag-floppy` row boots) is a hardware test suite
written against the real board by people with its schematics, and it
exercises paths no operating system touches.  Its "complete system test" is the closest
thing this machine has to a conformance suite, so the model was fitted
until it accepted the machine.  What it tests, and what each test cost:

| Test | Verdict now | What it took |
|---|---|---|
| PCI bridges: Bandit 1, Bandit 2, Grand Central, both 53C825s by config identity | pass | Grand Central's config header answered all-ones ("Grand Central not found"); it now carries Apple's identity, `$106B:$0002`, class `$FF0000` (grand_central.c) |
| Hardware configuration: memory per DIMM slot | 64 MB, 32 + 32 in slots 1A/1B | It read 0 MB everywhere, and the memory test then ran off the end of the map into a Data Access Exception.  The sizes come from POST's NVRAM table (`$1048 + 8k`: base, size per bank; `set-dimm-sizes` sums each slot's two banks), which POST fills from what its probe finds through the Hammerhead's **bank base registers** -- unmodelled until now.  hammerhead.c: 26 banks, `B[31:24]` = base >> 22, `A[24]` = base bit 30, `A[26]` = interleaved with the next bank; a bank shows its DIMM aliased through a 64 MB window at its base, an empty one reads nothing.  POST's power-on table puts bank k at k x 64 MB, its probe writes a pattern at the top of each window and walks down, then up for the alias, and it re-bases what it found contiguously from 0 and pairs equal neighbours as interleaved (the upper bank's base then marks the pair's end).  The profile's RAM is carved into matched DIMM pairs, 64 MB each at most, from slot pair 1 |
| POST result: parity | `$00010000`, "All memory (RAM) has parity" | POST's parity test writes every address's value at that address and reads it back with checking on; the bank model made it pass for the first time (before, the address-at-address pass hit a bank it could not see, the LCD said `ParityAddrAtAddrFail`, and `ans-rom-ladder` caught it) |
| 53C825 x 2: presence, init, registers, DMA FIFO | pass | "Cleared FIFO not indicating empty" / "FIFO not full": the DMA FIFO test path -- CTEST3 CLF, CTEST4 FBL lane steering, CTEST6 push/pop, CTEST1 FMT/FFL, 4 lanes x 134 deep (sym53c825.c) |
| LCD, NVRAM, 54M30 controller + VRAM | pass | nothing |
| Serial: PIO loopbacks A and B | pass | nothing (WR14 LOOP was already modelled) |
| Serial: DBDMA loopbacks A and B | pass | the ESCC's four DBDMA channels (4/5 A tx/rx, 6/7 B tx/rx) were not wired; grand_central.c gives them ports on the SCC's data registers |
| Serial: SDLC DBDMA loopback | **fails** | the utility expects the 80th received byte of its 80-byte SDLC frame to be `$28` -- not the data byte, not any CRC-CCITT variant of the frame -- and the model delivers the data byte.  What the real ESCC does at the end of a DMA-fed SDLC frame in local loopback is not understood; left as the one open item |
| Serial with the loopback connector | needs the cable | the model has the cable (`scc_set_external_loopback`); the row does not plug it in |
| Keyboard input | pass | `*` left Shift down for good: `keyboard.type()` queued Shift-down and the key in one report and the utility takes one transition per report -- now paced in guest time (docs/reference/hardware/keyboard.md) |

Two things it said that were not defects.  "Raid Card installed in
server -- test skipped" came only after the memory-test exception: the
utility restarts its `main` with the exception code in the register
that otherwise carries `CheckRaidCardBit`'s answer (GPREG bit 0 of the
first 53C825, low = RAID card fitted), so the message was the crash
talking.  And "Memory (RAM) has NO parity" on a first boot after
`clear_nvram()` is what a real machine says after a battery change:
Open Firmware wipes the DIMM table when it initialises a virgin store,
and the utility reads 0 MB until the next boot -- which is why the row
boots twice.

### Verification

| Row | Tier | What it holds |
|---|---|---|
| `ans-rom-ladder` | matrix | POST reaching the LCD, sizing memory, the CPU/bus and L2 banners, both keyswitch defaults, the active-low environmental register, and the absence of every published failure string whose device we model — on both profiles |
| `ans-pci-slots` | unit | six sockets and three builtins, IDSELs, the rewired interrupt map, the raw config-cycle identities including the `$14` Revision ID that gates machine identity |
| `ans-device-tree` | matrix | `dev / ls`, node properties and device aliases against Apple's published Listing 6-1, driven over the serial console |
| `ans-scsi` | matrix | the SCRIPTS engine, through Open Firmware's own `probe-scsi1` and `probe-scsi2`, on both fast/wide channels |
| `suite-ans` `ans500-of-console` | matrix | the machine booted as it SHIPPED — console on the monitor — with the derived 640x480x8 mode and a golden of what Open Firmware draws |
| `suite-ans` `ans500-proto20-macos` | matrix | the 2.0 prototype ROM booting Mac OS to the desktop on the same hardware model — two unrelated software stacks, one model |
| `suite-ans` `ans500-diag-floppy` | matrix, fixture-gated | the Diagnostic Utility booted from the internal floppy in Service position, driven from the ADB keyboard through its complete system test |
| `ans-aix-boot` | extended, fixture-gated | the documented Service-keyswitch install path, up to `bootapple` launching off the AIX 4.1.5 Install CD |
| `ans-aix-installed-boot` | extended, gs-test-data | an installed AIX 4.1.5 disk (gs-test-data `systems/aix_4_1_5_lp240s_234mb.img`) cold-booted through Open Firmware's default `disk2:aix` to the login prompt on the graphics console, then a root logon from the ADB keyboard |
| `ans-nt-install` | extended, fixture-gated | Windows NT 4.0 PowerPC installed end to end on the 2.26NT ROM from the [powermac-nt-hal](https://github.com/pappadf/powermac-nt-hal) boot floppy — `boot.of` (no NVRAM setting: the floppy switches the machine to little-endian itself), text-mode Setup, NT's restart through Cuda, `bootdisk.of`, GUI Setup — to the installed system's logon screen (rungs N1-N12; without a `product-id.txt` fixture it stops at GUI Setup's Registration page, N10). `NT_EXPORT=<path>` keeps the installed disk |
| `ans-nt-installed-boot` | extended, gs-test-data | the disk `ans-nt-install` produces (gs-test-data `systems/winnt_4_0_ppc_ans_512mb.img`), cold-booted on the 2.26NT ROM through the boot floppy's `bootdisk.of` to the logon screen, then Ctrl+Alt+Del and a logon as Administrator from the ADB keyboard to the desktop (rungs B1-B5). Needs gs-test-data 9b20396 or later and skips before it |
| `ans-nt-stock-boot` | extended, gs-test-data | the same boot on the **production 1.1.22 ROM**, the one every Network Server shipped with: since powermac-nt-hal 1741579 (6 November 2026) the floppy's firmware is an XCOFF the ROM's own `xcoff-loader` starts, walks FAT and ISO 9660 itself and reads the disk raw, so the 2.26NT ROM is no longer required. Rungs B1-B5 as above (shared in `lib/nt.lua`), 6.9 G instructions to the desktop against 8.3 G on 2.26NT. Needs gs-test-data 30b6b8e or later |
| `pm8500-of-screen` | matrix | the 8500's Open Firmware 1.0.5 on its own display and ADB keyboard (`output-device /chaos/control`, `input-device kbd`): the console on Control, pixel 0 at the start address (Control's pipe-delay rule), and a typed `1 2 + .` against a golden |
| `pm8500-nt-install` | extended, fixture-gated | Windows NT 4.0 PowerPC installed end to end on a **stock Power Macintosh 8500** — the disk at ID 0 and the CD-ROM at ID 3 on MESH, the display its built-in Control, no cards — from the powermac-nt-hal v1.3 floppy, which carries a MESH miniport (`mesh.sys`) and a Control video miniport (`pmctrl.sys`): `boot.of` at Open Firmware 1.0.5, text-mode Setup on Control ("Disk 0 at Id 0 on bus 0 on mesh"), NT's restart through Cuda, `bootdisk.of`, GUI Setup with the display detected as "pmctrl compatible display adapter", and the installed system's logon screen (rungs N1-N12; without a `product-id.txt` fixture it stops at Registration, N10). Shares `ans-nt-install`'s fixture folder. `NT_EXPORT=<path>` keeps the installed disk |
| `pm8500-nt-installed-boot` | extended, gs-test-data | the disk `pm8500-nt-install` produces (gs-test-data `systems/winnt_4_0_ppc_pm8500_512mb.img`) on a stock 8500, cold-booted through the v1.3 floppy's `bootdisk.of` (`systems/ans_nt_boot_floppy_cf3aa44.img`) off MESH to the logon screen on Control, then Ctrl+Alt+Del and a logon as Administrator from the ADB keyboard to the desktop (rungs B1-B5) |
| `tnt-pci-scsi-card` | matrix | a Power Macintosh 8500 with a Symbios 53C825A SCSI card in A1 (and its own SCSI bus, `….slot[1].card.bus`) and a Cirrus 54M30 in B1: System 7.6 boots from MESH to a desktop identical to the plain 8500's, the card bus takes drives and survives a checkpoint, a device on that bus without the card is refused, and Open Firmware builds `/bandit/pci1000,3` and `/bandit/pci1013,a0` for the two |
| `pm8500-os2-install` | extended, media-gated | OS/2 Warp (PowerPC Edition) installed on a **stock** 8500 from the [powermac-os2](https://github.com/pappadf/powermac-os2) patched CD and boot floppy (`os2boot.of`, nothing in NVRAM): the disk and the CD on MESH (`gc.scsi[1]`, IDs 0 and 3), the installer on the on-board Control, Easy Installation to "Installation Complete", with no General Protection Fault (rungs O1-O7). The floppy is gs-test-data `systems/os2_ppc_boot_floppy_8e5739e.img`; the patched CD is IBM's and comes from `$GS_EXTRA_MEDIA_DIR/os2-ppc-pm8500/`. `OS2_EXPORT=<path>` keeps the installed disk |
| `pm8500-os2-installed-boot` | extended, gs-test-data | the disk `pm8500-os2-install` produces (gs-test-data `systems/os2_warp_ppc_pm8500_1gb.img`, never booted), its first boot from the same floppy, over MESH and on Control, to the desktop with Introducing OS/2, and 20 G instructions more with no General Protection Fault (rungs B1-B4) |

Note the probe words: this machine has `probe-scsi0`, `probe-scsi1` and
`probe-scsi2`, one per controller. `probe-scsi` and `probe-scsi-all` do not
exist on it, so a row that typed those would prove nothing.

### Booting AIX — where this stands

The Install CD boots, and the boot path is Apple's own rather than an
invention. With a blank store, the front keyswitch in Service and the disc
in bay 0 — the documented condition, *"a Network Server that has never been
booted before"* — Open Firmware finds the disc, reads the EBCDIC `IBMA` IPL
record in its block 0, writes a boot configuration, prints

```
cd
RESETing to change Configuration!
```

asks Cuda to pull the system reset line, comes back through POST, and
launches **`bootapple`**, Apple's own bootstrap:

```
bootapple: launched by "OpenFirmware1.1.22"
bootapple: POST results AOK.  Code is  00010000
bootapple: "AAPL,cpu-id" property is  39002089
bootapple: model info is Power Macintosh,AAPL,ShinerESB;MacRISC
bootapple: boot device is "/bandit/53c825@11/sd@0:aix"
```

Every line there is a fact about this model that Apple's bootstrap checked
and accepted: POST's own recorded results, the CPU identity Hammerhead
supplies, the root `compatible` the 53C825A probe set, and the boot path
chosen off the disc. `bootapple` then reads about 2.7 MB off the disc —
1 360 blocks, two at a time — and jumps into the AIX kernel.

#### The LCD is the narrator, and it counts

From here the machine stops printing and starts *displaying*. The
front-panel LCD — built early because POST needs it — is the only
narrator AIX uses, and sampled as a sequence rather than a snapshot it is
a trace of the boot:

```
510   the configuration manager has started
811   the system planar
812   the standard I/O adapter
890   a SCSI-2 adapter                    (the 53C825As)
868   the integrated SCSI adapter         (the 53C94)
538   passing control to a configuration method
723   a CD-ROM drive or other SCSI device
512   restoring the base customised device information
831   an async (serial) adapter
874   a tty
c46   the BOS install: normal processing
c31   the BOS install: select the system console
```

— Apple's own table, in *What's New With the Network Server*. So the
kernel is up, `cfgmgr` walks the device tree, configures the fast/wide
controllers — `cfgpscsi`, driver `pscsidd`, exactly the pair the ODM
extraction named before any of this booted — configures the narrow chain
and the disc in bay 0, and goes looking for a root to mount. The driver
negotiates synchronous transfer, takes INQUIRY (standard and
vital-product-data), MODE SENSE and START STOP UNIT, and reads several
hundred blocks off the Install CD.

**Give it the memory.** That sequence is what 512 MB buys; at 64 MB the
configuration manager does not survive its first pass over the SCSI
adapters. The BOS install boots into a RAM filesystem, and a guest's
memory figure is part of the fixture rather than a detail of it — 64 MB is
a comfortable Macintosh number and it hid seven codes' worth of working
machine.

**Absent targets are the expensive case, and that is the part's design.**
Probing a wide bus means selecting fifteen other ids, most of which are
not there. Each one costs a selection time-out — two causes, in the
part's own order: the STO first, which the driver's handler fails upward
with "no device" so `cfgmgr` moves on, and the unexpected disconnect
stacked behind it, whose handler escalates through `bsc_cleanup_reset` to
a SCSI bus reset and `bsc_scsi_reset_received` — the one routine that
resynchronises the driver's SCRIPTS command ring, running exactly as
designed. With the driver's own post-reset settle that is roughly eleven
seconds per absent target, which is why the `890` phase dominates the
boot's wall clock. (For two sessions this looked like an unsolvable ring
stall ending in an `888`/`102`/`300` panic; the model was merging the two
causes into one 16-bit SIST read, through a mechanism no real bus access
has, and every measured ordering was an artefact of that merge.)

After the second configuration pass the async adapter and tty come up
(`831`, `874`, `727`), and then the BOS install takes the LCD over with
its own codes — `c46`, `c42`, and `c31` as it puts **"Please define the
System Console"** on the 54M30 framebuffer and waits for a key.

**The install runs to completion, and the installed system boots.** The
graphics console had no keyboard under AIX at first: the kernel's Cuda
transport is not the Macintosh ROM's, and four places where the model had
encoded the Mac's tolerance rather than the part's behaviour kept it from
ever enabling the VIA's shift-register interrupt; and even
with keys arriving, `cfgcuda` never defined a keyboard adapter because it
defines them from Cuda's device list — pseudo-command `$1A`, RdDevList,
which the Macintosh never sends and the model did not answer. So the install is driven on serial port B, where the same "define the
console" prompt appears; the BOS menus are driven there. A disk that AIX
will install to needs three more things from the device model: IBM's
SCSD INQUIRY page `$C7` (the size comes from it, not from READ CAPACITY),
RESERVE/RELEASE, SEND DIAGNOSTIC, and WRITE AND VERIFY,
and the SCRIPTS engine must yield to the CPU while the script polls its
completion mailbox. With those, "Restoring base operating
system" runs to "Base Operating System installation is complete" in
about eleven guest minutes (`c54`…`c58`). The reboot needs Board
Register 1 bit 8 high and the disk at SCSI id 2 — Open
Firmware's default boot device is `disk2:aix` — and then comes up
multi-user: `890 591 868`, "Multi-user initialization completed", the
Installation Assistant, and **`AIX Version 4 … Console login:`**.

With RdDevList answered, cfgmgr brings up `cudaka0`, `kbd0`, `cudama0`
and `mouse0`, the LFT attaches the keyboard, and the installed system
runs with its console on the 54M30: the Installation Assistant, the login
prompt and a root shell are all on the monitor, driven from the emulated
ADB keyboard (note that AIX, like MkLinux, reads the cursor
keys at their raw ADB codes `$3B`–`$3E`; `keyboard.md` has the
convention). That is what the `ans-aix-installed-boot` row asserts: the
login screen and the logged-in screen as pixel goldens, with `root` typed
in between.

#### What getting here cost, and what it says

Twenty-six defects, and every single one was in shared machinery that no
existing guest had pushed on.
In order:

| Defect | Where |
|---|---|
| Cuda's RESET SYSTEM only reset Cuda | `core/peripherals/cuda.c` |
| `ppc_reset` threw away the CPU's time binding | `cpu/ppc/ppc.c` |
| `Wait Reselect` jumped instead of parking | `scripts53c8xx.c` |
| Memory Move clobbered TEMP, the Call/Return link | `scripts53c8xx.c` |
| Interrupt-on-the-fly latched without driving `IRQ/` | `scripts53c8xx.c` |
| A Wait Disconnect still reported UNEXPECTED DISCONNECT | `scripts53c8xx.c` |
| A selection time-out took the Select instruction's alternate address | `scripts53c8xx.c` |
| A selection time-out was instantaneous instead of STIME0's 204.8 ms | `scripts53c8xx.c` |
| A command completed inside the store that started it | `scripts53c8xx.c` |
| A chip that was arbitrating accepted a second start | `scripts53c8xx.c` |
| `SCNTL1`'s RST bit did not drive the SCSI reset line | `scripts53c8xx.c` |
| `ISTAT`'s ABRT bit did not abandon the operation in flight | `scripts53c8xx.c` |
| Grand Central's mode-1 latch ignored the mask | `grand_central.c` |
| INQUIRY overstated its length and ignored EVPD | `core/peripherals/scsi.c` |
| A stacked SIST cause surfaced between the byte lanes of one 16-bit read | `sym53c825.c` |
| The time-out's two causes came disconnect-first; the driver needs STO first, UDC stacked | `scripts53c8xx.c` |
| Reading `CTEST2` did not return or clear `ISTAT`'s SIGP doorbell | `sym53c825.c`, `scripts53c8xx.c` |
| Hard disks did not serve IBM's SCSD VPD page, so AIX sized them at 0 MB | `core/peripherals/scsi.c` |
| RESERVE/RELEASE answered ILLEGAL REQUEST, so AIX's disk open failed | `core/peripherals/scsi.c` |
| A script that polls memory was declared a runaway and halted | `scripts53c8xx.c` |
| Board Register 1 bit 8 read clear, so POST's second boot entered its serial diagnostic monitor | `tnt/ans500.c`, `ans700.c` |
| Cuda negated TREQ inside the host's own ByteAck store at the end of a sync, so AIX's `cuda_sync` never saw it low | `core/peripherals/cuda.c` |
| A sync cycle cleared Cuda's autopoll setting, which AIX enables once and never again | `core/peripherals/cuda.c` |
| The first response byte after the attention byte was clocked inside the TIP store, overwriting the attention byte AIX had not yet read | `core/peripherals/cuda.c` |
| A 5 ms abandonment watchdog reaped replies AIX comes back for tens of milliseconds later | `core/peripherals/cuda.c` |
| RdDevList (`$1A`) was not answered, so `cfgcuda` found no keyboard or mouse and the LFT configured without one | `core/peripherals/cuda.c` |

Two patterns are worth carrying forward.

**Every one of the engine defects was the model being more helpful, or
faster, than the part.** Jump instead of park, write TEMP, latch without
asserting, report a disconnect the script had asked for, go somewhere
useful on a time-out instead of stopping dead — and, four times over, do in
no time at all something the hardware takes a fifth of a second to do. Each looked like
the forgiving choice and each one broke a driver that was doing something
perfectly ordinary.

The timing ones deserve their own sentence, because they are the least
obvious and did the most damage. **Zero is a wrong answer for how long
anything takes.** A selection time-out reported the instant nobody answers
completes the whole select-fail-report-retry cycle inside the driver's own
doorbell write; the interrupt storm that follows never lets the clock tick,
so the driver's timers never expire and nothing gives up. A command that
completes inside the store that started it re-enters the driver's interrupt
handler while it still holds its own lock, and AIX panics on the assertion
that catches exactly that. Neither is a performance question. Both are the
difference between a machine that is slow and a machine that has stopped.

The Open Firmware driver never noticed any of them because it never waits,
never calls, never uses interrupt-on-the-fly, never asks for a VPD page,
polls with interrupts masked and holds no locks: one guest agreeing with a
model proves much less than it feels like it does.

**The machine's own instruments are better than any amount of reasoning.**
`see <word>` at the Open Firmware prompt settled every question the ROM
could answer. Level-5 SCRIPTS logging over a whole boot costs one
200 000-line file and shows the runaway loop outright. And three digits on
a four-line character LCD, cross-referenced against a table Apple printed,
replaced an afternoon of guessing about where AIX had got to. On this
machine, read the LCD first.

AIX 4.1.5 for the Network Server has **no public source**, so the TNT
reflex — disassemble the guest — looks expensive. It is not. `pscsidd`
and `pscsiddpin` ship **uncompressed** on the Install CD, and although
their XCOFF symbol tables are stripped, every function still carries its
AIX **traceback table**: a zero word, a fixed header, and the function's
own name, sitting after its last instruction. Fifty lines of scanner
recover 24 and 44 named functions with their addresses, and from there the
interrupt handler reads directly. That is how `bsc_intr`'s dispatch on
`SIST0:SIST1` — read as one 16-bit value, masked `$048F` — was settled,
and it is the technique to reach for on any AIX binary.

Its SCRIPTS labels (`phase_reselect`, `sync_nego`, `reqack_too_large`,
`tpf_too_small`, `patcha`…`patchg`) are a specification of what the engine
still has to get right. Its C side has `bsc_ioctl_sleep` and
`e_sleep_thread`: the configuration method issues an ioctl and **sleeps**,
so a command that never completes shows up as a completely idle machine
rather than as anything resembling a crash. The fourth lever remains
`suite-ans`'s `ans500-proto20-macos` row: any device can be
cross-examined through a stack we do understand.
