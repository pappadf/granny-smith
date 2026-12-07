---
name: disasm-tool
description: >
  Standalone 68000/68030 disassembler for ROM images and binary files.
  Covers CLI usage, address calculation, output format, and common
  workflows for offline static analysis without the emulator.
triggers:
  - disassemble a file
  - disassemble ROM
  - disasm tool
  - offline disassembly
  - static disassembly
  - decode instructions
  - rom analysis
  - binary analysis
  - read ROM bytes
  - what's at address
  - hex dump
  - trap lookup
  - A-trap
  - explore ROM
---

# Granny Smith `disasm` Tool — Agent Skill

## Overview

`disasm` is a standalone command-line 68000/68030 disassembler (and, with `-A`,
DSP3210 and PowerPC) that works on raw binary files (ROM images, disk dumps,
code extracts). It uses the same decoder as
the emulator's built-in disassembler but runs independently — no emulator or
daemon needed.

## 1. Building

```bash
make -C tools/disasm
```

The binary is produced at `tools/disasm/disasm` (gitignored).

To rebuild from scratch:

```bash
make -C tools/disasm clean all
```

## 2. Location

```
tools/disasm/disasm          # the built executable
tools/disasm/disasm.c        # main source (CLI, annotation logic)
tools/disasm/stubs.c         # linker stubs for symbols the shared annotator references
tools/disasm/trap_lookup.h   # A-trap name lookup (implemented by src/core/debug/mac_traps_data.c)
tools/disasm/Makefile        # build rules
```

Core sources (`cpu_disasm.c` with its `cpu_decode.h` template,
`dsp3210/dsp3210_disasm.c`, `ppc/ppc_disasm.c`, `debug/mac_traps_data.c`) and
`tools/dump/annotate_disasm.c` (the branch-target annotation, shared with the
`dump` tool) are compiled directly from their directories — not copied. The
shared platform header `src/platform/platform.h` is force-included, as in
`tests/unit/`.

## 3. Command-Line Interface

```
./tools/disasm/disasm [OPTIONS] <input_file>
```

### Options

| Flag | Long form | Description | Default |
|------|-----------|-------------|---------|
| `-o` | `--offset <bytes>` | Starting byte offset in the input file (decimal or `0xHEX`) | `0` |
| `-l` | `--length <bytes>` | Number of bytes to disassemble from the offset | entire file from offset |
| `-a` | `--address-offset <addr>` | Base address added to displayed addresses (decimal or `0xHEX`) | `0` |
| `-n` | `--count <n>` | Maximum number of instructions to disassemble | unlimited |
| `-A` | `--arch <name>` | Instruction set: `m68k`, `dsp3210`, `ppc` (alias `ppc601`), `ppc604` or `ppc750` | `m68k` |
| `-h` | `--help` | Show help message | — |

### Address Calculation

The displayed address for each instruction is:

```
displayed_address = address_offset + file_offset + position_within_buffer
```

For example, if a ROM is memory-mapped at `0x40800000` and you want to
disassemble from byte offset `0x2A14`:

```bash
./tools/disasm/disasm -a 0x40800000 -o 0x2A14 -n 10 rom.bin
```

The first instruction will be displayed at address `0x40802A14`.

## 4. Output Format

Each line uses the same format as the emulator's built-in disassembler:

```
<address>  <opcode>  <mnemonic>  <operands>  [; -> $<target>]
```

- **address**: `$` prefix + 8-digit uppercase hex address (e.g., `$40802A14`)
- **opcode**: 4-digit lowercase hex first instruction word only (matching emulator)
- **mnemonic**: left-aligned in a 10-character field
- **operands**: instruction operands
- **branch annotation** (optional): for PC-relative branches (`Bcc`, `BRA`,
  `BSR`, `DBcc`, `FBcc`, `PBcc`), appends a tab and `; -> $HHHHHHHH` with the
  absolute destination address

The column layout matches the emulator's `debugger_disasm()` exactly:
`"$%08X  %04x  %-10s<operands>"`.

### Example Output

