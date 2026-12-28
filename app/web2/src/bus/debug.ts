// Typed bus surface for the Debug view. Everything the Debug view does
// goes through this module — DisassemblyPane, RegistersSection,
// MemorySection, BreakpointsSection, CallStackSection. Re-exports the
// scheduler/restart calls already in bus/emulator.ts so the Debug
// toolbar only needs to import here.
//
// This file owns the gsEval dispatch.

import {
  gsEval,
  gsOk,
  gsErrorText,
  isGsError,
  isGsObject,
  pauseEmulator,
  resumeEmulator,
  isModuleReady,
  onCoreEvent,
} from './emulator';
import { showNotification } from '@/state/toasts.svelte';
import { restartEmulator, shutdownEmulator } from './boot';
import { bumpBreakpoints, bumpDebugRefresh } from '@/state/debug.svelte';
import { isTaggedEnum } from '@/lib/taggedValue';

export interface Registers {
  d: number[]; // [D0..D7]
  a: number[]; // [A0..A7]
  pc: number;
  sr: number;
  usp: number;
  ssp: number;
}

// One row of the bundled debug frame — disassembly line plus
// per-instruction MMU translation (`phys` null when the walk failed).
export interface DebugFrameRow {
  addr: number;
  phys: number | null;
  valid: boolean;
  mnem: string;
  ops: string;
}

// One floating-point data register of a frame's `fpu` block. `hex` is the
// raw register as the core formats it (68K: 80-bit extended, exponent_
// mantissa; PPC: the 64-bit double; DSP3210: the 40-bit accumulator,
// mantissa_exponent). `val` is the human-readable decimal (or `Inf` /
// `-Inf` / `NaN`).
export interface FpuRegister {
  hex: string;
  val: string;
}

// The FPU register file in an architecture-neutral shape: the data
// registers (68K fp0-fp7, PPC fpr0-fpr31, the DSP3210's accumulators a0-a3)
// and the control registers by name (68K fpcr/fpsr/fpiar, PPC fpscr).
export interface FpuFrame {
  prefix: string; // display name of the data registers: 'FP', 'FPR' or 'A'
  data: FpuRegister[];
  control: Array<{ name: string; value: number }>;
}

// Bundled snapshot returned by `machine.<core>.frame` (debug.frame is the
// main CPU's): one bridge call rather than a per-register + per-row gsEval
// fan-out (~21 round-trips).
export interface DebugFrame {
  // The core's architecture tag: 'm68k', 'ppc' or 'dsp3210'.
  arch: string;
  pc: number;
  // Every register the core reported, by its own names.
  rawRegs: Record<string, number>;
  // The 68K register view — null on any other architecture, never a 68K
  // shape filled with zeros for registers the core does not have.
  regs: Registers | null;
  rows: DebugFrameRow[];
  // The floating-point block, when the core has one (68882/68040, PPC, DSP).
  fpu?: FpuFrame;
}

export interface Breakpoint {
  id: number;
  addr: number;
  enabled: boolean;
  condition?: string;
  hits: number;
}

// A watchpoint: a memory logpoint that stops the machine (debug.watchpoints).
export interface Watchpoint {
  id: number;
  addr: number;
  end: number;
  mode: 'read' | 'write' | 'rw';
  enabled: boolean;
  hits: number;
}

function coerceNum(v: unknown): number {
  if (typeof v === 'number') return v >>> 0;
  if (typeof v === 'string') {
    const t = v.trim().replace(/^\$/, '').replace(/^0x/i, '');
    const n = parseInt(t, 16);
    if (Number.isFinite(n)) return n >>> 0;
  }
  return 0;
}

// A core's object-model node name — `cpu`, or an auxiliary core's
// (capabilities.aux_cpus) — is one identifier: it becomes a path segment.
const CORE_NAME = /^[a-z][a-z0-9_]*$/;

