// URL-parameter media provisioning. Port of app/web/js/url-media.js.
//
// Usage: visit `?rom=/path/to/Plus.rom&fd0=/path/to/system.dsk&model=plus`
// and the page boots into a running machine without going through Welcome.
// Parameter names are case-insensitive (`ROM=`, `HD0=`); `hd` / `fd` mean the
// first bay / drive.  A value is fetched as given; it may continue through a
// container (`…/roms.zip/Mac%20IIci.ROM`) — see lib/mediaUrl.ts for the
// addressing rules.  What a file is stored and shown as is the file's name
// from the URL, or, when the URL names none, its slot and the time it was
// fetched (lib/mediaUrl urlMediaFileName); a ROM is stored under its own
// content id.
//
// Each parameter value is fetched, one at a time (relative paths resolve
// against the page origin), streamed to a scratch file of its own
// (/opfs/upload/.scratch/<nonce>-url_<slot>), the named member (or, for a
// bare archive, the first file of the slot's kind / the found medium) taken out of a container,
// then persisted into /opfs/images/<category>/ the way an upload of that
// kind is (upload.ts persistAs) and mounted from there.  The frontend owns
// where media lives; the core does not copy volatile paths into OPFS
// behind the caller's back.  A file that does not validate as its slot's
// category is rejected exactly as the same file dropped on its category is,
// with the validator's reason: a ROM that fails does not boot, a disk that
// fails is left out of the boot, and the run says so.  Nothing is attached
// from the scratch area, and every exit discards the scratch file.
//
// `hdN=blank:<model or size>` and `fdN=blank:<size>` create a new blank disk
// in that slot instead (lib/blankMedia.ts has the syntax), once the ROM has
// chosen the model: which bus a hard disk goes on (SCSI, ATA, the Lisa's
// ProFile) decides what it is, and a floppy the drive cannot read is refused
// before anything is created.  It is
// named for the link, so a reload reuses it (`blank!:` replaces it), and a
// spec that cannot be created is reported like a failed download: the boot
// goes ahead without that disk.
//
// `config=` is the configuration document, base64url-encoded JSON (the
// dialog's document; absent, the model's default configuration).  `hdN` and
// `cd` mean that document's Nth hard disk and its CD-ROM drive (a G3 link
// can put both on ATA, with config= or storage=), `fdN` floppy drive N; a floppy named for a position
// the default configuration leaves empty puts a drive there.  Every other
// parameter is a configuration edit by name -- an option of the model's tree
// (`addressing=32`, `memory=32768`), the screen (`monitor=`, `mode=`,
// `display=`), the storage (`storage=`, `startup=`) or an Open Firmware
// variable (`nvram.<name>=`) -- applied over that document (lib/urlConfig.ts).
//
// The ROM and a `vrom=` go into the one machine.boot document: the URL's
// declaration ROM is the ROM of the slot whose card it provides, ahead of any
// other revision of it already stored.  (Storing it also offers it to the
// core's ROM catalog, for later boots; that is not how this boot gets it.)
//
// While a ROM-led boot runs (state/urlBoot: the page was opened to boot),
// every file is listed up front and its download progress reported for the
// progress view that stands in for Welcome (components/display/UrlBootView).

import { gsEval, gsEvalWithProgress, gsErrorText, isGsObject, isModuleReady } from './emulator';
import { xferReadAll } from './xfer';
import { reconcileUiWithMachine, prepareFreshMachine, recordRecentBoot } from './boot';
import { showNotification } from '@/state/toasts.svelte';
import { routePrintLine } from './logSink';
import { activity, startActivity, endActivity } from '@/state/activity.svelte';
import { machine, type SchedulerMode } from '@/state/machine.svelte';
import {
  urlBoot,
  queueUrlFile,
  urlMediaNameFor,
  updateUrlFile,
  setUrlBootStage,
  skipQueuedUrlFiles,
  dismissUrlBoot,
  slotLabel,
} from '@/state/urlBoot.svelte';
import { images, setMounted, clearMounts } from '@/state/images.svelte';
import { configFromMounts } from '@/lib/recentMachines';
import {
  canonicalParamName,
  planMediaFetch,
  findMember,
  pickArchiveFile,
  MediaUrlError,
  decodeConfigParam,
  type MediaFetchPlan,
} from '@/lib/mediaUrl';
import { formatSize, orList } from '@/lib/format';
import { floppyDriveType, identifyRom, MEDIA_TYPES, type MediaTypeId } from '@/lib/media';
import {
  addUrlConfigParam,
  applyUrlConfig,
  busNamedDrive,
  emptyUrlConfigParams,
  isUrlConfigParam,
  type UrlConfigParams,
} from '@/lib/urlConfig';
import { persistAs, storeRomPair, streamToOpfs, stagedArchiveFormat } from './upload';
import { rmPath, walkFiles } from './vfs';
import { scratchPath, FD_DIR, HD_DIR } from '@/lib/opfsPaths';
import {
  parseBlankValue,
  blankUrlHash,
  blankDiskName,
  floppyBlankPlan,
  hardDiskBlankPlan,
  hardDiskSpecRefused,
  type BlankPlan,
  type BlankSpec,
} from '@/lib/blankMedia';
import { gsReason, plainCoreError } from '@/lib/gsResult';
import {
  getActiveProfile,
  getProfile,
  modelName,
  type ConfigDocument,
  type MachineProfile,
  type StorageBus,
} from './profile';
import { locateBay, orderedHardDisks } from '@/lib/machineConfig';
import {
  attachHardDisk,
  bayAt,
  mountImage,
  machineDevices,
  type MachineDevice,
  attachCdrom,
  detectFdDriveCount,
  insertFloppy,
  type MediaResult,
} from './media';
import { importImage, storedDmgName, type DiskCategory, type ImportSource } from './importImage';
import { decompressor } from '@/lib/zipStream';

export interface UrlMediaParams {
  rom: string | null;
  // A second ROM= value: the other chip of a ROM dumped as two byte-wide
  // halves (the Lisa's 341-0175/341-0176).  The page interleaves the pair.
  romPair: string | null;
  vrom: string | null;
  model: string | null;
  speed: string | null;
  // The configuration document from ?config= (decoded), or null.
  config: Record<string, unknown> | null;
  // ?config= was given but is not base64url JSON.
  configInvalid: boolean;
  floppies: Array<{ slot: string; url: string }>;
  hardDisks: Array<{ slot: string; url: string }>;
  cd: string | null;
  // The configuration edits by name (lib/urlConfig.ts): every parameter
  // that is not one of the above or another the page reads.
  settings: UrlConfigParams;
}

