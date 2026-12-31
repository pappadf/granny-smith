// The configuration dialog renders the machine-description tree and edits a
// configuration document.  Every tree here is a real catalog.profile answer
// (tests/helpers/configTree.ts); the boot it sends is read back from the
// mocked bridge.
import { render, fireEvent, waitFor } from '@testing-library/svelte';
import { describe, it, expect, vi, beforeEach } from 'vitest';
import WelcomeConfigSlide from '@/components/display/WelcomeConfigSlide.svelte';
import { machine } from '@/state/machine.svelte';
import { layout, setWelcomeSlide } from '@/state/layout.svelte';
import { _resetForTests, toasts } from '@/state/toasts.svelte';
import { opfs, setOpfsBackend } from '@/bus/opfs';
import { clearProfileCache, type ConfigDocument } from '@/bus/profile';
import { MockOpfs } from '../helpers/mockOpfs';
import { modelValue } from '../helpers/modelSelect';

// The MockOpfs ROMs: the Plus ROM boots the Plus; the other one stands in for
// a ROM of whichever models a test names.
const fake = vi.hoisted(() => ({
  other: ['iix'] as string[],
  calls: [] as Array<{ path: string; args: unknown }>,
  patch: null as null | ((id: string, t: Record<string, unknown>) => void),
  families: null as null | Array<{ label: string; models: string[] }>,
  bootBlocks: true, // files.identify's boot_blocks of every floppy
  refuse: '', // machine.boot's error, when it refuses
}));

vi.mock('@/bus/emulator', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@/bus/emulator')>();
  const helper = await import('../helpers/configTree');
  return {
    ...actual,
    whenModuleReady: () => Promise.resolve(),
    gsEval: async (path: string, args?: unknown) => {
      fake.calls.push({ path, args });
      const a = Array.isArray(args) ? args : [];
      if (path === 'machine.rom.identify') {
        const p = String(a[0] ?? '');
        if (p.endsWith('plus-v3-4d1f8172.rom')) return helper.romIdentity('plus-rom', ['plus']);
        if (p.endsWith('iix-iicx-se30-97221136.rom'))
          return helper.romIdentity('other-rom', fake.other);
        return null;
      }
      if (path === 'catalog.profile') {
        const id = String(a[0] ?? '');
        const t = helper.tree(id);
        if (t && fake.patch) fake.patch(id, t);
        return t ?? null;
      }
      if (path === 'files.identify')
        return String(a[0]).includes('/fd/')
          ? { opens: true, floppy: 'gcr800', fits: ['floppy'], boot_blocks: fake.bootBlocks }
          : null;
      if (path === 'catalog.families' && fake.families) return fake.families;
      if (path === 'machine.boot') return fake.refuse ? { error: fake.refuse } : true;
      // The booted Plus: one floppy drive and its SCSI CD-ROM drive's bay at
      // ID 3, each an object reference that find answers by role.
      if (path === 'machine.id') return 'plus';
      if (path === 'find') {
        const role = (args as { role?: string } | undefined)?.role;
        if (role === 'floppy_drive')
          return [{ object: 'floppy_drive', name: '', path: 'machine.floppy.drive[0]' }];
        if (role === 'scsi_device')
          return [{ object: 'scsi_device', name: '', path: 'machine.scsi.bus.device[3]' }];
        return [];
      }
      if (path.startsWith('machine.scsi.bus.device[3].')) {
        const member = path.slice('machine.scsi.bus.device[3].'.length);
        if (member === 'type') return 'cd';
        if (member === 'unit') return 3;
        if (member === 'present') return false;
        if (member === 'insert') return true;
        if (member === 'position') {
          const bus = (
            helper.tree('plus') as {
              storage: { path: string; label: string; units: { unit: number; label: string }[] }[];
            }
          ).storage.find((b) => b.path === 'machine.scsi.bus')!;
          return `${bus.label} · ${bus.units.find((u) => u.unit === 3)!.label}`;
        }
      }
      if (path.startsWith('machine.floppy.drive[')) return true;
      return null;
    },
  };
});

beforeEach(() => {
  _resetForTests();
  clearProfileCache();
  setOpfsBackend(new MockOpfs());
  machine.status = 'no-machine';
  machine.model = null;
  machine.ram = null;
  fake.other = ['iix'];
  fake.calls = [];
  fake.patch = null;
  fake.families = null;
  fake.refuse = '';
  fake.bootBlocks = true;
  setWelcomeSlide('configuration');
});

