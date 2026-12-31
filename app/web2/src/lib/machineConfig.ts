// Editing a configuration document against its machine-description tree.
//
// Pure functions over bus/profile.ts's types: the dialog renders the tree
// and calls these to change the document.  Nothing here knows a machine, a
// bus or a card -- every fact comes from the tree (which slots exist, what
// fits them, which units are free, what each thing is called), so a new
// machine or card needs no change here.

import type {
  Card,
  Choice,
  ConfigDocument,
  ConfigOption,
  MachineProfile,
  Slot,
  StartupDevice,
  StorageBus,
  StorageDevice,
  StorageUnit,
} from '@/bus/profile';

// The document id of the built-in display device.
export const BUILTIN = 'builtin';
// The monitor an unplugged port senses.
export const NO_MONITOR = 'none';

// A deep copy, so an edit never mutates the profile's defaults.
export function cloneDocument(doc: ConfigDocument): ConfigDocument {
  return JSON.parse(JSON.stringify(doc)) as ConfigDocument;
}

// The model's default configuration, ready to edit.
export function defaultDocument(profile: MachineProfile): ConfigDocument {
  return cloneDocument(profile.defaults);
}

// The model's defaults for an unedited document `doc` whose profile has
// changed under it (a card ROM was stored or deleted).  A card on Apple's ROM
// and the same card on the generic one are two cards, and so are the values
// of an option: what `doc` shows stays chosen while it is still offered, and
// only the user changes it.
export function refreshedDefaults(profile: MachineProfile, doc: ConfigDocument): ConfigDocument {
  const next = defaultDocument(profile);
  const base = (id: string) => card(profile, id)?.variant_of ?? id;
  for (const c of next.cards) {
    const shown = doc.cards.find((x) => x.slot === c.slot);
    if (!shown || shown.card === c.card) continue;
    if (!card(profile, shown.card) || base(shown.card) !== base(c.card)) continue;
    c.card = shown.card;
    if (doc.displays[c.slot]) next.displays[c.slot] = { ...doc.displays[c.slot] };
  }
  for (const o of profile.options) {
    const shown = doc.options[o.id];
    if (shown !== undefined && o.values.some((v) => v.id === shown)) next.options[o.id] = shown;
  }
  return next;
}

// --- Options --------------------------------------------------------------

// The options worth a row: those with a choice to make.
export function visibleOptions(options: ConfigOption[]): ConfigOption[] {
  return options.filter((o) => o.values.length > 1);
}

// An option's value in the document, else its default.
export function optionValue(doc: ConfigDocument, option: ConfigOption): string {
  return doc.options[option.id] ?? option.default;
}

// Set option `id`.  A card in a slot the new value takes away (a slot an
// option's value adds, Slot.requires) goes with it.
export function setOption(
  profile: MachineProfile,
  doc: ConfigDocument,
  id: string,
  value: string,
): ConfigDocument {
  let next = cloneDocument(doc);
  next.options[id] = value;
  for (const s of profile.slots) {
    if (!slotPresent(profile, next, s) && next.cards.some((c) => c.slot === s.id))
      next = removeCard(profile, next, s.id);
  }
  return next;
}

// --- Floppies -------------------------------------------------------------

// The drive type of floppy position `path` (its drive's path).
export function setFloppy(doc: ConfigDocument, path: string, type: string): ConfigDocument {
  const next = cloneDocument(doc);
  next.floppies[path] = type;
  return next;
}

// --- Storage --------------------------------------------------------------
//
// The document names a device by its bay's path; the tree lists every unit
// of every bus with its bay, so a bay is a (bus, unit) of the tree.  The
// dialog works by bus (a bus's path) and unit.

export function storageBus(profile: MachineProfile, path: string): StorageBus | undefined {
  return profile.storage.find((b) => b.path === path);
}

// The bus and unit whose bay is `bay`, or undefined for no bay of the tree.
export function locateBay(
  profile: MachineProfile,
  bay: string,
): { bus: StorageBus; unit: StorageUnit } | undefined {
  for (const bus of profile.storage) {
    const unit = bus.units.find((u) => u.bay === bay);
    if (unit) return { bus, unit };
  }
  return undefined;
}

// The bay of unit `unit` of the bus at `bus`, or undefined.
export function bayOf(profile: MachineProfile, bus: string, unit: number): string | undefined {
  return storageBus(profile, bus)?.units.find((u) => u.unit === unit)?.bay;
}

