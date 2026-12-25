# 6522 Versatile Interface Adapter (VIA)

## Contents

1. Overview
2. Register file
3. Behaviour
4. Programming model: the compact Macintosh wiring
5. Quirks & errata
6. Open questions
- References

## 1. Overview

The 6522 Versatile Interface Adapter is a general-purpose peripheral chip:
two 8-bit bidirectional ports (A and B) with four control lines (CA1, CA2,
CB1, CB2), two 16-bit timer/counters (T1 and T2), an 8-bit shift register
(SR) and an interrupt concentrator that drives one open-drain `/IRQ`
output [1] "Description", "Features". Rockwell (R6522), Synertek (SY6522)
and VTI made the part [2] p. 159; [3] p. III-39.

Every Macintosh from the 128K to the Quadra carries a 6522 or an ASIC
copy of its register bank. This page specifies the part itself (§2, §3)
and the wiring of the compact Macintosh 128K/512K/Plus, where one VIA does
all of the system-control and level-1 interrupt work (§4). Other families
wire it differently and document that on their own pages: the compact
family as a whole in [compact.md](../machines/compact/compact.md) §5.2;
the II-generation VIA1/VIA2 pair in [glue.md](../machines/glue/glue.md)
§3.4, §4.2; the IIsi-generation RBV, which folds VIA2's slot interrupts
into a custom register bank, in [rbv.md](../machines/mdu/rbv.md) §2; and
the IIfx, which routes interrupts through its OSS, in
[iifx.md](../machines/iifx/iifx.md) §2.2.

## 2. Register file

### 2.1 Register map

The chip decodes four register-select inputs RS3–RS0 into sixteen
registers [1] Table 1. A register is selected when CS1 is high and `/CS2`
is low; R/`W` gives the direction [1] "Chip Selects", "Read/Write".

| # | RS3–RS0 | Name | Write | Read |
|---|---|---|---|---|
| 0 | 0000 | ORB/IRB | Output register B | Input register B |
| 1 | 0001 | ORA/IRA | Output register A (with handshake) | Input register A (with handshake) |
| 2 | 0010 | DDRB | Data direction register B | Data direction register B |
| 3 | 0011 | DDRA | Data direction register A | Data direction register A |
| 4 | 0100 | T1C-L | T1 low-order latch | T1 low-order counter |
| 5 | 0101 | T1C-H | T1 high-order latch, then start (§2.3) | T1 high-order counter |
| 6 | 0110 | T1L-L | T1 low-order latch | T1 low-order latch |
| 7 | 0111 | T1L-H | T1 high-order latch | T1 high-order latch |
| 8 | 1000 | T2C-L | T2 low-order latch | T2 low-order counter |
| 9 | 1001 | T2C-H | T2 high-order counter, then start (§2.3) | T2 high-order counter |
| 10 | 1010 | SR | Shift register | Shift register |
| 11 | 1011 | ACR | Auxiliary control register | Auxiliary control register |
| 12 | 1100 | PCR | Peripheral control register | Peripheral control register |
| 13 | 1101 | IFR | Interrupt flag register (1 bits clear flags) | Interrupt flag register |
| 14 | 1110 | IER | Interrupt enable register (bit 7 selects set/clear) | Interrupt enable register |
| 15 | 1111 | ORA/IRA | Output register A, no handshake | Input register A, no handshake |

Registers 1 and 15 reach the same port-A register; only register 1 runs
the CA2 handshake and clears the CA1/CA2 flags [1] Table 1 note, Figure 29.

### 2.2 Port registers (ORA/IRA, ORB/IRB, DDRA, DDRB)

Each port has a data direction register: a 0 bit makes the pin an input
(high impedance), a 1 bit an output driven from the matching output-register
bit [1] "Port A and Port B Operation", Figures 7–8. A write to an output
register bit whose pin is an input is stored and takes effect when the pin
is later made an output [1] Figures 5–6.

Reads differ between the ports [1] "Port A and Port B Operation",
Figures 5–6:

| Port | Pin is | Latching off (ACR0/1 = 0) | Latching on (ACR0/1 = 1) |
|---|---|---|---|
| A | input or output | level on the pin | pin level at the last CA1 active edge |
| B | output | the ORB bit, whatever the pin's loading | the ORB bit |
| B | input | level on the pin | pin level at the last CB1 active edge |