const $ = <T extends Element = HTMLSelectElement>(c: HTMLElement, sel: string) =>
  c.querySelector(sel) as T | null;
const labels = (s: HTMLSelectElement | null) =>
  Array.from(s?.options ?? []).map((o) => o.textContent?.trim());
function choose(sel: HTMLSelectElement, value: string) {
  sel.value = value;
  sel.dispatchEvent(new Event('change', { bubbles: true }));
}

// Render the dialog with `model` selected and its document loaded.
async function open(model: string): Promise<HTMLElement> {
  if (model !== 'plus') fake.other = [model];
  const { container } = render(WelcomeConfigSlide);
  await waitFor(() => {
    const sel = $(container, '#cfg-model');
    if (!sel || !modelValue(sel, model)) throw new Error('not ready');
  });
  const sel = $(container, '#cfg-model')!;
  if (sel.value !== modelValue(sel, model)) choose(sel, modelValue(sel, model));
  await waitFor(() => {
    if (!$(container, '#cfg-opt-memory')) throw new Error('document not loaded');
  });
  return container;
}

// The machine.boot call's arguments, with its config parsed.
function lastBoot(): { model: string; rom: string; config: ConfigDocument } {
  const boots = fake.calls.filter((c) => c.path === 'machine.boot');
  const args = boots[boots.length - 1]?.args as Record<string, string>;
  return { model: args.model, rom: args.rom, config: JSON.parse(args.config) };
}

async function start(c: HTMLElement) {
  await fireEvent.submit(c.querySelector('form') as HTMLFormElement);
  await waitFor(() => {
    if (!fake.calls.some((x) => x.path === 'machine.boot')) throw new Error('no boot');
  });
}

// The button whose text is `text`.
const button = (c: HTMLElement, text: string) =>
  Array.from(c.querySelectorAll('button')).find((b) => b.textContent?.trim() === text)!;

const sectionTitles = (c: HTMLElement) =>
  Array.from(c.querySelectorAll('.config-section')).map((n) => n.textContent?.trim());

describe('the preselected model', () => {
  it('is the one the ROM lists first, not the oldest: the 7500, not the 9500', async () => {
    fake.other = ['pm7500', 'pm9500'];
    fake.families = [{ label: 'Power Macintosh (PCI)', models: ['pm9500', 'pm7500', 'plus'] }];
    const { container } = render(WelcomeConfigSlide);
    await waitFor(() => {
      if (!$(container, '#cfg-opt-memory')) throw new Error('document not loaded');
    });
    expect($(container, '#cfg-model')!.value).toBe('pm7500');
  });
});

