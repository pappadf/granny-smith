<script lang="ts">
  // The configuration dialog: a renderer over the machine-description tree
  // (bus/profile.ts) that edits a configuration document (lib/machineConfig.ts)
  // and boots it.  Every label, every choice and every default is the core's
  // (catalog.profile); nothing here knows a machine, a bus or a card.  The
  // only state the dialog adds is the images: which file goes into which
  // floppy drive, hard disk and CD-ROM drive.
  import { onMount, tick, untrack } from 'svelte';
  import { layout, requestConfigRom, setWelcomeSlide } from '@/state/layout.svelte';
  import { showNotification } from '@/state/toasts.svelte';
  import { initEmulator, opfs, whenModuleReady } from '@/bus';
  import { diskFits, identifyFloppy, isDataFloppy, romIdentity } from '@/bus/media';
  import { diskPartitions } from '@/bus/vfs';
  import { pickAndUploadAs } from '@/bus/upload';
  import {
    getProfile,
    clearProfileCache,
    catalogModels,
    catalogFamilies,
    type BlankDisk,
    type Card,
    type ConfigDocument,
    type ConfigOption,
    type MachineProfile,
    type StorageBus,
  } from '@/bus/profile';
  import { floppyFitRefusal, type MediaTypeId, type RomIdentity } from '@/lib/media';
  import { findMissingFiles } from '@/lib/recentMachines';
  import * as mc from '@/lib/machineConfig';
  import type { ImageCategory, MachineConfig, MediaImage, OpfsEntry } from '@/bus/types';
  import { images } from '@/state/images.svelte';
  import CreateImageDialog from './CreateImageDialog.svelte';
  import Button from '../ui/Button.svelte';
  import Field from '../ui/Field.svelte';
  import FormGrid from '../ui/FormGrid.svelte';
  import IconButton from '../ui/IconButton.svelte';
  import Link from '../ui/Link.svelte';
  import SectionHeading from '../ui/SectionHeading.svelte';
  import Select from '../ui/Select.svelte';
  import Separator from '../ui/Separator.svelte';

  const UPLOAD_SENTINEL = 'Load image...';
  const CREATE_SENTINEL = 'Create blank image...';
  const NO_DISK = '(no disk)';
  const NO_DISC = '(no disc)';
  const CHOOSE_IMAGE = 'Choose image…';

  // --- Model and ROM -------------------------------------------------------
  let modelId = $state('');
  let romPath = $state('');
  let scanning = $state(true);
  let startError = $state<string | null>(null); // the emulator failed to start
  let allRoms = $state<RomIdentity[]>([]);
  // model id -> its tree, from catalog.profile.
  let profiles = $state<Record<string, MachineProfile>>({});

  // model id -> the distinct ROMs (by content id) that boot it.  Two files
  // of one ROM are one choice: the first file found stands for it.
  let romsByModel = $derived.by(() => {
    const out: Record<string, RomIdentity[]> = {};
    for (const r of allRoms) {
      for (const id of new Set(r.compatible)) {
        const list = (out[id] ??= []);
        if (!list.some((e) => e.id === r.id)) list.push(r);
      }
    }
    return out;
  });
  // One Model entry per model/ROM pair, so every ROM a model can run is
  // directly choosable: "<model> (<variant>)" when several ROMs boot it.
  // The Model menu groups the models by family (catalog.families: compact
  // Macs, Macintosh II, ... Lisa), oldest first in each, not in the ROMs'
  // scan order.
  let modelOrder = $state<string[]>([]);
  // model id -> its family's heading; empty when the core gave no families.
  let familyOf = $state<Record<string, string>>({});
  const orderOf = (id: string) => {
    const i = modelOrder.indexOf(id);
    return i < 0 ? modelOrder.length : i;
  };
  let modelOptions = $derived(
    Object.entries(romsByModel)
      .sort(([a], [b]) => orderOf(a) - orderOf(b))
      .flatMap(([id, roms]) =>
        roms.map((r) => {
          const model = profiles[id]?.name ?? id;
          return {
            key: roms.length > 1 ? `${id}/${r.id}` : id,
            model: id,
            family: familyOf[id] ?? '',
            rom: r,
            label: r.variant
              ? `${model} (${r.variant})`
              : roms.length > 1
                ? `${model} (${r.id})`
                : model,
          };
        }),
      ),
  );
  // The options in runs of one family, for the menu's <optgroup>s.
  let modelGroups = $derived.by(() => {
    const out: { family: string; options: typeof modelOptions }[] = [];
    for (const o of modelOptions) {
      const last = out[out.length - 1];
      if (last && last.family === o.family) last.options.push(o);
      else out.push({ family: o.family, options: [o] });
    }
    return out;
  });
  let romsForCurrentModel = $derived(modelId ? (romsByModel[modelId] ?? []) : []);
  let currentRomId = $derived(romsForCurrentModel.find((r) => r.path === romPath)?.id ?? '');
  let profile = $derived(modelId ? profiles[modelId] : undefined);

  // --- The document ----------------------------------------------------------
  // The configuration being edited: the model's defaults on open and on every
  // model change (no remembered state), and on "Reset to defaults".
  let doc = $state<ConfigDocument | null>(null);
  let docFor = $state('');
  // The defaults `doc` was seeded from, serialised: an untouched document
  // follows the model's defaults when they change under it (a card ROM
  // uploaded while the dialog is open seats the factory card), but a card
  // already seated keeps its video ROM (mc.refreshedDefaults).
  let docSeed = '';
  // Images, by floppy position and by storage position, each by its bay's
  // path ("machine.floppy.drive[0]", "machine.scsi.bus.device[0]").
  let floppyImages = $state<Record<string, string>>({});
  let mediaImages = $state<Record<string, string>>({});

  function resetToDefaults(): void {
    if (!profile) return;
    doc = mc.defaultDocument(profile);
    docFor = profile.id;
    docSeed = JSON.stringify(doc);
    floppyImages = {};
    mediaImages = {};
    addingDeviceOn = null;
    addingCard = false;
  }

  $effect(() => {
    if (!profile) return;
    if (docFor !== profile.id) {
      resetToDefaults();
      return;
    }
    // Same model, fresh profile: re-seed only a document nobody has edited
    // (the images chosen for its positions stay).
    const shown = untrack(() => doc);
    if (!shown || JSON.stringify(shown) !== docSeed) return;
    const fresh = mc.refreshedDefaults(profile, shown);
    const seed = JSON.stringify(fresh);
    if (seed !== docSeed) {
      doc = fresh;
      docSeed = seed;
    }
  });

  // --- Image inventories -------------------------------------------------------
  let fdNames = $state<string[]>([]);
  let hdNames = $state<string[]>([]);
  let cdNames = $state<string[]>([]);
  // Filename -> the OPFS path it was scanned from: a category's listing is
  // not always one directory (scanImages('fd') folds in the legacy fdhd/).
  let fdPaths = $state<Record<string, string>>({});
  let hdPaths = $state<Record<string, string>>({});
  let cdPaths = $state<Record<string, string>>({});

  // Collapse a listing to unique filenames, the first (canonical) entry
  // winning, plus the path each resolves to.
  function mediaOptions(entries: OpfsEntry[]): { names: string[]; paths: Record<string, string> } {
    const names: string[] = [];
    const paths: Record<string, string> = {};
    for (const e of entries) {
      if (e.name in paths) continue;
      paths[e.name] = e.path;
      names.push(e.name);
      if (e.size) mediaSizes[e.path] = e.size;
      // Another file under the same name: what was asked of the old one goes
      const stamp = `${e.size}:${e.mtime}`;
      if (stamps.get(e.path) !== stamp) {
        stamps.set(e.path, stamp);
        fitsAsked.delete(e.path);
        volumesAsked.delete(e.path);
        if (e.path in volumesByPath) volumesByPath = without(volumesByPath, e.path);
      }
    }
    return { names, paths };
  }

  // Size and date by path, as last listed.
  // eslint-disable-next-line svelte/prefer-svelte-reactivity -- bookkeeping, not state
  const stamps = new Map<string, string>();

  // Stored size by path, where the listing knew it: enough to keep media a
  // drive cannot take out of its menu.  An image whose size is unknown stays
  // listed.
  const mediaSizes = $state<Record<string, number>>({});
  function fitsUnder(paths: Record<string, string>, max: number) {
    return (n: string) => {
      const size = mediaSizes[paths[n]];
      return !size || size <= max;
    };
  }
  // The largest floppy image a drive type reads: a 400K or 800K disk, raw or
  // Disk Copy 4.2 with its tag bytes.  A 1.4 MB disk was offered to the 800K
  // drives of the Plus and the Lisa.
  const FLOPPY_MAX: Record<string, number> = {
    '400k': 84 + 409_600 + 9_600,
    '800k': 84 + 819_200 + 19_200,
  };
  // A 720K disk is MFM, which those (GCR) drives do not read, though it is
  // smaller than an 800K one.
  const MFM_720K = new Set([737_280, 737_280 + 84]);
  // A MOOF file holds the disk's tracks as bit streams with their timing:
  // its size says nothing of the disk's (an 800K disk is a larger file), so
  // it is never judged by size.
  const BY_TRACKS = /\.moof$/i;
  function floppyChoices(type: string): string[] {
    const max = FLOPPY_MAX[type];
    if (!max) return fdNames;
    const fits = fitsUnder(fdPaths, max);
    return fdNames.filter(
      (n) => BY_TRACKS.test(n) || (fits(n) && !MFM_720K.has(mediaSizes[fdPaths[n]])),
    );
  }

  // The floppy images drive `id`'s menu offers: its type's, less any another
  // drive has (a drive set to none has nothing).  One image in two drives
  // is two drives writing one file.
  function floppyChoicesFor(type: string, id: string): string[] {
    return floppyChoices(type).filter((n) => !floppyTakenElsewhere(id, n));
  }
  function floppyTakenElsewhere(id: string, name: string): boolean {
    return Object.entries(floppyImages).some(
      ([k, v]) => k !== id && v === name && (floppyType(k) || 'none') !== 'none',
    );
  }
  // Whether the device at `key` is a CD-ROM drive.
  function isCd(key: string): boolean {
    return doc?.storage.some((d) => d.type === 'cd' && mc.positionKey(d) === key) ?? false;
  }
  // Whether another hard disk than `key` has image `name`.  A disc of the same
  // name in a CD-ROM drive is another file.
  function diskTakenElsewhere(key: string, name: string): boolean {
    return Object.entries(mediaImages).some(([k, v]) => k !== key && v === name && !isCd(k));
  }
  // A bus whose blank disks are no hard disks (the ProFile port's) takes
  // disks of their size: its menu left out nothing, so the Lisa's ProFile
  // port offered 170 MB SCSI disks.  Four times the largest blank disk's
  // data size (twice its blocks at 1 KB each) is a generous ceiling.
  // Only images of the bus's kind (mc.diskSuitsBus, from each image's
  // files.identify): no Mac SCSI disk at the ProFile port, no ProFile at a
  // SCSI ID.
  function diskChoices(bus: StorageBus): string[] {
    const suits = hdNames.filter((n) =>
      mc.diskSuitsBus(
        hdFits[hdPaths[n]],
        bus.blank_disks.map((b) => b.kind),
      ),
    );
    const blanks = bus.blank_disks;
    const small = blanks.length > 0 && blanks.every((b) => b.kind !== 'hd');
    if (!small) return suits;
    const max = 4 * Math.max(...blanks.map((b) => Number(b.size) || 0));
    return suits.filter(fitsUnder(hdPaths, max));
  }
  // The drive kinds each stored hard-disk image fits, by path, as the core
  // answers them (asked once per path, in the background).
  let hdFits = $state<Record<string, string[] | null>>({});
  // eslint-disable-next-line svelte/prefer-svelte-reactivity -- bookkeeping, not state
  const fitsAsked = new Set<string>();
  async function lookUpFits(paths: string[]): Promise<void> {
    for (const p of paths) {
      if (fitsAsked.has(p)) continue;
      fitsAsked.add(p);
      const fits = await diskFits(p);
      hdFits = { ...hdFits, [p]: fits };
    }
  }

  // The hard-disk images `key`'s menu offers: the bus's, less any another
  // device has.  One image at two SCSI ids is two targets writing one file.
  function diskChoicesFor(bus: StorageBus, key: string): string[] {
    return diskChoices(bus).filter((n) => !diskTakenElsewhere(key, n));
  }

  // The model to preselect, `oldest` being the first in the menu: the one its
  // ROM lists first, which is also what a drop of that ROM starts.  The oldest
  // on the 7500/8500/9500 ROM is the 9500, which has no built-in video.
  function preselect(oldest: string | undefined): string {
    if (!oldest) return '';
    const roms = allRoms.filter((r) => r.compatible.includes(oldest));
    return roms.some((r) => r.compatible[0] === oldest) ? oldest : roms[0].compatible[0];
  }

  async function refreshOpfs() {
    scanning = true;
    try {
      let scanned = true; // every image listing was read
      const scanFailed = () => ((scanned = false), []);
      const [roms, fds, hds, cds] = await Promise.all([
        opfs.scanRoms().catch(() => []),
        opfs.scanImages('fd').catch(scanFailed),
        opfs.scanImages('hd').catch(scanFailed),
        opfs.scanImages('cd').catch(scanFailed),
      ]);
      const identified = (await Promise.all(roms.map((r) => romIdentity(r.path)))).filter(
        (e): e is RomIdentity => e !== null,
      );
      // A card's availability follows the card ROMs stored, which may just
      // have changed: ask the core again.
      clearProfileCache();
      const families = await catalogFamilies();
      const order = families ? families.flatMap((f) => f.models) : await catalogModels();
      if (order) modelOrder = order;
      familyOf = Object.fromEntries(
        (families ?? []).flatMap((f) => f.models.map((m) => [m, f.label])),
      );
      const ids = [...new Set(identified.flatMap((r) => r.compatible))].sort(
        (a, b) => orderOf(a) - orderOf(b),
      );
      const fetched = await Promise.all(ids.map((id) => getProfile(id)));
      const next: Record<string, MachineProfile> = {};
      ids.forEach((id, i) => {
        const p = fetched[i];
        if (p) next[id] = p;
      });
      // Both at once, so a model is never listed before its name is known.
      allRoms = identified;
      profiles = next;
      if (!modelId || !ids.includes(modelId)) modelId = preselect(ids[0]);

      const fd = mediaOptions(fds);
      const hd = mediaOptions(hds);
      const cd = mediaOptions(cds);
      [fdNames, fdPaths] = [fd.names, fd.paths];
      [hdNames, hdPaths] = [hd.names, hd.paths];
      void lookUpFits(Object.values(hd.paths));
      [cdNames, cdPaths] = [cd.names, cd.paths];
      if (scanned) forgetGoneImages();
    } finally {
      // Never leave the dialog pinned on "Scanning ROMs…".
      scanning = false;
    }
  }

  // A chosen image that is no longer stored (deleted or renamed while the
  // form was open) is chosen no more: its menu goes back to empty.
  function forgetGoneImages(): void {
    const kept = (map: Record<string, string>, has: (key: string, name: string) => boolean) =>
      Object.fromEntries(Object.entries(map).filter(([k, n]) => !n || has(k, n)));
    floppyImages = kept(floppyImages, (_, n) => n in fdPaths);
    mediaImages = kept(mediaImages, (k, n) => n in (isCd(k) ? cdPaths : hdPaths));
  }

  // A ROM dropped on this form (bus/upload processDataTransfer): once the
  // scan has it, select it -- the current model when the ROM boots it, else
  // the ROM's first model.  The form is kept, not booted.
  $effect(() => {
    const want = layout.configRomPick;
    if (!want) return;
    const rom = allRoms.find((r) => r.path === want);
    if (!rom) return;
    if (rom.compatible.length)
      untrack(() => {
        if (!rom.compatible.includes(modelId)) modelId = rom.compatible[0];
        romPath = rom.path;
      });
    requestConfigRom(null);
  });

  // Keep romPath one of the current model's ROMs.
  $effect(() => {
    const list = romsForCurrentModel;
    if (!list.length) romPath = '';
    else if (!list.find((r) => r.path === romPath)) romPath = list[0].path;
  });

  onMount(() => {
    void (async () => {
      try {
        await whenModuleReady();
      } catch (e) {
        startError = e instanceof Error ? e.message : String(e);
        scanning = false;
        return;
      }
      await refreshOpfs();
    })();
  });

  // Re-scan whenever the image catalog changes elsewhere (uploads, renames,
  // deletes): the slides stay mounted, so onMount fires once per page load.
  let lastSeenRevision = -1;
  $effect(() => {
    const rev = images.revision;
    if (rev === lastSeenRevision) return;
    if (lastSeenRevision !== -1) void refreshOpfs();
    lastSeenRevision = rev;
  });

  // --- Derived views of the tree ---------------------------------------------
  let machineOptions = $derived(profile ? mc.visibleOptions(profile.options) : []);
  let devices = $derived(profile && doc ? mc.displayDevices(profile, doc) : []);
  let connectedId = $derived(doc ? mc.connectedDevice(doc) : null);
  let connected = $derived(devices.find((d) => d.id === connectedId));
  let monitorId = $derived(connected && doc ? (doc.displays[connected.id]?.monitor ?? '') : '');
  let monitorChoices = $derived(
    (connected?.monitors ?? [])
      .filter((m) => m !== mc.NO_MONITOR)
      .map((m) => ({ id: m, label: profile?.monitors.find((x) => x.id === m)?.label ?? m })),
  );
  let modeChoices = $derived(connected ? (connected.modes[monitorId] ?? []) : []);
  let modeValue = $derived(connected && doc ? (doc.displays[connected.id]?.mode ?? '') : '');
  // The Mac OS volumes of each hard disk image chosen, by OPFS path
  // (files.identify's volumes, numbered as the attached disk's partitions), and by
  // storage position: "Start up from" offers a disk's volumes by name.
  let volumesByPath = $state<Record<string, mc.DiskPartition[]>>({});
  // eslint-disable-next-line svelte/prefer-svelte-reactivity -- bookkeeping, not state
  const volumesAsked = new Set<string>();
  function hdPath(name: string): string {
    return hdPaths[name] ?? `/opfs/images/hd/${name}`;
  }
  async function lookUpVolumes(path: string): Promise<void> {
    volumesAsked.add(path);
    // An image the core cannot read offers no volumes: the disk itself.
    const r = (await diskPartitions(path)) as mc.DiskPartition[];
    volumesByPath = { ...volumesByPath, [path]: r };
  }
  $effect(() => {
    for (const d of doc?.storage ?? []) {
      const name = d.type === 'hd' ? mediaImages[mc.positionKey(d)] : undefined;
      if (name && !volumesAsked.has(hdPath(name))) void lookUpVolumes(hdPath(name));
    }
  });
  let volumes = $derived.by(() => {
    const out: Record<string, mc.DiskPartition[]> = {};
    for (const d of doc?.storage ?? []) {
      const name = d.type === 'hd' ? mediaImages[mc.positionKey(d)] : undefined;
      const known = name ? volumesByPath[hdPath(name)] : undefined;
      if (known) out[mc.positionKey(d)] = known;
    }
    return out;
  });
  // A disk whose volumes are known starts up from one of them: the one
  // chosen, else its Mac OS X volume, else its first.
  $effect(() => {
    const v = volumes;
    if (!doc) return;
    const next = mc.settleStartupPartition(doc, v);
    if (next !== doc) doc = next;
  });
  // What Start will boot from: a hard disk with no image cannot start the
  // machine, and the startup device moves off it, so "Start up from" offers
  // and shows that document's -- "No default" while the only hard disk (a Lisa's ProFile)
  // has no image, the disk again once it has one.
  let booting = $derived(
    profile && doc ? mc.dropImagelessDisks(profile, doc, mediaImages, volumes).doc : null,
  );
  let startups = $derived(profile && booting ? mc.startupChoices(profile, booting, volumes) : []);
  let startupProblem = $derived(
    profile && booting ? mc.startupWarning(profile, booting, volumes) : null,
  );
  let warnings = $derived(
    profile && booting ? mc.configWarnings(profile, booting, currentRomId) : [],
  );
  // A card entry's display status, for its row.
  function cardStatus(slot: string): string {
    return slot === connectedId ? 'connected' : 'no monitor';
  }

  // --- Edits -------------------------------------------------------------------
  function edit(fn: (p: MachineProfile, d: ConfigDocument) => ConfigDocument): void {
    if (profile && doc) doc = fn(profile, doc);
  }
  function optionRowValue(o: ConfigOption): string {
    return doc ? mc.optionValue(doc, o) : o.default;
  }

  // Storage: the inline "Add device" form, per bus.
  let addingDeviceOn = $state<string | null>(null);
  let addType = $state('');
  let addUnit = $state<number>(-1);
  function openAddDevice(bus: string): void {
    if (!profile || !doc) return;
    const b = mc.storageBus(profile, bus);
    addingDeviceOn = bus;
    addType = b?.accepts[0]?.id ?? 'hd';
    addUnit = mc.defaultUnit(profile, doc, bus, addType) ?? -1;
  }
  $effect(() => {
    // A type change moves the proposed unit to that type's preferred one.
    if (!addingDeviceOn || !profile || !doc) return;
    const unit = mc.defaultUnit(profile, doc, addingDeviceOn, addType);
    addUnit = unit ?? -1;
  });
  function confirmAddDevice(): void {
    if (!addingDeviceOn || addUnit < 0) return;
    const bus = addingDeviceOn;
    edit((p, d) => mc.addDevice(p, d, bus, addType, addUnit));
    addingDeviceOn = null;
  }
  // `map` without `key`.
  function without<T>(map: Record<string, T>, key: string): Record<string, T> {
    const next = { ...map };
    delete next[key];
    return next;
  }
  function removeDeviceAt(index: number): void {
    if (!doc) return;
    const gone = doc.storage[index];
    edit((p, d) => mc.removeDevice(p, d, index));
    if (gone) mediaImages = without(mediaImages, mc.positionKey(gone));
  }
  function moveDevice(index: number, unit: number): void {
    if (!doc) return;
    const d = doc.storage[index];
    if (!d) return;
    const oldKey = mc.positionKey(d);
    const image = mediaImages[oldKey];
    const bus = profile ? mc.deviceBus(profile, d) : undefined;
    const bay = profile && bus ? mc.bayOf(profile, bus, unit) : undefined;
    if (!bay) return;
    edit((p, cur) => mc.setDeviceUnit(p, cur, index, unit));
    const rest = without(mediaImages, oldKey);
    mediaImages = image ? { ...rest, [mc.positionKey({ bay })]: image } : rest;
  }
  function startupValue(): string {
    return booting?.startup ? mc.startupKey(booting.startup) : '';
  }
  function setStartupFrom(value: string): void {
    const [bay, partition] = value.split(':');
    edit((_, d) =>
      mc.setStartup(
        d,
        value ? { bay, ...(partition ? { partition: Number(partition) } : {}) } : null,
      ),
    );
  }

  // Cards: the inline "Add card" form.
  let addingCard = $state(false);
  let addCardId = $state('');
  let addSlot = $state('');
  // Every card of the tree, each that cannot be added now with the reason
  // (an unavailable ROM, no free slot it fits).  One without its ROM stays
  // choosable, so the form can say what it needs and offer to load it.
  let cardChoices = $derived(
    profile && doc
      ? profile.cards.map((c) => {
          const slots = mc.freeSlotsFor(profile!, doc!, c.id);
          const reason =
            c.status === 'unavailable'
              ? (c.reason ?? romNeeded(c))
              : slots.length === 0
                ? 'No free slot it fits'
                : '';
          return { card: c, slots, reason };
        })
      : [],
  );
  let addChoice = $derived(cardChoices.find((c) => c.card.id === addCardId));
  let addSlotChoices = $derived(addChoice?.slots ?? []);
  // A card the form can show: one that can be added, or one that only needs
  // its ROM loaded.
  const offered = (c: (typeof cardChoices)[number]) => !c.reason || c.card.status === 'unavailable';
  function openAddCard(): void {
    const first = cardChoices.find((c) => !c.reason) ?? cardChoices.find(offered);
    addCardId = first?.card.id ?? '';
    addSlot = first?.slots[0]?.id ?? '';
    addingCard = true;
  }
  $effect(() => {
    if (addingCard && !addSlotChoices.some((s) => s.id === addSlot))
      addSlot = addSlotChoices[0]?.id ?? '';
  });
  function confirmAddCard(): void {
    if (!addCardId || !addSlot || addChoice?.reason) return;
    const [id, slot] = [addCardId, addSlot];
    edit((p, d) => mc.addCard(p, d, id, slot));
    addingCard = false;
  }
  function romNeeded(c: Card): string {
    return c.rom?.kind === 'prom'
      ? 'Needs the card’s expansion ROM (.prom)'
      : 'Needs the card’s declaration ROM (.vrom)';
  }
  async function uploadCardRom(c: Card): Promise<void> {
    const kind: MediaTypeId = c.rom?.kind === 'prom' ? 'prom' : 'vrom';
    // The dialog selects the image for the machine it is building; it is
    // not put into the previous machine's drives.
    if (await pickAndUploadAs(kind, '', { autoMount: false })) await refreshOpfs();
  }

  // --- Image pickers -------------------------------------------------------------
  let createOpen = $state(false);
  let createKind = $state<'hd' | 'fd'>('hd');
  let createDisks = $state<BlankDisk[]>([]);
  let createTarget = $state(''); // the bay's path: a floppy drive's or a device's
  let createDrive = $state(''); // the floppy drive's type ("400k", "800k", "hd")
  // The picker the dialog was opened from, and the value it showed: the
  // dialog's every close puts both back (the picker showed "Create blank
  // image..." or nothing, and focus went to the hidden Home slide).
  let createSelect: HTMLSelectElement | null = null;
  let createPrevious = '';

  // The files being loaded from an image picker, by the picker's bay: its
  // menu names the file, and Start waits for it.
  let loadingImages = $state<Record<string, string>>({});

  // The new value of the image picker of bay `key`: the pick, or for "Load
  // image..." the loaded file -- or, when that was cancelled or `refusal`
  // says why the drive cannot take it, the previous value (and the <select>
  // is written back, since the state does not change).
  async function pickImage(
    select: HTMLSelectElement,
    key: string,
    previous: string,
    category: ImageCategory,
    refusal: (path: string, name: string) => Promise<string | null>,
  ): Promise<string> {
    const value = select.value;
    if (value !== UPLOAD_SENTINEL) return value;
    const mediaId: MediaTypeId = category === 'cd' ? 'cdrom' : (category as MediaTypeId);
    let next = previous;
    try {
      const persisted = await pickAndUploadAs(mediaId, '', {
        autoMount: false,
        onPicked: (file) => (loadingImages = { ...loadingImages, [key]: file }),
      });
      await refreshOpfs();
      const paths = category === 'fd' ? fdPaths : category === 'hd' ? hdPaths : cdPaths;
      const name = persisted ? Object.keys(paths).find((n) => paths[n] === persisted) : undefined;
      if (persisted && name) {
        const why = await refusal(persisted, name);
        if (why) showNotification(`'${name}' ${why}. It is stored in Images`, 'warning');
        else next = name;
      }
    } finally {
      loadingImages = without(loadingImages, key);
    }
    await tick();
    select.value = next;
    return next;
  }

  // The type of floppy drive `id`, as the form has it set.
  function floppyType(id: string): string {
    return doc?.floppies[id] ?? profile?.floppies.find((p) => p.path === id)?.default ?? '';
  }

  const TAKEN = 'is in another drive already';

  async function onFloppyImage(e: Event, id: string): Promise<void> {
    const select = e.target as HTMLSelectElement;
    if (select.value === CREATE_SENTINEL) {
      openCreate(select, floppyImages[id] || NO_DISK);
      createKind = 'fd';
      createTarget = id;
      createDrive = floppyType(id);
      createOpen = true;
      return;
    }
    const v = await pickImage(
      select,
      id,
      floppyImages[id] || NO_DISK,
      'fd',
      async (path, name) =>
        floppyFitRefusal(await identifyFloppy(path).catch(() => ''), floppyType(id)) ??
        (floppyTakenElsewhere(id, name) ? TAKEN : null),
    );
    floppyImages = { ...floppyImages, [id]: v === NO_DISK ? '' : v };
  }

  async function onDeviceImage(e: Event, key: string, type: string, disks: BlankDisk[]) {
    const select = e.target as HTMLSelectElement;
    const empty = type === 'cd' ? NO_DISC : CHOOSE_IMAGE;
    if (select.value === CREATE_SENTINEL) {
      openCreate(select, mediaImages[key] || empty);
      createKind = 'hd';
      createDisks = disks;
      createTarget = key;
      createOpen = true;
      return;
    }
    const v = await pickImage(
      select,
      key,
      mediaImages[key] || empty,
      type === 'cd' ? 'cd' : 'hd',
      async (path, name) => {
        if (type === 'cd') return null;
        const kinds = disks.map((b) => b.kind);
        if (!mc.diskSuitsBus(await diskFits(path), kinds)) return 'is not a disk this device takes';
        return diskTakenElsewhere(key, name) ? TAKEN : null;
      },
    );
    mediaImages = { ...mediaImages, [key]: v === empty ? '' : v };
  }

  function openCreate(select: HTMLSelectElement, previous: string): void {
    select.value = previous;
    createSelect = select;
    createPrevious = previous;
  }

  // The dialog closed (Cancel, Esc, or a disk made): the picker shows its
  // value -- the new disk, or what it showed before -- and has the focus.
  async function closeCreate(value: string): Promise<void> {
    createOpen = false;
    await tick();
    const select = createSelect;
    createSelect = null;
    if (!select?.isConnected) return;
    select.value = value;
    select.focus();
  }

  async function onImageCreated(name: string) {
    createOpen = false;
    await refreshOpfs();
    if (createKind === 'fd') floppyImages = { ...floppyImages, [createTarget]: name };
    else mediaImages = { ...mediaImages, [createTarget]: name };
    await closeCreate(name);
  }

  // --- Start ---------------------------------------------------------------------
  function onBack(e: Event) {
    e.preventDefault();
    setWelcomeSlide('home');
  }

  // A Start in progress: a second click (a double-click) built the machine
  // again.  Start is disabled meanwhile.
  let starting = $state(false);

  async function onSubmit(e: Event) {
    e.preventDefault();
    if (starting) return;
    starting = true;
    try {
      await start();
    } finally {
      starting = false;
    }
  }

  // Build and start the machine the form describes.
  async function start() {
    if (!modelId || !romsForCurrentModel.length || !profile || !doc) {
      showNotification('Load a ROM first (drag it in, or use Load ROM)', 'warning');
      return;
    }
    const selected = romsForCurrentModel.find((r) => r.path === romPath) ?? romsForCurrentModel[0];
    // A hard disk with no image is never a reason not to start: it is an
    // empty bay, to mount an image into from the Images tab while the
    // machine runs.  Leaving a slot empty is a choice (a Lisa started from a
    // diskette), so this is a note, not a warning.
    // Said only when nothing else was chosen to start from.
    const { doc: booted, empty } = mc.bootDocument(profile, doc, mediaImages, volumes);
    const floppies: Record<string, string> = {};
    for (const [id, name] of Object.entries(floppyImages)) {
      if (name && (booted.floppies[id] ?? 'none') !== 'none')
        floppies[id] = fdPaths[name] ?? `/opfs/images/fd/${name}`;
    }
    const media: MediaImage[] = [];
    for (const d of booted.storage) {
      const name = mediaImages[mc.positionKey(d)];
      if (!name) continue;
      const paths = d.type === 'cd' ? cdPaths : hdPaths;
      const dir = d.type === 'cd' ? 'cd' : 'hd';
      media.push({ ...d, path: paths[name] ?? `/opfs/images/${dir}/${name}` });
    }
    const config: MachineConfig = {
      model: modelId,
      rom: selected.path,
      config: booted,
      floppies,
      media,
    };
    // A file deleted behind the form's back (typed in the Terminal, or in
    // another tab): the form stays, with its menus read again.
    const label = profile.name;
    const [gone] = Object.values(
      await findMissingFiles([{ config, label, lastUsed: 0 }], opfs.list),
    );
    if (gone) {
      showNotification(`Not started: ${gone} is no longer in this browser's storage`, 'error');
      await refreshOpfs();
      return;
    }
    // A refused machine leaves the form as it was, to be corrected.
    if (!(await initEmulator(config))) return;
    if (!media.length && !Object.keys(floppies).length)
      for (const d of empty)
        showNotification(
          `Started with no disk in the hard disk at ${mc.storageLabel(profile, d)}: mount one from the Images tab`,
          'info',
        );
    else await warnOfDataFloppies(media, Object.values(floppies));
    setWelcomeSlide('home');
  }

  // A Mac given nothing but floppies it cannot start from ejects them and
  // waits at the blinking "?": say why.  (A Lisa's diskettes start without
  // Mac boot blocks, and so do those a PCI machine's Open Firmware starts.)
  async function warnOfDataFloppies(media: MediaImage[], floppies: string[]): Promise<void> {
    const caps = profile?.capabilities;
    if (media.length || caps?.pci || caps?.mmu?.kind === 'lisa_segment') return;
    for (const f of floppies) if (!(await isDataFloppy(f))) return;
    const names = floppies.map((f) => `'${f.split('/').pop()}'`).join(' and ');
    showNotification(
      `${names} ${floppies.length > 1 ? 'are not startup disks' : 'is not a startup disk'}: the Mac ejects it and waits for one that holds a System`,
      'warning',
    );
  }

  let loadingFile = $derived(Object.values(loadingImages)[0]);
  let canStart = $derived(
    !scanning && !starting && !loadingFile && !!modelId && romsForCurrentModel.length > 0 && !!doc,
  );