// Parse a URLSearchParams (or compatible) into structured params.  Names
// match case-insensitively (`ROM`, `Rom`, `rom` are one parameter; `HD` is
// `hd0`); the first occurrence of a name wins, a later spelling of it is
// ignored with a console warning.  The one exception is a second `rom=`:
// the other half of a two-chip ROM.  Any other name is a configuration edit
// (settings), unless the page reads it for something else.
export function parseUrlMediaParams(params: URLSearchParams): UrlMediaParams {
  const seen = new Map<string, string>();
  const settings = emptyUrlConfigParams();
  let romPair: string | null = null;
  for (const [k, v] of params.entries()) {
    const name = canonicalParamName(k);
    if (!name) {
      if (isUrlConfigParam(k.toLowerCase())) addUrlConfigParam(settings, k, v);
      continue;
    }
    if (name === 'rom' && seen.has('rom') && romPair === null) {
      romPair = v;
      continue;
    }
    if (seen.has(name)) {
      console.warn(`[urlMedia] ignoring ${k}=: ${name} is already set`);
      continue;
    }
    seen.set(name, v);
  }
  const out: UrlMediaParams = {
    rom: seen.get('rom') ?? null,
    romPair,
    vrom: seen.get('vrom') ?? null,
    model: seen.get('model') ?? null,
    speed: seen.get('speed') ?? null,
    config: null,
    configInvalid: false,
    floppies: [],
    hardDisks: [],
    cd: seen.get('cd') ?? null,
    settings,
  };
  const config = seen.get('config');
  if (config !== undefined) {
    out.config = decodeConfigParam(config);
    out.configInvalid = out.config === null;
  }
  for (const [name, v] of seen) {
    if (/^fd\d+$/.test(name)) out.floppies.push({ slot: name, url: v });
    if (/^hd\d+$/.test(name)) out.hardDisks.push({ slot: name, url: v });
  }
  return out;
}

// ?speed= as the toolbar's pacing mode, or null when absent or unknown.
// Accepts the core's three names only (paced, accelerated, turbo), as the
// scheduler.mode attribute and the headless --speed flag do.
export function urlSchedulerMode(speed: string | null): SchedulerMode | null {
  switch ((speed ?? '').toLowerCase()) {
    case 'paced':
      return 'live';
    case 'accelerated':
      return 'accel';
    case 'turbo':
      return 'turbo';
    default:
      return null;
  }
}

// --- Cancel and stall --------------------------------------------------------
//
// Every download of a URL boot goes through urlFetch: the progress view's
// Cancel aborts them all (cancelUrlBoot), and one that brings no data for
// STALL_MS fails as stalled, so a stalled ROM does not leave the page on the
// progress view for good.  An aborted download leaves nothing behind: the
// staged file and an import's partial image are removed on that exit as on
// any other.

// How long a download may bring no data before it fails.
let stallMs = 60_000;
// The running URL boot's downloads; replaced by each processUrlMedia.
let bootAbort = new AbortController();
// The user cancelled the running URL boot.
let userCancelled = false;
// The URLs whose download stalled in this boot: a failure that surfaces
// downstream (the image writer, the staging copy) is said as a stall.
const stalledUrls = new Set<string>();

// What a download that stopped bringing data says.
export const STALLED_TEXT = 'no data for 60 seconds: the download stalled';

// For tests: a shorter stall.
export function _setStallMsForTests(ms: number): void {
  stallMs = ms;
}

// The progress view's Cancel: every download stops, nothing is booted, and
// the page goes back to Home.  The import in flight (the status bar's
// Cancel) is told too, so it removes its partial image.
export function cancelUrlBoot(): void {
  if (userCancelled) return;
  userCancelled = true;
  bootAbort.abort(new MediaUrlError('cancelled'));
  activity.cancel?.();
  skipQueuedUrlFiles();
  dismissUrlBoot();
  showNotification('Download cancelled; nothing was started', 'info');
}

// A failed or stalled URL boot, again: the page reloads with its link.
// What the first try stored (the ROM, a disk stored with its URL as origin)
// is not downloaded again.
export function retryUrlBoot(): void {
  window.location.reload();
}

// Whether the user cancelled the running URL boot.
function cancelled(): boolean {
  return userCancelled;
}

// A failed download's toast, unless the user cancelled (then the failure
// is theirs, and said once by cancelUrlBoot).
function failNotice(label: string, msg: string): void {
  if (!userCancelled) showNotification(`${label}: ${msg}`, 'error');
}

// fetch() for a URL boot: aborted by cancelUrlBoot, and failed with
// STALLED_TEXT when STALL_MS pass without data (before the response, or
// between two chunks of its body).  A body is passed through so that every
// chunk restarts the clock.
async function urlFetch(url: string): Promise<Response> {
  const boot = bootAbort.signal;
  if (boot.aborted) throw boot.reason;
  const ctrl = new AbortController();
  const onBoot = () => ctrl.abort(boot.reason);
  boot.addEventListener('abort', onBoot, { once: true });
  let timer: ReturnType<typeof setTimeout> | undefined;
  const arm = () => {
    clearTimeout(timer);
    timer = setTimeout(() => {
      stalledUrls.add(url);
      ctrl.abort(new MediaUrlError(STALLED_TEXT));
    }, stallMs);
  };
  const done = () => {
    clearTimeout(timer);
    boot.removeEventListener('abort', onBoot);
  };
  arm();
  let res: Response;
  try {
    res = await fetch(url, { signal: ctrl.signal });
  } catch (e) {
    done();
    throw ctrl.signal.aborted ? ctrl.signal.reason : e;
  }
  if (!res.ok || !res.body) {
    done();
    return res;
  }
  arm();
  const body = res.body.pipeThrough(
    new TransformStream<Uint8Array, Uint8Array>({
      transform(chunk, c) {
        arm();
        c.enqueue(chunk);
      },
      flush: done,
    }),
  );
  return new Response(body, {
    status: res.status,
    statusText: res.statusText,
    headers: res.headers,
  });
}

export function hasUrlMedia(params: UrlMediaParams): boolean {
  return (
    !!(params.rom || params.vrom || params.cd) ||
    params.floppies.length > 0 ||
    params.hardDisks.length > 0
  );
}