So a port-A output pin that external loading pulls the other way reads
back the pin level, not what was written; a port-B output always reads
back the programmed ORB bit.

### 2.3 Timer registers

T1 has a 16-bit counter and two 8-bit latches; T2 has a 16-bit counter and
one write-only 8-bit low-order latch [1] Figures 12, 13, 17.

| Register | Write | Read |
|---|---|---|
| 4 T1C-L | low-order latch (same as register 6) | low-order counter; clears IFR6 |
| 5 T1C-H | high-order latch; both latches then copy into the counter, the count starts, and IFR6 clears | high-order counter |
| 6 T1L-L | low-order latch | low-order latch; IFR6 unchanged |
| 7 T1L-H | high-order latch; no latch-to-counter transfer; IFR6 clears | high-order latch |
| 8 T2C-L | low-order latch | low-order counter; clears IFR5 |
| 9 T2C-H | high-order counter; the low-order latch copies into the low-order counter, the count starts, and IFR5 clears | high-order counter |

The processor never writes T1C-L directly: the low-order counter is loaded
from the low-order latch when T1C-H is written [1] "Timer 1 Operation".
A T1L-H write also clears IFR6; the data sheet states it in its free-run
section [1] "Timer 1 Free-Run Mode".

### 2.4 Shift register (SR)

An 8-bit register shifted through the CB2 pin, most significant bit first,
counted by an internal modulo-8 counter [1] "Shift Register Operation".
Shifting out, bit 7 leaves first and is rotated back into bit 0; shifting
in, bits enter at bit 0 and move toward bit 7 [1] Figure 20. Reading or
writing the SR clears IFR2 [1] Figure 29.

### 2.5 Auxiliary control register (ACR)

[1] Figure 14.

| Bits | Field | Values |
|---|---|---|
| 7–6 | T1 control | `00` one interrupt per T1C-H load, PB7 disabled; `01` continuous interrupts, PB7 disabled; `10` one interrupt per load, one-shot pulse on PB7; `11` continuous interrupts, square wave on PB7 |
| 5 | T2 control | 0 timed interrupt; 1 count negative pulses on PB6 |
| 4–2 | SR control | mode 0–7, §3.5 |
| 1 | PB latch enable | 1 latches port B on the CB1 active edge |
| 0 | PA latch enable | 1 latches port A on the CA1 active edge |

### 2.6 Peripheral control register (PCR)

[1] Figure 11.

| Bits | Field |
|---|---|
| 7–5 | CB2 control |
| 4 | CB1 active edge: 0 negative, 1 positive |
| 3–1 | CA2 control |
| 0 | CA1 active edge: 0 negative, 1 positive |

CA2 (bits 3–1) and CB2 (bits 7–5) use the same codes:

| Code | Mode |
|---|---|
| `000` | input, interrupt on the negative edge |
| `001` | independent interrupt input, negative edge |
| `010` | input, interrupt on the positive edge |
| `011` | independent interrupt input, positive edge |
| `100` | handshake output |
| `101` | pulse output |
| `110` | low output |
| `111` | high output |

The CA1/CB1 edge bit also selects the edge on which port A/B input
latching happens [1] "Latching".

### 2.7 Interrupt flag register (IFR)

[1] Figure 29.

| Bit | Source | Set by | Cleared by |
|---|---|---|---|
| 7 | IRQ | any enabled flag set | clearing every enabled flag, or disabling them |
| 6 | Timer 1 | T1 time-out | read T1C-L, write T1C-H |
| 5 | Timer 2 | T2 time-out | read T2C-L, write T2C-H |
| 4 | CB1 | CB1 active edge | read or write ORB |
| 3 | CB2 | CB2 active edge | read or write ORB, unless CB2 is an independent interrupt input |
| 2 | SR | 8 shifts complete | read or write SR |
| 1 | CA1 | CA1 active edge | read or write ORA (register 1) |
| 0 | CA2 | CA2 active edge | read or write ORA (register 1), unless CA2 is an independent interrupt input |

