import { describe, it, expect, vi, beforeEach } from 'vitest';
import { readFileSync, readdirSync, statSync } from 'node:fs';
import { join } from 'node:path';
import { bridge, findReply } from '../helpers/bridgeMock';

vi.mock('@/bus/emulator', async () => (await import('../helpers/bridgeMock')).emulatorModule());

const {
  initEmulator,
  restartEmulator,
  shutdownEmulator,
  reconcileUiWithMachine,
  followMachineChanges,
} = await import('@/bus/boot');
const { dispatchCoreEvent } = await import('@/bus/emulator');
const { EVT_STATE } = await import('@/bus/mailbox');
const { toasts, _resetForTests: resetToasts } = await import('@/state/toasts.svelte');
const { maybeOfferBackgroundCheckpoint, resolveResume } = await import('@/bus/checkpoint');
const { clearProfileCache } = await import('@/bus/profile');
const { machine, markSchedulerChosen, _resetSchedulerChoiceForTests } =
  await import('@/state/machine.svelte');
const { debug } = await import('@/state/debug.svelte');
const { images } = await import('@/state/images.svelte');
const { printer } = await import('@/state/printer.svelte');

// The reconcile's first step reads the machine's id: its request marks that
// the reconcile ran.
const RECONCILE_MARK = 'machine.id';

// A running SE/30, as the core would answer after a boot or a restore.
// `realtime` is its profile's realtime_default (the Lisa family's).
function se30(mode = 'paced', realtime = false): void {
  bridge.reply('machine.boot', true);
  bridge.reply('machine.restart', null);
  bridge.reply('machine.id', 'se30');
  bridge.reply('machine.name', 'Macintosh SE/30');
  bridge.reply('machine.ram', 8192);
  bridge.reply(
    'find',
    findReply({ floppy_drive: ['machine.floppy.drive[0]', 'machine.floppy.drive[1]'] }),
  );
  bridge.reply('catalog.profile', {
    id: 'se30',
    capabilities: { mmu: { kind: '68030_pmmu' }, realtime_default: realtime },
  });
  bridge.reply('pacing.mode', null);
  // An enum reads as {enum, index} over the bridge.
  const index = ['paced', 'accelerated', 'turbo'].indexOf(mode);
  bridge.reply('machine.scheduler.mode', (args: unknown) => (args ? null : { enum: mode, index }));
  bridge.reply('machine.scheduler.run', null);
}

const BOOT = {
  model: 'se30',
  rom: '/opfs/images/rom/se30.rom',
};

