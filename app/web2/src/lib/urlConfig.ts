// A URL boot's configuration parameters: edits to the configuration document.
//
// Besides its media, a URL that boots a machine can choose what the
// configuration dialog chooses -- any scalar option of the model's tree, and
// the screen -- by name:
//
//   ?rom=…&hd0=…&addressing=32&memory=32768&monitor=21in_rgb&mode=1152x870x8
//
// Each parameter is an edit applied with the dialog's own editors
// (lib/machineConfig.ts) to the document the boot would otherwise use (the
// URL's config=, else the model's default configuration), and machine.boot
// validates the result like any document.  Nothing here knows a machine: an
// option parameter is any option id the model's tree declares, matched
// against that tree's values, so an option the core adds is a URL parameter
// with no change here.
//
// - <option id>=<value>: a scalar option (memory, appletalk, addressing,
//   power_supplies, …).  The value is one of the option's value ids, or its
//   label ignoring case and spaces (`32-bit`, `32MB`).  `ram=` is `memory=`.
// - display=<device>: the display device the monitor is plugged into
//   (`builtin`, `nubus_9`, `pci_1`), on a machine with more than one.
// - monitor=<id>: the monitor on that device (`13in_rgb`, `21in_rgb`).
// - mode=<W>x<H>x<D> (or <W>x<H>, the deepest mode at that size): the
//   startup video mode.  Without monitor=, the device's monitors are searched
//   for it, the plugged-in one first.
// - storage=<bay>:<type>[,…]: the whole storage list, each device by its
//   bay's path, as the headless drive= spells an entry
//   (`storage=machine.board.grackle.heathrow.ata.channel[0].device[0]:hd`);
//   a SCSI CD-ROM drive may name its model
//   (`machine.scsi.bus.device[3]:cd@applecd600i`).
// - startup=<bay>[:<partition>] (or `none`): the startup device, and
//   on a machine whose firmware boots a partition (the G3) the volume's
//   partition number on that disk (files.identify's volumes).  Without it, a
//   storage= boots from its first hard disk, as the core picks.  A model
//   with no startup-device setting (the Plus) leaves it out.
// - nvram.<variable>=<value>: an Open Firmware variable, as setenv sets it
//   (`nvram.boot-command=0 bootr`, `nvram.use-nvramrc?=true`).
//
// Together these say everything config= says but the cards, so a link can
// be read and edited as text; config= is still the document they edit.
//
// A parameter that names nothing in the tree, or a value it does not offer,
// is reported and left out: the machine boots without that edit.

import type {
  ConfigDocument,
  ConfigOption,
  MachineProfile,
  StartupDevice,
  StorageDevice,
} from '@/bus/profile';
import * as mc from './machineConfig';

// Names the page reads for something else: the media and boot parameters
// (bus/urlMedia.ts), the audio latency (audio/latency.ts), the skin, the
// diagnostics switches (perf, debug), and the component gallery's.  They are never option names; a core option id that
// collided with one could not be set from a URL (tests/unit/urlConfig.test.ts
// keeps the trees clear of them).
const PAGE_PARAM =
  /^(rom|vrom|model|speed|audio_latency|cd|config|skin|perf|debug|gallery|story|variant|motion|view|(fd|hd)\d*)$/;

// The display edits' names.
const DISPLAY_PARAMS = ['display', 'monitor', 'mode'] as const;

// The edits of the document's list nodes, and the prefix of an NVRAM
// variable's name.
const STORAGE_PARAMS = ['storage', 'startup'] as const;
const NVRAM_PREFIX = 'nvram.';

// Other spellings of an option id.
const OPTION_ALIASES: Record<string, string> = { ram: 'memory' };

// The configuration edits a URL asks for, in the order given; names are
// lower case, aliases resolved.
export interface UrlConfigParams {
  options: Array<{ id: string; value: string; name: string }>;
  display: string | null;
  monitor: string | null;
  mode: string | null;
  storage: string | null;
  startup: string | null;
  // Open Firmware variables; the name as given (they are case-sensitive).
  nvram: Array<{ name: string; value: string }>;
}

export function emptyUrlConfigParams(): UrlConfigParams {
  return {
    options: [],
    display: null,
    monitor: null,
    mode: null,
    storage: null,
    startup: null,
    nvram: [],
  };
}

