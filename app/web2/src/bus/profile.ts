// The one reader of `catalog.profile(id)` and `catalog.default_config(id)`.
//
// The core publishes each model's configuration space as one tree -- options,
// floppy drives and storage buses (each named by its canonical object path,
// as is every bay a document names), expansion slots, the cards that fit them,
// the display devices and the monitors they take -- with every label
// already written, and the default configuration as a document that
// mirrors the tree node by node (src/machines/machine_config.c).  This file
// owns the shape and memoises it per model for the session.  A card's
// availability follows the ROMs uploaded, so the cache is dropped when the
// stored ROM set changes (clearProfileCache).

import { gsEval, isGsObject } from './emulator';

// One choice: an id the document carries and the label the core wrote.
export interface Choice {
  id: string;
  label: string;
  detail?: string;
}

// A scalar option (memory, AppleTalk, power supplies, a card's video memory).
export interface ConfigOption {
  id: string;
  label: string;
  detail?: string;
  kind: 'choice';
  values: Choice[];
  default: string;
  requires?: { value: string; option: string; not: string };
}

// A floppy drive position: the drive types it takes ("none" where the
// position can be empty).  It is named by its drive's path, the key the
// document's `floppies` uses.
export interface FloppyPosition {
  path: string; // "machine.floppy.drive[0]"
  label: string;
  types: Choice[];
  default: string;
}

// A unit a storage device may use: its bay's path (what the document names a
// device by), with the position text the core composed ("ID 0 · Internal
// hard disk bay", "Master") and its short form without the bay ("ID 0"), for
// a narrow unit menu.
export interface StorageUnit {
  unit: number;
  bay: string; // "machine.scsi.bus.device[0]"
  label: string;
  short?: string;
}

// A physical bay of a bus, by unit and its name ("Internal hard disk bay").
export interface StorageBay {
  unit: number;
  label: string;
}

export interface StorageBus {
  path: string; // the bus's canonical path ("machine.scsi.bus"; the ProFile port's: its bay's)
  label: string;
  detail?: string;
  kind: string;
  width?: string;
  units: StorageUnit[];
  reserved: number[];
  shares_units_with: string[]; // the paths of buses in the same ID space
  external_connector: boolean;
  bays: StorageBay[];
  accepts: Choice[]; // device types: hd, cd
  startup: boolean; // the startup record can name a device here
  mac_os_x: boolean; // Mac OS X starts from a disk here
  // The blank hard disks its drives take: the files.* method that creates
  // one (with `arg`), and the new file's name stem and extension.
  blank_disks: BlankDisk[];
  // A PCI card's bus: it exists only while the slot of this id holds a card
  // that brings one (Card.scsi_bus).  Absent on the board's own buses.
  card_slot?: string;
}

// One blank disk a bus's drives take: files.create(path, kind, size).
export interface BlankDisk {
  label: string;
  kind: string;
  size: number;
  name: string;
  ext: string;
}

export interface Slot {
  id: string;
  label: string;
  detail?: string;
  bus: string;
  kind: string;
  excludes: string[];
  fill_order: number;
  // A slot an option's value adds (the Centris 660AV's NuBus adapter): it
  // exists only while that option has that value.
  requires?: { option: string; value: string };
}

export interface Card {
  id: string;
  label: string;
  detail?: string;
  class: string;
  fits: string[];
  rom: { kind: string; substitute: boolean } | null;
  status: 'ok' | 'substitute' | 'unavailable';
  reason?: string;
  // A NuBus card's substitute-ROM variant (`<card>_generic`) names its card.
  variant_of?: string;
  monitors: string[];
  // Startup video modes per monitor ("WxHxD" ids, labels from the core).
  modes: Record<string, Choice[]>;
  options: ConfigOption[];
  // The card brings a SCSI bus of its own (the storage bus whose card_slot
  // is its slot).
  scsi_bus: boolean;
}

export interface BuiltinDisplay {
  id: 'builtin';
  label: string;
  detail?: string;
  monitors: string[];
  default_monitor: string;
  modes: Record<string, Choice[]>;
  options: ConfigOption[];
}

export interface Monitor {
  id: string;
  label: string;
  width: number;
  height: number;
}

// The configuration document machine.boot's config= takes.  A device is
// named by its bay's path, as the tree's units list it.
export interface StorageDevice {
  bay: string; // "machine.scsi.bus.device[0]"
  type: string; // "hd" | "cd"
  model?: string; // a SCSI CD-ROM drive's model id ("applecd600i"); absent = the profile's
}

export interface CardEntry {
  slot: string;
  card: string;
  options: Record<string, string>;
}

export interface DisplayEntry {
  monitor: string;
  mode?: string;
}

// The startup device: a device's bay, and the startup volume's partition
// number on that disk (files.identify's volumes), when one is chosen.
export interface StartupDevice {
  bay: string;
  partition?: number;
}

export interface ConfigDocument {
  model: string;
  options: Record<string, string>;
  floppies: Record<string, string>; // drive type by floppy drive path
  storage: StorageDevice[];
  startup: StartupDevice | null;
  cards: CardEntry[];
  displays: Record<string, DisplayEntry>;
}

