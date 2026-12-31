// lib/machineConfig.ts: editing a configuration document against a tree.
import { describe, it, expect } from 'vitest';
import * as mc from '@/lib/machineConfig';
import type { ConfigDocument, MachineProfile } from '@/bus/profile';
import { tree } from '../helpers/configTree';
import { decodeConfigParam, encodeConfigParam } from '@/lib/mediaUrl';
import { urlConfig } from '@/bus/urlMedia';

const profile = (id: string) => tree(id) as unknown as MachineProfile;

// The buses the trees name, by their paths, and a unit's bay on one.
const SCSI = 'machine.scsi.bus';
const ATA0 = 'machine.board.grackle.heathrow.ata.channel[0]';
const bay = (bus: string, unit: number) => `${bus}.device[${unit}]`;

// The Quadra 900's two SCSI connectors are one bus: one ID space.
const Q900_INT = 'machine.scsi[0].bus';
const Q900_EXT = 'machine.scsi[1].bus';
function q900(): MachineProfile {
  const p = profile('iix');
  const units = (bus: string) =>
    [0, 1, 2, 3, 4, 5, 6].map((u) => ({ unit: u, bay: bay(bus, u), label: `ID ${u}` }));
  p.storage = [
    { ...p.storage[0], path: Q900_INT, units: units(Q900_INT), shares_units_with: [Q900_EXT] },
    {
      ...p.storage[0],
      path: Q900_EXT,
      label: 'External SCSI',
      units: units(Q900_EXT),
      startup: false,
      bays: [],
    },
  ];
  p.defaults.storage = [
    { bay: bay(Q900_INT, 0), type: 'hd' },
    { bay: bay(Q900_INT, 3), type: 'cd' },
  ];
  p.defaults.startup = { bay: bay(Q900_INT, 0) };
  return p;
}