```
$40802A14  3e7c  MOVEA.W   #$2000,A7
$40802A18  7e00  MOVEQ     #$00,D7
$40802A1A  7c00  MOVEQ     #$00,D6
$40802A1C  41fa  LEA       *-$216,A0	; -> $40802806
$40802A20  4e7b  MOVEC     A0,VBR
...
; 10 instructions disassembled, 38 bytes
```

## 5. Common Workflows

### Disassemble the beginning of a ROM

SE/30 ROM is mapped at `0x40800000`:

```bash
./tools/disasm/disasm -a 0x40800000 -n 50 tests/data/roms/iix-iicx-se30-97221136.rom
```

### Disassemble from a specific offset

The SE/30 entry point is at ROM offset `0x90`:

```bash
./tools/disasm/disasm -a 0x40800000 -o 0x90 -n 20 tests/data/roms/iix-iicx-se30-97221136.rom
```

### Disassemble a specific byte range

Show exactly 256 bytes starting at offset `0x3F61C`:

```bash
./tools/disasm/disasm -a 0x40800000 -o 0x3F61C -l 256 tests/data/roms/iix-iicx-se30-97221136.rom
```

### View a code region without address remapping

If you just want raw offsets (no base address):

```bash
./tools/disasm/disasm -o 0x90 -n 10 tests/data/roms/iix-iicx-se30-97221136.rom
```

Addresses will start from `0x00000090`.

### Disassemble a non-ROM binary file

Works on any raw 68K binary (disk sector dumps, code resources, etc.):

```bash
./tools/disasm/disasm -a 0x1000 mycode.bin
```

## 6. ROM Base Addresses

| Machine | ROM file | Base address |
|---------|----------|-------------|
| SE/30 | `tests/data/roms/iix-iicx-se30-97221136.rom` | `0x40800000` |
| Mac Plus | `tests/data/roms/plus-v3-4d1f8172.rom` | `0x00400000` |
| IIcx | `tests/data/roms/iix-iicx-se30-97221136.rom` | `0x40800000` |

## 7. Tips

- The tool reads big-endian binary data natively — no byte-swapping needed for
  Motorola 68K ROM images.
- Offset and length values accept both decimal (`144`) and hex (`0x90` or `$90`) formats.
  The `-a` address-offset flag also accepts `$` prefix: `-a $40800000`.
- A-trap instructions (opcodes `0xA000`–`0xAFFF`) are automatically resolved to
  human-readable names (e.g., `_SwapMMUMode`, `_NewPtr`).
- PC-relative target annotations (`; -> $addr`) appear for all PC-relative operands
  including branch instructions (Bcc, BRA, BSR, DBcc) as well as LEA, PEA, JSR,
  and JMP that use PC-relative addressing modes.
- PMMU instructions (PMOVE, PFLUSH, PFLUSHA, PLOAD, PTEST) are fully decoded with
  register names (TC, SRP, CRP, TT0, TT1, MMUSR) and function code operands.
- A summary line at the end shows the total number of instructions and bytes
  disassembled.
- The output format is identical to the emulator's built-in disassembler
  (`debugger_disasm()`), so disasm tool output can be compared directly with
  headless emulator single-step traces.

## 8. Pitfalls

- The disassembler processes bytes linearly — it cannot distinguish code from data.
  If you disassemble a region containing inline data (e.g., lookup tables or string
  literals embedded between subroutines), those bytes will be decoded as (nonsense)
  instructions. Use `-n` or `-l` to limit output to known code regions.
- The `-a` (address offset) flag only affects displayed addresses and branch target
  annotations. It does not change which bytes are read from the file. Use `-o` to
  control file position.
- DBcc displacement zero (`*+$0000`) means the branch target is the DBcc instruction
  itself — a common self-loop pattern (e.g., `DBF D0,*+$0000` for a busy-wait).

## 9. Cross-References

- **Headless emulator debugging**: See the `headless-debug` skill for interactive
  debugging (single-step, breakpoints, memory examine) using the headless daemon.
  The daemon's `machine.debug.disasm` uses the same disassembler engine as this tool.
- **Source code**: `src/core/cpu/cpu_disasm.c` is the disassembler core, included
  by both this tool and the emulator. `src/core/cpu/cpu_decode.h` is the shared
  instruction decoder template.