export interface MachineProfile {
  id: string;
  name: string;
  freq: number;
  // Derived capability probe: the typed facts the UI reads instead of
  // guessing from the model name.
  capabilities: {
    cpu?: { model?: number; address_bits?: number; fpu?: boolean };
    mmu?: { present?: boolean; kind?: string };
    nubus?: boolean;
    pci?: boolean;
    video_in?: boolean;
    audio_in?: boolean;
    aux_cpus?: Array<{ name?: string; arch?: string; freq?: number }>;
    realtime_default?: boolean;
  };
  options: ConfigOption[];
  floppies: FloppyPosition[];
  storage: StorageBus[];
  slots: Slot[];
  cards: Card[];
  displays: { builtin: BuiltinDisplay | null; max_connected: number };
  monitors: Monitor[];
  defaults: ConfigDocument;
}

const cache = new Map<string, Promise<MachineProfile | null>>();

// The profile of `model`, or null when the core does not know it.  Memoised
// per session; a failed lookup is not cached, so a retry can succeed.
export function getProfile(model: string): Promise<MachineProfile | null> {
  const hit = cache.get(model);
  if (hit) return hit;
  const p = (async () => {
    const r = await gsEval('catalog.profile', [model]);
    if (!isGsObject(r)) return null;
    return normalise(r as Partial<MachineProfile>);
  })();
  cache.set(model, p);
  void p.then((v) => {
    if (!v) cache.delete(model);
  });
  return p;
}

// The running machine's profile, or null with no machine.
export async function getActiveProfile(): Promise<MachineProfile | null> {
  const id = await gsEval('machine.id');
  return typeof id === 'string' && id ? getProfile(id) : null;
}

// Forget every cached profile: tests, and an upload that changes which card
// ROMs are present (a card's status is the core's answer to that).
export function clearProfileCache(): void {
  cache.clear();
}

// An empty document for a model (what normalise fills a missing one with).
function emptyDocument(model: string): ConfigDocument {
  return {
    model,
    options: {},
    floppies: {},
    storage: [],
    startup: null,
    cards: [],
    displays: {},
  };
}

// Fill the arrays and maps a consumer iterates, so no caller needs `?? []`.
function normalise(r: Partial<MachineProfile>): MachineProfile {
  const id = r.id ?? '';
  const d = (r.defaults ?? {}) as Partial<ConfigDocument>;
  return {
    id,
    name: r.name ?? '',
    freq: r.freq ?? 0,
    capabilities: r.capabilities ?? {},
    options: r.options ?? [],
    floppies: r.floppies ?? [],
    storage: (r.storage ?? []).map((b) => ({
      ...b,
      units: b.units ?? [],
      reserved: b.reserved ?? [],
      shares_units_with: b.shares_units_with ?? [],
      bays: b.bays ?? [],
      accepts: b.accepts ?? [],
      blank_disks: b.blank_disks ?? [],
      startup: b.startup === true,
      mac_os_x: b.mac_os_x === true,
      external_connector: b.external_connector === true,
      card_slot: b.card_slot ?? undefined,
    })),
    slots: (r.slots ?? []).map((s) => ({ ...s, excludes: s.excludes ?? [] })),
    cards: (r.cards ?? []).map((c) => ({
      ...c,
      fits: c.fits ?? [],
      monitors: c.monitors ?? [],
      modes: c.modes ?? {},
      options: c.options ?? [],
      rom: c.rom ?? null,
      status: c.status ?? 'ok',
      scsi_bus: c.scsi_bus === true,
    })),
    displays: {
      builtin: r.displays?.builtin
        ? {
            ...r.displays.builtin,
            monitors: r.displays.builtin.monitors ?? [],
            modes: r.displays.builtin.modes ?? {},
            options: r.displays.builtin.options ?? [],
          }
        : null,
      max_connected: r.displays?.max_connected ?? 1,
    },
    monitors: r.monitors ?? [],
    defaults: {
      ...emptyDocument(id),
      ...d,
      storage: d.storage ?? [],
      cards: (d.cards ?? []).map((c) => ({ ...c, options: c.options ?? {} })),
      displays: d.displays ?? {},
      options: d.options ?? {},
      floppies: d.floppies ?? {},
      startup: d.startup ?? null,
    },
  };
}

// The models the core can build, in its registry order (catalog.models);
// null when it does not answer with a list.
export async function catalogModels(): Promise<string[] | null> {
  const order = await gsEval('catalog.models').catch(() => null);
  return Array.isArray(order) ? order.filter((m): m is string => typeof m === 'string') : null;
}

// A family of models, as the Model menu groups them: its heading and its
// model ids, oldest first.
export interface ModelFamily {
  label: string;
  models: string[];
}

// The models grouped by family, families in menu order (catalog.families);
// null when the core does not answer with a list.
export async function catalogFamilies(): Promise<ModelFamily[] | null> {
  const fams = await gsEval('catalog.families').catch(() => null);
  if (!Array.isArray(fams)) return null;
  return fams
    .filter((f): f is { label: unknown; models: unknown } => !!f && typeof f === 'object')
    .map((f) => ({
      label: typeof f.label === 'string' ? f.label : '',
      models: Array.isArray(f.models)
        ? f.models.filter((m): m is string => typeof m === 'string')
        : [],
    }));
}

// A model's name as the UI shows it ("Macintosh Plus"), for notices; its
// id when the core does not know it.
export async function modelName(id: string): Promise<string> {
  const p = await getProfile(id).catch(() => null);
  return p?.name ?? id;
}