describe('storage', () => {
  it('a unit taken on one connector is taken on the other', () => {
    const p = q900();
    const doc = mc.defaultDocument(p); // scsi 0 hd, scsi 3 cd
    expect(mc.freeUnits(p, doc, Q900_EXT).map((u) => u.unit)).toEqual([1, 2, 4, 5, 6]);
  });

  it('a new device goes where the default configuration puts its type, else a bay, else the lowest', () => {
    const p = profile('plus');
    let doc = mc.defaultDocument(p);
    expect(mc.defaultUnit(p, doc, SCSI, 'hd')).toBe(1);
    doc = mc.removeDevice(p, doc, 0);
    expect(mc.defaultUnit(p, doc, SCSI, 'hd')).toBe(0);
  });

  it('removing or moving the startup device carries the startup choice', () => {
    const p = profile('iix');
    let doc = mc.addDevice(p, mc.defaultDocument(p), SCSI, 'hd', 4);
    doc = mc.setDeviceUnit(p, doc, 0, 2);
    expect(doc.startup).toEqual({ bay: bay(SCSI, 2) });
    doc = mc.removeDevice(p, doc, 0);
    expect(doc.startup).toEqual({ bay: bay(SCSI, 4) });
    doc = mc.removeDevice(
      p,
      doc,
      doc.storage.findIndex((d) => d.bay === bay(SCSI, 4)),
    );
    expect(doc.startup).toBeNull();
  });

  // The Plus's ROM boots the highest SCSI ID.
  it('a model with no startup record has no startup device or choices', () => {
    const p = profile('plus');
    const doc = mc.addDevice(p, mc.defaultDocument(p), SCSI, 'hd', 4);
    expect(doc.startup).toBeNull();
    expect(mc.startupChoices(p, doc)).toEqual([]);
  });

  it('the startup list holds only devices on a bus whose record can name them', () => {
    const p = q900();
    const doc = mc.addDevice(p, mc.defaultDocument(p), Q900_EXT, 'hd');
    expect(mc.startupChoices(p, doc).map((s) => mc.deviceBus(p, s))).toEqual([Q900_INT, Q900_INT]);
  });

  it('a disk whose volumes are known is one startup choice per volume, by name', () => {
    const p = profile('pmg3dt');
    const doc = mc.addDevice(p, mc.defaultDocument(p), ATA0, 'hd');
    const volumes = {
      [bay(ATA0, 0)]: [
        { partition: 3, name: 'Macintosh HD', filesystem: 'HFS+', powerpc_booter: true },
        { partition: 4, name: 'Data', filesystem: 'HFS', powerpc_booter: false },
      ],
    };
    const choices = mc.startupChoices(p, doc, volumes).filter((s) => mc.deviceBus(p, s) === ATA0);
    expect(choices.map((s) => mc.startupKey(s))).toEqual([
      `${bay(ATA0, 0)}:3`,
      `${bay(ATA0, 0)}:4`,
    ]);
    expect(choices[0].label).toMatch(/· Macintosh HD$/);
  });

  it('the startup partition follows the disk: its Mac OS X volume, else its first', () => {
    const p = profile('pmg3dt');
    let doc = mc.addDevice(p, mc.defaultDocument(p), ATA0, 'hd');
    doc = mc.setStartup(doc, { bay: bay(ATA0, 0) });
    const vols = (booter: number) => ({
      [bay(ATA0, 0)]: [3, 4].map((n) => ({
        partition: n,
        name: `V${n}`,
        filesystem: 'HFS+',
        powerpc_booter: n === booter,
      })),
    });
    // Not looked at yet: the document stands.
    expect(mc.settleStartupPartition(doc, {})).toBe(doc);
    doc = mc.settleStartupPartition(doc, vols(4));
    expect(doc.startup).toEqual({ bay: bay(ATA0, 0), partition: 4 });
    // A chosen volume the disk has stays chosen.
    doc = mc.setStartup(doc, { bay: bay(ATA0, 0), partition: 3 });
    expect(mc.settleStartupPartition(doc, vols(4))).toBe(doc);
    // Another image, with no volume there: the disk's default again.
    doc = mc.setStartup(doc, { bay: bay(ATA0, 0), partition: 9 });
    expect(mc.settleStartupPartition(doc, vols(0)).startup?.partition).toBe(3);
    // A disk with no volumes names none.
    expect(mc.settleStartupPartition(doc, { [bay(ATA0, 0)]: [] }).startup).toEqual({
      bay: bay(ATA0, 0),
    });
  });

  it('a Mac OS X volume on a SCSI disk is said not to start', () => {
    const p = profile('pmg3dt');
    const volumes = (at: string) => ({
      [at]: [
        { partition: 3, name: 'X', filesystem: 'HFS+', powerpc_booter: true },
        { partition: 4, name: 'Nine', filesystem: 'HFS', powerpc_booter: false },
      ],
    });
    const scsi = mc.defaultDocument(p);
    const disk = scsi.storage.find((d) => d.type === 'hd')!.bay;
    const from = (doc: ConfigDocument, at: string, partition: number) =>
      mc.startupWarning(p, mc.setStartup(doc, { bay: at, partition }), volumes(at));
    expect(from(scsi, disk, 3)).toMatch(/ATA disk only/);
    expect(from(scsi, disk, 4)).toBeNull();
    const ata = mc.addDevice(p, scsi, ATA0, 'hd');
    expect(from(ata, bay(ATA0, 0), 3)).toBeNull();
  });

  it('the startup device that moves off a dropped disk names a volume Start up from offers', () => {
    // A G3 with its default SCSI disk left empty and a disk on the
    // ATA bus.  The startup device moves to the ATA disk; with its volumes
    // known it must name one, or the menu selects nothing and Open Firmware
    // boots no partition.
    const p = profile('pmg3dt');
    const doc = mc.addDevice(p, mc.defaultDocument(p), ATA0, 'hd');
    const images = { [bay(ATA0, 0)]: 'osx.dmg' };
    const volumes = {
      [bay(ATA0, 0)]: [3, 4].map((n) => ({
        partition: n,
        name: `V${n}`,
        filesystem: 'HFS+',
        powerpc_booter: n === 4,
      })),
    };
    const booted = mc.dropImagelessDisks(p, doc, images, volumes).doc;
    expect(booted.startup).toEqual({ bay: bay(ATA0, 0), partition: 4 });
    const keys = mc.startupChoices(p, booted, volumes).map((s) => mc.startupKey(s));
    expect(keys).toContain(mc.startupKey(booted.startup!));
    // Volumes not looked at yet: the bare disk, which the menu offers as such.
    const early = mc.dropImagelessDisks(p, doc, images).doc;
    expect(early.startup).toEqual({ bay: bay(ATA0, 0) });
    expect(mc.startupChoices(p, early).map((s) => mc.startupKey(s))).toContain(
      mc.startupKey(early.startup!),
    );
  });

  it('the startup list names devices by unit number, not by bay', () => {
    const p = profile('iici');
    expect(mc.startupChoices(p, mc.defaultDocument(p)).map((s) => s.label)).toEqual([
      'Hard disk · ID 0',
      'CD-ROM drive · ID 3',
    ]);
  });

  it('hard disks with no image are dropped; a CD-ROM drive stays', () => {
    const p = profile('plus');
    const { doc, dropped } = mc.dropImagelessDisks(p, mc.defaultDocument(p), {});
    expect(dropped).toEqual([{ bay: bay(SCSI, 0), type: 'hd' }]);
    expect(doc.storage).toEqual([{ bay: bay(SCSI, 3), type: 'cd' }]);
    expect(doc.startup).toBeNull();
  });

  // The disk left without an image is still a bay of the running
  // machine, to mount into; only the startup record moves off it.
  it('Start keeps a hard disk with no image as an empty bay, not the startup disk', () => {
    const p = profile('plus');
    const { doc, empty } = mc.bootDocument(p, mc.defaultDocument(p), {});
    expect(empty).toEqual([{ bay: bay(SCSI, 0), type: 'hd' }]);
    expect(doc.storage).toEqual([
      { bay: bay(SCSI, 0), type: 'hd' },
      { bay: bay(SCSI, 3), type: 'cd' },
    ]);
    expect(doc.startup).toBeNull();
    // On a model with "Start up from", the record moves off the empty disk;
    // with an image the disk is the startup disk as before.
    const ci = profile('iici');
    const start = mc.defaultDocument(ci).startup;
    expect(start?.bay).toBe(bay(SCSI, 0));
    expect(mc.bootDocument(ci, mc.defaultDocument(ci), {}).doc.startup).toBeNull();
    const withDisk = mc.bootDocument(ci, mc.defaultDocument(ci), { [bay(SCSI, 0)]: 'hd1.dmg' });
    expect(withDisk.empty).toEqual([]);
    expect(withDisk.doc.startup).toEqual(start);
  });
});