// Top-level entry. Returns true if a machine was successfully booted.
export async function processUrlMedia(rawParams: URLSearchParams): Promise<boolean> {
  if (!isModuleReady()) {
    showNotification(
      'The emulator was still starting, so the link’s ROM and disks were not loaded; reload the page',
      'warning',
    );
    setUrlBootStage('failed', 'The emulator was not ready to take the URL’s media.');
    return false;
  }
  const params = parseUrlMediaParams(rawParams);
  if (!hasUrlMedia(params)) return false;
  bootAbort = new AbortController();
  userCancelled = false;
  stalledUrls.clear();

  // A Mac started without the drives its link means shows a black screen or a
  // "?": the link stops here, before anything is downloaded.
  const outdated = params.rom ? busNamedDrive(params.settings, params.config) : null;
  if (outdated) {
    const why =
      `it names its disk drives in an old way (${outdated}) that no longer works. ` +
      'Ask for a new link, or start the Mac from New Machine';
    showNotification(`The link was not started: ${why}`, 'error');
    setUrlBootStage('failed', `The link is out of date: ${why}.`);
    return false;
  }

  // Slot -> the path to attach it from: its persisted path, or undefined
  // when the fetch failed or the file was rejected.  One download at a time:
  // in parallel, every large image was in flight at once.
  const paths = new Map<string, string | undefined>();
  if (params.rom) {
    queueUrlFile('rom', params.rom);
    if (params.romPair) queueUrlFile('rom2', params.romPair);
  }
  if (params.vrom) queueUrlFile('vrom', params.vrom);
  for (const fd of params.floppies) queueUrlFile(fd.slot, fd.url);
  for (const hd of params.hardDisks) queueUrlFile(hd.slot, hd.url);
  if (params.cd) queueUrlFile('cd', params.cd);
  // A blank disk is listed under the name it will have (its extension is
  // the bus's, known once the model is).
  const hash = blankUrlHash(urlMediaEntries(params));
  for (const d of [...params.floppies, ...params.hardDisks]) {
    const blank = parseBlankValue(d.url);
    if (blank)
      updateUrlFile(d.slot, { name: blankDiskName(d.slot, blank.spec, hash, ''), blank: true });
  }

  // The ROM first: without it nothing boots, so the disks (which can be
  // hundreds of megabytes) are not fetched for nothing.
  if (params.rom && params.romPair)
    paths.set('rom', await fetchRomPair(params.rom, params.romPair));
  else if (params.rom) paths.set('rom', await fetchAndPersist('rom', params.rom, 'rom'));
  if (cancelled()) return false;
  if (params.rom && !paths.get('rom')) {
    skipQueuedUrlFiles();
    setUrlBootStage(
      'failed',
      'There is no ROM to boot: it could not be downloaded, or is not a ROM.',
    );
    return false;
  }

  const wanted: Array<[string, string, MediaTypeId]> = [];
  if (params.vrom) wanted.push(['vrom', params.vrom, 'vrom']);
  for (const fd of params.floppies) wanted.push([fd.slot, fd.url, 'fd']);
  for (const hd of params.hardDisks) wanted.push([hd.slot, hd.url, 'hd']);
  if (params.cd) wanted.push(['cd', params.cd, 'cdrom']);
  for (const [slot, url, category] of wanted) {
    if (cancelled()) return false;
    // A blank disk waits for the model (below).
    if (parseBlankValue(url) && (category === 'hd' || category === 'fd')) continue;
    paths.set(slot, await fetchAndPersist(slot, url, category));
  }
  if (cancelled()) return false;

  if (!params.rom) {
    // Without a ROM there's no machine to boot; insert floppies into the
    // existing machine if one is running (a resumed one included).  Whatever
    // does not go in is stored only, and said so.
    const live = machine.status === 'running' || machine.status === 'paused';
    const running = live ? await getActiveProfile().catch(() => null) : null;
    const drives = live ? await detectFdDriveCount(true) : null;
    await provideBlankFloppies(params, paths, hash, running, (n) => drives === null || n < drives);
    if (live) await insertUrlFloppies(params, paths);
    const unused = [...paths]
      .filter(([slot, p]) => p && !(live && slot.startsWith('fd')))
      .map(([slot]) => slotLabel(slot));
    if (unused.length)
      showNotification(
        `${unused.join(', ')}: stored in Images, not attached: ` +
          (live
            ? 'a link without rom= only inserts floppies into the running machine'
            : 'no machine is running, and a link without rom= boots none'),
        'warning',
      );
    return false;
  }

  // ROM-led boot. rom.identify tells us which models the image lights up;
  // prefer the URL's `model=` if it's in the compatible list, else pick the
  // first compatible model.
  const romPath = paths.get('rom');
  if (!romPath) {
    setUrlBootStage(
      'failed',
      'There is no ROM to boot: it could not be downloaded, or is not a ROM.',
    );
    return false;
  }
  const info = await identifyRom(gsEval, romPath);
  if (!info || !info.compatible.length) {
    showNotification('The link’s ROM is not the ROM of a machine Granny Smith emulates', 'error');
    setUrlBootStage(
      'failed',
      'The ROM was downloaded, but it is not one of a machine Granny Smith emulates.',
    );
    return false;
  }
  setUrlBootStage('booting');
  const chosen =
    params.model && info.compatible.includes(params.model) ? params.model : info.compatible[0];
  // Notices name the machine as the UI does ("Macintosh Plus"), not by id.
  const name = await modelName(chosen);
  // A model= this ROM cannot boot is reported, not silently replaced by the
  // ROM's first model as if the link had named it.
  if (params.model && chosen !== params.model) {
    const asked = await modelName(params.model);
    const names = await Promise.all(info.compatible.map(modelName));
    showNotification(
      `The link asks for a ${asked}, but its ROM is for the ${orList(names)}; starting a ${name}`,
      'warning',
    );
  }

  // One boot document: the core validates model/rom together, installs the
  // ROM itself and boots the model's own default RAM (there was a 4096 KB
  // fallback here, which two models cannot boot).  The URL's vROM is part of
  // it -- vrom= is the ROM of its card's slot -- unless it could not be
  // had (not downloaded, or not a vROM): then the boot goes ahead without
  // it, and says so.
  const vrom = paths.get('vrom');
  if (params.vrom && !vrom)
    showNotification(`Starting the ${name} without the link’s video card ROM`, 'warning');
  if (params.configInvalid)
    showNotification(
      `The link’s configuration (config=) could not be read; starting the ${name} as it comes`,
      'warning',
    );
  const profile = await getProfile(chosen);
  let config = urlConfig(profile, params);
  if (profile) {
    const applied = applyUrlConfig(profile, config, params.settings);
    config = applied.config;
    for (const w of applied.warnings) showNotification(`${w}; booting without it`, 'warning');
  }
  // With a config= or a storage=, hdN= is that configuration's N-th hard
  // disk (as attached below), blank ones too -- not the default's.
  const ownStorage = !!params.config || params.settings.storage !== null;
  const ownDisks =
    ownStorage && profile && config && Array.isArray(config.storage)
      ? orderedHardDisks(profile, config as unknown as ConfigDocument)
      : null;
  const floppyDoc = (config ?? profile?.defaults) as Partial<ConfigDocument> | undefined;
  await provideBlankFloppies(params, paths, hash, profile, (n) => {
    if (!profile) return true;
    const pos = profile.floppies[n];
    return !!pos && (floppyDoc?.floppies?.[pos.path] ?? pos.default) !== 'none';
  });
  for (const hd of params.hardDisks) {
    const blank = parseBlankValue(hd.url);
    if (!blank) continue;
    const n = parseInt(hd.slot.replace('hd', ''), 10);
    const own = ownDisks?.[n];
    const bus = !profile
      ? null
      : ownDisks
        ? own
          ? (locateBay(profile, own.bay)?.bus ?? null)
          : null
        : hardDiskBus(profile, n);
    const plan: BlankPlan = bus
      ? hardDiskBlankPlan(blank.spec, bus.blank_disks)
      : { ok: false, reason: `the ${name} has no hard disk ${n + 1} to create a blank disk for` };
    paths.set(hd.slot, await provideBlank(hd.slot, blank, plan, HD_DIR, hash));
  }
  // Cancelled while the last disk was made: no machine for a page that
  // went back to Home.
  if (cancelled()) return false;
  const bootArgs = {
    model: chosen,
    rom: romPath,
    ...(config ? { config: JSON.stringify(config) } : {}),
  };
  let booted = await gsEval('machine.boot', vrom ? { ...bootArgs, vrom } : bootArgs);
  if (booted !== true && vrom) {
    // The ROM of a card this machine does not have is left out, as every
    // other setting that does not fit is.
    const refused = booted;
    booted = await gsEval('machine.boot', bootArgs);
    if (booted === true) {
      const cards = Object.fromEntries((profile?.cards ?? []).map((c) => [c.id, c.label]));
      routePrintLine(`URL boot: vrom= refused: ${gsErrorText(refused)}`);
      notAttached('vrom', gsReason(refused, { [chosen]: name, ...cards }));
    }
  }
  if (booted !== true) {
    // A rejected document leaves the previous machine (or none) in place:
    // do not attach media to it or report a boot.
    // The core's words name its methods and ids: the notice says what went
    // wrong in the UI's words, the terminal keeps the core's text.
    const why = plainCoreError(gsErrorText(booted), { [chosen]: name });
    routePrintLine(`URL boot: machine.boot refused: ${gsErrorText(booted)}`);
    showNotification(`Could not start the ${name} from the link: ${why}`, 'error');
    setUrlBootStage('failed', `Could not start the ${name}: ${why}`);
    return false;
  }
  clearMounts();

  await insertUrlFloppies(params, paths);
  // ?hdN= is the default configuration's N-th hard disk (hd0 is the startup
  // disk, which the configuration names), on whatever bus it is -- not SCSI
  // id N on the first bus.
  // With a config= or a storage=, the N-th hard disk is that configuration's
  // (its startup disk first): a link that puts the disk on another bus (a
  // G3's ATA, not its default SCSI ID 0) gets it there.
  const configured = ownStorage ? await configuredHardDisks(config ?? {}) : null;
  for (const hd of params.hardDisks) {
    const p = paths.get(hd.slot);
    if (!p) continue;
    const n = parseInt(hd.slot.replace('hd', ''), 10);
    const dev = configured?.[n];
    // A position the model does not have, said as fd1= says it (the core's
    // refusal names its 0-based shell argument).
    if (!dev && !ownStorage && profile && !hardDiskBus(profile, n)) {
      notAttached(hd.slot, `this machine has no hard disk ${n + 1}`);
      continue;
    }
    report(hd.slot, p, dev ? await mountImage('hd', p, dev) : await attachHardDisk(p, n));
  }
  // ?cd= likewise: a configuration's own CD-ROM drive (a G3's on ATA), else
  // the default configuration's.
  const cdPath = paths.get('cd');
  if (cdPath) {
    const cd = ownStorage ? (await machineDevices('cd'))[0] : undefined;
    report('cd', cdPath, cd ? await mountImage('cd', cdPath, cd) : await attachCdrom(cdPath));
  }

  await reconcileUiWithMachine('boot');
  // On the Home screen's Recent list like a machine from the dialog: its
  // boot document and the stored media that went in.  The
  // URL's vrom= is not part of it: the core finds that ROM among the stored
  // ones, as for any boot.
  await recordRecentBoot(
    configFromMounts(
      { model: chosen, rom: romPath, config: (config ?? undefined) as ConfigDocument | undefined },
      images.mounted,
    ),
  );
  await prepareFreshMachine();
  // A medium that could not be had was said once, in a toast that is gone
  // long before anyone wonders why the Mac shows a question-mark disk:
  // the boot's own message names what it went without, and so does the
  // terminal, where it stays.
  const missing = urlBoot.files.filter((f) => f.status === 'failed');
  if (missing.length) {
    const list = missing.map((f) => `${f.label}: ${f.error ?? 'not available'}`).join('; ');
    // A stalled download may come through on a second try.
    const stalled = missing.some((f) => f.error === STALLED_TEXT);
    showNotification(
      `Started the ${name} without ${list}`,
      'warning',
      stalled ? [{ label: 'Retry', action: retryUrlBoot }] : undefined,
    );
    for (const f of missing)
      routePrintLine(
        `URL boot: ${f.label} (${f.slot}) not attached: ${f.error ?? 'not available'}`,
      );
  } else {
    showNotification(`Started the ${name} from the link`, 'info');
  }
  return true;
}