export function hasUrlConfigParams(p: UrlConfigParams): boolean {
  return (
    p.options.length > 0 ||
    p.nvram.length > 0 ||
    !!(p.display || p.monitor || p.mode || p.storage || p.startup)
  );
}

// Whether `name` (lower case) is a configuration parameter: not one the page
// reads for anything else.  Which option ids exist is the model's tree's to
// say, once the ROM has chosen the model (applyUrlConfig).
export function isUrlConfigParam(name: string): boolean {
  return !PAGE_PARAM.test(name);
}

// Record one configuration parameter (the first spelling of a name wins).
export function addUrlConfigParam(p: UrlConfigParams, rawName: string, value: string): void {
  const name = rawName.toLowerCase();
  if ((DISPLAY_PARAMS as readonly string[]).includes(name)) {
    const key = name as (typeof DISPLAY_PARAMS)[number];
    if (p[key] === null) p[key] = value;
    return;
  }
  if ((STORAGE_PARAMS as readonly string[]).includes(name)) {
    const key = name as (typeof STORAGE_PARAMS)[number];
    if (p[key] === null) p[key] = value;
    return;
  }
  if (name.startsWith(NVRAM_PREFIX)) {
    const variable = rawName.slice(NVRAM_PREFIX.length);
    if (!variable || p.nvram.some((v) => v.name === variable)) {
      console.warn(`[urlConfig] ignoring ${rawName}=`);
      return;
    }
    p.nvram.push({ name: variable, value });
    return;
  }
  const id = OPTION_ALIASES[name] ?? name;
  if (p.options.some((o) => o.id === id)) {
    console.warn(`[urlConfig] ignoring ${rawName}=: ${id} is already set`);
    return;
  }
  p.options.push({ id, value, name: rawName });
}

// Lower case, without spaces, so "32 MB" is "32mb".
function squash(s: string): string {
  return s.toLowerCase().replace(/\s+/g, '');
}

// The value id of `option` that `value` names, or null.
function optionValueId(option: ConfigOption, value: string): string | null {
  const v = value.trim();
  const byId = option.values.find((c) => c.id.toLowerCase() === v.toLowerCase());
  if (byId) return byId.id;
  const byLabel = option.values.find((c) => squash(c.label) === squash(v));
  return byLabel ? byLabel.id : null;
}

// storage=: "<bay>:<type>" entries, the bay by its path as the tree's units
// list it, separated by commas (or by semicolons, as the headless drive=
// separates them); a type "cd@<model>" names a CD-ROM drive's model.
// Returns the list, or why it is not one; the core checks the units, their
// sharing and the model.
function parseStorage(profile: MachineProfile, s: string): StorageDevice[] | string {
  const out: StorageDevice[] = [];
  for (const raw of s.split(/[,;]/)) {
    const e = raw.trim();
    if (!e) continue;
    const m = /^([^:\s]+):([^:@\s]+)(?:@([^:\s]+))?$/.exec(e);
    if (!m) return `${e} is not <bay>:<type>`;
    const at = mc.locateBay(profile, m[1]);
    if (!at) return `${profile.name} has no bay ${m[1]}`;
    const type = at.bus.accepts.find((a) => a.id.toLowerCase() === m[2].toLowerCase());
    if (!type) return `${at.bus.label} takes ${at.bus.accepts.map((a) => a.id).join(', ')}`;
    const device: StorageDevice = { bay: at.unit.bay, type: type.id };
    if (m[3]) device.model = m[3].toLowerCase(); // the core checks the drive model exists
    out.push(device);
  }
  return out;
}

// The part of a link that names a drive by a bus id and a unit
// ("ata0:0:hd", startup "ata0:0", a config= document's `bus`), or null.
// Links have to name it by its bay's path, which always has a dot, and such a
// link cannot put its disks where it means to.
export function busNamedDrive(
  params: UrlConfigParams,
  config: Record<string, unknown> | null,
): string | null {
  const entry = (params.storage ?? '').split(/[,;]/).find((e) => /^\s*[^:\s.]+:\d+:/.test(e));
  if (entry) return `storage=${entry.trim()}`;
  if (/^\s*[^:\s.]+:\d+/.test(params.startup ?? '')) return `startup=${params.startup!.trim()}`;
  const storage = Array.isArray(config?.storage) ? config.storage : [];
  const named = [...storage, config?.startup].some(
    (d) => d !== null && typeof d === 'object' && 'bus' in d,
  );
  return named ? 'config=' : null;
}

