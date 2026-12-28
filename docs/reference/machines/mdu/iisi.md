# Macintosh IIsi

The Macintosh IIsi is a 20 MHz Motorola MC68030 Macintosh II-family machine [1]
p. 2. Its family page — the board architecture, address decode and interrupt
architecture it shares with the Macintosh IIci — is
[mdu.md](mdu.md); this page holds the IIsi's own wiring. Like the IIci, its
architecture is based on two custom chips [1] p. 2:

- **MDU - Memory Decode Unit**: address decoding, RAM control, ROM mapping behavior, RAM burst support, refresh, and some I/O acknowledge behavior ([mdu.md](mdu.md) §2).
- **RBV - RAM-Based Video**: on-board video using system DRAM as the frame buffer, plus virtual VIA2 functions ([rbv.md](rbv.md) §1).

Other custom or semi-custom devices [1] pp. 2–4, ch. 5:

- **Combo SCC/SCSI chip**: combines functions software-compatible with the 85C30 SCC and the 53C80 SCSI controller (§10).
- **SWIM floppy controller**: controls the internal SuperDrive and the external floppy port (§11).
- **ASC - Apple Sound Chip**: Macintosh II-family compatible sound output and four-voice synthesis (§12.1).
- **Sound input hardware**: mono 8-bit digitizing path with FIFO and interrupt-driven control logic (§12.2).
- **Custom 68HC05 ADB microcontroller**: ADB controller, real-time clock, parameter RAM, soft power, reset, NMI, wakeup, and network boot flag support (§13; [egret.md](../../hardware/egret.md) §1).
- **Optional 68882 FPU**: not on the base logic board. Present only when the user installs either the PDS adaptor or NuBus adaptor; both adaptor kits include a 20 MHz MC68882 (§14).

The IIsi is supported by System 6.0.6 and by System 7.0 [1] ch. 7, "System software". Its ROM is
a universal Macintosh II-family ROM that determines at startup which hardware features are present
and configures itself for them [1] ch. 7, "The Macintosh IIsi ROM".

## 1. Identity

| Identity value | Value | Source |
|---|---|---|
| Gestalt `gestaltMachineType` | 18 (`gestaltMacIIsi`) | [2] p. 3-53 |
| Processor | MC68030 at 20 MHz; FPU only on the PDS or NuBus adaptor (MC68882) | [1] pp. 2–3, 8 |
| Custom ICs | MDU (memory decode), RBV (video and VIA2 functions), Combo (SCC + SCSI), SWIM, ASC, ADB microcontroller (Egret) | [1] p. 2, ch. 5; [mdu.md](mdu.md) |

## 2. CPU and execution model

- CPU: **Motorola MC68030**, 20 MHz [1] p. 3.
- Internal caches: **256-byte instruction cache** and **256-byte data cache** [1] p. 3.
- On-chip MMU is used for memory management and to make discontiguous physical RAM appear contiguous to software [1] pp. 6, 12.
- The MDU supports MC68030 **burst reads** from RAM into the cache [1] p. 2.
- Base system does **not** include an FPU; software must test for one (through the Gestalt Manager) rather than assume one because a 68030 is present [1] pp. 8–9.


## 3. Physical address map

The MDU changes the low physical address map after ROM has first been accessed at its true ROM space
[1] p. 12. The maps are [1] Figure 2-1, p. 14.

### 3.1 Power-up physical map

At reset, ROM is selected for addresses `$0000_0000` through `$3FFF_FFFF`. This allows the reset vectors fetched by the 68030 from address zero to come from ROM [1] p. 12.

| Physical range | Meaning at power-up |
|---:|---|
| `$0000_0000` - `$3FFF_FFFF` | ROM: the figure labels it "Duplicate Image of ROM" and "More Images of ROM" |
| `$4000_0000` - `$4FFF_FFFF` | True ROM space and reserved ROM space |
| `$5000_0000` - `$52FF_FFFF` | I/O devices |
| `$5300_0000` - `$5FFF_FFFF` | Expansion I/O space |
| `$6000_0000` - `$EFFF_FFFF` | NuBus super-slot space |
| `$F000_0000` - `$F0FF_FFFF` | Reserved; no device assigned |
| `$F100_0000` - `$FFFF_FFFF` | NuBus slot space |

Trigger for normal map: **the first access to `$4000_0000` - `$4FFF_FFFF` causes the MDU to impose the normal map**. The only change is that `$0000_0000` - `$3FFF_FFFF` stops selecting ROM and selects RAM/reserved RAM instead [1] p. 12.