// The bus a device is on (its path), and its unit there.
export function deviceBus(profile: MachineProfile, d: { bay: string }): string | undefined {
  return locateBay(profile, d.bay)?.bus.path;
}
export function deviceUnit(profile: MachineProfile, d: { bay: string }): number {
  return locateBay(profile, d.bay)?.unit.unit ?? -1;
}

// Whether the card in slot `slot` brings a SCSI bus of its own.
function slotHasCardBus(profile: MachineProfile, doc: ConfigDocument, slot: string): boolean {
  return doc.cards.some((e) => e.slot === slot && card(profile, e.card)?.scsi_bus === true);
}

// The buses a device can go on in this configuration: the board's own,
// and a PCI card's bus while its slot holds a card that brings one.
export function visibleBuses(profile: MachineProfile, doc: ConfigDocument): StorageBus[] {
  return profile.storage.filter((b) => !b.card_slot || slotHasCardBus(profile, doc, b.card_slot));
}

// The position text the core composed for (bus, unit), in its short form
// ("ID 0", not "ID 0 · Internal hard disk bay"): the dialog names units by
// number alone.
export function positionLabel(profile: MachineProfile, bus: string, unit: number): string {
  const u = storageBus(profile, bus)?.units.find((x) => x.unit === unit);
  return u?.short ?? u?.label ?? `${unit}`;
}

// A device type's label, as the bus names it.
export function deviceTypeLabel(profile: MachineProfile, bus: string, type: string): string {
  return storageBus(profile, bus)?.accepts.find((a) => a.id === type)?.label ?? type;
}

// A device's type label, as its bus names it.
export function deviceLabel(profile: MachineProfile, d: StorageDevice): string {
  return deviceTypeLabel(profile, deviceBus(profile, d) ?? '', d.type);
}

// The buses that share one ID space with `bus` (itself included).
function idSpace(profile: MachineProfile, bus: string): string[] {
  const out = new Set([bus]);
  for (const b of profile.storage) {
    if (b.path === bus) b.shares_units_with.forEach((s) => out.add(s));
    if (b.shares_units_with.includes(bus)) out.add(b.path);
  }
  return [...out];
}

// The units of `bus` a device may take: every unit not used by another
// device on that bus or on a bus sharing its ID space.  `except` is the
// index of a device being moved, whose own unit stays available.
export function freeUnits(
  profile: MachineProfile,
  doc: ConfigDocument,
  bus: string,
  except = -1,
): StorageUnit[] {
  const b = storageBus(profile, bus);
  if (!b) return [];
  const space = idSpace(profile, bus);
  const used = new Set<number>();
  doc.storage.forEach((d, i) => {
    const at = locateBay(profile, d.bay);
    if (i !== except && at && space.includes(at.bus.path)) used.add(at.unit.unit);
  });
  return b.units.filter((u) => !used.has(u.unit));
}

// Where a newly added device of `type` goes on `bus`: the unit the default
// configuration gives that type if free, else the lowest free bay, else the
// lowest free unit.  Null when the bus is full.
export function defaultUnit(
  profile: MachineProfile,
  doc: ConfigDocument,
  bus: string,
  type: string,
): number | null {
  const free = freeUnits(profile, doc, bus);
  if (!free.length) return null;
  const preferred = profile.defaults.storage.find(
    (d) => deviceBus(profile, d) === bus && d.type === type,
  );
  const unit = preferred ? deviceUnit(profile, preferred) : -1;
  if (preferred && free.some((u) => u.unit === unit)) return unit;
  const bays = storageBus(profile, bus)?.bays ?? [];
  const bay = free.find((u) => bays.some((y) => y.unit === u.unit));
  return (bay ?? free[0]).unit;
}

// Add a device; the startup device stays where it was (or, with none yet,
// becomes the first hard disk).
export function addDevice(
  profile: MachineProfile,
  doc: ConfigDocument,
  bus: string,
  type: string,
  unit?: number,
): ConfigDocument {
  const at = unit ?? defaultUnit(profile, doc, bus, type);
  const bay = at === null ? undefined : bayOf(profile, bus, at);
  if (!bay) return doc;
  const next = cloneDocument(doc);
  next.storage.push({ bay, type });
  if (!next.startup) next.startup = firstStartupDevice(profile, next);
  return next;
}

// Remove device `index`.  Removing the startup device moves the choice to
// the first remaining hard disk, else to "no default".
export function removeDevice(
  profile: MachineProfile,
  doc: ConfigDocument,
  index: number,
): ConfigDocument {
  const next = cloneDocument(doc);
  const [gone] = next.storage.splice(index, 1);
  if (gone && next.startup && next.startup.bay === gone.bay)
    next.startup = firstStartupDevice(profile, next);
  return next;
}