// startup=: "<bay>[:<partition>]", a bay of the tree, or "none" for no
// startup device; undefined when it is neither.
function parseStartup(profile: MachineProfile, s: string): StartupDevice | null | undefined {
  if (s.trim().toLowerCase() === 'none') return null;
  const m = /^\s*([^:\s]+)(?::(\d+))?\s*$/.exec(s);
  if (!m || !mc.locateBay(profile, m[1])) return undefined;
  return m[2] === undefined ? { bay: m[1] } : { bay: m[1], partition: Number(m[2]) };
}

// "1152x870x8" → [1152, 870, 8]; "1152x870" → [1152, 870, null]; else null.
function parseMode(s: string): [number, number, number | null] | null {
  const m = /^\s*(\d+)\s*[x×]\s*(\d+)\s*(?:[x×]\s*(\d+))?\s*$/i.exec(s);
  if (!m) return null;
  return [Number(m[1]), Number(m[2]), m[3] === undefined ? null : Number(m[3])];
}

// The mode id among `ids` that `want` names: the exact one, or for a size
// alone the deepest at that size.
function pickMode(ids: string[], want: [number, number, number | null]): string | null {
  let best: string | null = null;
  let bestDepth = -1;
  for (const id of ids) {
    const m = parseMode(id);
    if (!m || m[0] !== want[0] || m[1] !== want[1] || m[2] === null) continue;
    if (want[2] !== null) {
      if (m[2] === want[2]) return id;
    } else if (m[2] > bestDepth) {
      best = id;
      bestDepth = m[2];
    }
  }
  return best;
}

// A document the edits can work on: the default configuration, or `base` (a
// URL's config=, which may leave nodes out to mean "the default") with just
// the nodes the edits read filled in -- options, and the cards and displays
// the screen edits look at.  Every other node it leaves out stays out, so
// the core still derives it from what `base` did say (its startup device
// from its storage); displays are filled only along with the cards, so a
// config= that chose its own cards keeps "displays follow the cards".
function editable(profile: MachineProfile, base: Record<string, unknown> | null): ConfigDocument {
  const defaults = mc.defaultDocument(profile);
  if (!base) return defaults;
  const doc = JSON.parse(JSON.stringify(base)) as Record<string, unknown>;
  doc.options ??= {};
  if (!('cards' in doc)) {
    doc.cards = defaults.cards;
    doc.displays ??= defaults.displays;
  }
  doc.displays ??= {};
  return doc as unknown as ConfigDocument;
}