### 3.2 Normal physical map

| Physical range | Size / notes | Meaning in normal map |
|---:|---:|---|
| `$0000_0000` upward | variable | Video screen buffer begins at physical zero when on-board video is active |
| `$0000_0000` - `$03FF_FFFF` | 64 MB window | **RAM Bank A**: soldered logic-board RAM; contains video frame buffer at bottom when on-board video is used |
| `$0400_0000` - `$07FF_FFFF` | 64 MB window | **RAM Bank B**: SIMM expansion RAM |
| `$0800_0000` - `$3FFF_FFFF` | reserved | Reserved RAM space |
| `$4000_0000` - `$4FFF_FFFF` | 256 MB region | ROM region (32 MB) plus reserved ROM space |
| `$4000_0000` - `$4007_FFFF` | 512 KB | The 512 KB ROM (§7) |
| `$4008_0000` | +512 KB | ROM-size boundary marked in the figure |
| `$4010_0000` | +1 MB | ROM-size boundary marked in the figure |
| `$4020_0000` | +2 MB | ROM-size boundary marked in the figure |
| `$4080_0000` | +8 MB | ROM-size boundary marked in the figure (printed `$4800 0000`, §15) |
| `$4200_0000` - `$4FFF_FFFF` | reserved | Reserved ROM space |
| `$5000_0000` - `$52FF_FFFF` | 48 MB | I/O devices, decoded as in §5.2 |
| `$5300_0000` - `$5FFF_FFFF` | 208 MB | Expansion I/O space |
| `$6000_0000` - `$EFFF_FFFF` | 2.25 GB | NuBus super-slot space |
| `$F000_0000` - `$F0FF_FFFF` | 16 MB | Reserved; no device assigned |
| `$F100_0000` - `$FFFF_FFFF` | 240 MB | NuBus slot space |

### 3.3 RAM bank layout and mirroring

Each RAM bank is decoded into a fixed 64 MB physical window [1] p. 20:

| Bank | Physical window | Hardware contents |
|---|---:|---|
| Bank A | `$0000_0000` - `$03FF_FFFF` | Logic-board RAM, fixed 1 MB soldered in base design |
| Bank B | `$0400_0000` - `$07FF_FFFF` | Four SIMM sockets, optional expansion RAM |

If a bank contains less than 64 MB, the existing RAM wraps throughout that 64 MB window, and the
ROM uses this wrapping to determine how much memory each bank holds [1] p. 20. With Bank A's 1 MB,
the image at `$0000_0000` - `$000F_FFFF` repeats at 1 MB intervals through `$03FF_FFFF`, 64 images
in all. ([1] p. 20 prints the second image as `$0001 0000` to `$0001 FFFF` and counts "63 copies"
besides the normal one; 1 MB intervals put it at `$0010_0000` - `$001F_FFFF`.)

## 4. Logical address spaces and 24-bit compatibility mapping

The memory map is designed to support both old 24-bit addressing software and 32-bit software. The MMU creates logical mappings over the physical address space, and maps the video frame buffer into NuBus super-slot space [1] p. 13, Figure 2-2 p. 16.

### 4.1 32-bit logical address space overview

From [1] Figure 2-2, p. 16:

| 32-bit logical range | Meaning |
|---:|---|
| `$0000_0000` - `$3FFF_FFFF` | RAM logical space |
| `$4000_0000` - `$4FFF_FFFF` | ROM logical space |
| `$5000_0000` - `$5FFF_FFFF` | I/O space |
| `$6000_0000` - `$EFFF_FFFF` | NuBus super-slot logical space |
| `$F000_0000` - `$F0FF_FFFF` | Reserved |
| `$F100_0000` - `$FFFF_FFFF` | NuBus slot logical space |

### 4.2 24-bit to 32-bit mapping mode

[1] Table 2-1, p. 15:

| Usage | 24-bit address range | 32-bit address range |
|---|---:|---:|
| RAM | `$xx00_0000` - `$xx7F_FFFF` | `$0000_0000` - `$07FF_FFFF` |
| ROM | `$xx80_0000` - `$xx8F_FFFF` | `$4000_0000` - `$400F_FFFF` |
| NuBus / 030 slot, NuBus address `$9` | `$xx90_0000` - `$xx9F_FFFF` | `$F900_0000` - `$F90F_FFFF` |
| 030 slot, NuBus address `$A` | `$xxA0_0000` - `$xxAF_FFFF` | `$FA00_0000` - `$FA0F_FFFF` |
| 030 slot, NuBus address `$B` | `$xxB0_0000` - `$xxBF_FFFF` | `$FB00_0000` - `$FB0F_FFFF` |
| Not used | `$xxC0_0000` - `$xxCF_FFFF` | `$FC00_0000` - `$FC0F_FFFF` |
| Not used | `$xxD0_0000` - `$xxDF_FFFF` | `$FD00_0000` - `$FD0F_FFFF` |
| On-board video, NuBus address `$E` | `$xxE0_0000` - `$xxEF_FFFF` | `$FE00_0000` - `$FE0F_FFFF` |
| I/O space | `$xxF0_0000` - `$xxFF_FFFF` | `$5000_0000` - `$500F_FFFF` |


## 5. I/O address map

The I/O range is `$5000_0000` - `$5FFF_FFFF`. [1] Figure 5-1, p. 38, gives the detailed I/O decode. Only the bold entries in the figure are used on the IIsi, which the figure's note calls the "Ray Ban".

### 5.1 Top-level complete map

| Physical range | Meaning |
|---:|---|
| `$0000_0000` - `$3FFF_FFFF` | RAM |
| `$4000_0000` - `$4FFF_FFFF` | ROM |
| `$5000_0000` - `$5FFF_FFFF` | I/O devices |
| `$6000_0000` - `$FFFF_FFFF` | NuBus |

### 5.2 Detailed I/O decode

| Address / range marker | Meaning |
|---:|---|
| `$5000_0000` | VIA1 |
| `$5000_2000` | Reserved |
| `$5000_4000` | SCC |
| `$5000_6000` | SCSI pseudo-DMA with DRQ |
| `$5000_8000` - below `$5001_0000` | Reserved |
| `$5001_0000` | SCSI normal mode |
| `$5001_2000` | SCSI pseudo-DMA with no DRQ |
| `$5001_4000` | Sound |
| `$5001_6000` | SWIM floppy controller |
| `$5001_8000` - below `$5002_4000` | Reserved |
| `$5002_4000` | VDAC |
| `$5002_6000` | RBV |
| `$5002_8000` - below `$5004_0000` | Reserved |
| `$5004_0000` - below `$5100_0000` | Reserved; repeated image of `$5000_0000` - `$5003_FFFF` |
| `$5100_0000` - below `$5800_0000` | Reserved |
| `$5800_0000` - below `$5900_0000` | Factory test space |
| `$5900_0000` - below `$6000_0000` | Reserved |

The figure marks three ranges as "MDU provides DSACK": `$5000_0000` - `$5000_7FFF` (VIA1,
reserved, SCC, SCSI pseudo-DMA with DRQ), `$5001_0000` - `$5001_7FFF` (SCSI, sound, SWIM) and
`$5002_4000` - `$5002_7FFF` (VDAC, RBV) [1] p. 38. How the MDU terminates accesses to the reserved
ranges is not shown (§15).

## 6. RAM subsystem

### 6.1 Installed RAM configurations

The logic board supports 1 MB to 65 MB total RAM [1] p. 20:

- Bank A: fixed 1 MB soldered RAM on the logic board, made from eight 256K x 4 fast-page-mode DRAMs; it cannot be changed in the field.
- Bank B: four 30-pin SIMM sockets.

Configurations ([1] Figure 3-1, p. 21, up to 17 MB; 65 MB from the four 16 MB SIMMs of [1] p. 20):

| Total RAM | Bank A | Bank B |
|---:|---:|---|
| 1 MB | 1 MB soldered | Empty |
| 2 MB | 1 MB soldered | Four 256 KB SIMMs |
| 3 MB | 1 MB soldered | Four 512 KB SIMMs |
| 5 MB | 1 MB soldered | Four 1 MB SIMMs |
| 9 MB | 1 MB soldered | Four 2 MB SIMMs |
| 17 MB | 1 MB soldered | Four 4 MB SIMMs |
| 65 MB | 1 MB soldered | Four 16 MB SIMMs |

The text lists four 256 KB, four 1 MB, four 4 MB or four 16 MB SIMMs for Bank B [1] p. 20; the
figure adds four 512 KB and four 2 MB SIMMs [1] p. 21. The basic system ships with 1 MB in the SIMM
sockets [1] p. 2. RAM must be 100 ns, fast page mode [1] pp. 6, 23.

### 6.2 RAM performance behavior