Writing a 1 to a flag bit clears that flag; writing 0 leaves it. Bit 7 is
not a flag: it reads 1 while any enabled flag is set and cannot be written
[1] "Interrupt Flag Register". An independent-interrupt-input flag (PCR
code `001` or `011`) is cleared only by writing 1 to it [1] Figure 29 note.

### 2.8 Interrupt enable register (IER)

[1] Figure 30, "Interrupt Enable Register". Bits 6–0 enable the IFR flag in
the same position. A write with bit 7 = 1 sets every enable whose data bit
is 1; a write with bit 7 = 0 clears every enable whose data bit is 1; data
bits that are 0 leave their enables unchanged. A read returns the enables
in bits 6–0 and 1 in bit 7.

## 3. Behaviour

### 3.1 Reset

`/RES` clears every internal register except the T1 and T2 counters and
latches and the SR. All PA and PB lines become inputs, and the timers, the
SR and the interrupt logic are disabled [1] "Reset".

### 3.2 Interrupt request

`/IRQ` is low whenever

    IFR6·IER6 + IFR5·IER5 + IFR4·IER4 + IFR3·IER3 + IFR2·IER2 + IFR1·IER1 + IFR0·IER0

is true. The output is open drain, so it can be wire-ORed with other
sources [1] "Interrupt Request", "Interrupt Operation". The chip has no
priority logic or vectors: software reads the IFR and examines the flags in
the order it chooses [1] "Interrupt Operation".

### 3.3 Handshake

Port A handshakes on reads and writes, port B on writes only [1]
"Handshake Control of Data Transfers".

- **Read handshake (port A).** The peripheral's "data ready" edge on CA1
  sets IFR1; the processor reads port A; CA2 produces "data taken", either
  as a pulse (code `101`) or as a level (code `100`) that the read sets low
  and the next CA1 edge clears [1] "Read Handshake".
- **Write handshake (port A or B).** Writing the output register makes
  CA2/CB2 a "data ready" output (handshake or pulse mode); the peripheral's
  "data taken" edge on CA1/CB1 sets the flag and clears "data ready" [1]
  "Write Handshake".

### 3.4 Timers

Both timers decrement at the Φ2 clock rate [1] "Counter/Timers".

**T1 one-shot (ACR6 = 0).** Writing T1C-H clears IFR6, copies the latches
into the counter and starts the count. When the count passes zero, IFR6 is
set and, with ACR7 = 1, PB7 returns high (it went low on the clock after
the T1C-H write), giving one negative pulse. The counter keeps
decrementing, so software can read the time since the interrupt. IFR6 is
not set again until T1C-H is rewritten [1] "Timer 1 One-Shot Mode".

**T1 free-run (ACR6 = 1).** At each time-out IFR6 is set, PB7 inverts (with
ACR7 = 1), and the counter reloads from both latches and continues. Latch
writes (registers 6 and 7) change the next period without disturbing the
current one [1] "Timer 1 Free-Run Mode". PB7 acts as the timer output only
when both DDRB7 and ACR7 are 1; with only one of them set, PB7 is an
ordinary ORB7 output [1] same section.

**Re-triggering.** Rewriting T1C-H (or T2C-H) always restarts the period;
a timer rewritten before it expires never times out [1] "Timer 1 Free-Run
Mode".

**T2 one-shot (ACR5 = 0).** Writing T2C-H starts one interval and clears
IFR5. After the time-out the counter keeps decrementing, but IFR5 is not
set again until T2C-H is rewritten [1] "Timer 2 One-Shot Mode".

**T2 pulse counting (ACR5 = 1).** After a T2C-H write the counter
decrements once per negative-going pulse on PB6, which must be low at the
leading edge of Φ2. IFR5 is set when the count passes zero; a T2C-H rewrite
is needed before it can be set again [1] "Timer 2 Pulse Counting Mode".

**When the flag sets.** The data sheet says T1 sets its flag "upon reaching
zero" and T2 "when T2 counts down past zero" [1] "Timer 1 Operation",
"Timer 2 Pulse Counting Mode". It does not give the clock-exact relation
between the loaded value N and the flag; the timing diagrams of the CMOS
second source do (§5.1).