// Apply a URL's configuration parameters to the document the boot would use
// (`base`: config= or the floppy fix-up's document, null for the default).
// Returns the document to boot (`base` itself when nothing applied) and what
// was left out, each as a sentence for the page to show.
export function applyUrlConfig(
  profile: MachineProfile,
  base: Record<string, unknown> | null,
  params: UrlConfigParams,
): { config: Record<string, unknown> | null; warnings: string[] } {
  const warnings: string[] = [];
  if (!hasUrlConfigParams(params)) return { config: base, warnings };
  let doc = editable(profile, base);
  let changed = false;

  // Scalar options: whatever the model's tree declares.
  for (const p of params.options) {
    const option = profile.options.find((o) => o.id === p.id);
    if (!option) {
      // Not this model's: an option another model has, or a parameter for
      // someone else (a tracking tag).  Nothing to say to the user.
      console.warn(`[urlConfig] ${p.name}=: ${profile.name} has no such option`);
      continue;
    }
    const id = optionValueId(option, p.value);
    if (id === null) {
      const values = option.values.map((v) => v.label).join(', ');
      warnings.push(`${p.name}=${p.value}: ${option.label} is one of ${values}`);
      continue;
    }
    doc = mc.setOption(profile, doc, option.id, id);
    changed = true;
  }

  // Storage and the startup device.
  if (params.storage !== null) {
    const parsed = parseStorage(profile, params.storage);
    if (typeof parsed === 'string') warnings.push(`storage=${params.storage}: ${parsed}`);
    else {
      doc.storage = parsed;
      // The default's startup device may be gone; the core points the
      // startup record at the new list's first hard disk.
      if (params.startup === null) delete (doc as Partial<ConfigDocument>).startup;
      changed = true;
    }
  }
  if (params.startup !== null) {
    const parsed = parseStartup(profile, params.startup);
    if (parsed === undefined)
      warnings.push(`startup=${params.startup}: a startup device is <bay>[:<partition>], or none`);
    else if (!profile.storage.some((b) => b.startup)) {
      // No startup-device setting (the Plus's ROM boots the highest SCSI
      // ID): nothing to set, and the core would ignore it.
      if (parsed !== null)
        warnings.push(`startup=${params.startup}: ${profile.name} has no startup device setting`);
    } else {
      doc.startup = parsed;
      changed = true;
    }
  }

  // Open Firmware variables: the core checks them against the firmware's.
  if (params.nvram.length > 0) {
    const d = doc as ConfigDocument & { nvram?: Record<string, unknown> };
    d.nvram = { ...(d.nvram ?? {}) };
    for (const v of params.nvram) d.nvram[v.name] = v.value;
    changed = true;
  }

  // The screen: which device, which monitor, which startup mode.
  if (params.display || params.monitor || params.mode) {
    const devices = mc.displayDevices(profile, doc);
    let deviceId = mc.connectedDevice(doc);
    if (params.display) {
      const want = params.display.toLowerCase();
      const dev = devices.find((d) => d.id.toLowerCase() === want);
      if (!dev) {
        const ids = devices.map((d) => d.id).join(', ');
        warnings.push(
          ids
            ? `display=${params.display}: this configuration's displays are ${ids}`
            : `display=${params.display}: this configuration has no display`,
        );
      } else if (dev.id !== deviceId) {
        doc = mc.connectTo(profile, doc, dev.id);
        deviceId = dev.id;
        changed = true;
      }
    }
    if (!deviceId && devices.length > 0 && (params.monitor || params.mode)) {
      doc = mc.connectTo(profile, doc, devices[0].id);
      deviceId = devices[0].id;
      changed = true;
    }
    const device = devices.find((d) => d.id === deviceId);
    if (!device) {
      if (params.monitor || params.mode)
        warnings.push('monitor= / mode=: this configuration has no display');
    } else {
      const plugged = (): string => doc.displays[device.id]?.monitor ?? mc.NO_MONITOR;
      const monitorLabel = (id: string): string =>
        profile.monitors.find((m) => m.id === id)?.label ?? id;
      let monitorOk = true;
      if (params.monitor) {
        const want = params.monitor.toLowerCase();
        const monitor = device.monitors.find(
          (m) =>
            m !== mc.NO_MONITOR &&
            (m.toLowerCase() === want || squash(monitorLabel(m)) === squash(params.monitor!)),
        );
        if (!monitor) {
          monitorOk = false;
          const ids = device.monitors.filter((m) => m !== mc.NO_MONITOR).join(', ');
          warnings.push(`monitor=${params.monitor}: ${device.label} takes ${ids}`);
        } else if (monitor !== plugged()) {
          doc = mc.setMonitor(doc, device.id, monitor);
          changed = true;
        }
      }
      if (params.mode) {
        const want = parseMode(params.mode);
        // The monitors to look in: the one asked for, else the plugged-in
        // one first and then the rest of the device's.
        const current = plugged();
        const order = params.monitor
          ? monitorOk
            ? [current]
            : []
          : [current, ...device.monitors.filter((m) => m !== current && m !== mc.NO_MONITOR)];
        let found: { monitor: string; mode: string } | null = null;
        for (const m of want ? order : []) {
          const mode = pickMode(
            (device.modes[m] ?? []).map((c) => c.id),
            want!,
          );
          if (mode) {
            found = { monitor: m, mode };
            break;
          }
        }
        if (!found) {
          const offered = (device.modes[current] ?? []).map((c) => c.id).join(', ');
          warnings.push(
            want
              ? `mode=${params.mode}: ${monitorLabel(current)} on ${device.label} offers ${offered || 'no modes'}`
              : `mode=${params.mode}: a mode is <width>x<height>[x<depth>]`,
          );
        } else {
          if (found.monitor !== current) doc = mc.setMonitor(doc, device.id, found.monitor);
          doc = mc.setMode(doc, device.id, found.mode);
          changed = true;
        }
      }
    }
  }

  return { config: changed ? (doc as unknown as Record<string, unknown>) : base, warnings };
}