// The running machine's hard-disk devices in configuration order, the
// startup device (as `config` names it) moved first: what hd0, hd1, ...
// mean for a URL that brought its own configuration.
async function configuredHardDisks(config: Record<string, unknown>): Promise<MachineDevice[]> {
  const devs = await machineDevices('hd');
  const start = config.startup as { bay?: unknown } | null | undefined;
  const startBay = start && typeof start.bay === 'string' ? await bayAt(start.bay) : null;
  const i = startBay ? devs.findIndex((d) => d.bay === startBay.bay) : -1;
  if (i > 0) devs.unshift(...devs.splice(i, 1));
  return devs;
}

// The URL's media parameters as [canonical name, value] pairs, in a fixed
// order: what a blank disk's name is hashed from (lib/blankMedia.ts), so the
// same link names the same disks however its parameters are ordered.
function urlMediaEntries(params: UrlMediaParams): Array<[string, string]> {
  const out: Array<[string, string]> = [];
  if (params.rom) out.push(['rom', params.rom]);
  if (params.romPair) out.push(['rom2', params.romPair]);
  if (params.vrom) out.push(['vrom', params.vrom]);
  const bySlot = (a: { slot: string }, b: { slot: string }) =>
    parseInt(a.slot.slice(2), 10) - parseInt(b.slot.slice(2), 10);
  for (const fd of [...params.floppies].sort(bySlot)) out.push([fd.slot, fd.url]);
  for (const hd of [...params.hardDisks].sort(bySlot)) out.push([hd.slot, hd.url]);
  if (params.cd) out.push(['cd', params.cd]);
  return out;
}