// Fetch a core's frame, `machine.<core>.frame`, in a single bridge
// round-trip: the main CPU by default, or an auxiliary core (the AV DSP) —
// every CPU-like object answers the same contract. Default is 32 rows
// starting at PC. When `addr` is omitted the C side uses PC.
// Returns null on parse failure or when the module isn't ready.
// `before` (with no addr): how many rows to show ahead of the PC; the core
// re-synchronises the window so a row always lands exactly on the PC.
export async function loadDebugFrame(
  addr?: number,
  count = 32,
  before = 0,
  core = 'cpu',
): Promise<DebugFrame | null> {
  if (!CORE_NAME.test(core)) return null;
  if (!isModuleReady()) return null;
  // Named arguments: a lone positional argument is `addr` to the core, so
  // `[0, n]` would disassemble from address 0.
  const args: Record<string, number> = { count };
  if (addr !== undefined) args.addr = addr >>> 0;
  else if (before > 0) args.before = before;
  // The frame is a native nested object (VK_MAP through the gsEval bridge) —
  // no inner JSON.parse.
  const parsed = await gsEval(`machine.${core}.frame`, args);
  if (!isGsObject(parsed)) return null;
  const obj = parsed as {
    arch?: unknown;
    pc?: unknown;
    regs?: Record<string, unknown>;
    rows?: unknown[];
  };
  if (!obj.regs || !Array.isArray(obj.rows)) return null;
  const arch = typeof obj.arch === 'string' ? obj.arch : 'm68k';
  const rawRegs: Record<string, number> = {};
  for (const [k, v] of Object.entries(obj.regs)) rawRegs[k] = coerceNum(v);
  const regs: Registers | null =
    arch === 'm68k'
      ? {
          d: Array.from({ length: 8 }, (_, i) => rawRegs[`d${i}`] ?? 0),
          a: Array.from({ length: 8 }, (_, i) => rawRegs[`a${i}`] ?? 0),
          pc: rawRegs.pc ?? 0,
          sr: rawRegs.sr ?? 0,
          usp: rawRegs.usp ?? 0,
          ssp: rawRegs.ssp ?? 0,
        }
      : null;
  const rows: DebugFrameRow[] = obj.rows
    .map((row) => {
      if (!row || typeof row !== 'object') return null;
      const o = row as {
        addr: unknown;
        phys: unknown;
        valid: unknown;
        mnem: unknown;
        ops: unknown;
      };
      return {
        addr: coerceNum(o.addr),
        phys: o.phys === null || o.phys === undefined ? null : coerceNum(o.phys),
        valid: o.valid === true,
        mnem: String(o.mnem ?? ''),
        ops: String(o.ops ?? ''),
      };
    })
    .filter((x): x is DebugFrameRow => x !== null);

  // The core's floating-point block, only when it has one (absent on a
  // Plus): 68K {fp, fpcr, fpsr, fpiar}, PPC {fpr, fpscr}, DSP3210 {a}.  The
  // one list is the data registers, named after its key; every number is a
  // control register.  Mapped onto one shape so the pane needs no per-arch
  // code.
  let fpu: FpuFrame | undefined;
  const fpuObj = (parsed as { fpu?: unknown }).fpu;
  if (fpuObj && typeof fpuObj === 'object') {
    const raw = fpuObj as Record<string, unknown>;
    const listKey = Object.keys(raw).find((k) => Array.isArray(raw[k])) ?? '';
    const list = listKey ? (raw[listKey] as unknown[]) : [];
    const data: FpuRegister[] = list.map((entry) => {
      if (!entry || typeof entry !== 'object') return { hex: '', val: '' };
      const e = entry as { hex?: unknown; val?: unknown };
      return { hex: String(e.hex ?? ''), val: String(e.val ?? '') };
    });
    const control = Object.entries(raw)
      .filter(([k, v]) => k !== listKey && typeof v === 'number')
      .map(([name, v]) => ({ name, value: coerceNum(v) }));
    fpu = { prefix: listKey.toUpperCase(), data, control };
  }

  return { arch, pc: coerceNum(obj.pc ?? rawRegs.pc), rawRegs, regs, rows, fpu };
}

// A register name is one identifier: it becomes a path segment, so anything
// else (a space, '=', '.') would address something other than a register.
const REGISTER_NAME = /^[a-z][a-z0-9_]*$/;

export async function writeRegister(name: string, value: number): Promise<boolean> {
  if (!isModuleReady() || !REGISTER_NAME.test(name)) return false;
  // The typed setter: an attribute path plus exactly one argument.  A
  // "path = value" string is shell syntax, not a gsEval path — the core
  // rejects it, so a register edit would fail silently.
  const r = await gsEval(`machine.cpu.${name}`, [value >>> 0]);
  return gsOk(r);
}