// Move device `index` to another unit of its bus.
export function setDeviceUnit(
  profile: MachineProfile,
  doc: ConfigDocument,
  index: number,
  unit: number,
): ConfigDocument {
  const d = doc.storage[index];
  const bus = d ? deviceBus(profile, d) : undefined;
  const bay = bus ? bayOf(profile, bus, unit) : undefined;
  if (!d || !bay) return doc;
  const next = cloneDocument(doc);
  const wasStartup = !!next.startup && next.startup.bay === d.bay;
  next.storage[index].bay = bay;
  if (wasStartup && next.startup) next.startup = { ...next.startup, bay };
  return next;
}

// A Mac OS volume of a hard disk image, as files.identify's volumes report it: its
// partition number on the disk as attached, its name, its filesystem, and
// whether its partition carries PowerPC boot code (Mac OS X's BootX).
export interface DiskPartition {
  partition: number;
  name: string;
  filesystem: string;
  powerpc_booter: boolean;
}

export interface StartupChoice extends StartupDevice {
  label: string;
}

// The devices the startup record can name: hard disks and CD-ROM drives on
// a bus whose record can name them.  A hard disk whose volumes are known
// (`partitions`, by bay) is one choice per volume, by name.
export function startupChoices(
  profile: MachineProfile,
  doc: ConfigDocument,
  partitions: Record<string, DiskPartition[]> = {},
): StartupChoice[] {
  return doc.storage
    .filter((d) => locateBay(profile, d.bay)?.bus.startup)
    .flatMap((d) => {
      const label = `${deviceLabel(profile, d)} · ${storageLabel(profile, d)}`;
      const parts = d.type === 'hd' ? (partitions[positionKey(d)] ?? []) : [];
      if (parts.length === 0) return [{ bay: d.bay, label }];
      return parts.map((p) => ({
        bay: d.bay,
        partition: p.partition,
        label: `${label} · ${p.name}`,
      }));
    });
}

// The key a startup choice is selected under: its bay, and its partition
// when it names one ("<bay>:3").
export function startupKey(s: StartupDevice): string {
  return s.partition ? `${positionKey(s)}:${s.partition}` : positionKey(s);
}

// The volume a disk starts up from when none is chosen: the one with
// PowerPC boot code (Mac OS X on a G3), else the first.
export function defaultStartupPartition(parts: DiskPartition[]): number | undefined {
  return (parts.find((p) => p.powerpc_booter) ?? parts[0])?.partition;
}

// What keeps the chosen startup volume from starting, or null.  Open
// Firmware's SCSI driver cannot read a disk here, so on a model with ATA
// buses a volume with PowerPC boot code (Mac OS X) starts from those only.
export function startupWarning(
  profile: MachineProfile,
  doc: ConfigDocument,
  partitions: Record<string, DiskPartition[]>,
): string | null {
  const s = doc.startup;
  const bus = s && locateBay(profile, s.bay)?.bus;
  if (!s?.partition || !bus || bus.kind === 'ata') return null;
  if (!profile.storage.some((b) => b.kind === 'ata')) return null;
  const volume = partitions[positionKey(s)]?.find((p) => p.partition === s.partition);
  if (!volume?.powerpc_booter) return null;
  return 'Mac OS X starts from an ATA disk only. Add a hard disk on an ATA bus and choose this image there.';
}

// Keep the startup device's partition one its disk has: with the disk's
// volumes known, a missing or stale partition becomes the disk's default;
// a disk known to have none names none; a disk not looked at yet keeps what
// the document says.  Returns `doc` itself when nothing changes.
export function settleStartupPartition(
  doc: ConfigDocument,
  partitions: Record<string, DiskPartition[]>,
): ConfigDocument {
  const s = doc.startup;
  if (!s) return doc;
  const parts = partitions[positionKey(s)];
  if (!parts) return doc;
  const want = parts.some((p) => p.partition === s.partition)
    ? s.partition
    : defaultStartupPartition(parts);
  if (want === s.partition) return doc;
  const next = cloneDocument(doc);
  next.startup = want ? { bay: s.bay, partition: want } : { bay: s.bay };
  return next;
}