</script>

{#snippet optionSelect(o: ConfigOption, id: string, value: string, set: (v: string) => void)}
  <Select {id} {value} onchange={(e) => set((e.target as HTMLSelectElement).value)}>
    {#each o.values as v (v.id)}
      <option value={v.id}>{v.label}</option>
    {/each}
  </Select>
{/snippet}

{#snippet uploadOption(key: string)}
  <option value={UPLOAD_SENTINEL}>
    {loadingImages[key] ? `Loading ${loadingImages[key]}…` : UPLOAD_SENTINEL}
  </option>
{/snippet}

<div class="config-content">
  <div class="back-row">
    <Link href="#back" class="back-link" icon="arrow-left" onclick={onBack}>Back</Link>
  </div>
  <h2 class="config-title">New Machine</h2>
  <FormGrid class="config-form" onsubmit={onSubmit}>
    {#if startError}
      <Field class="form-row" label="Model" help={`The emulator did not start: ${startError}`} />
    {:else if scanning && modelOptions.length === 0}
      <Field class="form-row" label="Model" help="Scanning ROMs…" />
    {:else if modelOptions.length === 0}
      <Field
        class="form-row"
        label="Model"
        help="No ROMs in storage. Drag a ROM file in, or use Load ROM on the Home screen."
      />
    {:else}
      <SectionHeading class="config-section">Machine</SectionHeading>
      <Field class="form-row" label="Model" for="cfg-model">
        <!-- A choice is a model AND the ROM it boots: selecting one sets both. -->
        <Select
          id="cfg-model"
          bind:value={
            () =>
              modelOptions.find((o) => o.model === modelId && o.rom.id === currentRomId)?.key ?? '',
            (key) => {
              const opt = modelOptions.find((o) => o.key === key);
              if (opt) {
                modelId = opt.model;
                romPath = opt.rom.path;
              }
            }
          }
        >
          {#each modelGroups as g, gi (gi)}
            {#if g.family}
              <optgroup label={g.family}>
                {#each g.options as opt (opt.key)}
                  <option value={opt.key} data-model={opt.model}>{opt.label}</option>
                {/each}
              </optgroup>
            {:else}
              {#each g.options as opt (opt.key)}
                <option value={opt.key} data-model={opt.model}>{opt.label}</option>
              {/each}
            {/if}
          {/each}
        </Select>
      </Field>
      {#if profile && doc}
        {#each machineOptions as o (o.id)}
          <Field class="form-row" label={o.label} for={`cfg-opt-${o.id}`} help={o.detail}>
            {@render optionSelect(o, `cfg-opt-${o.id}`, optionRowValue(o), (v) =>
              edit((p, d) => mc.setOption(p, d, o.id, v)),
            )}
          </Field>
        {/each}

        {#if devices.length > 0}
          <SectionHeading class="config-section" rule>Monitor</SectionHeading>
          {#if devices.length > 1}
            <Field class="form-row" label="Connected to" for="cfg-display">
              <Select
                id="cfg-display"
                value={connectedId ?? ''}
                onchange={(e) =>
                  edit((p, d) => mc.connectTo(p, d, (e.target as HTMLSelectElement).value))}
              >
                {#each devices as dev (dev.id)}
                  <option value={dev.id}>{dev.label}</option>
                {/each}
              </Select>
            </Field>
          {/if}
          {#if connected && monitorChoices.length > 1}
            <Field class="form-row" label="Monitor" for="cfg-monitor">
              <Select
                id="cfg-monitor"
                value={monitorId}
                onchange={(e) =>
                  edit((_, d) =>
                    mc.setMonitor(d, connected!.id, (e.target as HTMLSelectElement).value),
                  )}
              >
                {#each monitorChoices as m (m.id)}
                  <option value={m.id}>{m.label}</option>
                {/each}
              </Select>
            </Field>
          {:else if connected && monitorChoices.length === 1}
            <Field class="form-row" label="Monitor" help={monitorChoices[0].label} />
          {/if}
          {#if connected && modeChoices.length > 1}
            <Field class="form-row" label="Video mode" for="cfg-video-mode">
              <Select
                id="cfg-video-mode"
                value={modeValue}
                onchange={(e) =>
                  edit((_, d) =>
                    mc.setMode(d, connected!.id, (e.target as HTMLSelectElement).value),
                  )}
              >
                <option value="">Default (chosen by the Mac)</option>
                {#each modeChoices as m (m.id)}
                  <option value={m.id}>{m.label}</option>
                {/each}
              </Select>
            </Field>
          {/if}
          {#if connected && connected.id !== mc.BUILTIN}
            {@const entry = doc.cards.find((c) => c.slot === connected!.id)}
            {#each mc.visibleOptions(connected.options) as o (o.id)}
              <Field class="form-row" label={o.label} for={`cfg-display-opt-${o.id}`}>
                {@render optionSelect(
                  o,
                  `cfg-display-opt-${o.id}`,
                  entry?.options[o.id] ?? o.default,
                  (v) => edit((_, d) => mc.setCardOption(d, connected!.id, o.id, v)),
                )}
              </Field>
            {/each}
          {/if}
        {/if}

        {#if profile.slots.length > 0}
          <div class="section-head">
            <SectionHeading class="config-section" rule>Expansion cards</SectionHeading>
            {#if !addingCard && cardChoices.some(offered)}
              <Button size="sm" icon="plus" onclick={openAddCard} data-testid="cfg-add-card">
                Add card
              </Button>
            {/if}
          </div>
          {#each doc.cards as entry (entry.slot)}
            {@const c = mc.card(profile, entry.card)}
            <div class="item-row" data-slot={entry.slot} data-card={entry.card}>
              <span class="item-name">{c?.label ?? entry.card}</span>
              <span class="item-pos">{mc.slotLabel(profile, entry.slot)}</span>
              {#if c && entry.slot !== connectedId}
                {#each mc.visibleOptions(c.options) as o (o.id)}
                  {@render optionSelect(
                    o,
                    `cfg-card-opt-${entry.slot}-${o.id}`,
                    entry.options[o.id] ?? o.default,
                    (v) => edit((_, d) => mc.setCardOption(d, entry.slot, o.id, v)),
                  )}
                {/each}
              {/if}
              {#if c?.class === 'display'}
                <span class="item-status">{cardStatus(entry.slot)}</span>
              {/if}
              <IconButton
                icon="close"
                size="sm"
                tone="panel"
                label={`Remove ${c?.label ?? entry.card}`}
                onclick={() => edit((p, d) => mc.removeCard(p, d, entry.slot))}
              />
            </div>
            {#if c?.status === 'substitute'}
              <p class="item-note">
                Using the emulator’s substitute ROM — upload the card’s ROM to use Apple’s.
                <Link href="#upload" onclick={(e: Event) => (e.preventDefault(), uploadCardRom(c))}>
                  Load ROM…
                </Link>
              </p>
            {/if}
          {/each}
          {#if addingCard}
            <div class="add-form">
              <Select id="cfg-add-card" bind:value={addCardId} aria-label="Card">
                <!-- A card on the emulator's substitute ROM, or without the
                     ROM it needs, is marked in the list. -->
                {#each cardChoices as ch (ch.card.id)}
                  {@const badge =
                    ch.card.status === 'unavailable'
                      ? 'ROM needed'
                      : ch.card.status === 'substitute'
                        ? 'Substitute ROM'
                        : undefined}
                  <option
                    value={ch.card.id}
                    disabled={!offered(ch)}
                    data-badge={badge}
                    data-badge-intent={ch.card.status === 'unavailable' ? 'warning' : 'info'}
                  >
                    {ch.card.label}{ch.reason && ch.card.status !== 'unavailable'
                      ? ` — ${ch.reason}`
                      : ''}
                  </option>
                {/each}
              </Select>
              <Select id="cfg-add-card-slot" bind:value={addSlot} aria-label="Slot">
                {#each addSlotChoices as s (s.id)}
                  <option value={s.id}>{s.label}</option>
                {/each}
              </Select>
              <Button
                size="sm"
                variant="primary"
                onclick={confirmAddCard}
                disabled={!addSlot || !!addChoice?.reason}
              >
                Add
              </Button>
              <Button size="sm" variant="ghost" onclick={() => (addingCard = false)}>Cancel</Button>
            </div>
            {#if addChoice?.card.status === 'unavailable'}
              {@const needs = addChoice.card}
              <p class="item-note" data-testid="cfg-add-card-needs">
                {addChoice.reason}.
                <Link
                  href="#upload"
                  onclick={(e: Event) => (e.preventDefault(), uploadCardRom(needs))}
                >
                  Load ROM…
                </Link>
              </p>
            {/if}
          {/if}
        {/if}

        {#each warnings as w (w)}
          <p class="item-note warning" role="status">{w}</p>
        {/each}

        {#if profile.floppies.length > 0}
          <SectionHeading class="config-section" rule>Floppy drives</SectionHeading>
          {#each profile.floppies as pos, i (pos.path)}
            {@const type = doc.floppies[pos.path] ?? pos.default}
            <Field class="form-row" label={pos.label} for={`cfg-fd${i}`}>
              <div class="pair">
                {#if pos.types.length > 1}
                  <Select
                    id={`cfg-fd-type-${mc.domId(pos.path)}`}
                    aria-label={`${pos.label} type`}
                    value={type}
                    onchange={(e) =>
                      edit((_, d) =>
                        mc.setFloppy(d, pos.path, (e.target as HTMLSelectElement).value),
                      )}
                  >
                    {#each pos.types as t (t.id)}
                      <option value={t.id}>{t.label}</option>
                    {/each}
                  </Select>
                {/if}
                {#if type !== 'none'}
                  <Select
                    id={`cfg-fd${i}`}
                    value={loadingImages[pos.path]
                      ? UPLOAD_SENTINEL
                      : floppyImages[pos.path] || NO_DISK}
                    disabled={!!loadingImages[pos.path]}
                    onchange={(e) => onFloppyImage(e, pos.path)}
                  >
                    <option>{NO_DISK}</option>
                    {#each floppyChoicesFor(type, pos.path) as n (n)}
                      <option>{n}</option>
                    {/each}
                    {@render uploadOption(pos.path)}
                    <option>{CREATE_SENTINEL}</option>
                  </Select>
                {/if}
              </div>
            </Field>
          {/each}
        {/if}

        {#if profile.storage.length > 0}
          <SectionHeading class="config-section" rule>Storage</SectionHeading>
          {#each mc.visibleBuses(profile, doc) as bus (bus.path)}
            {@const onBus = doc.storage
              .map((d, index) => ({ d, index }))
              .filter((x) => mc.deviceBus(profile, x.d) === bus.path)}
            <div class="section-head bus-head" data-bus={bus.path}>
              <span class="bus-label">{bus.label}</span>
              {#if addingDeviceOn !== bus.path && mc.freeUnits(profile, doc, bus.path).length > 0}
                <Button
                  size="sm"
                  icon="plus"
                  onclick={() => openAddDevice(bus.path)}
                  data-testid={`cfg-add-device-${mc.domId(bus.path)}`}
                >
                  Add device
                </Button>
              {/if}
            </div>
            {#each onBus as { d, index } (mc.positionKey(d))}
              {@const key = mc.positionKey(d)}
              {@const empty = d.type === 'cd' ? NO_DISC : CHOOSE_IMAGE}
              <div class="item-row device-row" data-device-type={d.type} data-position={key}>
                <span class="item-name">{mc.deviceLabel(profile, d)}</span>
                <Select
                  id={`cfg-unit-${mc.domId(d.bay)}`}
                  class="unit-select"
                  aria-label="Position"
                  value={mc.deviceUnit(profile, d)}
                  disabled={!!loadingImages[key]}
                  onchange={(e) => moveDevice(index, Number((e.target as HTMLSelectElement).value))}
                >
                  {#each mc.freeUnits(profile, doc, bus.path, index) as u (u.unit)}
                    <option value={u.unit}>{u.short ?? u.label}</option>
                  {/each}
                </Select>
                <Select
                  id={`cfg-media-${mc.domId(d.bay)}`}
                  class="media-select"
                  title={mediaImages[key] || undefined}
                  aria-label={`${mc.deviceLabel(profile, d)} image`}
                  value={loadingImages[key] ? UPLOAD_SENTINEL : mediaImages[key] || empty}
                  disabled={!!loadingImages[key]}
                  onchange={(e) => onDeviceImage(e, key, d.type, bus.blank_disks)}
                >
                  <option>{empty}</option>
                  {#each d.type === 'cd' ? cdNames : diskChoicesFor(bus, key) as n (n)}
                    <option>{n}</option>
                  {/each}
                  {@render uploadOption(key)}
                  {#if d.type !== 'cd'}<option>{CREATE_SENTINEL}</option>{/if}
                </Select>
                <IconButton
                  icon="close"
                  size="sm"
                  tone="panel"
                  label={`Remove ${mc.deviceLabel(profile, d)}`}
                  disabled={!!loadingImages[key]}
                  onclick={() => removeDeviceAt(index)}
                />
              </div>
            {/each}
            {#if addingDeviceOn === bus.path}
              <div class="add-form">
                {#if bus.accepts.length > 1}
                  <Select
                    id={`cfg-add-type-${mc.domId(bus.path)}`}
                    bind:value={addType}
                    aria-label="Device"
                  >
                    {#each bus.accepts as a (a.id)}
                      <option value={a.id}>{a.label}</option>
                    {/each}
                  </Select>
                {:else}
                  <span class="item-name">{bus.accepts[0]?.label}</span>
                {/if}
                <Select
                  id={`cfg-add-unit-${mc.domId(bus.path)}`}
                  bind:value={addUnit}
                  aria-label="Position"
                >
                  {#each mc.freeUnits(profile, doc, bus.path) as u (u.unit)}
                    <option value={u.unit}>{u.short ?? u.label}</option>
                  {/each}
                </Select>
                <Button
                  size="sm"
                  variant="primary"
                  onclick={confirmAddDevice}
                  disabled={addUnit < 0}
                >
                  Add
                </Button>
                <Button size="sm" variant="ghost" onclick={() => (addingDeviceOn = null)}>
                  Cancel
                </Button>
              </div>
            {/if}
          {/each}
          {#if profile.storage.some((b) => b.startup)}
            <Field class="form-row" label="Start up from" for="cfg-startup">
              <Select
                id="cfg-startup"
                value={startupValue()}
                onchange={(e) => setStartupFrom((e.target as HTMLSelectElement).value)}
              >
                {#each startups as s (mc.startupKey(s))}
                  <option value={mc.startupKey(s)}>{s.label}</option>
                {/each}
                <option value="">No default (search all drives)</option>
              </Select>
            </Field>
            {#if startupProblem}
              <p class="item-note warning" role="status">{startupProblem}</p>
            {/if}
          {/if}
        {/if}
      {/if}
    {/if}
    <Separator orientation="horizontal" class="form-divider" />
    <div class="form-actions">
      {#if profile && doc}
        <Button size="lg" variant="ghost" onclick={resetToDefaults} data-testid="cfg-reset">
          Reset to defaults
        </Button>
      {/if}
      <Button
        type="submit"
        size="lg"
        variant="primary"
        class="primary-button"
        disabled={!canStart}
        title={loadingFile ? `${loadingFile} is still loading` : undefined}
      >
        Start
      </Button>
    </div>
  </FormGrid>
</div>

<CreateImageDialog
  open={createOpen}
  kind={createKind}
  disks={createDisks}
  drive={createDrive}
  onClose={() => void closeCreate(createPrevious)}
  onCreated={onImageCreated}
/>

<style>
  .config-content {
    container-type: inline-size;
    max-width: 640px;
    width: 100%;
    padding: var(--gs-space-12) var(--gs-space-8) var(--gs-space-8);
  }
  .config-title {
    font-size: var(--gs-font-size-3xl);
    font-weight: var(--gs-font-weight-light);
    color: var(--gs-text-strong);
    margin: 0 0 var(--gs-space-5) 0;
  }
  .back-row {
    margin-bottom: var(--gs-space-4);
  }
  .section-head {
    display: flex;
    align-items: baseline;
    justify-content: space-between;
    gap: var(--gs-space-2);
  }
  .bus-label {
    color: var(--gs-text-muted);
  }
  .item-row,
  .add-form,
  .pair {
    display: flex;
    flex-wrap: wrap;
    align-items: center;
    gap: var(--gs-space-2);
  }
  .item-name {
    min-width: 8em;
  }
  /* One device to a line: the type, a narrow unit menu, then the image menu
     taking the rest of the row at a fixed width whatever the image's name. */
  .device-row {
    flex-wrap: nowrap;
    gap: var(--gs-space-3);
  }
  /* The device's name in the form's label column, so its unit menu lines up
     with the controls of the rows around it (Start up from, Model…). */
  .device-row .item-name {
    flex: none;
    width: var(--gs-form-label-width);
    min-width: 0;
  }
  .device-row :global(.unit-select) {
    flex: none;
  }
  .device-row :global(.media-select) {
    flex: 1 1 0;
    min-width: 0;
  }
  /* In a narrow window the image menu gets a line of its own, under the device. */
  @container (max-width: 480px) {
    .device-row {
      flex-wrap: wrap;
    }
    .device-row .item-name {
      flex: 1 1 0;
    }
    .device-row :global(.media-select) {
      order: 1;
      flex-basis: 100%;
    }
  }
  .item-pos,
  .item-status {
    color: var(--gs-text-muted);
  }
  .item-note {
    margin: 0;
    color: var(--gs-text-muted);
    font-size: var(--gs-font-size-sm);
  }
  .form-actions {
    display: flex;
    justify-content: flex-end;
    gap: var(--gs-space-2);
    margin-top: var(--gs-space-4);
  }
</style>