### 3.5 Shift register modes

ACR bits 4–2 select the mode [1] Figure 21 and "SR Mode 0"…"SR Mode 7".
CB1 carries the shift clock (an output in the internally clocked modes, an
input in modes 0, 3 and 7) and CB2 the data.

| Mode | ACR4–2 | Direction | Clock | Stops after 8 bits | IFR2 |
|---|---|---|---|---|---|
| 0 | `000` | in | CB1 positive edges | — | held at 0 |
| 1 | `001` | in | T2: low-order T2 latch sets the CB1 period | yes | set after 8 CB1 pulses |
| 2 | `010` | in | Φ2 | yes; CB1 pulses stop | set after 8 pulses |
| 3 | `011` | in | external, on CB1 | yes | set after 8 bits |
| 4 | `100` | out | T2 rate, free running | no; the 8 bits recirculate on CB2 | counter disabled |
| 5 | `101` | out | T2 | yes; CB2 holds the last bit | set after 8 pulses |
| 6 | `110` | out | Φ2 | not stated | not stated |
| 7 | `111` | out | external, on CB1 | no | set after each 8 pulses |

Details the table does not carry:

- **Starting.** In modes 1 and 5 a read or write of the SR starts shifting
  at once if IFR2 is set, otherwise at the next T2 time-out; each SR access
  resets the counter [1] "SR Mode 1", "SR Mode 5". In mode 2 an SR access
  starts the shift [1] "SR Mode 2". In modes 3 and 7 an SR access clears
  IFR2 and restarts the count of 8 [1] "SR Mode 3", "SR Mode 7".
- **Shift-in sampling.** In modes 1 and 3 data is taken during the first
  Φ2 cycle after the positive CB1 edge, so it must be stable then; the
  minimum CB1 high time is one clock period [1] "SR Mode 1", "SR Mode 3".
- **Mode 2** shifts into bit 0 on the trailing edge of each Φ2 pulse [1]
  "SR Mode 2".
- **Mode 6.** The data sheet gives only the clock source for mode 6
  [1] "SR Mode 6" (§6, item 2).

## 4. Programming model: the compact Macintosh wiring

This section covers the 128K, 512K and Plus. The Macintosh SE wires
port B and the PCR differently [2] Tables 4-12, 4-18; the II-generation
machines are covered on the pages named in §1.

### 4.1 Address decode and bus timing

The VIA sits on the upper byte of the data bus, so software uses
even-addressed byte accesses only [2] p. 159; [3] p. III-39. It occupies
$EFE000–$EFFFFF [2] pp. 159–160. Register *n* is at vBase + *n* × $200, where vBase = $EFE1FE (also held in
the global `VIA`) [3] p. III-43:

| # | Offset | Name | Address |
|---|---|---|---|
| 0 | $0000 | vBufB | $EFE1FE |
| 2 | $0400 | vDirB | $EFE5FE |
| 3 | $0600 | vDirA | $EFE7FE |
| 4 | $0800 | vT1C | $EFE9FE |
| 5 | $0A00 | vT1CH | $EFEBFE |
| 6 | $0C00 | vT1L | $EFEDFE |
| 7 | $0E00 | vT1LH | $EFEFFE |
| 8 | $1000 | vT2C | $EFF1FE |
| 9 | $1200 | vT2CH | $EFF3FE |
| 10 | $1400 | vSR | $EFF5FE |
| 11 | $1600 | vACR | $EFF7FE |
| 12 | $1800 | vPCR | $EFF9FE |
| 13 | $1A00 | vIFR | $EFFBFE |
| 14 | $1C00 | vIER | $EFFDFE |
| 15 | $1E00 | vBufA | $EFFFFE |

The sixteen registers span 8 KB at 512-byte spacing. The system software
uses register 15 (no handshake) for port A and never names register 1 [3]
p. III-43. The VIA is the one device clocked by the E clock (Φ2), which
runs at 783.36 kHz, one count per 1.2766 µs [2] pp. 73, 182. The CPU
synchronises each access with E, which is why VIA accesses are slow
([compact.md](../machines/compact/compact.md) §2.2).

### 4.2 Port A