describe('WelcomeConfigSlide: the tree, rendered', () => {
  it('names each model as the core does', async () => {
    const c = await open('iici');
    expect(labels($(c, '#cfg-model'))).toEqual(
      expect.arrayContaining(['Macintosh Plus', 'Macintosh IIci']),
    );
  });

  // One flat menu in registry order; now grouped by family,
  // oldest first in each.
  it('groups the models by family, in the order the core gives', async () => {
    fake.other = ['lisa', 'iici', 'iix'];
    fake.families = [
      { label: 'Compact Macs', models: ['mac128k', 'plus'] },
      { label: 'Macintosh II', models: ['iix', 'iici'] },
      { label: 'Lisa', models: ['lisa'] },
    ];
    const { container } = render(WelcomeConfigSlide);
    await waitFor(() => {
      const sel = $(container, '#cfg-model');
      if (!sel || !modelValue(sel, 'lisa')) throw new Error('not ready');
    });
    const groups = Array.from(container.querySelectorAll('#cfg-model optgroup')).map((g) => [
      (g as HTMLOptGroupElement).label,
      Array.from(g.querySelectorAll('option')).map((o) => o.dataset.model),
    ]);
    expect(groups).toEqual([
      ['Compact Macs', ['plus']],
      ['Macintosh II', ['iix', 'iici']],
      ['Lisa', ['lisa']],
    ]);
  });

  it('a slotless machine: options, its screen, two floppies and its SCSI defaults', async () => {
    const c = await open('plus');
    expect($(c, '#cfg-opt-memory')!.value).toBe('4096');
    expect(labels($(c, '#cfg-opt-memory'))).toContain('4 MB');
    expect($(c, '#cfg-opt-appletalk')).not.toBeNull();
    // The ImageWriter on the serial port AppleTalk leaves free, off by default
    expect(labels($(c, '#cfg-opt-imagewriter'))).toEqual(['None', 'ImageWriter', 'ImageWriter II']);
    expect($(c, '#cfg-opt-imagewriter')!.value).toBe('none');
    expect(sectionTitles(c)).toEqual(['Machine', 'Monitor', 'Floppy drives', 'Storage']);
    // One device, one monitor: nothing to choose.
    expect($(c, '#cfg-display')).toBeNull();
    expect($(c, '#cfg-monitor')).toBeNull();
    expect(c.querySelectorAll('select[id^="cfg-fd"]:not([id^="cfg-fd-type"])').length).toBe(2);
    // The external drive can be taken out.
    expect(labels($(c, '#cfg-fd-type-machine-floppy-drive-1'))).toContain('None');
    const rows = Array.from(c.querySelectorAll('.device-row')).map((r) =>
      r.getAttribute('data-position'),
    );
    expect(rows).toEqual(['machine.scsi.bus.device[0]', 'machine.scsi.bus.device[3]']);
    // Its ROM boots the highest SCSI ID: no startup device to choose.
    expect($(c, '#cfg-startup')).toBeNull();
  });

  it('an empty floppy position has no disk picker until a drive is put there', async () => {
    const c = await open('iix');
    expect($(c, '#cfg-fd1')).toBeNull();
    choose($(c, '#cfg-fd-type-machine-floppy-drive-1')!, 'hd');
    await waitFor(() => expect($(c, '#cfg-fd1')).not.toBeNull());
  });

  it('cancelling Create blank image puts the picker back, with the focus', async () => {
    const c = await open('plus');
    const fd0 = $(c, '#cfg-fd0')!;
    choose(fd0, 'Disk_Tools.dsk');
    await waitFor(() => expect(fd0.value).toBe('Disk_Tools.dsk'));
    choose(fd0, 'Create blank image...');
    const cancel = await waitFor(() => {
      const b = Array.from(document.querySelectorAll('.modal-card button')).find(
        (x) => x.textContent?.trim() === 'Cancel',
      );
      expect(b).toBeDefined();
      return b as HTMLButtonElement;
    });
    await fireEvent.click(cancel);
    await waitFor(() => expect(document.querySelector('.modal-card')).toBeNull());
    await waitFor(() => expect(document.activeElement).toBe(fd0));
    expect(fd0.value).toBe('Disk_Tools.dsk');
  });

  it('a model change and Reset to defaults reload the defaults', async () => {
    const c = await open('iix');
    const other = Array.from($(c, '#cfg-opt-memory')!.options).map((o) => o.value)[3];
    choose($(c, '#cfg-opt-memory')!, other);
    await waitFor(() => expect($(c, '#cfg-opt-memory')!.value).toBe(other));
    await fireEvent.click(c.querySelector('[data-testid="cfg-reset"]')!);
    await waitFor(() => expect($(c, '#cfg-opt-memory')!.value).toBe('8192'));
    choose($(c, '#cfg-opt-memory')!, other);
    const model = $(c, '#cfg-model')!;
    choose(model, modelValue(model, 'plus'));
    await waitFor(() => expect($(c, '#cfg-opt-memory')!.value).toBe('4096'));
  });
});