describe('orderedHardDisks', () => {
  it("a storage= link's hard disks, startup first, then by unit (E1-07)", () => {
    const p = profile('iici');
    const doc = {
      ...mc.defaultDocument(p),
      storage: [
        { bay: bay(SCSI, 2), type: 'hd' },
        { bay: bay(SCSI, 6), type: 'cd' },
        { bay: bay(SCSI, 4), type: 'hd' },
      ],
      startup: { bay: bay(SCSI, 4) },
    };
    expect(mc.orderedHardDisks(p, doc).map((d) => d.bay)).toEqual([bay(SCSI, 4), bay(SCSI, 2)]);
    expect(mc.orderedHardDisks(p, { ...doc, startup: null }).map((d) => d.bay)).toEqual([
      bay(SCSI, 2),
      bay(SCSI, 4),
    ]);
  });
});

describe('refreshedDefaults: a card ROM is stored while the form is open', () => {
  // The IIx's tree with the 8•24 listed once per ROM: its generic entry
  // always, the real one (then the default) once Apple's ROM is offered.
  function iix(realOffered: boolean) {
    const p = profile('iix');
    const real = p.cards.find((c) => c.id === 'mdc_8_24')!;
    p.cards = p.cards.filter((c) => c !== real || realOffered);
    p.cards.push({ ...real, id: 'mdc_8_24_generic', variant_of: 'mdc_8_24' });
    p.defaults.cards[0].card = realOffered ? 'mdc_8_24' : 'mdc_8_24_generic';
    return p;
  }

  it('the generic card stays, and so does the real one', () => {
    const generic = mc.defaultDocument(iix(false));
    expect(mc.refreshedDefaults(iix(true), generic)).toEqual(generic);
    const real = mc.defaultDocument(iix(true));
    expect(mc.refreshedDefaults(iix(true), real)).toEqual(real);
  });

  it('a card no longer offered gives way to the default', () => {
    const real = mc.defaultDocument(iix(true));
    expect(mc.refreshedDefaults(iix(false), real).cards[0].card).toBe('mdc_8_24_generic');
  });

  it("an option's value stays while it is offered", () => {
    const p = profile('iix');
    const rom = (values: string[]) => ({
      id: 'video_rom',
      label: 'Video ROM',
      kind: 'choice' as const,
      values: values.map((id) => ({ id, label: id })),
      default: values[0],
    });
    p.options.push(rom(['real', 'generic']));
    p.defaults.options.video_rom = 'real';
    const doc = mc.defaultDocument(p);
    doc.options.video_rom = 'generic';
    expect(mc.refreshedDefaults(p, doc).options.video_rom).toBe('generic');
  });

  it('a factory card that has got its ROM is seated', () => {
    const p = profile('pm9500');
    const doc = mc.defaultDocument(p);
    expect(doc.cards).toEqual([]);
    p.defaults.cards = [{ slot: 'pci_1', card: 'mach64_gx', options: {} }];
    expect(mc.refreshedDefaults(p, doc).cards).toEqual(p.defaults.cards);
  });
});