// The bus the default configuration's `n`-th hard disk is on -- the one
// machine.attach_hd(path, n) attaches to -- or null when there is none.
function hardDiskBus(profile: MachineProfile, n: number): StorageBus | null {
  const dev = profile.defaults.storage.filter((d) => d.type === 'hd')[n];
  return dev ? (locateBay(profile, dev.bay)?.bus ?? null) : null;
}

// The blank floppies the URL asks for, each checked against its drive first:
// a position with no drive (`hasDrive`), or a size the drive of `profile`
// there cannot read, is refused with nothing created.
async function provideBlankFloppies(
  params: UrlMediaParams,
  paths: Map<string, string | undefined>,
  hash: string,
  profile: MachineProfile | null,
  hasDrive: (n: number) => boolean,
): Promise<void> {
  for (const fd of params.floppies) {
    const blank = parseBlankValue(fd.url);
    if (!blank) continue;
    const n = parseInt(fd.slot.replace('fd', ''), 10);
    const plan: BlankPlan = hasDrive(n)
      ? floppyBlankPlan(blank.spec, floppyDriveType(profile, n))
      : { ok: false, reason: `this machine has no floppy drive ${n + 1}` };
    paths.set(fd.slot, await provideBlank(fd.slot, blank, plan, FD_DIR, hash));
  }
}

// `slot`'s blank disk, in `dir`, by `plan`: the one an earlier load of this
// URL created when it is there (blank: -- reloading the link does not pile
// up blank images), else a new one (and always a new one for blank!:,
// which removes the old).  Created the way the New Machine dialog's Create
// blank image does (CreateImageDialog.svelte), plain blank for the guest to
// format.  Returns the path to attach from, or undefined -- the boot goes
// ahead without it -- with the reason in the progress view and a toast,
// as for a failed download.
async function provideBlank(
  slot: string,
  blank: BlankSpec,
  plan: BlankPlan,
  dir: string,
  hash: string,
): Promise<string | undefined> {
  const label = slotLabel(slot);
  const fail = (why: string): undefined => {
    showNotification(`${label}: ${why}`, 'error');
    updateUrlFile(slot, { status: 'failed', error: why });
    return undefined;
  };
  if (!plan.ok) return fail(plan.reason);
  const name = blankDiskName(slot, blank.spec, hash, plan.ext);
  const path = `${dir}/${name}`;
  updateUrlFile(slot, { name, blank: true });
  if ((await gsEval('files.path_exists', [path])) === true) {
    if (!blank.fresh) {
      updateUrlFile(slot, { status: 'done', reused: true });
      if (!urlBoot.requested) showNotification(`${label}: ${name} (blank, already stored)`, 'info');
      return path;
    }
    try {
      await rmPath(path, { checked: true });
    } catch (e) {
      return fail(`could not replace ${name}: ${e instanceof Error ? e.message : String(e)}`);
    }
  }
  const made = await gsEval('files.create', [path, plan.kind, plan.size]);
  if (made !== true) {
    // The core parses a hard disk's spec; its refusal is the spec's fault.
    if (plan.kind === 'hd') return fail(hardDiskSpecRefused(blank.spec));
    return fail(`could not create ${name}: ${gsErrorText(made)}`);
  }
  updateUrlFile(slot, { status: 'done' });
  if (!urlBoot.requested) showNotification(`${label}: ${name} (new blank disk)`, 'info');
  return path;
}

// The document to boot: ?config= as given, else -- when an ?fdN= names a
// floppy position the default configuration leaves empty -- the default
// configuration with a drive there (the position's first drive type), else
// null for the default configuration itself.
export function urlConfig(
  profile: MachineProfile | null,
  params: Pick<UrlMediaParams, 'config' | 'floppies'>,
): Record<string, unknown> | null {
  if (params.config) return params.config;
  if (!profile) return null;
  let doc: ConfigDocument | null = null;
  for (const fd of params.floppies) {
    // ?fdN= is the N-th floppy position (page syntax for its drive's path).
    const pos = profile.floppies[parseInt(fd.slot.replace('fd', ''), 10)];
    if (!pos || (profile.defaults.floppies[pos.path] ?? pos.default) !== 'none') continue;
    const type = pos.types.find((t) => t.id !== 'none');
    if (!type) continue;
    doc ??= JSON.parse(JSON.stringify(profile.defaults)) as ConfigDocument;
    doc.floppies[pos.path] = type.id;
  }
  // A drive at a later position needs the ones before it.
  if (doc) {
    for (const pos of profile.floppies) {
      if (doc.floppies[pos.path] !== 'none') continue;
      const later = profile.floppies.slice(profile.floppies.indexOf(pos) + 1);
      const type = pos.types.find((t) => t.id !== 'none');
      if (type && later.some((l) => doc!.floppies[l.path] && doc!.floppies[l.path] !== 'none'))
        doc.floppies[pos.path] = type.id;
    }
  }
  return doc as Record<string, unknown> | null;
}

// ?fdN= goes into drive N -- it always went into drive 0, so ?fd0=a&fd1=b
// left b refused and dropped -- and only a drive the machine has.
async function insertUrlFloppies(
  params: UrlMediaParams,
  paths: Map<string, string | undefined>,
): Promise<void> {
  const drives = await detectFdDriveCount(true);
  for (const fd of params.floppies) {
    const p = paths.get(fd.slot);
    if (!p) continue;
    const n = parseInt(fd.slot.replace('fd', ''), 10);
    if (n >= drives) {
      notAttached(fd.slot, `this machine has no floppy drive ${n + 1}`);
      continue;
    }
    report(fd.slot, p, await insertFloppy(p, null, n));
  }
}

// Record where a URL medium went, or say that it did not go in.
function report(slot: string, path: string, r: MediaResult): void {
  if (r.ok) setMounted(path, r.mount);
  else notAttached(slot, r.reason);
}