// A 32-bit read of a LOGICAL address, whatever the architecture: on 68K
// machine.memory.peek goes through the MMU; on PPC it is physical, so read
// through the core's own translation (machine.cpu.mmu.peek) instead.
export async function peekLogicalL(addr: number, arch: string): Promise<number | null> {
  if (arch !== 'ppc') return peekL(addr);
  if (!isModuleReady()) return null;
  const r = await gsEval('machine.cpu.mmu.peek', [addr >>> 0, 4]);
  if (r === null || r === undefined || isGsError(r)) return null;
  return coerceNum(r);
}

export async function peekL(addr: number): Promise<number | null> {
  if (!isModuleReady()) return null;
  const r = await gsEval('machine.memory.peek.l', [addr >>> 0]);
  if (r === null || r === undefined || isGsError(r)) return null;
  return coerceNum(r);
}

// `count` bytes at `addr`, in one bridge round-trip.  `space` is passed
// explicitly: "logical" reads through the CPU's own translation on every
// architecture (68K MMU, Lisa segment MMU, PowerPC), "physical" reads the
// physical address.  The C side serialises VK_BYTES as "0x<hex>".
// On the Lisa, `context` (0-3) reads a logical address through that MMU
// context's segments; "physical" there is main memory by physical address.
export async function peekBytes(
  addr: number,
  count: number,
  space: 'logical' | 'physical' = 'logical',
  context?: number,
): Promise<Uint8Array | null> {
  if (!isModuleReady()) return null;
  const args: unknown[] = [addr >>> 0, count, space];
  if (context !== undefined && space === 'logical') args.push(context);
  const r = await gsEval('machine.memory.peek.bytes', args);
  if (typeof r !== 'string') return null;
  const hex = r.startsWith('0x') ? r.slice(2) : r;
  const bytes = hex.length / 2;
  const out = new Uint8Array(bytes);
  for (let i = 0; i < bytes; i++) {
    out[i] = parseInt(hex.slice(i * 2, i * 2 + 2), 16) & 0xff;
  }
  return out;
}

// The main CPU's program counter, or null when it cannot be read.  Read
// while the machine runs too (the Debug view's live PC).
export async function readPc(): Promise<number | null> {
  if (!isModuleReady()) return null;
  const r = await gsEval('machine.cpu.pc');
  return typeof r === 'number' || typeof r === 'string' ? coerceNum(r) : null;
}

export async function listBreakpoints(): Promise<Breakpoint[]> {
  if (!isModuleReady()) return [];
  // Enumerate by id, not by count: ids are stable and never reused, so after
  // one removal `count` no longer indexes the live entries.  meta.indices
  // returns exactly the live ids.  (`machine.debug.breakpoints.entries.count` never
  // resolved at all: the synthetic count hangs off the collection's owner.)
  const ids = await gsEval('machine.debug.breakpoints.meta.indices', ['entries']);
  if (!Array.isArray(ids)) return [];
  const out: Breakpoint[] = [];
  for (const raw of ids) {
    const id = coerceNum(raw);
    const base = `machine.debug.breakpoints.entries[${id}]`;
    const addr = await gsEval(`${base}.addr`);
    if (isGsError(addr)) continue; // removed between the listing and this read
    const enabled = await gsEval(`${base}.enabled`);
    const cond = await gsEval(`${base}.condition`);
    const hits = await gsEval(`${base}.hit_count`);
    out.push({
      id,
      addr: coerceNum(addr),
      enabled: enabled === true,
      condition: typeof cond === 'string' && cond.length ? cond : undefined,
      hits: coerceNum(hits),
    });
  }
  return out;
}

// Add a breakpoint.  The core returns the existing entry for an address that
// already has one, so a repeated add never stacks a duplicate (a condition
// given replaces the old one).  True, or why it was not added: the core
// refuses a condition that does not parse ("invalid breakpoint condition
// '((( x': expected ')'").
export async function addBreakpoint(addr: number, condition?: string): Promise<true | string> {
  if (!isModuleReady()) return 'the emulator is not ready';
  const args: unknown[] = [addr >>> 0];
  if (condition && condition.trim().length) args.push(condition.trim());
  const r = await gsEval('machine.debug.breakpoints.add', args);
  return gsOk(r) ? true : gsErrorText(r);
}