The RAM cycle timings — /STERM-terminated bursts of 5 + 2 + 2 + 2 clocks, 5-clock random reads, 4-clock
random writes — are the family's, and this board's 100 ns DRAM grade is in the same table
([mdu.md](mdu.md) §2.3; [1] pp. 20, 23). A PDS card mastering RAM must honour /STERM (§14.1; mdu.md §2.4).

### 6.3 Refresh behavior

Refresh is the family's: /CAS-before-/RAS, six clocks every 15.6 µs, started together in both banks
and continued independently ([mdu.md](mdu.md) §2.3; [1] p. 26).


## 7. ROM subsystem

The ROM is 512 KB. Early production units carry it on a 512 KB ROM SIMM; later units use a soldered
4-Mbit device (256K × 16, 44-pin quad flat pack), and the ROM SIMM socket (64 pins) remains for
revisions [1] p. 26. The five-clock access, the
absence of burst reads in ROM space and the power-up overlay are the family's ([mdu.md](mdu.md) §2.3,
§2.6).


## 8. On-board video

The IIsi includes on-board RAM-based video. It can also use NuBus or PDS
video cards [1] p. 3. The RBV's register file, interrupt-bank behaviour and video fetch
engine are [rbv.md](rbv.md) §2–§3; this section gives the IIsi-side wiring and
timings.

### 8.1 Supported monitor modes

The monitor-sense decode is the RBV's ([rbv.md](rbv.md) §3.5). On this board code `010` is live and
selects the 12-inch RGB monitor at 512 × 384, up to 8 bits per pixel; the 640 × 480 (12-inch B&W and
13-inch RGB) and 640 × 870 (15-inch portrait) codes are as on the IIci, and the remaining codes halt
on-board video [1] ch. 4, pp. 24–25, Tables 4-1 and 4-2. The 12-inch and 13-inch monitors run at up
to 8 bits per pixel and the 15-inch portrait at up to 4 [1] ch. 4, p. 24.

### 8.2 Video memory organization

- On-board video uses **Bank A** DRAM as its frame buffer.
- The frame buffer starts at **physical `$0000_0000`**.
- The RBV only uses the amount of memory required for the current screen size and bit depth.
- At startup, software chooses the maximum bit depth to reserve. If the user later selects a smaller bit depth, system software may reuse the extra space.
- The OS maps this physical frame-buffer region into logical NuBus super-slot `$E`, so it behaves like a NuBus video device.
- The RBV itself does not understand screen addresses or mapping. It requests data bursts; the MDU increments an internal pointer through the frame buffer and resets it to physical `$0000_0000` at the end of a screen.

These are [1] ch. 3, "Use of RAM by the video", p. 22; the fetch engine itself is [rbv.md](rbv.md) §3.4.

### 8.3 Video DMA and CPU contention

The contention rules — the RBV's eight-longword bursts from bank A, the processor delayed on bank A
only, the cost rising with screen size and depth — are the RBV's ([rbv.md](rbv.md) §3.4, §3.7; [1]
ch. 3 p. 22, ch. 4 pp. 25–26).

### 8.4 Timing details by monitor

The horizontal and vertical timing of all three formats, including the IIsi-only 512 × 384, is in
[rbv.md](rbv.md) §3.6 ([1] ch. 4, pp. 27–31, Table 4-2, Figures 4-3 to 4-5).

## 9. VIA, RBV, and interrupts

The IIsi maintains compatibility with existing Macintosh software through [1] p. 43:

- A physical **VIA1**.
- A **virtual VIA2** implemented by RBV circuitry.

VIA2 functions provided by the RBV include:

- Decoding expansion slot interrupts.
- Handling two SCSI interrupts.
- Handling the sound subsystem interrupt.
- Blocking NuBus accesses to RAM.
- Decoding NuBus transaction errors.

Several VIA1 bits are redefined so the ROM can distinguish between different machines [1] p. 43.
[1] gives no VIA register map; the RBV's VIA2 registers are [rbv.md](rbv.md) §2, and which VIA1
bits are redefined is §15.

## 10. Serial and SCSI - Combo chip

The IIsi uses a custom **Combo** chip that combines SCC and SCSI [1] p. 39.

### 10.1 SCC

- Software compatible with the SCC 85C30 it replaces [1] p. 39.
- Provides two serial ports, each independently programmable for asynchronous, synchronous, or AppleTalk protocols [1] p. 39.
- Uses the same 8-pin miniature DIN serial connectors as other Macintosh II-family computers [1] p. 39.

### 10.2 SCSI