describe('one post-boot reconciliation, every path', () => {
  beforeEach(() => {
    bridge.reset();
    clearProfileCache();
    machine.model = null;
    machine.ram = null;
    machine.scheduler = 'live';
    machine.mmuKind = 'none';
    // The tests below choose a pacing; the rest run as the user who has not.
    markSchedulerChosen();
  });

  it('a dialog boot reconciles, then runs', async () => {
    se30();
    await initEmulator(BOOT);
    const paths = bridge.paths();
    expect(paths).toContain(RECONCILE_MARK);
    expect(paths.indexOf(RECONCILE_MARK)).toBeLessThan(paths.lastIndexOf('machine.scheduler.run'));
    expect(machine.model).toBe('Macintosh SE/30');
    expect(machine.ram).toBe('8 MB');
    expect(machine.mmuKind).toBe('68030_pmmu');
    // A boot keeps the toolbar's pacing: pacing is the page's, not the
    // machine's, so nothing reads it back from the core.
    se30('turbo');
    await initEmulator(BOOT);
    expect(machine.scheduler).toBe('live');
  });

  // A rejected boot document leaves the previous machine in place, so
  // nothing may be attached to it, reconciled from it, or run.
  it('a rejected boot attaches, reconciles and runs nothing', async () => {
    bridge.reply('machine.boot', { error: 'machine.boot: unknown model' });
    await initEmulator({
      ...BOOT,
      media: [{ bay: 'machine.scsi.bus.device[0]', type: 'hd', path: '/opfs/images/hd/a.img' }],
    });
    // Only the model's name is read, for the notice.
    expect(bridge.paths().filter((p) => p !== 'catalog.profile')).toEqual(['machine.boot']);
  });

  // The configuration names the startup device and the core seeds it at
  // construction: the page sends the document and attaches each image to
  // its device -- it writes no PRAM or NVRAM of its own.
  it('a boot sends the document and attaches each image by position, writing no PRAM', async () => {
    se30();
    bridge.reply(
      'find',
      findReply({
        floppy_drive: ['machine.floppy.drive[0]', 'machine.floppy.drive[1]'],
        scsi_device: ['machine.scsi.bus.device[4]'],
      }),
    );
    bridge.reply('catalog.profile', {
      id: 'se30',
      capabilities: { mmu: { kind: '68030_pmmu' }, realtime_default: false },
      storage: [{ id: 'scsi', label: 'SCSI', kind: 'scsi', units: [{ unit: 4, label: 'ID 4' }] }],
    });
    bridge.reply('machine.scsi.bus.device[4].type', 'hd');
    bridge.reply('machine.scsi.bus.device[4].unit', 4);
    bridge.reply('machine.scsi.bus.device[4].position', 'SCSI \u00b7 ID 4');
    bridge.reply('machine.scsi.bus.device[4].present', false);
    bridge.reply('machine.scsi.bus.device[4].insert', true);
    const config = {
      model: 'se30',
      options: {},
      floppies: {},
      storage: [{ bay: 'machine.scsi.bus.device[4]', type: 'hd' }],
      startup: { bay: 'machine.scsi.bus.device[4]' },
      cards: [],
      displays: {},
    };
    await initEmulator({
      ...BOOT,
      config,
      media: [{ bay: 'machine.scsi.bus.device[4]', type: 'hd', path: '/opfs/images/hd/a.img' }],
    });
    const boot = bridge.calls.find((c) => c.path === 'machine.boot');
    expect(JSON.parse((boot?.args as unknown as { config: string }).config)).toEqual(config);
    const attach = bridge.calls.find((c) => c.path === 'machine.scsi.bus.device[4].insert');
    expect(attach?.args).toEqual(['/opfs/images/hd/a.img']);
    const paths = bridge.paths();
    expect(paths.some((p) => p.includes('pram') || p.includes('nvram'))).toBe(false);
  });

  it("a boot without a document is the model's default configuration", async () => {
    se30();
    await initEmulator(BOOT);
    const boot = bridge.calls.find((c) => c.path === 'machine.boot');
    expect(boot?.args).toEqual({ model: 'se30', rom: '/opfs/images/rom/se30.rom' });
  });

  // machine.restart power-cycles the SAME machine: its PRAM still names the
  // startup disk and nothing about the machine changed, so the page writes
  // nothing and reconciles nothing -- it only runs it.
  it('a restart re-asserts nothing, then runs', async () => {
    se30();
    images.mounted['/opfs/images/hd/a.img'] = {
      kind: 'hd',
      bay: 'machine.scsi.bus.device[2]',
      drive: 2,
    };
    await restartEmulator();
    expect(bridge.paths()).toEqual(['machine.restart', 'machine.scheduler.run']);
    delete images.mounted['/opfs/images/hd/a.img'];
  });

  // The previous machine's media went with it: no badge may offer to eject
  // from a drive the new (or restored) machine does not have.
  it("a boot or a restore forgets the previous machine's mounts", async () => {
    se30();
    bridge.reply(
      'find',
      findReply({
        floppy_drive: ['machine.floppy.drive[0]', 'machine.floppy.drive[1]'],
        scsi_device: ['machine.scsi.bus.device[4]'],
      }),
    );
    bridge.reply('catalog.profile', {
      id: 'se30',
      capabilities: { mmu: { kind: '68030_pmmu' }, realtime_default: false },
      storage: [{ id: 'scsi', label: 'SCSI', kind: 'scsi', units: [{ unit: 4, label: 'ID 4' }] }],
    });
    bridge.reply('machine.scsi.bus.device[4].type', 'hd');
    bridge.reply('machine.scsi.bus.device[4].unit', 4);
    bridge.reply('machine.scsi.bus.device[4].position', 'SCSI \u00b7 ID 4');
    bridge.reply('machine.scsi.bus.device[4].present', false);
    bridge.reply('machine.scsi.bus.device[4].insert', true);
    images.mounted['/opfs/images/fd/old.img'] = {
      kind: 'fd',
      bay: 'machine.floppy.drive[1]',
      drive: 1,
    };
    await initEmulator({
      ...BOOT,
      media: [{ bay: 'machine.scsi.bus.device[4]', type: 'hd', path: '/opfs/images/hd/a.img' }],
    });
    expect(Object.keys(images.mounted)).toEqual(['/opfs/images/hd/a.img']);
    await reconcileUiWithMachine('restore');
    expect(images.mounted).toEqual({});
  });

  // A restore brings the checkpoint's media without the page attaching them:
  // the mounts are read back from the machine's drives, with the same badge
  // and eject target an attach would have recorded.
  it("a restore marks the checkpoint's media mounted, where the machine holds them", async () => {
    se30();
    images.mounted['/opfs/images/fd/old.img'] = {
      kind: 'fd',
      bay: 'machine.floppy.drive[1]',
      drive: 1,
    };
    bridge.reply('machine.floppy.drive[0].present', true);
    bridge.reply('machine.floppy.drive[1].present', false);
    bridge.reply('machine.floppy.drive[0].image.source', '/opfs/images/fd/sys.img');
    const bays: Array<[string, string, string, number, boolean, string]> = [
      ['scsi_device', 'machine.scsi.bus.device[0]', 'hd', 0, true, '/opfs/images/hd/a.img'],
      ['scsi_device', 'machine.scsi.bus.device[3]', 'cd', 3, true, '/opfs/images/cd/c.iso'],
      ['scsi_device', 'machine.scsi.bus.device[4]', 'cd', 4, false, ''],
      [
        'ata_device',
        'machine.board.grackle.heathrow.ata.channel[1].device[0]',
        'hd',
        0,
        true,
        '/opfs/images/hd/b.img',
      ],
    ];
    const byRole: Record<string, string[]> = {
      floppy_drive: ['machine.floppy.drive[0]', 'machine.floppy.drive[1]'],
    };
    for (const [role, bay, type, unit, present, source] of bays) {
      (byRole[role] ??= []).push(bay);
      bridge.reply(`${bay}.type`, type);
      bridge.reply(`${bay}.unit`, unit);
      bridge.reply(`${bay}.position`, '');
      bridge.reply(`${bay}.present`, present);
      bridge.reply(`${bay}.image.source`, source || { error: 'no image' });
    }
    bridge.reply('find', findReply(byRole));
    await reconcileUiWithMachine('restore');
    expect(images.mounted).toEqual({
      '/opfs/images/fd/sys.img': { kind: 'fd', bay: 'machine.floppy.drive[0]', drive: 0 },
      '/opfs/images/hd/a.img': { kind: 'hd', bay: 'machine.scsi.bus.device[0]', drive: 0 },
      '/opfs/images/cd/c.iso': { kind: 'cd', bay: 'machine.scsi.bus.device[3]', drive: 3 },
      '/opfs/images/hd/b.img': {
        kind: 'hd',
        bay: 'machine.board.grackle.heathrow.ata.channel[1].device[0]',
        drive: 0,
      },
    });
    expect(images.fdDriveCount).toBe(2);
    // A machine that cannot say what it holds shows nothing mounted.
    bridge.reply('find', findReply({ floppy_drive: ['machine.floppy.drive[0]'] }));
    bridge.reply('machine.floppy.drive[0].image.source', { error: 'no disk' });
    await reconcileUiWithMachine('restore');
    expect(images.mounted).toEqual({});
  });

  it("a chosen pacing is the page's: neither a boot nor a restore reads or re-asserts it", async () => {
    se30('turbo');
    await reconcileUiWithMachine('restore');
    await reconcileUiWithMachine('boot');
    expect(machine.scheduler).toBe('live');
    expect(bridge.paths()).not.toContain('machine.scheduler.mode');
    expect(bridge.paths()).not.toContain('pacing.mode');
    expect(images.fdDriveCount).toBe(-1);
  });

  // Until the user picks a pacing (the toolbar, ?speed=), each machine that
  // appears gets its model's default: Faster, or Real where the profile asks
  // for it (the Lisa family).
  it("with no pacing chosen, a machine starts at its model's default", async () => {
    _resetSchedulerChoiceForTests();
    se30();
    await reconcileUiWithMachine('boot');
    expect(machine.scheduler).toBe('accel');
    expect(bridge.calls.find((c) => c.path === 'pacing.mode')?.args).toEqual(['accelerated']);

    bridge.reset();
    clearProfileCache();
    se30('paced', true);
    await reconcileUiWithMachine('restore');
    expect(machine.scheduler).toBe('live');
    expect(bridge.calls.find((c) => c.path === 'pacing.mode')?.args).toEqual(['paced']);
  });

  // A new machine's status bar does not offer the previous machine's
  // printed document.
  it("a new machine drops the previous machine's printed document", async () => {
    se30();
    printer.document = {
      printer: 'LaserWriter',
      name: '00004-Macintosh_HD.pdf',
      title: 'Macintosh HD',
      pages: 1,
      url: 'blob:old',
    };
    await reconcileUiWithMachine('boot');
    expect(printer.document).toBeNull();
  });

  it('a restore of the same model keeps the Debug layout; another model resets it', async () => {
    se30();
    await reconcileUiWithMachine('boot');
    debug.sections.registers = true;
    await reconcileUiWithMachine('restore');
    expect(debug.sections.registers).toBe(true);
    bridge.reply('machine.id', 'plus');
    await reconcileUiWithMachine('restore');
    expect(debug.sections.registers).toBe(false);
  });

  it('a Resume after a reload keeps the layout saved with its model (S1018-83)', async () => {
    se30();
    // As loaded from localStorage on a fresh page: the layout and its model.
    debug.sections.registers = true;
    debug.sectionsModel = 'se30';
    await reconcileUiWithMachine('restore');
    expect(debug.sections.registers).toBe(true);
  });

  it('a restore sets the run state from the core, from Welcome too (#239)', async () => {
    se30();
    machine.status = 'no-machine';
    bridge.reply('machine.scheduler.running', true);
    bridge.reply('checkpoint.was_running', true);
    await reconcileUiWithMachine('restore');
    // The checkpoint was saved running: the page runs the restored machine
    expect(bridge.paths()).toContain('machine.scheduler.run');
    expect(machine.status).toBe('running');
    bridge.reply('machine.scheduler.running', false);
    await reconcileUiWithMachine('restore');
    expect(machine.status).toBe('paused');
  });

  it('a checkpoint saved paused restores paused: the page does not run it', async () => {
    se30();
    bridge.reply('checkpoint.was_running', false);
    bridge.reply('machine.scheduler.running', false);
    await reconcileUiWithMachine('restore');
    expect(bridge.paths()).not.toContain('machine.scheduler.run');
    expect(machine.status).toBe('paused');
  });

  it('after a running restore, the stop that follows shows as paused (#267)', async () => {
    const { dispatchCoreEvent } = await import('@/bus/emulator');
    const { EVT_STATE } = await import('@/bus/mailbox');
    se30();
    // A paused machine first, so the bridge's mirror says "not running".
    dispatchCoreEvent(EVT_STATE, '{"event":"mode_ended","mode":1}');
    machine.status = 'no-machine';
    bridge.reply('machine.scheduler.running', true);
    await reconcileUiWithMachine('restore');
    expect(machine.status).toBe('running');
    dispatchCoreEvent(EVT_STATE, '{"event":"mode_ended","mode":1}');
    expect(machine.status).toBe('paused');
  });

  // Shut down tears the machine down in the core and discards its autosave:
  // the page then shows no machine, as at a first
  // load.  The log settings are reset on the core's machine_shut_down event
  // (below), not here.
  it('a shut down leaves no machine and discards its checkpoint', async () => {
    se30();
    await initEmulator(BOOT);
    machine.status = 'running';
    images.mounted['/opfs/images/fd/a.img'] = {
      kind: 'fd',
      bay: 'machine.floppy.drive[0]',
      drive: 0,
    };
    printer.document = {
      printer: 'LaserWriter',
      name: '00004-Macintosh_HD.pdf',
      title: 'Macintosh HD',
      pages: 1,
      url: 'blob:old',
    };
    bridge.reset();
    bridge.reply('machine.shutdown', true);
    bridge.reply('checkpoint.clear', true);
    resetToasts();
    await shutdownEmulator();
    expect(bridge.paths().slice(0, 2)).toEqual(['machine.shutdown', 'checkpoint.clear']);
    expect(bridge.paths()).not.toContain('log.reset');
    expect(machine.status).toBe('no-machine');
    expect(machine.model).toBeNull();
    expect(machine.ram).toBeNull();
    expect(machine.mmuKind).toBe('none');
    expect(machine.drives).toEqual({ hd: false, fd: false, cd: false });
    expect(images.mounted).toEqual({});
    // The last printed document went with the machine
    expect(printer.document).toBeNull();
    expect(toasts.active.map((t) => t.msg)).toContain('Machine shut down');
  });

  // However the machine went (the toolbar, machine.shutdown in the
  // Terminal), the core says machine_shut_down: the log settings go back to
  // their defaults once and the loaded profile is forgotten
  it('the machine_shut_down event resets the logging once', async () => {
    const { dispatchCoreEvent } = await import('@/bus/emulator');
    const { EVT_STATE } = await import('@/bus/mailbox');
    const { logViews } = await import('@/state/logViews.svelte');
    logViews.loaded = { profile: { v: 1, name: 'x' } } as unknown as typeof logViews.loaded;
    bridge.reset();
    bridge.reply('log.reset', null);
    bridge.reply('log.levels', { gates: [], roles: [], filters: [] });
    dispatchCoreEvent(EVT_STATE, '{"event":"machine_shut_down"}');
    await vi.waitFor(() => expect(bridge.paths()).toContain('log.levels'));
    expect(bridge.paths().filter((p) => p === 'log.reset')).toHaveLength(1);
    expect(logViews.loaded).toBeNull();
  });

  it('machine.shutdown typed in the Terminal leaves the page as Shut down does', async () => {
    se30();
    await initEmulator(BOOT);
    machine.status = 'running';
    bridge.reset();
    bridge.reply('machine.created', false);
    bridge.reply('checkpoint.clear', true);
    dispatchCoreEvent(EVT_STATE, '{"event":"machine_shut_down"}');
    await vi.waitFor(() => expect(machine.status).toBe('no-machine'));
    expect(machine.model).toBeNull();
    expect(bridge.paths()).toContain('checkpoint.clear');
  });

  it('a replacement that could not be built keeps the autosave', async () => {
    machine.status = 'running';
    bridge.reset();
    bridge.reply('machine.created', false);
    dispatchCoreEvent(EVT_STATE, '{"event":"machine_shut_down","failed":true}');
    await vi.waitFor(() => expect(machine.status).toBe('no-machine'));
    expect(bridge.paths()).not.toContain('checkpoint.clear');
  });

  it('a machine started right after a shut down stays', async () => {
    machine.status = 'running';
    bridge.reset();
    bridge.reply('machine.created', true);
    dispatchCoreEvent(EVT_STATE, '{"event":"machine_shut_down"}');
    await vi.waitFor(() => expect(bridge.paths()).toContain('log.levels'));
    expect(machine.status).toBe('running');
    expect(bridge.paths()).not.toContain('checkpoint.clear');
  });

  it('a refused shut down changes nothing and says why', async () => {
    se30();
    await initEmulator(BOOT);
    machine.status = 'running';
    bridge.reset();
    bridge.reply('machine.shutdown', { error: 'machine.shutdown: no machine is running' });
    resetToasts();
    await shutdownEmulator();
    expect(bridge.paths()).toEqual(['machine.shutdown']);
    expect(machine.status).toBe('running');
    expect(machine.model).toBe('Macintosh SE/30');
    expect(toasts.active.map((t) => t.msg)).toContain('Could not shut down: no machine is running');
  });

  it('the resume prompt reconciles after checkpoint.load', async () => {
    se30();
    bridge.reply('checkpoint.probe', true);
    bridge.reply('checkpoint.load', true);
    bridge.reply('machine.scheduler.running', true);
    const resumed = maybeOfferBackgroundCheckpoint();
    await vi.waitFor(() => expect(bridge.paths()).toContain('checkpoint.probe'));
    resolveResume(true);
    expect(await resumed).toBe(true);
    expect(bridge.paths()).toContain(RECONCILE_MARK);
  });
});

