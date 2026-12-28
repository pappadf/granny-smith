import { describe, it, expect, vi, beforeEach } from 'vitest';
import { bridge } from '../helpers/bridgeMock';

vi.mock('@/bus/emulator', async () => {
  const { emulatorModule, bridge: b } = await import('../helpers/bridgeMock');
  // Continue goes through the bridge too, so a test sees the run it starts
  return { ...(await emulatorModule()), resumeEmulator: () => b.gsEval('machine.scheduler.run') };
});

const {
  listBreakpoints,
  addBreakpoint,
  removeBreakpoint,
  removeBreakpointAt,
  writeRegister,
  stepInto,
  stepOver,
  isStepOverCall,
  loadDebugFrame,
  listWatchpoints,
} = await import('@/bus/debug');
const { dispatchCoreEvent } = await import('@/bus/emulator');
const { EVT_STATE } = await import('@/bus/mailbox');
const { debug } = await import('@/state/debug.svelte');

// Teach the double two sparse breakpoints, ids 2 and 5 (0, 1, 3, 4 removed).
function twoBreakpoints(): void {
  bridge.reply('machine.debug.breakpoints.meta.indices', (args: unknown[] | undefined) =>
    args?.[0] === 'entries' ? [2, 5] : { error: 'x' },
  );
  const entries: Record<
    number,
    { addr: number; enabled: boolean; condition: string; hit_count: number }
  > = {
    2: { addr: 0x400100, enabled: true, condition: '', hit_count: 0 },
    5: { addr: 0x400200, enabled: false, condition: 'd0 == 1', hit_count: 3 },
  };
  for (const [id, e] of Object.entries(entries)) {
    for (const [k, v] of Object.entries(e))
      bridge.reply(`machine.debug.breakpoints.entries[${id}].${k}`, v);
  }
}