// A URL medium that was had but could not go in: its row is marked failed,
// so a URL boot's closing message names it with the media it went without;
// outside a URL boot, a toast says so.
function notAttached(slot: string, why: string): void {
  updateUrlFile(slot, { status: 'failed', error: why });
  if (!urlBoot.requested) showNotification(`${slotLabel(slot)}: not attached: ${why}`, 'error');
}

// An image of `category` an earlier download of `url` stored: one whose
// UDIF records that exact URL as its origin (gs-origin, written by the
// import; files.udif_info reads it back).  The URL is compared as given --
// two spellings of one file are two URLs.  A stored image is never written
// to (a machine's writes go to a delta of its own), so it is still what was
// downloaded.  Answers its path, the progress view and the run told, or
// null: then it is downloaded.  Only UDIF images carry an origin, which is
// why every hard disk or CD a URL brings is stored as one, whatever its size
// and however it arrived (fetchAndImport, storeCompact).
async function storedFromUrl(
  slot: string,
  url: string,
  category: MediaTypeId,
): Promise<string | null> {
  const origin = url.trim();
  const dir = MEDIA_TYPES[category].persistDir;
  const entries = await gsEval('files.list', [dir]);
  if (!Array.isArray(entries)) return null;
  for (const e of entries as { name?: unknown; kind?: unknown }[]) {
    if (typeof e?.name !== 'string' || e.kind === 'directory' || !/\.dmg$/i.test(e.name)) continue;
    const path = `${dir}/${e.name}`;
    const info = (await gsEval('files.udif_info', [path])) as {
      origin?: unknown;
      bytes?: unknown;
    } | null;
    if (!info || typeof info !== 'object' || info.origin !== origin) continue;
    const bytes = typeof info.bytes === 'number' ? info.bytes : 0;
    updateUrlFile(slot, {
      name: e.name,
      status: 'done',
      reused: true,
      received: bytes,
      total: bytes,
    });
    if (!urlBoot.requested)
      showNotification(`${slotLabel(slot)}: ${e.name} (already stored, not downloaded)`, 'info');
    return path;
  }
  return null;
}

// Fetch a URL, stage it, and persist it as `category`.  Returns the
// persisted /opfs/images/<category>/ path to attach from, or undefined when
// the fetch failed or the file is not valid as that category (rejected,
// with the validator's reason).  The staging copy is discarded either way.
async function fetchAndPersist(
  slot: string,
  url: string,
  category: MediaTypeId,
): Promise<string | undefined> {
  // A Mac archive the streamed import downloaded and left to the staged
  // flow: unpacked from that copy, not fetched again.
  let archive: string | undefined;
  if (category === 'hd' || category === 'cdrom') {
    const stored = await storedFromUrl(slot, url, category);
    if (stored) return stored;
    const imported = await fetchAndImport(slot, url, category);
    if (imported !== false && typeof imported !== 'object') return imported;
    if (typeof imported === 'object') archive = imported.archive;
  }
  const staged = await fetchAndStage(slot, url, category, archive);
  if (!staged) return undefined;
  try {
    if (category === 'hd' || category === 'cdrom') {
      const stored = await storeCompact(slot, staged, url, category);
      if (stored !== false) return stored;
    }
    const stored = await persistAs(staged.path, staged.name, category);
    if (stored.ok) return stored.path;
    rejectDownload(slot, staged.name, stored.reason);
    return undefined;
  } finally {
    await rmPath(staged.path);
  }
}

// Store a staged hard disk or CD as a compact UDIF recording `url` as its
// origin, so the next boot of the same link finds it (storedFromUrl) instead
// of downloading it again.  For the disks the streamed import leaves to the
// staged flow: a small one (onSmall), and a Mac archive member that import
// refuses (a Disk Copy 6 image -- NDIF -- unpacked, then converted).  Returns the
// stored path, undefined when the image was rejected, or false when the core
// cannot read the staged file as a disk (the caller stores it as it is, and
// the validator has its say).
async function storeCompact(
  slot: string,
  staged: { path: string; name: string },
  url: string,
  category: DiskCategory,
): Promise<string | undefined | false> {
  const part = scratchPath(`url_${slot}.dmg.part`);
  // Compressing a large disk takes a while: the progress view shows it,
  // rather than a finished row that sits there.
  const before = urlBoot.files.find((f) => f.slot === slot)?.status;
  updateUrlFile(slot, { status: 'storing', stored: { done: 0, total: 0 } });
  let last = 0;
  try {
    const r = await gsEvalWithProgress(
      'files.convert',
      [staged.path, part, 64, 1, 'udif', staged.name, url.trim()],
      (done, total) => {
        const now = performance.now();
        // At most ten a second, but always the last byte (the view then
        // says the result is being checked and stored).
        const end = total > 0 && done >= total;
        if (!end && now - last < 100) return;
        last = now;
        updateUrlFile(slot, { stored: { done, total } });
      },
    );
    if (!isGsObject(r)) {
      // The caller stores the staged file as it is.
      if (before) updateUrlFile(slot, { status: before });
      return false;
    }
    const name = storedDmgName(staged.name);
    const stored = await persistAs(part, name, category);
    if (stored.ok) {
      updateUrlFile(slot, { name: stored.path.split('/').pop() ?? name, status: 'done' });
      return stored.path;
    }
    rejectDownload(slot, staged.name, stored.reason);
    return undefined;
  } finally {
    await rmPath(part);
  }
}

// A download its slot's category refuses: rejected as the same file dropped
// on that category is, with the validator's reason, and never attached.
function rejectDownload(slot: string, name: string, reason: string): void {
  const why = `'${name}' ${reason}`;
  showNotification(`${slotLabel(slot)}: ${why}`, 'error');
  updateUrlFile(slot, { status: 'failed', error: why });
}