// Every place that makes a machine appear must reconcile: the unit tests
// above drive the paths that need no DOM or network; this pins the rest (the
// URL boot, the dropped ROM and .checkpoint, Checkpoints ▸ Load) at source.
describe('every machine-making call site reconciles', () => {
  const srcDir = join(process.cwd(), 'src');
  function walk(dir: string): string[] {
    const out: string[] = [];
    for (const entry of readdirSync(dir)) {
      const p = join(dir, entry);
      if (statSync(p).isDirectory()) out.push(...walk(p));
      else if (/\.(ts|svelte)$/.test(entry)) out.push(p);
    }
    return out;
  }
  const makers = /gsEval\(\s*'(machine\.boot|machine\.rebuild|checkpoint\.load)'/;

  it('each file that boots, rebuilds or loads a checkpoint calls reconcileUiWithMachine', () => {
    const offenders = walk(srcDir)
      .filter((f) => makers.test(readFileSync(f, 'utf8')))
      .filter((f) => !/reconcileUiWithMachine\(/.test(readFileSync(f, 'utf8')));
    expect(offenders).toEqual([]);
  });
});

// A machine replaced from the Terminal (machine.boot, checkpoint.load) runs
// none of the page's flows; the views follow the core's machine_booted event
// instead (the first machine's model, MMU and RAM).
describe('a machine replaced behind the page', () => {
  beforeEach(() => {
    bridge.reset();
    clearProfileCache();
    machine.model = 'Lisa 2';
    machine.ram = '1 MB';
    machine.mmuKind = 'lisa_segment';
    machine.mmuEnabled = true;
  });

  function plus(ramKb: number): void {
    bridge.reply('machine.id', 'plus');
    bridge.reply('machine.name', 'Macintosh Plus');
    bridge.reply('machine.ram', ramKb);
    bridge.reply('catalog.profile', { id: 'plus', capabilities: {} });
  }

  const booted = (restored: boolean) =>
    dispatchCoreEvent(
      EVT_STATE,
      JSON.stringify({ event: 'machine_booted', model: 'plus', restored }),
    );

  it('the identity and the MMU follow a Terminal machine.boot', async () => {
    const off = followMachineChanges();
    try {
      plus(2048);
      booted(false);
      await vi.waitFor(() => expect(machine.mmuEnabled).toBe(false));
      expect(machine.model).toBe('Macintosh Plus');
      expect(machine.ram).toBe('2 MB');
      expect(machine.mmuKind).toBe('none');
    } finally {
      off();
    }
  });

  it("the RAM follows a Terminal checkpoint.load: the machine's, not the dialog's", async () => {
    const off = followMachineChanges();
    try {
      machine.model = 'Macintosh Plus';
      machine.ram = '4 MB';
      plus(2048);
      booted(true);
      await vi.waitFor(() => expect(machine.ram).toBe('2 MB'));
      expect(machine.model).toBe('Macintosh Plus');
    } finally {
      off();
    }
  });

  it('other events read nothing', () => {
    const off = followMachineChanges();
    try {
      dispatchCoreEvent(EVT_STATE, JSON.stringify({ event: 'machine_replacing' }));
      expect(bridge.paths()).toEqual([]);
    } finally {
      off();
    }
  });
});