- Software compatible with the 53C80 SCSI controller used in other Macintosh II-family machines [1] p. 39.
- Supports the SCSI interface as defined by the ANSI X3T9.2 committee [1] p. 40.
- Provides an internal 50-pin ribbon connector for an internal hard drive and an external DB-25 connector [1] p. 40.
- The I/O map includes normal SCSI mode and two pseudo-DMA regions: with DRQ and with no DRQ (§5.2).


## 11. Floppy subsystem

- Controller: **SWIM**, one chip for the internal and the optional external drive [1] p. 41.
- Controls one internal 1.4 MB 3.5-inch SuperDrive [1] p. 3.
- Supports one external 800 KB floppy drive or one external 1.4 MB SuperDrive, on a DB-19 connector [1] pp. 3, 41.
- The external floppy port does **not** support the 400 KB floppy disk drive, but it does support 400 KB disks used in an 800 KB drive [1] p. 6.
- The signal interface between the SWIM and the drives is identical to other Macintosh II-family computers [1] p. 41.


## 12. Sound output and sound input

### 12.1 Sound output

From [1] p. 44:

- Uses the **Apple Sound Chip (ASC)**.
- Macintosh II-family compatible sound output.
- Supports four-voice synthesis in hardware.
- Two Sony sound chips filter the pulse-width-modulated signal and drive the speaker or the external jack, as on the Macintosh II, IIx, IIcx, and IIci.

### 12.2 Sound input

The IIsi adds built-in mono sound input:

- Input is digitized as **8-bit monaural** audio [1] p. 3.
- Hardware path includes input jack, audio filter/preamplifier, FIFO buffer, and control logic [1] p. 44.
- Sound input is interrupt-driven and buffered by a large FIFO, reducing CPU bandwidth needs compared with external solutions [1] p. 44.
- Low-level ROM routines support sound input [1] ch. 7.
- The Sound Input Manager presents high-level and low-level software interfaces [1] ch. 8; [2], Sound Manager chapter.
- The input hardware's registers and FIFO interface are not documented in [1] (§15).


## 13. ADB microcontroller, RTC, PRAM, power, and reset

The IIsi uses a custom version of the Motorola 68HC05 microcontroller that integrates functions earlier
models implement with separate devices [1] pp. 3, 45.

### 13.1 Integrated functions

From [1] pp. 3, 45:

- ADB controller.
- Real-time clock.
- Parameter RAM.
- Soft power control.
- Power-on reset.
- Keyboard reset.
- Keyboard NMI.
- Programmable wakeup.
- File-server style power recovery and network boot flag support.

### 13.2 ADB

- ADB is a single-master, multiple-slave asynchronous serial bus, on a 4-pin miniature DIN connector [1] p. 45.
- The IIsi supports the standard keyboard and mouse and allows additional input devices [1] p. 3.
- A maximum of three chained ADB devices is supported [1] p. 3.
- Software that addresses the ADB hardware directly will probably not work [1] p. 7.

### 13.3 RTC and PRAM

From [1] p. 47:

- The microcontroller contains a 32-bit counter that operates like the RTC chip in other Macintosh II-family machines.
- Battery or trickle power keeps the counter and PRAM alive while off or unplugged.
- RTC and PRAM are accessed through modified ADB-style commands ([egret.md](../../hardware/egret.md) §2.4).
- Software using the existing driver routines keeps working; software that addressed the RTC hardware directly does not.

### 13.4 Power control

From [1] pp. 47–48:

- The ADB microcontroller polls the keyboard power switch and the rear-panel power switch using the supply's +5 V trickle output while the main machine is off.
- Pressing a power switch raises the PFW (power fail warning) signal and turns the power supply on within two seconds.
- Shutdown is software controlled: the OS sends a command that lets the microcontroller pull PFW low, shutting down the supply after pending activity is complete.
- Pressing the rear-panel power switch while the machine is on causes a hard-off after two milliseconds without notifying software.
- If the rear-panel switch is locked on, the system automatically powers back on after AC power loss, useful for file-server mode.
- Software can program automatic power-on.

### 13.5 Reset and NMI

From [1] p. 49:

- No external programmer reset or NMI switches are present.
- NMI sequence: **Command + power button**, held at least one second.
- Hard reset sequence: **Command + Control + power button**, held at least one second.
- NMI is disabled by default and must be enabled using a control panel device.
- Hard reset is equivalent to a power-on reset.
- On power-up, the microcontroller asserts Reset and Test. Test, with the shorter time constant, resets the MDU so it can initialize the RAM controller and I/O decode before the processor runs; Reset, with the longer one, goes to the 68030 and other I/O devices and lets the processor stabilize.