// A device's place as a sentence fragment: "SCSI ID 0", the bus named only
// when the machine has several.
export function storageLabel(profile: MachineProfile, d: StorageDevice): string {
  const at = locateBay(profile, d.bay);
  if (!at) return d.bay;
  const pos = at.unit.short ?? at.unit.label;
  if (profile.storage.length < 2) return pos;
  return `${at.bus.label} ${pos}`;
}

// The first hard disk the startup record can name, else null ("no default").
function firstStartupDevice(profile: MachineProfile, doc: ConfigDocument): StartupDevice | null {
  const hd = doc.storage.find((d) => d.type === 'hd' && locateBay(profile, d.bay)?.bus.startup);
  return hd ? { bay: hd.bay } : null;
}

export function setStartup(doc: ConfigDocument, startup: StartupDevice | null): ConfigDocument {
  const next = cloneDocument(doc);
  next.startup = startup;
  return next;
}

// --- Expansion cards -----------------------------------------------------

export function card(profile: MachineProfile, id: string): Card | undefined {
  return profile.cards.find((c) => c.id === id);
}

export function slotLabel(profile: MachineProfile, id: string): string {
  return profile.slots.find((s) => s.id === id)?.label ?? id;
}

// Whether `slot` exists with the document's options: a slot an option's
// value adds needs that value.
function slotPresent(profile: MachineProfile, doc: ConfigDocument, slot: Slot): boolean {
  if (!slot.requires) return true;
  const o = profile.options.find((x) => x.id === slot.requires?.option);
  const v = doc.options[slot.requires.option] ?? o?.default;
  return v === slot.requires.value;
}

// Slots that exist, no card occupies and no occupied slot excludes.
function slotIsFree(profile: MachineProfile, doc: ConfigDocument, slotId: string): boolean {
  const cards = doc.cards;
  if (cards.some((c) => c.slot === slotId)) return false;
  const slot = profile.slots.find((s) => s.id === slotId);
  if (!slot || !slotPresent(profile, doc, slot)) return false;
  return !cards.some((c) => slot.excludes.includes(c.slot));
}

// The free slots card `id` fits, in Apple's fill order.
export function freeSlotsFor(
  profile: MachineProfile,
  doc: ConfigDocument,
  id: string,
): Array<{ id: string; label: string }> {
  const c = card(profile, id);
  if (!c) return [];
  return profile.slots
    .filter((s) => c.fits.includes(s.id) && slotIsFree(profile, doc, s.id))
    .sort((a, b) => a.fill_order - b.fill_order)
    .map((s) => ({ id: s.id, label: s.label }));
}

// The cards that could be added now: every card with a free slot it fits.
export function addableCards(profile: MachineProfile, doc: ConfigDocument): Card[] {
  return profile.cards.filter((c) => freeSlotsFor(profile, doc, c.id).length > 0);
}

// Add card `id`, in `slot` or the first free slot it fits.  A display card
// joins the display devices unplugged: adding a card never moves the
// monitor (D6) -- unless nothing has it, when the new card gets it.
export function addCard(
  profile: MachineProfile,
  doc: ConfigDocument,
  id: string,
  slot?: string,
): ConfigDocument {
  const c = card(profile, id);
  const target = slot ?? freeSlotsFor(profile, doc, id)[0]?.id;
  if (!c || !target) return doc;
  const next = cloneDocument(doc);
  const options: Record<string, string> = {};
  for (const o of c.options) options[o.id] = o.default;
  next.cards.push({ slot: target, card: id, options });
  if (c.class === 'display') {
    const nobody = connectedDevice(next) === null;
    next.displays[target] = { monitor: nobody && c.monitors[0] ? c.monitors[0] : NO_MONITOR };
  }
  return next;
}

// Remove the card in `slot`.  If it had the monitor, the monitor moves to
// the first remaining display device.
export function removeCard(
  profile: MachineProfile,
  doc: ConfigDocument,
  slot: string,
): ConfigDocument {
  const next = cloneDocument(doc);
  const wasConnected = connectedDevice(next) === slot;
  next.cards = next.cards.filter((c) => c.slot !== slot);
  delete next.displays[slot];
  // A card's bus goes with the card, and the devices on it.
  const onCard = (bay: string) => locateBay(profile, bay)?.bus.card_slot === slot;
  if (profile.storage.some((b) => b.card_slot === slot)) {
    next.storage = next.storage.filter((d) => !onCard(d.bay));
    if (next.startup && onCard(next.startup.bay)) next.startup = firstStartupDevice(profile, next);
  }
  if (wasConnected) {
    const first = displayDevices(profile, next)[0];
    if (first) return connectTo(profile, next, first.id);
  }
  return next;
}