describe('WelcomeConfigSlide: storage', () => {
  it('adds a device at a free unit, never a used or reserved one', async () => {
    const c = await open('plus');
    await fireEvent.click(c.querySelector('[data-testid="cfg-add-device-machine-scsi-bus"]')!);
    const unit = $(c, '#cfg-add-unit-machine-scsi-bus')!;
    const offered = Array.from(unit.options).map((o) => Number(o.value));
    expect(offered).toEqual([1, 2, 4, 5, 6]);
    choose($(c, '#cfg-add-type-machine-scsi-bus')!, 'hd');
    choose(unit, '4');
    const add = button(c, 'Add');
    await fireEvent.click(add);
    await waitFor(() =>
      expect(c.querySelector('[data-position="machine.scsi.bus.device[4]"]')).not.toBeNull(),
    );
  });

  // One image at two SCSI ids is two targets writing one file.
  it('a hard-disk image another device has is not offered', async () => {
    const c = await open('plus');
    await fireEvent.click(c.querySelector('[data-testid="cfg-add-device-machine-scsi-bus"]')!);
    choose($(c, '#cfg-add-type-machine-scsi-bus')!, 'hd');
    choose($(c, '#cfg-add-unit-machine-scsi-bus')!, '4');
    await fireEvent.click(button(c, 'Add'));
    await waitFor(() => expect($(c, '#cfg-media-machine-scsi-bus-device-4')).not.toBeNull());
    choose($(c, '#cfg-media-machine-scsi-bus-device-0')!, 'hd1.img');
    await waitFor(() =>
      expect(labels($(c, '#cfg-media-machine-scsi-bus-device-4'))).not.toContain('hd1.img'),
    );
    expect(labels($(c, '#cfg-media-machine-scsi-bus-device-4'))).toContain('hd2.img');
    expect(labels($(c, '#cfg-media-machine-scsi-bus-device-0'))).toContain('hd1.img');
  });

  // One image in two drives is two drives writing one file.
  it('a floppy image the other drive has is not offered', async () => {
    const c = await open('plus');
    choose($(c, '#cfg-fd0')!, 'Disk_Tools.dsk');
    await waitFor(() => expect(labels($(c, '#cfg-fd1'))).not.toContain('Disk_Tools.dsk'));
    expect(labels($(c, '#cfg-fd0'))).toContain('Disk_Tools.dsk');
  });

  // A MOOF file is larger than the disk it holds.
  it('an 800K drive offers a stored .moof disk, and a 1.4 MB raw one not', async () => {
    const backend = new MockOpfs();
    backend.addFile('/opfs/images/fd/Dark Castle.moof', 1_300_000);
    const scan = backend.scanImages.bind(backend);
    const sizes: Record<string, number> = {
      'System_7.0_Install.dsk': 1440 * 1024,
      'Disk_Tools.dsk': 800 * 1024,
      'Dark Castle.moof': 1_300_000,
    };
    backend.scanImages = async (cat) =>
      (await scan(cat)).map((e) => (cat === 'fd' ? { ...e, size: sizes[e.name] } : e));
    setOpfsBackend(backend);
    const c = await open('plus');
    expect(labels($(c, '#cfg-fd0'))).toContain('Dark Castle.moof');
    expect(labels($(c, '#cfg-fd0'))).not.toContain('System_7.0_Install.dsk');
  });

  it('removing the startup disk moves the startup choice', async () => {
    const c = await open('iix');
    choose($(c, '#cfg-media-machine-scsi-bus-device-0')!, 'hd1.img');
    await waitFor(() => expect($(c, '#cfg-startup')!.value).toBe('machine.scsi.bus.device[0]'));
    const remove = c.querySelector(
      '[data-position="machine.scsi.bus.device[0]"] button',
    ) as HTMLButtonElement;
    await fireEvent.click(remove);
    await waitFor(() =>
      expect(c.querySelector('[data-position="machine.scsi.bus.device[0]"]')).toBeNull(),
    );
    expect($(c, '#cfg-startup')!.value).toBe('');
  });

  it('names each bus of a two-bus machine, and the startup list only where it can point', async () => {
    const c = await open('pmg3dt');
    const heads = Array.from(c.querySelectorAll('.bus-head')).map((h) =>
      h.getAttribute('data-bus'),
    );
    expect(heads).toEqual([
      'machine.board.grackle.heathrow.scsi.bus',
      'machine.board.grackle.heathrow.ata.channel[0]',
      'machine.board.grackle.heathrow.ata.channel[1]',
    ]);
    // An ATA bus takes hard disks only: no type picker.
    await fireEvent.click(
      c.querySelector(
        '[data-testid="cfg-add-device-machine-board-grackle-heathrow-ata-channel-0"]',
      )!,
    );
    expect($(c, '#cfg-add-type-machine-board-grackle-heathrow-ata-channel-0')).toBeNull();
    const add = button(c, 'Add');
    await fireEvent.click(add);
    await waitFor(() =>
      expect(
        c.querySelector(
          '[data-position="machine.board.grackle.heathrow.ata.channel[0].device[0]"]',
        ),
      ).not.toBeNull(),
    );
    expect(Array.from($(c, '#cfg-startup')!.options).map((o) => o.value)).not.toContain(
      'machine.board.grackle.heathrow.ata.channel[0].device[0]',
    );
  });

  it('the Network Server: two channels and its keyswitch', async () => {
    const c = await open('ans500');
    expect(labels($(c, '#cfg-opt-keyswitch'))).toEqual(['Unlocked', 'Service', 'Locked']);
    expect(c.textContent).toContain('Internal SCSI bus 0');
    expect(c.textContent).toContain('Internal SCSI bus 1');
    choose($(c, '#cfg-media-machine-board-pci-bridge-0-scsi-0-bus-device-2')!, 'hd1.img');
    await waitFor(() =>
      expect($(c, '#cfg-startup')!.value).toBe('machine.board.pci_bridge[0].scsi[0].bus.device[2]'),
    );
  });

  it('the Lisa: one ProFile, no SCSI', async () => {
    const c = await open('lisa');
    expect(c.textContent).toContain('ProFile port');
    expect(c.querySelector('[data-bus="machine.scsi.bus"]')).toBeNull();
  });

  // With the ProFile empty the boot ROM would stop at error 42
  // looking for it; the disk is the default again once it has an image.
  it('the Lisa starts up from no default until the ProFile has an image', async () => {
    const c = await open('lisa');
    expect($(c, '#cfg-startup')!.value).toBe('');
    expect(Array.from($(c, '#cfg-startup')!.options).map((o) => o.value)).toEqual(['']);
    choose($(c, '#cfg-media-machine-disk')!, 'hd1.img');
    await waitFor(() => expect($(c, '#cfg-startup')!.value).toBe('machine.disk'));
  });

  // Kept as an empty bay, to mount into while the machine runs.
  it('a hard disk with no image is an empty bay at Start, with a notice; images go to their device', async () => {
    const c = await open('plus');
    choose($(c, '#cfg-media-machine-scsi-bus-device-3')!, 'system7.iso');
    choose($(c, '#cfg-fd0')!, 'Disk_Tools.dsk');
    await waitFor(() =>
      expect($(c, '#cfg-media-machine-scsi-bus-device-3')!.value).toBe('system7.iso'),
    );
    await start(c);
    const boot = lastBoot();
    expect(boot.config.storage).toEqual([
      { bay: 'machine.scsi.bus.device[0]', type: 'hd' },
      { bay: 'machine.scsi.bus.device[3]', type: 'cd' },
    ]);
    expect(boot.config.startup).toBeNull();
    // The CD and the floppy were chosen to start from: an empty hard disk is
    // not worth a word.
    await waitFor(() => expect(layout.welcomeSlide).toBe('home'));
    expect(
      [...toasts.active, ...toasts.queued].some((t) =>
        t.msg.includes('no disk in the hard disk at'),
      ),
    ).toBe(false);
    // Nothing is inserted into the empty bay.
    expect(fake.calls.some((x) => x.path === 'machine.scsi.bus.device[0].insert')).toBe(false);
    await waitFor(() => {
      const attach = fake.calls.find((x) => x.path === 'machine.scsi.bus.device[3].insert');
      expect(attach?.args).toEqual(['/opfs/images/cd/system7.iso']);
    });
    expect(fake.calls.some((x) => x.path === 'machine.floppy.drive[0].insert')).toBe(true);
  });
});