### 13.6 Network booting and wakeup

- A control panel can set a microcontroller flag to boot from a communications network such as Ethernet or LocalTalk [1] p. 50.
- A programmable wakeup time can cause automatic power-up at a specified time [1] p. 51.


## 14. Expansion architecture

The IIsi has one 120-pin expansion connector on the logic board. A user-installable adaptor selects one of two expansion modes [1] p. 53:

- 68030 Direct Slot / PDS adaptor.
- NuBus adaptor.

Both adaptors include a 20 MHz 68882 FPU.

### 14.1 Processor-direct slot mode

- Intended to support existing Macintosh SE/30 PDS cards, provided they work at the IIsi's 20 MHz clock [1] p. 54.
- New or revised cards should use 32-bit addressing [1] p. 54.
- The connector is electrically and functionally identical to the Macintosh SE/30 68030 Direct Slot [1] p. 63, with one difference for RAM bus-master cycles: the IIsi terminates them with the MDU's `/STERM`, supporting burst transfers, where the SE/30 uses `/DSACK`; a master that waits only for `/DSACK` does not work [1] p. 73.
- PDS cards can occupy 32-bit addresses `$F900_0000` - `$FBFF_FFFF`, equivalent to geographic NuBus locations `$9`, `$A`, and `$B` [1] p. 63.
- New PDS cards should use the pseudo-slot design method, so that the existing ROM firmware treats the card like a NuBus card [1] p. 63; [3] ch. 14.

### 14.2 NuBus adaptor mode

From [1] pp. 78–79:

- Allows installation of one standard NuBus card, through a 96-pin connector on the adaptor.
- Functionally equivalent to NuBus in other Macintosh II-family machines.
- The IIsi has only one NuBus slot, at geographic address `$9`.
- The address mapping difference is transparent to NuBus cards.
- The NuBus adaptor contains the NuBus interface logic, the NuChip 30 and transceivers, in addition to the FPU.

## 15. Open questions

1. **The 8 MB ROM boundary.** [1] Figure 2-1 prints `$4800 0000` for the 8 MB mark; §3.2 reads
   it as `$4080_0000`, the boundary 8 MB above `$4000_0000` (*inferred*).
2. **Reserved I/O ranges.** Figure 5-1 shows where the MDU returns `DSACK`; what an access to a
   reserved range outside those bands does (bus error or silent termination) is not documented.
3. **Redefined VIA1 bits.** [1] p. 43 says several VIA1 bits are redefined to identify the machine
   but does not name them.
4. **Sound input registers.** The sound-input FIFO and control logic (§12.2) are described only
   as blocks; their register map, FIFO depth and interrupt wiring are not in [1].
5. **Egret command set.** [1] says RTC and PRAM use "modified ADB style commands" without listing
   them; the command surface is [egret.md](../../hardware/egret.md) §2.4.
6. **Power-on reset timing.** [1] p. 49 gives the order of Test and Reset but no durations.

## References

1. Apple Computer, Inc., *Macintosh IIsi Computer Developer Note*, Developer Technical
   Publications, 1990 — cited by printed page: ch. 1 pp. 1–10 ("Features" pp. 2–4,
   "Compatibility" pp. 6–9), ch. 2 pp. 11–17 (Figure 2-1 p. 14, Table 2-1 p. 15, Figure 2-2 p. 16),
   ch. 3 pp. 19–27 (RAM interface p. 20, Figure 3-1 p. 21, "Use of RAM by the video" p. 22, DRAM
   requirements and refresh pp. 23–26, ROM interface p. 26), ch. 4 pp. 23–35 (the printed
   numbering restarts; Tables 4-1, 4-2, Figures 4-1 to 4-5), ch. 5 pp. 37–51 (Figure 5-1 p. 38),
   ch. 6 pp. 53–83, ch. 7 "Software Overview" and ch. 8 "Sound Input".
2. Apple Computer, Inc., *Inside Macintosh*, Volume VI, Addison-Wesley, 1991 — Gestalt Manager
   summary, p. 3-53 (`gestaltMacIIsi` = 18); Sound Manager chapter (Sound Input Manager).
3. Apple Computer, Inc., *Designing Cards and Drivers for the Macintosh Family*, 2nd ed.,
   Addison-Wesley, 1990 — ch. 14 (pseudo-slot design).