describe('cards and displays', () => {
  it('a slot excluded by an occupied one is not free', () => {
    const p = profile('iici');
    p.slots[1].excludes = ['nubus_c'];
    const doc = mc.addCard(p, mc.defaultDocument(p), 'mdc_8_24', 'nubus_c');
    expect(mc.freeSlotsFor(p, doc, 'mdc_8_24').map((s) => s.id)).toEqual(['nubus_e']);
  });

  it('a slot an option adds exists only with that option, and its card goes with it', () => {
    // The Centris 660AV's NuBus adapter, modelled on the IIci's tree: slot
    // $E exists only while the adapter option is installed.
    const p = profile('iici');
    p.options = [
      ...p.options,
      {
        id: 'nubus_adapter',
        label: 'NuBus adapter card',
        kind: 'choice',
        values: [
          { id: 'none', label: 'None' },
          { id: 'installed', label: 'Installed' },
        ],
        default: 'none',
      },
    ];
    p.slots[2].requires = { option: 'nubus_adapter', value: 'installed' };
    let doc = mc.defaultDocument(p);
    expect(mc.freeSlotsFor(p, doc, 'mdc_8_24').map((s) => s.id)).toEqual(['nubus_c', 'nubus_d']);
    doc = mc.setOption(p, doc, 'nubus_adapter', 'installed');
    doc = mc.addCard(p, doc, 'mdc_8_24', 'nubus_e');
    expect(doc.cards.map((c) => c.slot)).toEqual(['nubus_e']);
    doc = mc.setOption(p, doc, 'nubus_adapter', 'none');
    expect(doc.cards).toEqual([]);
    expect(doc.displays.nubus_e).toBeUndefined();
  });

  it('removing the connected card moves the monitor to the first remaining device', () => {
    const p = profile('iici');
    let doc = mc.addCard(p, mc.defaultDocument(p), 'mdc_8_24');
    doc = mc.connectTo(p, doc, 'nubus_c');
    expect(mc.connectedDevice(doc)).toBe('nubus_c');
    expect(doc.displays.builtin.monitor).toBe('none');
    doc = mc.removeCard(p, doc, 'nubus_c');
    expect(mc.connectedDevice(doc)).toBe('builtin');
  });

  it('the first display card added to a machine with no screen gets the monitor', () => {
    const p = profile('pm9500');
    const doc = mc.addCard(p, mc.defaultDocument(p), 'mach64_gx');
    expect(mc.connectedDevice(doc)).toBe('pci_1');
    expect(mc.configWarnings(p, doc)).toEqual([]);
    expect(mc.configWarnings(p, mc.defaultDocument(p))).toHaveLength(1);
  });

  it('warns that Plus ROM revisions 1 and 2 cannot start from a hard disk', () => {
    const p = profile('plus');
    const doc = mc.defaultDocument(p);
    expect(mc.configWarnings(p, doc, '4d1f8172')).toEqual([]);
    expect(mc.configWarnings(p, doc, '4d1eeee1')).toHaveLength(1);
    expect(mc.configWarnings(p, doc, '4d1eeae1')).toHaveLength(1);
    const { doc: floppyOnly } = mc.dropImagelessDisks(p, doc, {});
    expect(mc.configWarnings(p, floppyOnly, '4d1eeee1')).toEqual([]);
  });
});

describe('the URL’s config=', () => {
  it('round-trips a document as base64url', () => {
    const doc = { model: 'iix', storage: [{ bay: bay(SCSI, 0), type: 'hd' }], note: 'é+/' };
    const enc = encodeConfigParam(doc);
    expect(enc).not.toMatch(/[+/=]/);
    expect(decodeConfigParam(enc)).toEqual(doc);
    expect(decodeConfigParam('not json')).toBeNull();
  });

  it('fdN on a position the default leaves empty puts a drive there', () => {
    const p = profile('iix');
    expect(urlConfig(p, { config: null, floppies: [{ slot: 'fd0', url: 'a' }] })).toBeNull();
    const doc = urlConfig(p, { config: null, floppies: [{ slot: 'fd1', url: 'a' }] }) as {
      floppies: Record<string, string>;
    };
    expect(doc.floppies).toEqual({
      'machine.floppy.drive[0]': 'hd',
      'machine.floppy.drive[1]': 'hd',
    });
    const given = { model: 'iix' };
    expect(urlConfig(p, { config: given, floppies: [{ slot: 'fd1', url: 'a' }] })).toBe(given);
  });
});