describe('WelcomeConfigSlide: a floppy without a System', () => {
  it.each([
    [false, true],
    [true, false],
  ])('boot blocks %s: warned %s', async (boots, warned) => {
    fake.bootBlocks = boots;
    const c = await open('plus');
    choose($(c, '#cfg-fd0')!, 'Disk_Tools.dsk');
    await new Promise((r) => setTimeout(r, 0));
    await start(c);
    await waitFor(() => expect(layout.welcomeSlide).toBe('home'));
    const said = [...toasts.active, ...toasts.queued].map((t) => t.msg);
    expect(said.some((m) => m.startsWith("'Disk_Tools.dsk' is not a startup disk"))).toBe(warned);
  });
});

describe('WelcomeConfigSlide: a refused Start', () => {
  const said = () => [...toasts.active, ...toasts.queued].map((t) => t.msg);

  it('stays on the form with the reason alone', async () => {
    const c = await open('plus');
    fake.refuse = 'machine.boot: no';
    await start(c);
    await waitFor(() => expect(said()).toEqual(['Could not start the Macintosh Plus: no']));
    expect(layout.welcomeSlide).toBe('configuration');
  });

  it('a ROM that is gone is named, and nothing is started', async () => {
    const c = await open('plus');
    await opfs.delete('/opfs/images/rom/plus-v3-4d1f8172.rom');
    await fireEvent.submit(c.querySelector('form') as HTMLFormElement);
    await waitFor(() =>
      expect(said()).toEqual([
        "Not started: the Macintosh Plus ROM is no longer in this browser's storage",
      ]),
    );
    expect(fake.calls.some((x) => x.path === 'machine.boot')).toBe(false);
  });
});