// Fetch a hard-disk or CD value and stream it into a compact UDIF
// (bus/importImage.ts): the body -- or the named member of a zip body, or a
// gzip body's content -- goes into the core's writer as it arrives, so a
// 45 MB download of a 2 GB disk never needs 2 GB.  A small file is staged,
// then stored as a UDIF too (storeCompact): only a UDIF records the URL it
// came from, which is what lets the next boot of the link reuse it.  Returns the path to attach from, undefined when
// nothing was stored, or -- when the body is a Mac archive, which the staged
// flow unpacks -- the archive as downloaded ({ archive }), or false when
// there is none to hand over.
async function fetchAndImport(
  slot: string,
  url: string,
  category: DiskCategory,
): Promise<string | undefined | false | { archive: string }> {
  const label = slotLabel(slot);
  let plan: MediaFetchPlan;
  try {
    plan = planMediaFetch(url, window.location.href);
  } catch (e) {
    const msg = fetchFailureText(e, url);
    failNotice(label, msg);
    updateUrlFile(slot, { status: 'failed', error: msg });
    return undefined;
  }
  const storeAs = urlMediaNameFor(slot, url);
  updateUrlFile(slot, { name: storeAs, status: 'downloading' });
  let res: Response;
  try {
    try {
      res = await urlFetch(plan.fetchUrl);
    } catch (e) {
      throw new MediaUrlError(fetchFailureText(e, plan.fetchUrl));
    }
    if (!res.ok) {
      const what = res.status === 404 ? 'not found' : `${res.status} ${res.statusText}`;
      throw new MediaUrlError(`${plan.containerName ?? plan.fileName}: ${what}`);
    }
  } catch (e) {
    const msg = fetchFailureText(e, plan.fetchUrl);
    failNotice(label, msg);
    updateUrlFile(slot, { status: 'failed', error: msg });
    return undefined;
  }
  const length = Number(res.headers.get('Content-Length'));
  const total = Number.isFinite(length) && length > 0 ? length : null;
  updateUrlFile(slot, { total });
  const source: ImportSource = res.body
    ? { kind: 'stream', stream: res.body, total }
    : { kind: 'blob', blob: await res.blob() };
  const progress = progressReporter(slot);
  let rejected = false;
  // In the status bar like an upload, with its Cancel button (importImage
  // sets it while the import can be cancelled).
  startActivity(storeAs, 'Downloading');
  const out = await importImage(
    source,
    plan.container === 'zip' ? plan.fileName : (plan.containerName ?? plan.fileName),
    {
      categories: [category],
      member: plan.container ? plan.member : null,
      storeAs,
      origin: url.trim(),
      keepArchive: true,
      onProgress: (read) => progress(read),
      // importImage discards the staged file when this returns.
      onSmall: async (path) => {
        const compact = await storeCompact(slot, { path, name: storeAs }, url, category);
        if (compact !== false) {
          rejected = compact === undefined;
          return compact ?? null;
        }
        const stored = await persistAs(path, storeAs, category);
        if (stored.ok) return stored.path;
        rejectDownload(slot, storeAs, stored.reason);
        rejected = true;
        return null;
      },
    },
  ).finally(endActivity);
  if (!out.handled) return out.archive ? { archive: out.archive } : false;
  if (!out.path) {
    if (!rejected)
      updateUrlFile(slot, {
        status: 'failed',
        error: stalledUrls.has(plan.fetchUrl) ? STALLED_TEXT : 'not stored',
      });
    return undefined;
  }
  const size = await gsEval('files.path_size', [out.path]);
  const name = out.path.split('/').pop() ?? plan.fileName;
  if (!urlBoot.requested)
    showNotification(
      `${label}: ${name}${typeof size === 'number' ? ` (${formatSize(size)} stored)` : ''}`,
      'info',
    );
  // The row's size is the disk's: what was received is the compressed
  // download, and only as of the last progress report.
  const disk = await diskBytes(out.path);
  updateUrlFile(slot, { name, status: 'done', ...(disk ? { received: disk, total: disk } : {}) });
  return out.path;
}

// The size of the disk a stored image holds: a UDIF's disk, not its
// compressed file; null when unknown.
async function diskBytes(path: string): Promise<number | null> {
  const info = (await gsEval('files.udif_info', [path])) as { bytes?: unknown } | null;
  if (info && typeof info === 'object' && typeof info.bytes === 'number') return info.bytes;
  const size = await gsEval('files.path_size', [path]);
  return typeof size === 'number' ? size : null;
}

// Fetch the two chips of a ROM dumped as byte-wide halves, and store them
// interleaved as one ROM, in whichever order verifies (upload.ts
// storeRomPair, which uploaded chips pair through too).  Returns the
// persisted path, or undefined (with a message) when the pair is not a ROM.
// Both halves' scratch files are discarded on every exit.
async function fetchRomPair(urlA: string, urlB: string): Promise<string | undefined> {
  const a = await fetchAndStage('rom', urlA, 'rom');
  if (!a) return undefined;
  let b: { path: string; name: string } | null = null;
  try {
    b = await fetchAndStage('rom2', urlB, 'rom');
    if (!b) return undefined;
    const name = `${a.name}+${b.name}`;
    const stored = await storeRomPair(a.path, b.path, name);
    if (stored.ok) return stored.path;
    rejectDownload('rom', name, stored.reason);
    return undefined;
  } finally {
    await rmPath(a.path);
    if (b) await rmPath(b.path);
  }
}

// A failed fetch() of `url`: a TypeError is the browser refusing to hand the
// page the response (no network, or no CORS header on it).
function fetchFailureText(e: unknown, url: string): string {
  if (e instanceof MediaUrlError) return e.message;
  if (e instanceof TypeError)
    return `could not read ${new URL(url).host}: network error, or the server does not allow this page to download it (CORS)`;
  return e instanceof Error ? e.message : String(e);
}