// Remove the breakpoint with stable id `id`.
export async function removeBreakpoint(id: number): Promise<boolean> {
  if (!isModuleReady()) return false;
  const r = await gsEval(`machine.debug.breakpoints.entries[${id}].remove`);
  return gsOk(r);
}

// Remove the breakpoint at `addr`, for callers that know an address but not
// an id (the Disassembly pane's context menu).  False when there is none.
export async function removeBreakpointAt(addr: number): Promise<boolean> {
  const hit = (await listBreakpoints()).find((b) => b.addr === addr >>> 0);
  return hit ? removeBreakpoint(hit.id) : false;
}

// The watchpoints, enumerated by stable id like the breakpoints.
export async function listWatchpoints(): Promise<Watchpoint[]> {
  if (!isModuleReady()) return [];
  const ids = await gsEval('machine.debug.watchpoints.meta.indices', ['entries']);
  if (!Array.isArray(ids)) return [];
  const out: Watchpoint[] = [];
  for (const raw of ids) {
    const id = coerceNum(raw);
    const base = `machine.debug.watchpoints.entries[${id}]`;
    const addr = await gsEval(`${base}.addr`);
    if (isGsError(addr)) continue; // removed between the listing and this read
    const end = await gsEval(`${base}.end_addr`);
    // An enum attribute: {enum, index}, its label in `enum`.
    const modeVal = await gsEval(`${base}.mode`);
    const mode = isTaggedEnum(modeVal) ? modeVal.enum : modeVal;
    const enabled = await gsEval(`${base}.enabled`);
    const hits = await gsEval(`${base}.hit_count`);
    out.push({
      id,
      addr: coerceNum(addr),
      end: coerceNum(end),
      mode: mode === 'read' || mode === 'rw' ? mode : 'write',
      enabled: enabled === true,
      hits: coerceNum(hits),
    });
  }
  return out;
}

// Add a watchpoint on `addr`; `width` widens it to the b/w/l access
// overlapping the address.
export async function addWatchpoint(
  addr: number,
  mode: 'read' | 'write' | 'rw' = 'write',
  width: 'b' | 'w' | 'l' | '' = '',
): Promise<boolean> {
  if (!isModuleReady()) return false;
  const r = await gsEval('machine.debug.watchpoints.add', [addr >>> 0, mode, width]);
  return gsOk(r);
}

// Remove the watchpoint with stable id `id`.
export async function removeWatchpoint(id: number): Promise<boolean> {
  if (!isModuleReady()) return false;
  const r = await gsEval(`machine.debug.watchpoints.entries[${id}].remove`);
  return gsOk(r);
}

export async function continueExec(): Promise<void> {
  if (!isModuleReady()) return;
  await resumeEmulator();
}

export async function pauseExec(): Promise<void> {
  if (!isModuleReady()) return;
  await pauseEmulator();
}

export async function stepInto(n = 1): Promise<void> {
  if (!isModuleReady()) return;
  // debug.step runs N instructions through the frame loop (VBL and timers
  // keep running) and stops before it returns.
  if (!gsOk(await gsEval('machine.debug.step', [n]))) return;
  // The step opens and closes a run mode, so mode_started / mode_ended also
  // re-fetch the frame; bumping refreshGen covers a step whose events have
  // not arrived yet.  The register diff tolerates the repeated frame.
  bumpDebugRefresh();
}

// An instruction Step Over runs over rather than into.  68K: a subroutine
// call (JSR, BSR), an A-line trap (a Toolbox or OS call: "_GetResource", or
// LINEA where the traps are not Macintosh ones) or a TRAP #n.  PowerPC: a
// branch that sets the link register (bl, bctrl, blrl, bnel+, ...; not ble
// or blr) or a system call.
const STEP_OVER_CALL: Record<string, RegExp> = {
  m68k: /^(jsr|bsr(\.[bswl])?|trap|linea|_)/i,
  ppc: /^(sc|b(lt|gt|eq|so|ge|le|ne|ns|dnz|dz|c)?(lr|ctr)?la?[+-]?)$/i,
};
export function isStepOverCall(mnem: string, arch = 'm68k'): boolean {
  return STEP_OVER_CALL[arch]?.test(mnem.trim()) ?? false;
}