[2] Table 4-2, pp. 160–161; [3] pp. III-39, III-43.

| Bit | Name | Dir | Function |
|---|---|---|---|
| 7 | vSCCWrReq | in | 0 = SCC wait/request on channel A or B (the two lines are wire-ORed) |
| 6 | vPage2 | out | 0 = alternate screen buffer, 1 = main |
| 5 | vHeadSel | out | floppy state-control line SEL |
| 4 | vOverlay | out | 1 = ROM overlay address map (startup only) |
| 3 | vSndPg2 | out | 0 = alternate sound buffer, 1 = main |
| 2–0 | vSound | out | volume, 111 = maximum, 000 = minimum |

The system's initial values are DDRA = $7F and port A = $7B (medium
volume) [3] p. III-43.

### 4.3 Port B

[2] Table 4-11, p. 168; [3] pp. III-40, III-44.

| Bit | Name | Dir | Function |
|---|---|---|---|
| 7 | vSndEnb | out | 0 = sound enabled; T1 can toggle it (ACR7, §3.4) |
| 6 | vH4 | in | 1 = horizontal blanking |
| 5 | vY2 | in | mouse Y2 quadrature |
| 4 | vX2 | in | mouse X2 quadrature |
| 3 | vSW | in | 0 = mouse button down |
| 2 | rTCEnb | out | 0 = RTC serial interface enabled |
| 1 | rTCClk | out | RTC data clock |
| 0 | rTCData | in/out | RTC serial data; direction set by DDRB0 |

The system's initial values are DDRB = $87 and port B = $07 [3] p. III-44.

### 4.4 Control lines and interrupt sources

[2] Table 4-17, p. 176; [3] p. III-40; [2] pp. 183–184.

| Line | PCR bits | Signal | IFR bit |
|---|---|---|---|
| CA1 | 0 | vertical blanking, 60.15 Hz | 1 |
| CA2 | 3–1 | RTC one-second tick | 0 |
| CB1 | 4 | keyboard clock, driven by the keyboard | 4 |
| CB2 | 7–5 | keyboard data, bidirectional | 3 |
| SR | — | keyboard byte complete | 2 |
| T1 | — | Sound Driver timer | 6 |
| T2 | — | Disk Driver timer | 5 |

Apple's documents tell software not to change the PCR [2] p. 176. The
VIA's `/IRQ` is the machine's level-1 interrupt
([compact.md](../machines/compact/compact.md) §5.1).

### 4.5 Level-1 dispatch order

The system's level-1 handler reads the IFR and IER and calls the handler in
the secondary vector table `Lvl1DT`, which is ordered [4] p. II-197,
Figure 5:

| Table offset | Source | VIA line |
|---|---|---|
| 0 | one-second interrupt | CA2 |
| 4 | vertical retrace | CA1 |
| 8 | shift register (keyboard) | SR |
| 12 | not used | (CB2) |
| 16 | not used | (CB1) |
| 20 | T2: Disk Driver | T2 |
| 24 | T1: Sound Driver | T1 |
| 28 | not used | — |

"The interrupts are handled in order of their entry in the table, and only
one interrupt handler is called per level-1 interrupt (even if two or more
sources are interrupting)" [4] p. II-197. The one-second tick is therefore
served first and T1 last; the table order matches IFR bits 0–6.

### 4.6 Timers

T1 belongs to the Sound Driver and Sound Manager and T2 to the Disk Driver
[2] p. 182. Software sets a timer with two byte stores, low byte first,
because the bytes are not at adjacent addresses and the high-byte write
starts the count [2] p. 182. T1 free-running with ACR7 = 1 toggles PB7
(vSndEnb), the classic square-wave sound technique [2] pp. 179–180.

### 4.7 Keyboard transfers through the SR

The keyboard drives the clock on CB1 in both directions, so the VIA uses
the external-clock modes: mode 3 to shift a byte in and mode 7 to shift one
out [2] p. 282. To receive, the keyboard sends eight clock cycles of 330 µs
(160 µs low, 170 µs high), placing each bit on the data line 40 µs before
the falling edge; the VIA takes the bit on the rising clock edge. To send,
the keyboard sends eight cycles of 400 µs (180 µs low, 220 µs high); the
Macintosh places each bit on the falling edge and the keyboard reads it
80 µs after the rising edge [2] p. 282. A byte therefore takes about
2.6 ms in and 3.2 ms out, and IFR2 sets when the eighth keyboard clock
pulse arrives, not a fixed number of Φ2 cycles after the SR write. The
command protocol is in [keyboard.md](keyboard.md).