describe('bus/debug against the real object-model paths', () => {
  beforeEach(() => bridge.reset());

  it('lists breakpoints by their live ids, never by count', async () => {
    twoBreakpoints();
    const list = await listBreakpoints();
    expect(list.map((b) => b.id)).toEqual([2, 5]);
    expect(list[1]).toMatchObject({
      addr: 0x400200,
      enabled: false,
      condition: 'd0 == 1',
      hits: 3,
    });
    // The path that never resolved is gone.
    expect(bridge.paths().some((p) => p.includes('.count'))).toBe(false);
  });

  it('removes by id through the entry, and reports a core error as failure', async () => {
    bridge.reply('machine.debug.breakpoints.entries[5].remove', null); // VK_NONE success
    expect(await removeBreakpoint(5)).toBe(true);
    expect(bridge.calls.at(-1)).toEqual({
      path: 'machine.debug.breakpoints.entries[5].remove',
      args: undefined,
    });
    // No route: the double answers { error } as the core does.
    expect(await removeBreakpoint(9)).toBe(false);
    // Nothing ever calls add to remove.
    expect(bridge.paths()).not.toContain('machine.debug.breakpoints.add');
  });

  it('lists each watchpoint with the mode the core holds (S1018-38)', async () => {
    bridge.reply('machine.debug.watchpoints.meta.indices', (args: unknown[] | undefined) =>
      args?.[0] === 'entries' ? [1, 2, 3] : { error: 'x' },
    );
    // `mode` is an enum attribute: the core answers it tagged.
    const modes = { 1: ['write', 1], 2: ['read', 2], 3: ['rw', 3] } as const;
    for (const [id, [label, index]] of Object.entries(modes)) {
      const base = `machine.debug.watchpoints.entries[${id}]`;
      bridge.reply(`${base}.addr`, 0x400);
      bridge.reply(`${base}.end_addr`, 0x401);
      bridge.reply(`${base}.mode`, { enum: label, index });
      bridge.reply(`${base}.enabled`, true);
      bridge.reply(`${base}.hit_count`, 0);
    }
    const list = await listWatchpoints();
    expect(list.map((w) => w.mode)).toEqual(['write', 'read', 'rw']);
  });

  it('removes by address by finding the id first', async () => {
    twoBreakpoints();
    bridge.reply('machine.debug.breakpoints.entries[5].remove', null);
    expect(await removeBreakpointAt(0x400200)).toBe(true);
    expect(bridge.paths()).toContain('machine.debug.breakpoints.entries[5].remove');
    expect(await removeBreakpointAt(0x999999)).toBe(false);
  });

  it('reports a failed add, with the reason', async () => {
    bridge.reply('machine.debug.breakpoints.add', {
      error: "invalid breakpoint condition '((( x': expected ')'",
    });
    expect(await addBreakpoint(0x400100, '((( x')).toBe(
      "invalid breakpoint condition '((( x': expected ')'",
    );
    bridge.reply('machine.debug.breakpoints.add', { kind: 'object' });
    expect(await addBreakpoint(0x400100, ' d0 == 1 ')).toBe(true);
    expect(bridge.calls.at(-1)).toEqual({
      path: 'machine.debug.breakpoints.add',
      args: [0x400100, 'd0 == 1'],
    });
  });

  it('writes a register through the typed setter', async () => {
    bridge.reply('machine.cpu.d0', null);
    expect(await writeRegister('d0', 0x1234)).toBe(true);
    expect(bridge.calls.at(-1)).toEqual({ path: 'machine.cpu.d0', args: [0x1234] });
  });

  it('refuses a register name that is not one identifier, without calling the core', async () => {
    expect(await writeRegister('d0 = 1', 5)).toBe(false);
    expect(await writeRegister('mmu.tc', 5)).toBe(false);
    expect(bridge.calls).toEqual([]);
  });

  it('reports a register the core refuses', async () => {
    expect(await writeRegister('r99', 1)).toBe(false);
  });

  it('steps, and makes the panes re-fetch', async () => {
    bridge.reply('machine.debug.step', null);
    const gen = debug.refreshGen;
    await stepInto(1);
    expect(bridge.calls).toEqual([{ path: 'machine.debug.step', args: [1] }]);
    expect(debug.refreshGen).toBe(gen + 1);
  });

  it('asks for the frame by named arguments', async () => {
    bridge.reply('machine.cpu.frame', { arch: 'm68k', pc: 0x400, regs: { pc: 0x400 }, rows: [] });
    await loadDebugFrame();
    await loadDebugFrame(0x1000, 8);
    expect(bridge.calls.map((c) => c.args)).toEqual([{ count: 32 }, { count: 8, addr: 0x1000 }]);
  });

  it('never fills a 68K register view on another architecture', async () => {
    bridge.reply('machine.cpu.frame', {
      arch: 'ppc',
      pc: 0xfff0345c,
      regs: { r1: 0x1234, pc: 0xfff0345c, lr: 0 },
      rows: [{ addr: 0xfff0345c, phys: 0xfff0345c, valid: true, mnem: 'b', ops: '' }],
      fpu: { fpr: [], fpscr: 0 },
    });
    const f = await loadDebugFrame();
    expect(f?.arch).toBe('ppc');
    expect(f?.regs).toBeNull(); // not d0..a7 of zeros
    expect(f?.rawRegs.r1).toBe(0x1234);
    expect(f?.pc).toBe(0xfff0345c);
    // The PPC FPU block maps onto the generic shape, not the 68K one.
    expect(f?.fpu).toEqual({ prefix: 'FPR', data: [], control: [{ name: 'fpscr', value: 0 }] });
  });

  // An auxiliary core answers the same frame: the AV DSP3210.
  it("reads an auxiliary core's frame from its own node", async () => {
    bridge.reply('machine.dsp.frame', {
      arch: 'dsp3210',
      pc: 0x50030000,
      regs: { r1: 7, pc: 0x50030000, emr: 0x8000 },
      rows: [{ addr: 0x50030000, phys: 0x50030000, valid: true, mnem: 'r1 = r2', ops: '' }],
      fpu: { a: [{ hex: '40000000_81', val: '1' }] },
    });
    const f = await loadDebugFrame(undefined, 8, 2, 'dsp');
    expect(bridge.calls).toEqual([{ path: 'machine.dsp.frame', args: { count: 8, before: 2 } }]);
    expect(f?.arch).toBe('dsp3210');
    expect(f?.regs).toBeNull();
    expect(f?.rawRegs.emr).toBe(0x8000);
    expect(f?.fpu).toEqual({ prefix: 'A', data: [{ hex: '40000000_81', val: '1' }], control: [] });
  });

  it('refuses a core name that is not one identifier, without calling the core', async () => {
    expect(await loadDebugFrame(undefined, 8, 0, 'cpu.mmu')).toBeNull();
    expect(bridge.calls).toEqual([]);
  });
});