// A 9500 with the Symbios SCSI card on offer and the bus it brings in slot
// pci_2, as catalog.profile describes a PCI card's bus: a storage bus whose
// card_slot names the slot, and a card with scsi_bus.
const CARD_BUS = 'machine.board.pci_bridge[0].slot[2].card.bus';
const MESH = 'machine.board.pci_bridge[0].gc.scsi[1].bus';
function pm9500WithScsiCard(): MachineProfile {
  const p = profile('pm9500');
  const units = [0, 1, 2, 3, 4, 5, 6].map((u) => ({
    unit: u,
    bay: bay(CARD_BUS, u),
    label: `ID ${u}`,
    short: `ID ${u}`,
  }));
  p.storage.push({
    ...p.storage[0],
    path: CARD_BUS,
    label: 'SCSI card in PCI slot 2',
    units,
    reserved: [7],
    bays: [],
    startup: false,
    card_slot: 'pci_2',
  });
  p.cards.push({
    id: 'sym53c825',
    label: 'Symbios 53C825A SCSI card',
    class: 'scsi',
    fits: ['pci_1', 'pci_2', 'pci_3'],
    rom: null,
    status: 'ok',
    monitors: [],
    modes: {},
    options: [],
    scsi_bus: true,
  });
  return p;
}

describe('a PCI card that brings its own SCSI bus', () => {
  it('its bus is offered only while the card is in that slot', () => {
    const p = pm9500WithScsiCard();
    let doc = mc.defaultDocument(p);
    expect(mc.visibleBuses(p, doc).map((b) => b.path)).toEqual([MESH]);
    doc = mc.addCard(p, doc, 'sym53c825', 'pci_1');
    expect(mc.visibleBuses(p, doc).map((b) => b.path)).toEqual([MESH]);
    doc = mc.addCard(p, doc, 'sym53c825', 'pci_2');
    expect(mc.visibleBuses(p, doc).map((b) => b.path)).toEqual([MESH, CARD_BUS]);
  });

  it('removing the card takes its bus and the devices on it', () => {
    const p = pm9500WithScsiCard();
    let doc = mc.addCard(p, mc.defaultDocument(p), 'sym53c825', 'pci_2');
    doc = mc.addDevice(p, doc, CARD_BUS, 'hd', 0);
    doc = mc.addDevice(p, doc, CARD_BUS, 'cd', 3);
    expect(doc.storage.filter((d) => mc.deviceBus(p, d) === CARD_BUS)).toHaveLength(2);
    doc = mc.removeCard(p, doc, 'pci_2');
    expect(doc.storage.filter((d) => mc.deviceBus(p, d) === CARD_BUS)).toEqual([]);
    expect(mc.visibleBuses(p, doc).map((b) => b.path)).toEqual([MESH]);
  });

  it('a card without a bus leaves the storage alone when it goes', () => {
    const p = pm9500WithScsiCard();
    let doc = mc.addCard(p, mc.defaultDocument(p), 'mach64_gx', 'pci_3');
    const before = JSON.stringify(doc.storage);
    doc = mc.removeCard(p, doc, 'pci_3');
    expect(JSON.stringify(doc.storage)).toBe(before);
  });
});

// A drive menu offers only images of its bus's kind.
describe('diskSuitsBus', () => {
  it('keeps ProFile images at the ProFile port and Mac disks off it', () => {
    // The ProFile port's blanks are 'profile'; a SCSI or ATA bus's are 'hd'.
    const proFile = ['profile', 'profile'];
    const scsi = ['hd', 'hd'];
    expect(mc.diskSuitsBus(['hd', 'profile'], proFile)).toBe(true);
    expect(mc.diskSuitsBus(['hd'], proFile)).toBe(false);
    expect(mc.diskSuitsBus(['hd', 'profile'], scsi)).toBe(false);
    expect(mc.diskSuitsBus(['hd', 'cd'], scsi)).toBe(true);
    expect(mc.diskSuitsBus(['hd'], ['hd'])).toBe(true);
    // A bus that takes no blank disk (none listed) takes plain disks
    expect(mc.diskSuitsBus(['hd'], [])).toBe(true);
    // Not identified yet: offered.
    expect(mc.diskSuitsBus(undefined, proFile)).toBe(true);
  });
});