describe('WelcomeConfigSlide: cards and the monitor', () => {
  it('a NuBus machine without built-in video: its default card is the screen', async () => {
    const c = await open('iix');
    const row = c.querySelector('[data-slot="nubus_9"]')!;
    expect(row.textContent).toContain('Macintosh Display Card 8•24');
    expect(row.textContent).toContain('NuBus slot 1');
    expect(row.textContent).toContain('connected');
    expect($(c, '#cfg-display')).toBeNull(); // one display device
    expect(labels($(c, '#cfg-monitor')).length).toBeGreaterThan(1);
    await fireEvent.click(row.querySelector('button')!);
    await waitFor(() => expect(c.textContent).toContain('It will start with no screen'));
  });

  it('adding a card never moves the monitor; Connected to moves it', async () => {
    const c = await open('iici');
    await fireEvent.click(c.querySelector('[data-testid="cfg-add-card"]')!);
    expect(labels($(c, '#cfg-add-card-slot'))).toEqual([
      'NuBus slot 4',
      'NuBus slot 5',
      'NuBus slot 6',
    ]);
    const add = button(c, 'Add');
    await fireEvent.click(add);
    await waitFor(() => expect($(c, '#cfg-display')).not.toBeNull());
    expect($(c, '#cfg-display')!.value).toBe('builtin');
    expect(labels($(c, '#cfg-display'))).toEqual([
      'Built-in video',
      'Macintosh Display Card 8•24 (NuBus slot 4)',
    ]);
    expect(c.querySelector('[data-slot="nubus_c"]')!.textContent).toContain('no monitor');
    choose($(c, '#cfg-display')!, 'nubus_c');
    await waitFor(() => expect($(c, '#cfg-display')!.value).toBe('nubus_c'));
    await start(c);
    const { config } = lastBoot();
    expect(config.cards).toEqual([{ slot: 'nubus_c', card: 'mdc_8_24', options: {} }]);
    expect(config.displays.builtin.monitor).toBe('none');
    expect(config.displays.nubus_c.monitor).toBe('13in_rgb');
  });

  it('a video mode is offered for the chosen monitor, the Mac’s own choice first', async () => {
    const c = await open('iix');
    const modes = labels($(c, '#cfg-video-mode'));
    expect(modes[0]).toBe('Default (chosen by the Mac)');
    expect(modes).toContain('640 × 480, 256 colors');
  });

  it('a PCI card’s options are rendered from the tree, with the monitor’s device', async () => {
    // Its expansion ROM is loaded.
    fake.patch = (id, t) => {
      if (id !== 'pm7500') return;
      for (const card of t.cards as Array<Record<string, unknown>>)
        if (card.id === 'mach64_gx') card.status = 'ok';
    };
    const c = await open('pm7500');
    await fireEvent.click(c.querySelector('[data-testid="cfg-add-card"]')!);
    choose($(c, '#cfg-add-card')!, 'mach64_gx');
    await fireEvent.click(button(c, 'Add'));
    // Not connected: its video memory is on its own row.
    await waitFor(() => expect($(c, '#cfg-card-opt-pci_1-vram')).not.toBeNull());
    expect(labels($(c, '#cfg-card-opt-pci_1-vram'))).toEqual(['2 MB', '4 MB (expansion module)']);
    // Connected: under Monitor instead.
    choose($(c, '#cfg-display')!, 'pci_1');
    await waitFor(() => expect($(c, '#cfg-display-opt-vram')).not.toBeNull());
    expect($(c, '#cfg-card-opt-pci_1-vram')).toBeNull();
    choose($(c, '#cfg-display-opt-vram')!, '4m');
    await start(c);
    expect(lastBoot().config.cards).toEqual([
      { slot: 'pci_1', card: 'mach64_gx', options: { vram: '4m' } },
    ]);
  });

  it('a card with a one-value option shows no picker for it', async () => {
    const c = await open('pm7500');
    await fireEvent.click(c.querySelector('[data-testid="cfg-add-card"]')!);
    choose($(c, '#cfg-add-card')!, 'voodoo2');
    await fireEvent.click(button(c, 'Add'));
    await waitFor(() => expect(c.querySelector('[data-slot="pci_1"]')).not.toBeNull());
    expect(c.querySelector('[data-slot="pci_1"]')!.textContent).toContain('3dfx Voodoo2');
    expect($(c, '#cfg-card-opt-pci_1-raster')).toBeNull();
  });

  // The list marks each such card, instead of a note under it.
  it('a card whose ROM is missing is marked in the list; chosen, it says why and cannot be added', async () => {
    fake.patch = (id, t) => {
      if (id !== 'pm9500') return;
      const cards = t.cards as Array<Record<string, unknown>>;
      cards[0].status = 'unavailable';
    };
    const c = await open('pm9500');
    expect(c.textContent).toContain('It will start with no screen');
    // No note under the section names the card before the list is opened.
    expect(c.textContent).not.toContain('expansion ROM (.prom)');
    await fireEvent.click(c.querySelector('[data-testid="cfg-add-card"]')!);
    const opt = Array.from($(c, '#cfg-add-card')!.options).find((o) => o.value === 'mach64_gx')!;
    expect(opt.dataset.badge).toBe('ROM needed');
    expect(opt.dataset.badgeIntent).toBe('warning');
    choose($(c, '#cfg-add-card')!, 'mach64_gx');
    await waitFor(() =>
      expect(c.querySelector('[data-testid="cfg-add-card-needs"]')?.textContent).toContain(
        'expansion ROM (.prom)',
      ),
    );
    expect(c.querySelector('[data-testid="cfg-add-card-needs"]')?.textContent).toContain(
      'Load ROM…',
    );
    expect((button(c, 'Add') as HTMLButtonElement).disabled).toBe(true);
  });

  it('a card on the substitute ROM is marked in the list', async () => {
    const c = await open('iici');
    await fireEvent.click(c.querySelector('[data-testid="cfg-add-card"]')!);
    const opt = Array.from($(c, '#cfg-add-card')!.options).find((o) => o.value === 'mdc_8_24')!;
    expect(opt.dataset.badge).toBe('Substitute ROM');
    expect(opt.disabled).toBe(false);
    expect(c.querySelector('[data-testid="cfg-add-card-needs"]')).toBeNull();
  });
});