export function setCardOption(
  doc: ConfigDocument,
  slot: string,
  key: string,
  value: string,
): ConfigDocument {
  const next = cloneDocument(doc);
  const entry = next.cards.find((c) => c.slot === slot);
  if (entry) entry.options[key] = value;
  return next;
}

// --- Displays ------------------------------------------------------------

// One display device of a configuration: built-in video, or a display card.
export interface DisplayDevice {
  id: string; // "builtin" or the card's slot id
  label: string; // "Built-in video", "Macintosh Display Card 8•24 (NuBus slot 1)"
  detail?: string;
  monitors: string[];
  modes: Record<string, Choice[]>;
  options: ConfigOption[];
  defaultMonitor: string;
}

export function displayDevices(profile: MachineProfile, doc: ConfigDocument): DisplayDevice[] {
  const out: DisplayDevice[] = [];
  const b = profile.displays.builtin;
  if (b)
    out.push({
      id: BUILTIN,
      label: b.label,
      detail: b.detail,
      monitors: b.monitors,
      modes: b.modes,
      options: b.options,
      defaultMonitor: b.default_monitor,
    });
  for (const entry of doc.cards) {
    const c = card(profile, entry.card);
    if (!c || c.class !== 'display') continue;
    out.push({
      id: entry.slot,
      label: `${c.label} (${slotLabel(profile, entry.slot)})`,
      detail: c.detail,
      monitors: c.monitors,
      modes: c.modes,
      options: c.options,
      defaultMonitor: c.monitors[0] ?? NO_MONITOR,
    });
  }
  return out;
}

// The device the monitor is plugged into, or null (no screen).
export function connectedDevice(doc: ConfigDocument): string | null {
  for (const [id, d] of Object.entries(doc.displays)) if (d.monitor !== NO_MONITOR) return id;
  return null;
}

// Plug the monitor into `device`: it keeps the monitor it had when the new
// device takes it, else the device's default; every other device unplugged.
export function connectTo(
  profile: MachineProfile,
  doc: ConfigDocument,
  device: string,
): ConfigDocument {
  const devices = displayDevices(profile, doc);
  const target = devices.find((d) => d.id === device);
  if (!target) return doc;
  const current = connectedDevice(doc);
  const carried = current ? doc.displays[current]?.monitor : undefined;
  const monitor =
    carried && target.monitors.includes(carried) ? carried : target.defaultMonitor || NO_MONITOR;
  const next = cloneDocument(doc);
  next.displays = {};
  for (const d of devices)
    next.displays[d.id] = { monitor: d.id === device ? monitor : NO_MONITOR };
  return next;
}

export function setMonitor(doc: ConfigDocument, device: string, monitor: string): ConfigDocument {
  const next = cloneDocument(doc);
  next.displays[device] = { monitor };
  return next;
}

export function setMode(doc: ConfigDocument, device: string, mode: string): ConfigDocument {
  const next = cloneDocument(doc);
  const d = next.displays[device] ?? { monitor: NO_MONITOR };
  next.displays[device] = mode ? { ...d, mode } : { monitor: d.monitor };
  return next;
}

// --- Before a boot -------------------------------------------------------

// A path as a piece of a DOM id: its runs of punctuation as one hyphen
// ("machine.scsi.bus.device[0]" -> "machine-scsi-bus-device-0").
export function domId(path: string): string {
  return path.replace(/[^A-Za-z0-9]+/g, '-').replace(/^-|-$/g, '');
}

// The key an image is chosen under: a storage position, by its bay's path
// (a floppy position's is its drive's path).
export function positionKey(d: { bay: string }): string {
  return d.bay;
}

// The document with every hard disk that has no image left out, and the
// startup device moved off them -- what "Start up from" may name (a disk
// with no image cannot start the machine).  Returns that document and the
// devices left out.  With the disks' volumes known (`partitions`, by bay), a
// startup device that moved to a disk names that disk's startup volume, as
// the one chosen in the dialog does: "Start up from" offers a known disk only
// by volume, so a bare bay would select nothing, and on a G3 Open Firmware
// would boot no partition (an ATA disk beside the default, imageless
// SCSI disk).
export function dropImagelessDisks(
  profile: MachineProfile,
  doc: ConfigDocument,
  images: Record<string, string>,
  partitions: Record<string, DiskPartition[]> = {},
): { doc: ConfigDocument; dropped: StorageDevice[] } {
  let next = cloneDocument(doc);
  const dropped: StorageDevice[] = [];
  for (let i = next.storage.length - 1; i >= 0; i--) {
    const d = next.storage[i];
    if (d.type === 'hd' && !images[positionKey(d)]) {
      dropped.unshift(d);
      next = removeDevice(profile, next, i);
    }
  }
  if (dropped.length) next = settleStartupPartition(next, partitions);
  return { doc: next, dropped };
}