## 5. Quirks & errata

### 5.1 Time-out relative to the loaded count

The R6522 data sheet's wording ("upon reaching zero", "counts down past
zero") does not settle when a timer loaded with N sets its flag (§3.4). The
timing diagrams of the W65C22, the CMOS second source, do [5] Figures 2-3,
2-4: the counter loads half a cycle after the T1C-H/T2C-H write, reads
N … 0, and sets the flag as it passes to $FFFF — N + 1.5 clocks after the
write. A free-running T1 then reads $FFFF for one clock before the reloaded
N, so every period after the first is N + 2 clocks. In T2's pulse-counting
mode the flag sets on the (N + 1)th pulse on PB6. Whether the NMOS parts
match the W65C22 diagrams is §6, item 1.

### 5.2 Port A reads pin levels

Port A reads the pin, port B reads its output register for output pins
(§2.2). A heavily loaded port-A output can read back the opposite of what
was written [1] "Port A and Port B Operation".

## 6. Open questions

1. **NMOS timer timing.** §5.1's N + 1.5 / N + 2 comes from the W65C22's
   timing diagrams; the R6522 data sheet held has no such diagram. A
   timing diagram from an NMOS 6522 data sheet or a measurement on
   hardware would confirm that the Rockwell, Synertek and VTI parts match.
2. **Variant differences.** Whether the Rockwell, Synertek and VTI parts
   (and the later 65C22) differ in shift-register or timer behaviour is not
   established from primary sources.
3. **Power-on PCR and ACR values on the Macintosh.** The values the boot
   ROM writes are known only by observation of the ROM; no Apple document
   lists them.

## References

1. Rockwell International, *R6522 Versatile Interface Adapter (VIA)* data
   sheet. Cited by section heading and figure: Description, Features,
   Interface Signals (Reset, Read/Write, Chip Selects, Interrupt Request),
   Table 1 (register addressing), Port A and Port B Operation, Figures 5–8
   (port and DDR registers), Handshake Control of Data Transfers, Latching,
   Figure 11 (PCR), Counter/Timers, Figures 12–13 (T1), Figure 14 (ACR),
   Timer 1 One-Shot Mode, Timer 1 Free-Run Mode, Timer 2 One-Shot Mode,
   Timer 2 Pulse Counting Mode, Figure 17 (T2), Shift Register Operation,
   SR Modes 0–7, Figures 20–21 (SR), Interrupt Operation, Interrupt Flag
   Register, Interrupt Enable Register, Figures 29–30 (IFR, IER).
2. Apple Computer, Inc., *Guide to the Macintosh Family Hardware*, second
   edition, Addison-Wesley, 1990. One VIA in the compact machines p. 73;
   VIA chapter pp. 159–184: base address and bus pp. 159–160, Data
   register A Table 4-2 pp. 160–161, Data register B Tables 4-11 and 4-12
   p. 168, PCR Tables 4-17 and 4-18 p. 176, ACR and T1 sound use
   pp. 179–180, event timers p. 182, processor-interrupt registers
   pp. 183–184; keyboard communication p. 282.
3. Apple Computer, Inc., *Inside Macintosh*, Volume III, Addison-Wesley,
   1985. "The Macintosh Hardware": the VIA pp. III-39 – III-41; summary of
   VIA addresses, offsets and initial values pp. III-43 – III-44.
4. Apple Computer, Inc., *Inside Macintosh*, Volume II, Addison-Wesley,
   1985. Device Manager, "Level-1 (VIA) Interrupts" and Figure 5, p. II-197.
5. Western Design Center, *W65C22 Versatile Interface Adapter (VIA)* data
   sheet. Figure 2-3 (timer 1 and 2 one-shot timing), Figure 2-4 (timer 1
   free-run timing).
