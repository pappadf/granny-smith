// lib/urlConfig.ts: a URL boot's configuration parameters as document edits.
import { describe, it, expect } from 'vitest';
import type { MachineProfile } from '@/bus/profile';
import { parseUrlMediaParams } from '@/bus/urlMedia';
import { applyUrlConfig, isUrlConfigParam } from '@/lib/urlConfig';
import { tree, TREE_IDS } from '../helpers/configTree';

const profile = (id: string) => tree(id) as unknown as MachineProfile;

// The edits a query string asks for, applied to the default configuration.
function apply(id: string, qs: string, base: Record<string, unknown> | null = null) {
  return applyUrlConfig(profile(id), base, parseUrlMediaParams(new URLSearchParams(qs)).settings);
}

type Doc = {
  options: Record<string, string>;
  displays: Record<string, { monitor: string; mode?: string }>;
};

describe('URL configuration parameters', () => {
  it('no option of any model is a name the page reads for something else', () => {
    for (const id of TREE_IDS)
      for (const o of profile(id).options)
        expect(isUrlConfigParam(o.id), `${id}: ${o.id}`).toBe(true);
  });

  it('media and page parameters are not configuration edits', () => {
    const p = parseUrlMediaParams(
      new URLSearchParams(
        'rom=/r&HD0=/h&fd1=/f&model=iix&speed=turbo&audio_latency=80&skin=x&perf=1&debug=1&config=e30&addressing=32',
      ),
    );
    expect(p.settings.options).toEqual([{ id: 'addressing', value: '32', name: 'addressing' }]);
  });

  it('no edits: the document is left as it was', () => {
    expect(apply('iix', '')).toEqual({ config: null, warnings: [] });
  });

  it('any option of the model, by value id or label', () => {
    const { config, warnings } = apply('iix', 'Addressing=32-bit&appletalk=inactive&ram=32MB');
    expect(warnings).toEqual([]);
    expect((config as Doc).options).toMatchObject({
      addressing: '32',
      appletalk: 'inactive',
      memory: '32768',
    });
  });

  it('the ImageWriter, by value id or label', () => {
    expect((apply('plus', 'imagewriter=imagewriter2').config as Doc).options.imagewriter).toBe(
      'imagewriter2',
    );
    expect((apply('lisa', 'ImageWriter=ImageWriter').config as Doc).options.imagewriter).toBe(
      'imagewriter',
    );
  });

  it('a value the option does not offer is reported and left out', () => {
    const { config, warnings } = apply('iix', 'addressing=33');
    expect(config).toBeNull();
    expect(warnings).toEqual(['addressing=33: Addressing is one of 24-bit, 32-bit']);
  });

  it('an option the model does not have is skipped quietly', () => {
    // The Plus runs 24-bit only: its tree has no addressing option.
    expect(apply('plus', 'addressing=32&utm_source=x')).toEqual({ config: null, warnings: [] });
  });

  it('monitor= and mode= edit the connected display', () => {
    const { config, warnings } = apply('iix', 'monitor=21in_rgb&mode=1152x870x8');
    expect(warnings).toEqual([]);
    expect((config as Doc).displays.nubus_9).toEqual({ monitor: '21in_rgb', mode: '1152x870x8' });
  });

  it('a size alone is the deepest mode, found on whichever monitor offers it', () => {
    const { config } = apply('iix', 'mode=640x870');
    expect((config as Doc).displays.nubus_9).toEqual({
      monitor: '15in_portrait',
      mode: '640x870x8',
    });
  });

  it('a mode the monitor does not offer is reported', () => {
    const { config, warnings } = apply('iici', 'mode=1152x870x8');
    expect(config).toBeNull();
    expect(warnings[0]).toMatch(
      /^mode=1152x870x8: .* offers 640x480x1, 640x480x2, 640x480x4, 640x480x8$/,
    );
  });

  it('display= moves the monitor to another device', () => {
    const base = {
      cards: [{ slot: 'nubus_c', card: 'mdc_8_24', options: {} }],
      displays: { builtin: { monitor: '13in_rgb' }, nubus_c: { monitor: 'none' } },
    };
    const { config } = apply('iici', 'display=nubus_c&monitor=21in_rgb', base);
    expect((config as Doc).displays).toEqual({
      builtin: { monitor: 'none' },
      nubus_c: { monitor: '21in_rgb' },
    });
  });

  it('a config= keeps the nodes it left out out, and its own values', () => {
    const base = { model: 'iix', options: { appletalk: 'inactive' }, storage: [] };
    const { config } = apply('iix', 'addressing=32', base);
    expect(config).toMatchObject({
      options: { appletalk: 'inactive', addressing: '32' },
      storage: [],
    });
    expect(config).not.toHaveProperty('startup');
    expect(base.options).toEqual({ appletalk: 'inactive' });
  });

  it('storage= replaces the list; the core picks the startup disk', () => {
    const { config, warnings } = apply(
      'pmg3dt',
      'storage=machine.board.grackle.heathrow.ata.channel[0].device[0]:hd,machine.board.grackle.heathrow.scsi.bus.device[3]:CD',
    );
    expect(warnings).toEqual([]);
    expect(config).toMatchObject({
      storage: [
        { bay: 'machine.board.grackle.heathrow.ata.channel[0].device[0]', type: 'hd' },
        { bay: 'machine.board.grackle.heathrow.scsi.bus.device[3]', type: 'cd' },
      ],
    });
    expect(config).not.toHaveProperty('startup');
  });

  it("storage= carries a CD-ROM drive's model on its type", () => {
    const { config, warnings } = apply(
      'pm9500',
      'storage=machine.board.pci_bridge[0].gc.scsi[1].bus.device[3]:cd@AppleCD1200i',
    );
    expect(warnings).toEqual([]);
    expect(config).toMatchObject({
      storage: [
        {
          bay: 'machine.board.pci_bridge[0].gc.scsi[1].bus.device[3]',
          type: 'cd',
          model: 'applecd1200i',
        },
      ],
    });
  });

  it('storage= takes the headless drive= separator too, and startup=', () => {
    const { config } = apply(
      'pmg3dt',
      'storage=machine.board.grackle.heathrow.scsi.bus.device[0]:hd;machine.board.grackle.heathrow.scsi.bus.device[1]:hd&startup=machine.board.grackle.heathrow.scsi.bus.device[1]',
    );
    expect(config).toMatchObject({
      storage: [
        { bay: 'machine.board.grackle.heathrow.scsi.bus.device[0]', type: 'hd' },
        { bay: 'machine.board.grackle.heathrow.scsi.bus.device[1]', type: 'hd' },
      ],
      startup: { bay: 'machine.board.grackle.heathrow.scsi.bus.device[1]' },
    });
    expect((apply('pmg3dt', 'startup=none').config as { startup: unknown }).startup).toBeNull();
    expect(
      (
        apply(
          'pmg3dt',
          'storage=machine.board.grackle.heathrow.ata.channel[0].device[0]:hd&startup=machine.board.grackle.heathrow.ata.channel[0].device[0]:3',
        ).config as { startup: unknown }
      ).startup,
    ).toEqual({ bay: 'machine.board.grackle.heathrow.ata.channel[0].device[0]', partition: 3 });
  });

  // S1018-56: the Plus's ROM boots the highest SCSI ID; it has no setting.
  it('startup= on a model with no startup device setting is reported and left out', () => {
    expect(apply('plus', 'startup=machine.scsi.bus.device[0]')).toEqual({
      config: null,
      warnings: [
        'startup=machine.scsi.bus.device[0]: Macintosh Plus has no startup device setting',
      ],
    });
    expect(apply('plus', 'startup=none')).toEqual({ config: null, warnings: [] });
  });

  it("storage= takes a PCI card's bus; the core checks the card is seated", () => {
    const p = profile('pm9500');
    p.storage.push({
      ...p.storage[0],
      path: 'machine.board.pci_bridge[0].slot[2].card.bus',
      label: 'SCSI card in PCI slot 2',
      units: [
        { unit: 0, bay: 'machine.board.pci_bridge[0].slot[2].card.bus.device[0]', label: 'ID 0' },
      ],
      card_slot: 'pci_2',
    });
    const settings = parseUrlMediaParams(
      new URLSearchParams('storage=machine.board.pci_bridge[0].slot[2].card.bus.device[0]:hd'),
    ).settings;
    const { config, warnings } = applyUrlConfig(p, null, settings);
    expect(warnings).toEqual([]);
    expect(config).toMatchObject({
      storage: [{ bay: 'machine.board.pci_bridge[0].slot[2].card.bus.device[0]', type: 'hd' }],
    });
  });

  it('a storage= the model cannot take is reported and left out', () => {
    // A bus id and a unit name no bay: the old spelling is refused.
    expect(apply('pmg3dt', 'storage=scsi:0:hd')).toEqual({
      config: null,
      warnings: ['storage=scsi:0:hd: scsi:0:hd is not <bay>:<type>'],
    });
    expect(apply('pmg3dt', 'storage=machine.ide9.device[0]:hd')).toEqual({
      config: null,
      warnings: [
        'storage=machine.ide9.device[0]:hd: Power Macintosh G3 Desktop has no bay machine.ide9.device[0]',
      ],
    });
    expect(
      apply('pmg3dt', 'storage=machine.board.grackle.heathrow.scsi.bus.device[0]:tape').warnings,
    ).toEqual([
      'storage=machine.board.grackle.heathrow.scsi.bus.device[0]:tape: SCSI takes hd, cd',
    ]);
    expect(apply('pmg3dt', 'startup=scsi').warnings).toEqual([
      'startup=scsi: a startup device is <bay>[:<partition>], or none',
    ]);
  });

  it('nvram.<name>= sets an Open Firmware variable, name as given', () => {
    const qs = new URLSearchParams();
    qs.set('nvram.use-nvramrc?', 'true');
    qs.set('nvram.boot-command', '0 bootr');
    qs.set('nvram.nvramrc', 'hex\n: $D find-device ;');
    const base = { model: 'pmg3dt', nvram: { 'load-base': '600000' } };
    const { config } = apply('pmg3dt', qs.toString(), base);
    expect((config as { nvram: unknown }).nvram).toEqual({
      'load-base': '600000',
      'use-nvramrc?': 'true',
      'boot-command': '0 bootr',
      nvramrc: 'hex\n: $D find-device ;',
    });
    expect(base.nvram).toEqual({ 'load-base': '600000' });
  });

  it('storage, startup and nvram names are not options', () => {
    for (const id of TREE_IDS)
      for (const o of profile(id).options)
        expect(['storage', 'startup'].includes(o.id) || o.id.startsWith('nvram.')).toBe(false);
  });
});