// The document Start boots: every device the dialog configured, a hard disk
// with no image kept as an empty bay to mount an image into while the
// machine runs (so Mount does not find "every hard disk in use"), and the
// startup device off any such disk, as
// dropImagelessDisks moves it.  `empty`: those disks, for the notice.
export function bootDocument(
  profile: MachineProfile,
  doc: ConfigDocument,
  images: Record<string, string>,
  partitions: Record<string, DiskPartition[]> = {},
): { doc: ConfigDocument; empty: StorageDevice[] } {
  const { doc: settled, dropped } = dropImagelessDisks(profile, doc, images, partitions);
  const next = cloneDocument(doc);
  next.startup = settled.startup;
  return { doc: next, empty: dropped };
}

// Revisions 1 and 2 of the Macintosh Plus ROM.  They give up on a SCSI disk
// that answers its first command after power-on with "unit attention", as the
// emulated disks do; revision 3 asks again.
const NO_SCSI_START_ROMS = new Set(['4d1eeee1', '4d1eeae1']);

// Warnings the dialog shows for `doc` as Start will boot it, with ROM
// `romId`; none of them blocks Start.
export function configWarnings(profile: MachineProfile, doc: ConfigDocument, romId = ''): string[] {
  const out: string[] = [];
  if (NO_SCSI_START_ROMS.has(romId.toLowerCase()) && doc.storage.some((d) => d.type === 'hd'))
    out.push(
      "This revision of the Plus ROM can't start from a hard disk. Start from a floppy; the hard disk then appears on the desktop.",
    );
  if (displayDevices(profile, doc).length === 0 && profile.slots.length > 0)
    out.push('This machine has no built-in video. It will start with no screen.');
  return out;
}

// The hard disks of configuration `doc` as a URL's hdN= counts them: in the
// tree's bus and unit order (the running machine's bays are listed so), the
// startup disk moved first.  Only devices on a bus of `profile`'s tree.
export function orderedHardDisks(profile: MachineProfile, doc: ConfigDocument): StorageDevice[] {
  // A device's place in the tree: bus index, then unit index within it.
  const place = (d: StorageDevice): number[] => {
    for (const [i, bus] of profile.storage.entries()) {
      const j = bus.units.findIndex((u) => u.bay === d.bay);
      if (j >= 0) return [i, j];
    }
    return [-1, -1];
  };
  const out = doc.storage
    .filter((d) => d.type === 'hd' && place(d)[0] >= 0)
    .sort((a, b) => {
      const [pa, pb] = [place(a), place(b)];
      return pa[0] - pb[0] || pa[1] - pb[1];
    });
  const i = doc.startup ? out.findIndex((d) => d.bay === doc.startup!.bay) : -1;
  if (i > 0) out.unshift(...out.splice(i, 1));
  return out;
}

// The drive kinds (files.identify `fits`) every disk drive reads whatever
// its layout; any other kind a disk fits is a block layout of its own (the
// Lisa ProFile's 532-byte blocks).
const PLAIN_DISK_KINDS = new Set(['hd', 'cd', 'floppy']);

// Whether a stored disk image whose drive kinds are `fits` (files.identify)
// belongs in the menu of a bus whose blank disks are of `blankKinds`
// (StorageBus.blank_disks[].kind: what files.create makes for it).  A bus
// whose blanks have a layout of their own takes only disks of that layout;
// any other bus takes disks of no special layout -- a Lisa ProFile image or
// blank opens as a raw disk too, and was offered at SCSI IDs, while the
// ProFile port offered Mac SCSI disks.  From the profile's data, not
// the bus's kind.  Not known yet (null): offered.
export function diskSuitsBus(fits: string[] | null | undefined, blankKinds: string[]): boolean {
  if (!fits) return true;
  const layouts = fits.filter((k) => !PLAIN_DISK_KINDS.has(k));
  const busLayouts = blankKinds.filter((k) => !PLAIN_DISK_KINDS.has(k));
  if (busLayouts.length) return layouts.some((k) => busLayouts.includes(k));
  return layouts.length === 0;
}