// Fetch a URL-media value and stage its bytes at a scratch path of its own
// (scratchPath, so a later URL boot of the same slot never writes the file a
// running machine may still be reading), streamed through the one chunked writer (upload.ts streamToOpfs).  When
// the value names a member of a container, the container is fetched whole
// and the member taken out of it by the core's archive reader (peeler, through
// files.archive.extract), whatever kind of archive it is; archive.org extracts
// zip members itself.  A container fetched without a member path gives a
// zip's first file of `category`, a Mac archive's found medium.  Returns the
// staged path and the name to store it under -- the caller discards it --
// or null, with nothing left behind.  `downloaded` is the value's body
// already staged (a Mac archive fetchAndImport left over): it is taken over,
// and nothing is fetched.
async function fetchAndStage(
  slot: string,
  url: string,
  category: MediaTypeId,
  downloaded?: string,
): Promise<{ path: string; name: string } | null> {
  const label = slotLabel(slot);
  let plan: MediaFetchPlan;
  try {
    plan = planMediaFetch(url, window.location.href);
  } catch (e) {
    const msg = fetchFailureText(e, url);
    failNotice(label, msg);
    updateUrlFile(slot, { status: 'failed', error: msg });
    if (downloaded) await rmPath(downloaded);
    return null;
  }
  const storeAs = urlMediaNameFor(slot, url);
  updateUrlFile(slot, { name: storeAs, status: downloaded ? 'unpacking' : 'downloading' });
  const staged = downloaded ?? scratchPath(`url_${slot}`);
  // What the file is stored and shown as: the URL's name, or what an
  // archive it came in held.
  let shown = storeAs;
  let handedOver = false;
  try {
    let ct = '';
    if (!downloaded) {
      let res: Response;
      try {
        res = await urlFetch(plan.fetchUrl);
      } catch (e) {
        throw new MediaUrlError(fetchFailureText(e, plan.fetchUrl));
      }
      if (!res.ok) {
        const what = res.status === 404 ? 'not found' : `${res.status} ${res.statusText}`;
        throw new MediaUrlError(`${plan.containerName ?? plan.fileName}: ${what}`);
      }
      const length = Number(res.headers.get('Content-Length'));
      const total = Number.isFinite(length) && length > 0 ? length : null;
      updateUrlFile(slot, { total });
      ct = res.headers.get('Content-Type') ?? '';
      const body = res.body ?? (await res.blob());
      if (!(await streamToOpfs(staged, body, progressReporter(slot)))) {
        const stalled = stalledUrls.has(plan.fetchUrl);
        const error = stalled ? STALLED_TEXT : 'could not store the download';
        if (stalled) failNotice(label, error);
        updateUrlFile(slot, { status: 'failed', error });
        return null;
      }
    }
    // Whether the download is an archive is the core's call, from its content.
    const archive = await stagedArchiveFormat(staged);
    if (plan.member !== null || archive) updateUrlFile(slot, { status: 'unpacking' });

    if (plan.member !== null) {
      // The value named a member: take exactly that one out.
      const pick = { member: plan.member, plan };
      if ((await unpackArchive(slot, staged, plan.containerName ?? plan.fileName, pick)) === null)
        return null;
    } else if (archive === 'gz' || (!archive && /gzip/i.test(ct))) {
      // A gzip body: what it holds (a floppy, a ROM).  Not a zip, though its
      // Content-Type ("application/gzip") says "zip" too.
      updateUrlFile(slot, { status: 'unpacking' });
      const gz = await xferReadAll(staged);
      const body = new ReadableStream<Uint8Array>({
        start(c) {
          c.enqueue(gz);
          c.close();
        },
      }).pipeThrough(decompressor('gzip'));
      await rmPath(staged);
      if (!(await streamToOpfs(staged, body))) return null;
      // Stored and listed as what it holds: System_6_0_5.dsk, not .dsk.gz.
      shown = storeAs.replace(/\.gz$/i, '') || storeAs;
    } else if (archive === 'zip' || /\bzip/i.test(ct)) {
      // A bare zip: its first file of the slot's kind, stored and announced
      // by that file's name, not the zip's.
      updateUrlFile(slot, { status: 'unpacking' });
      const hit = await unpackArchive(slot, staged, plan.fileName, { first: category });
      if (hit === null) return null;
      shown = hit.split('/').pop() || storeAs;
    } else if (archive) {
      await unpackArchive(slot, staged, plan.fileName, 'medium');
    }

    const size = await gsEval('files.path_size', [staged]);
    const sz = typeof size === 'number' ? ` (${formatSize(size)})` : '';
    // The progress view lists each file as it lands; a toast per file is
    // for a page that is not showing it.
    if (!urlBoot.requested) showNotification(`${label}: ${shown}${sz}`, 'info');
    updateUrlFile(slot, {
      name: shown,
      status: 'done',
      ...(typeof size === 'number' ? { received: size, total: size } : {}),
    });
    handedOver = true;
    return { path: staged, name: shown };
  } catch (e) {
    console.error(`[urlMedia] fetch ${slot} failed`, e);
    const msg = fetchFailureText(e, plan.fetchUrl);
    failNotice(label, msg);
    updateUrlFile(slot, { status: 'failed', error: msg });
    return null;
  } finally {
    // Every exit but the one handing the file to the caller discards it.
    if (!handedOver) await rmPath(staged);
  }
}

// A streamToOpfs progress callback for `slot`'s row in the progress view, at
// most ten updates a second (a large download reports every network chunk).
function progressReporter(slot: string): (bytes: number) => void {
  let last = 0;
  return (bytes) => {
    const now = performance.now();
    if (now - last < 100) return;
    last = now;
    updateUrlFile(slot, { received: bytes });
  };
}

// What to take out of an archive: the member a URL named, its first file of
// a media kind (a bare zip), or the medium files.find_media picks (a bare
// Mac archive).
type ArchivePick = { member: string; plan: MediaFetchPlan } | { first: MediaTypeId } | 'medium';

// Unpack the archive staged at `staged` (named `name`; zip, StuffIt, BinHex,
// Compact Pro, MacBinary, tar -- whatever the core's reader identifies) and
// put what `pick` names in its place.  Throws MediaUrlError when the file is
// not an archive and something was to be taken out of it, or when the member
// is absent (listing what is there).
async function unpackArchive(
  slot: string,
  staged: string,
  name: string,
  pick: ArchivePick,
): Promise<string | null> {
  if (!(await stagedArchiveFormat(staged))) {
    if (pick === 'medium') return '';
    throw new MediaUrlError(`${name} is not an archive this page can read`);
  }
  const extractDir = scratchPath(`url_${slot}_unpacked`);
  try {
    if ((await gsEval('files.archive.extract', [staged, extractDir])) !== true)
      throw new MediaUrlError(`could not unpack ${name}`);
    if (pick === 'medium') {
      await gsEval('files.find_media', [extractDir, staged]);
      return '';
    }
    // A subdirectory that cannot be listed rejects the URL's media, never
    // passes for an empty one.
    const names = await walkFiles(extractDir, { relative: true }).catch((e: unknown) => {
      throw new MediaUrlError(e instanceof Error ? e.message : String(e));
    });
    let hit: string | null;
    if ('first' in pick) {
      // The first file of the slot's kind (a read-me beside the disk is
      // passed over), checked as the slot's validator checks it.
      const kind = MEDIA_TYPES[pick.first];
      hit = await pickArchiveFile(names, async (n) => {
        const v = await kind.validate(`${extractDir}/${n}`, gsEval);
        return v.valid ? 'fits' : v.reject ? 'refused' : 'no';
      });
      if (!hit) throw new MediaUrlError(`${name}: the zip is empty`);
    } else {
      hit = findMember(names, pick.member);
      if (!hit) throw memberNotFound(pick.plan, names);
    }
    return (await gsEval('files.cp', [`${extractDir}/${hit}`, staged])) === true ? hit : null;
  } finally {
    await rmPath(extractDir);
  }
}

// The error for a member path that is not in its container.
function memberNotFound(plan: MediaFetchPlan, names: string[]): MediaUrlError {
  const shown = names.slice(0, 5).join(', ');
  return new MediaUrlError(
    `"${plan.member}" is not in ${plan.containerName}` +
      (names.length ? ` (it has ${shown}${names.length > 5 ? ', ...' : ''})` : ''),
  );
}