// Step Over: a call runs to the next instruction through a
// temporary breakpoint that goes when the run ends; anything else steps.
describe('stepOver', () => {
  // A 68K frame at `pc` whose first row is `mnem`, the next instruction at `next`
  function frameAt(mnem: string, pc = 0x400ab6, next = 0x400abc, a7 = 0x1ff0) {
    bridge.reply('machine.cpu.frame', {
      arch: 'm68k',
      pc,
      regs: { pc, a7 },
      rows: [
        { addr: pc, phys: pc, valid: true, mnem, ops: '$401F62' },
        { addr: next, phys: next, valid: true, mnem: 'MOVE.L', ops: 'D0,D1' },
      ],
    });
  }
  // A breakpoint table the bus can add to and remove from
  function breakpointTable(initial: Array<{ addr: number; condition?: string }> = []) {
    const table = new Map<number, { addr: number; condition: string }>();
    let nextId = 1;
    for (const b of initial) table.set(nextId++, { addr: b.addr, condition: b.condition ?? '' });
    bridge.reply('machine.debug.breakpoints.meta.indices', () => [...table.keys()]);
    bridge.reply('machine.debug.breakpoints.add', (args: unknown) => {
      const [addr, condition] = args as [number, string?];
      const id = nextId++;
      table.set(id, { addr, condition: condition ?? '' });
      for (const k of ['addr', 'enabled', 'condition', 'hit_count'])
        bridge.reply(`machine.debug.breakpoints.entries[${id}].${k}`, () =>
          k === 'addr' ? addr : k === 'condition' ? (condition ?? '') : k === 'enabled' ? true : 0,
        );
      bridge.reply(`machine.debug.breakpoints.entries[${id}].remove`, () => {
        table.delete(id);
        return null;
      });
      return { object: 'breakpoint', path: `machine.debug.breakpoints.entries[${id}]` };
    });
    for (const [id, b] of table) {
      bridge.reply(`machine.debug.breakpoints.entries[${id}].addr`, b.addr);
      bridge.reply(`machine.debug.breakpoints.entries[${id}].condition`, b.condition);
      bridge.reply(`machine.debug.breakpoints.entries[${id}].enabled`, true);
    }
    bridge.reply('machine.scheduler.run', null);
    bridge.reply('machine.debug.step', null);
    return table;
  }
  const runEnds = () => {
    dispatchCoreEvent(EVT_STATE, JSON.stringify({ event: 'mode_started', mode: 'run' }));
    dispatchCoreEvent(EVT_STATE, JSON.stringify({ event: 'mode_ended', reason: 'breakpoint' }));
  };

  beforeEach(() => bridge.reset());

  it('knows a call from any other instruction', () => {
    for (const m of ['JSR', 'BSR', 'BSR.S', 'bsr.l', 'TRAP', '_GetResource', '_A9A0', 'LINEA'])
      expect(isStepOverCall(m)).toBe(true);
    for (const m of ['MOVE.L', 'BRA', 'JMP', 'RTS', 'DBF', 'BEQ.S'])
      expect(isStepOverCall(m)).toBe(false);
  });

  it('runs over a call to a temporary breakpoint on the next instruction, removed when the run ends', async () => {
    frameAt('JSR');
    const table = breakpointTable();
    await stepOver();
    const add = bridge.calls.find((c) => c.path === 'machine.debug.breakpoints.add');
    // Stopped only once the stack is back where it was: not in a recursive call
    expect(add?.args).toEqual([0x400abc, 'machine.cpu.a7 >= 0x1ff0']);
    expect(bridge.paths()).toContain('machine.scheduler.run');
    expect(bridge.paths()).not.toContain('machine.debug.step');
    expect(table.size).toBe(1);
    runEnds();
    await vi.waitFor(() => expect(table.size).toBe(0));
  });

  it('runs over an A-line trap the same way', async () => {
    frameAt('_GetResource', 0x401f62, 0x401f64);
    breakpointTable();
    await stepOver();
    expect(bridge.calls.find((c) => c.path === 'machine.debug.breakpoints.add')?.args?.[0]).toBe(
      0x401f64,
    );
  });

  it('keeps a breakpoint the user already has on the next instruction', async () => {
    frameAt('JSR');
    const table = breakpointTable([{ addr: 0x400abc }]);
    await stepOver();
    expect(bridge.paths()).not.toContain('machine.debug.breakpoints.add');
    expect(bridge.paths()).toContain('machine.scheduler.run');
    runEnds();
    await Promise.resolve();
    expect(table.size).toBe(1);
  });

  it('steps once on anything that is not a call', async () => {
    frameAt('MOVE.L');
    breakpointTable();
    await stepOver();
    expect(bridge.calls.find((c) => c.path === 'machine.debug.step')?.args).toEqual([1]);
    expect(bridge.paths()).not.toContain('machine.scheduler.run');
  });

  // The core keeps one breakpoint per address: a disabled or conditional one
  // on the next instruction would let the run go past it.
  it.each([
    { enabled: false, condition: '', during: 'machine.cpu.a7 >= 0x1ff0' },
    { enabled: false, condition: 'd0 == 1', during: 'machine.cpu.a7 >= 0x1ff0' },
    { enabled: true, condition: 'd0 == 1', during: '(d0 == 1) or (machine.cpu.a7 >= 0x1ff0)' },
  ])(
    "borrows the user's breakpoint there ($enabled, '$condition') and gives it back",
    async ({ enabled, condition, during }) => {
      frameAt('JSR');
      const table = breakpointTable([{ addr: 0x400abc }]);
      const bp: Record<string, unknown> = { enabled, condition };
      for (const k of ['enabled', 'condition'])
        bridge.reply(`machine.debug.breakpoints.entries[1].${k}`, (args: unknown) => {
          if (!Array.isArray(args)) return bp[k];
          bp[k] = args[0];
          return null;
        });
      await stepOver();
      expect(bp).toEqual({ enabled: true, condition: during });
      expect(bridge.paths()).toContain('machine.scheduler.run');
      runEnds();
      await vi.waitFor(() => expect(bp).toEqual({ enabled, condition }));
      expect(table.size).toBe(1);
    },
  );

  it('knows a PowerPC call: a branch that links, or sc', () => {
    for (const m of [
      'bl',
      'bla',
      'bctrl',
      'blrl',
      'bcl',
      'bnel+',
      'blel',
      'bltctrl-',
      'bdnzl',
      'sc',
    ])
      expect(isStepOverCall(m, 'ppc'), m).toBe(true);
    for (const m of ['b', 'ba', 'blr', 'bctr', 'ble', 'blt+', 'blelr', 'bdnz', 'bne-', 'stw'])
      expect(isStepOverCall(m, 'ppc'), m).toBe(false);
  });

  // A PowerPC frame whose first instruction is `mnem`
  function ppcFrame(mnem: string) {
    bridge.reply('machine.cpu.frame', {
      arch: 'ppc',
      pc: 0x100,
      regs: { pc: 0x100, r1: 0x7ff0 },
      rows: [
        { addr: 0x100, phys: 0x100, valid: true, mnem, ops: '$00000200' },
        { addr: 0x104, phys: 0x104, valid: true, mnem: 'nop', ops: '' },
      ],
    });
  }

  it('runs over a PowerPC call, by its stack pointer r1', async () => {
    ppcFrame('bl');
    const table = breakpointTable();
    await stepOver();
    const add = bridge.calls.find((c) => c.path === 'machine.debug.breakpoints.add');
    expect(add?.args).toEqual([0x104, 'machine.cpu.r1 >= 0x7ff0']);
    expect(bridge.paths()).toContain('machine.scheduler.run');
    runEnds();
    await vi.waitFor(() => expect(table.size).toBe(0));
  });

  it('steps once on a PowerPC branch that does not link', async () => {
    ppcFrame('b');
    breakpointTable();
    await stepOver();
    expect(bridge.paths()).toContain('machine.debug.step');
    expect(bridge.paths()).not.toContain('machine.debug.breakpoints.add');
  });
});