describe('WelcomeConfigSlide: navigation', () => {
  it('Back returns to the home slide', async () => {
    const { container } = render(WelcomeConfigSlide);
    await waitFor(() => {
      if (!container.querySelector('.back-link')) throw new Error('not ready');
    });
    await fireEvent.click(container.querySelector('.back-link') as HTMLAnchorElement);
    expect(layout.welcomeSlide).toBe('home');
  });

  it('Start boots the model with its ROM and the document, then returns home', async () => {
    const c = await open('plus');
    await start(c);
    const boot = lastBoot();
    expect(boot.model).toBe('plus');
    expect(boot.rom).toBe('/opfs/images/rom/plus-v3-4d1f8172.rom');
    expect(boot.config.options.memory).toBe('4096');
    await waitFor(() => expect(layout.welcomeSlide).toBe('home'));
  });

  // A double-click on Start builds the machine once.
  it('a second Start while one is under way is ignored', async () => {
    const c = await open('plus');
    const form = c.querySelector('form') as HTMLFormElement;
    form.dispatchEvent(new Event('submit', { bubbles: true, cancelable: true }));
    form.dispatchEvent(new Event('submit', { bubbles: true, cancelable: true }));
    await waitFor(() => expect(layout.welcomeSlide).toBe('home'));
    expect(fake.calls.filter((x) => x.path === 'machine.boot')).toHaveLength(1);
  });
});