// The register each architecture keeps its stack pointer in.
const STACK_REG: Record<string, string> = { m68k: 'a7', ppc: 'r1' };

// The condition of Step Over's temporary breakpoint: the call has returned
// when the stack is back at (or, with its arguments popped, above) where
// it was -- not on a recursive call reaching the same address deeper down.
export function stepOverCondition(sp: number, arch = 'm68k'): string {
  return `machine.cpu.${STACK_REG[arch]} >= 0x${(sp >>> 0).toString(16)}`;
}

// Calls `undo` when the run that is about to start ends, however it ends
// (Step Over's breakpoint, another one, Pause).
function whenRunEnds(undo: () => Promise<unknown>): void {
  let started = false;
  const off = onCoreEvent((ev) => {
    if (ev.kind !== 'state') return;
    if (ev.event === 'mode_started') started = true;
    else if (ev.event === 'mode_ended' && started) {
      off();
      // The Breakpoints list and the Disassembly markers follow
      void undo().then(() => bumpBreakpoints());
    }
  });
}

// Makes the next run stop at `addr` once `returned` holds, and puts the
// breakpoints back when that run ends.  True, or why it could not.
async function armReturnStop(addr: number, returned: string): Promise<true | string> {
  const present = (await listBreakpoints()).find((b) => b.addr === addr);
  if (!present) {
    const added = await addBreakpoint(addr, returned);
    if (added !== true) return added;
    const temp = (await listBreakpoints()).find((b) => b.addr === addr);
    if (temp) whenRunEnds(() => removeBreakpoint(temp.id));
    return true;
  }
  // One that always stops does the job by itself, and stays.
  if (present.enabled && !present.condition) return true;
  // The core keeps one breakpoint per address, so a disabled or conditional
  // one there stops for this run too, then gets its own settings back.
  const base = `machine.debug.breakpoints.entries[${present.id}]`;
  const condition = present.enabled ? `(${present.condition}) or (${returned})` : returned;
  const set = await gsEval(`${base}.condition`, [condition]);
  if (!gsOk(set)) return gsErrorText(set);
  await gsEval(`${base}.enabled`, [true]);
  whenRunEnds(async () => {
    await gsEval(`${base}.condition`, [present.condition ?? '']);
    await gsEval(`${base}.enabled`, [present.enabled]);
  });
  return true;
}

// Step Over: on a call, run until the instruction after it, through a
// temporary breakpoint there that goes when the run stops; anything else is
// one Step Into.  The run stops earlier at any other breakpoint the call
// reaches.
export async function stepOver(): Promise<void> {
  if (!isModuleReady()) return;
  const frame = await loadDebugFrame(undefined, 2);
  const [here, next] = frame?.rows ?? [];
  const sp = frame?.rawRegs[STACK_REG[frame.arch]];
  if (
    !frame ||
    sp === undefined ||
    !here ||
    !next ||
    here.addr !== frame.pc ||
    !isStepOverCall(here.mnem, frame.arch)
  ) {
    await stepInto(1);
    return;
  }
  const armed = await armReturnStop(next.addr, stepOverCondition(sp, frame.arch));
  if (armed !== true) {
    showNotification(`Step Over failed: ${armed}`, 'error');
    return;
  }
  bumpBreakpoints();
  await continueExec();
}

export async function stopMachine(): Promise<void> {
  await shutdownEmulator();
}

// Restart the current machine: machine.restart power-cycles it in the core
// without tearing it down, so the mounted media and the PRAM/NVRAM stay
// where they were — no cached-config replay or manual re-insertion needed.
export async function restart(): Promise<void> {
  if (!isModuleReady()) return;
  await restartEmulator();
  bumpDebugRefresh();
}

// An auxiliary core's run state (`machine.<name>.state`), or null.
export async function auxCoreState(name: string): Promise<string | null> {
  const s = await gsEval(`machine.${name}.state`);
  return typeof s === 'string' ? s : null;
}
