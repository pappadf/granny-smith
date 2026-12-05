// One attach helper for every frontend path.
//
// initEmulator, the URL parameters, the drop auto-mount and the Images panel
// all attach media through here, and every call reports whether it worked.
// The core owns the positions: machine.attach_media names a device of the
// configuration by its bus and unit (the storage tree's ids), and
// machine.attach_hd / attach_cdrom are its shorthand for "the Nth hard disk /
// the CD-ROM drive of the model's default configuration".  Nothing here
// knows a bus.

import { gsEval, gsEvalWithProgress, gsOk, gsErrorText, isGsObject } from './emulator';
import {
  MEDIA_TYPES,
  identifyFile,
  identifyRom,
  identifyCardRom,
  type MediaTypeId,
  type RomIdentity,
} from '@/lib/media';
import type { MediaBay } from './profile';
import { images, type MountInfo } from '@/state/images.svelte';
import { findRole } from '@/lib/objectFind';

// The running machine's floppy drives, by their paths: the drives it was
// built with, which is what its configuration asked for (a position left
// empty has no drive), wherever its model puts them (find role=floppy_drive).
let fdDrives: string[] = [];

// How many floppy drives the running machine has.  Cached in the Images
// state (the badge names the drive only when there are several);
// refresh=true after a machine change.
export async function detectFdDriveCount(refresh = false): Promise<number> {
  if (images.fdDriveCount >= 0 && !refresh) return images.fdDriveCount;
  fdDrives = await findRole(gsEval, 'floppy_drive');
  images.fdDriveCount = fdDrives.length;
  return fdDrives.length;
}

// The path of floppy drive `d` (0 is the first), for a member of it.
async function fdDrive(d: number): Promise<string> {
  if (images.fdDriveCount < 0 || d >= fdDrives.length) await detectFdDriveCount(true);
  return fdDrives[d] ?? `floppy_drive_${d}_absent`; // a path that resolves to nothing
}

export type MediaResult =
  | { ok: true; mount: MountInfo }
  // `full`: nothing was wrong with the image; every drive is occupied.
  | { ok: false; reason: string; full?: boolean };

function bayResult(kind: 'hd' | 'cd', r: unknown): MediaResult {
  if (!isGsObject(r)) return { ok: false, reason: gsErrorText(r) };
  const bay = r as Partial<MediaBay>;
  return { ok: true, mount: { kind, bus: bay.bus ?? '', drive: bay.id ?? 0 } };
}

// Attach a hard disk to the default configuration's `n`-th hard disk (0 is
// the startup disk), on whatever bus it is.
export async function attachHardDisk(path: string, n = 0): Promise<MediaResult> {
  return bayResult('hd', await gsEval('machine.attach_hd', [path, n]));
}

// An image into the configuration's device at (bus, unit): a hard disk's
// image, or a disc in a CD-ROM drive.
export async function attachMedia(
  bus: string,
  unit: number,
  type: string,
  path: string,
): Promise<MediaResult> {
  const kind = type === 'cd' ? 'cd' : 'hd';
  return bayResult(kind, await gsEval('machine.attach_media', [bus, unit, type, path]));
}

// One storage device of the running machine (machine.storage): a position
// an image attaches to, as its configuration built it.
export interface MachineDevice {
  bus: string;
  busLabel: string;
  unit: number;
  position: string;
  type: 'hd' | 'cd';
  present: boolean;
}

// The running machine's devices that take `type`.
export async function machineDevices(type: 'hd' | 'cd'): Promise<MachineDevice[]> {
  const r = await gsEval('machine.storage');
  if (!Array.isArray(r)) return [];
  return (r as Record<string, unknown>[])
    .filter((d) => d.type === type)
    .map((d) => ({
      bus: String(d.bus ?? ''),
      busLabel: String(d.bus_label ?? d.bus ?? ''),
      unit: Number(d.unit ?? 0),
      position: String(d.position ?? ''),
      type,
      present: d.present === true,
    }));
}

// "Internal SCSI · ID 0 · Internal hard disk bay".
export function deviceLabel(d: MachineDevice): string {
  return d.position ? `${d.busLabel} · ${d.position}` : d.busLabel;
}

// An image into one of the running machine's devices that take `type`:
// `device`, or the first with nothing in it.  A hard disk only ever goes to a
// hard-disk device the machine was built with (drives are construction).
export async function mountImage(
  type: 'hd' | 'cd',
  path: string,
  device?: MachineDevice,
): Promise<MediaResult> {
  if (device) return attachMedia(device.bus, device.unit, device.type, path);
  const devices = await machineDevices(type);
  if (!devices.length)
    return {
      ok: false,
      reason: type === 'hd' ? 'this machine has no hard disk' : 'this machine has no CD-ROM drive',
    };
  const free = devices.find((d) => !d.present);
  if (!free)
    return {
      ok: false,
      full: true,
      reason: type === 'hd' ? 'every hard disk is in use' : 'every CD-ROM drive is full',
    };
  return attachMedia(free.bus, free.unit, free.type, path);
}

// Insert a CD into the default configuration's CD-ROM drive (refused when the
// running machine has none there).
export async function attachCdrom(path: string): Promise<MediaResult> {
  return bayResult('cd', await gsEval('machine.attach_cdrom', [path]));
}

// Insert a floppy into `drive`, or, with no drive, into the first empty one
// of the machine's drives — the physical
// metaphor of dropping a disk into a Mac.  Every UI path inserts the disk as
// it is, as a drop does (`writable` null): writable, unless the disk records
// its own write protection (a MOOF capture of a locked original); `writable`
// true or false overrides that.
export async function insertFloppy(
  path: string,
  writable: boolean | null,
  drive?: number,
): Promise<MediaResult> {
  const insert = async (d: number): Promise<MediaResult> => {
    const args = writable === null ? [path] : [path, writable];
    const r = await gsEval(`${await fdDrive(d)}.insert`, args);
    return gsOk(r)
      ? { ok: true, mount: { kind: 'fd', bus: 'floppy', drive: d } }
      : { ok: false, reason: gsErrorText(r) };
  };
  if (drive !== undefined) return insert(drive);
  const count = await detectFdDriveCount(true);
  for (let d = 0; d < count; d++) {
    if ((await gsEval(`${await fdDrive(d)}.present`)) === true) continue;
    // An empty drive that refuses means the image could not be opened, not
    // that the drives are full; the next drive would refuse it too.
    return insert(d);
  }
  return {
    ok: false,
    full: count > 0,
    reason: count > 0 ? 'every floppy drive is full' : 'this machine has no floppy drive',
  };
}

// What the running machine holds, as path → MountInfo: each floppy drive's
// disk (its source path) and each storage device's image, with the bay
// machine.storage names for it -- the same MountInfo insertFloppy and
// attachMedia answer, so the badge and the eject target are the same as if
// the page had attached it.  For a machine the page attached nothing to (a
// checkpoint restore).  A query that fails leaves its drive out.
export async function readMounts(): Promise<Record<string, MountInfo>> {
  const out: Record<string, MountInfo> = {};
  const count = await detectFdDriveCount(true);
  for (let d = 0; d < count; d++) {
    const name = await gsEval(`${await fdDrive(d)}.image.source`);
    if (gsOk(name) && typeof name === 'string' && name)
      out[name] = { kind: 'fd', bus: 'floppy', drive: d };
  }
  const devices = await gsEval('machine.storage');
  if (!Array.isArray(devices)) return out;
  for (const d of devices as Record<string, unknown>[]) {
    const bay = d.media as Partial<MediaBay> | undefined;
    if (d.present !== true || typeof d.source !== 'string' || !d.source || !bay) continue;
    out[d.source] = {
      kind: d.type === 'cd' ? 'cd' : 'hd',
      bus: bay.bus ?? '',
      drive: bay.id ?? 0,
    };
  }
  return out;
}

// Take a medium back out, wherever attach put it.
export async function ejectMedia(mount: MountInfo): Promise<{ ok: boolean; reason?: string }> {
  const r =
    mount.kind === 'fd'
      ? await gsEval(`${await fdDrive(mount.drive)}.eject`)
      : await gsEval('machine.eject_media', [mount.bus ?? '', mount.drive]);
  return gsOk(r) ? { ok: true } : { ok: false, reason: gsErrorText(r) };
}

// Every image the running machine is using: what its drives hold (readMounts)
// and what the page recorded attaching.  Renaming, moving or deleting one of
// these under the machine leaves it writing to a path that no longer exists,
// so every checkpoint (and Save State, and the next Resume) fails.
export async function pathsInUse(): Promise<Set<string>> {
  const out = new Set(Object.keys(images.mounted));
  try {
    for (const p of Object.keys(await readMounts())) out.add(p);
  } catch {
    // No machine to ask: the page's own record is all there is.
  }
  return out;
}

// The first image in use that is one of `paths` or lies under one of them (a
// folder, an archive holding the medium), or null.
export async function imageInUseUnder(paths: string[]): Promise<string | null> {
  const used = await pathsInUse();
  for (const p of paths) for (const u of used) if (u === p || u.startsWith(`${p}/`)) return u;
  return null;
}

// Whether a machine exists to attach to: asked of the core, since a machine
// booted from the terminal exists before it first runs.
export async function machineCreated(): Promise<boolean> {
  return (await gsEval('machine.created')) === true;
}

// Whether floppy drive `d` holds a disk.
export async function fdDrivePresent(d: number): Promise<boolean> {
  return (await gsEval(`${await fdDrive(d)}.present`)) === true;
}

// The floppy layout `path` is (gcr400, gcr800, mfm720, mfm1440), or "" when
// it is no floppy (files.identify).
export async function identifyFloppy(path: string): Promise<string> {
  return (await identifyFile(gsEval, path))?.floppy ?? '';
}

// Whether the core takes `path` as a medium of type `id` (lib/media).
export async function validateMedium(id: MediaTypeId, path: string): Promise<boolean> {
  return (await MEDIA_TYPES[id].validate(path, gsEval)).valid;
}

// The ROM at `path` as the core identifies it (lib/media identifyRom).
export function romIdentity(path: string): Promise<RomIdentity | null> {
  return identifyRom(gsEval, path);
}

// The card ROM at `path` as the core identifies it (lib/media identifyCardRom).
export function cardRomIdentity(
  what: 'vrom' | 'prom',
  path: string,
): ReturnType<typeof identifyCardRom> {
  return identifyCardRom(gsEval, what, path);
}

// Create a blank image of `kind` and `size` at `path` (files.create): a
// profile's blank-disk entry, or a floppy of its size.  true when made, or
// the core's reason.
export async function createBlankImage(
  disk: { kind: string; size: number | string },
  path: string,
): Promise<true | string> {
  const res = await gsEval('files.create', [path, disk.kind, disk.size]);
  return res === true ? true : gsErrorText(res);
}

// Convert the image at `src` to a UDIF at `dest` (files.convert, an I/O
// job reporting its progress): the core's stats, or its reason.
export async function convertImage(
  src: string,
  dest: string,
  onProgress: (done: number, total: number) => void,
): Promise<{ bytes_in?: number; stored_bytes?: number } | string> {
  const r = await gsEvalWithProgress('files.convert', [src, dest], onProgress);
  return isGsObject(r) ? (r as { bytes_in?: number; stored_bytes?: number }) : gsErrorText(r);
}

// The file name an attached image suggests for itself (`<image>.source`).
export async function imageFileName(target: string): Promise<string> {
  const r = await gsEval(`${target}.source`);
  return typeof r === 'string' ? r : '';
}

// Export an attached image to `dest`: true, or the core's raw answer (an
// error naming why, or false).
export async function exportImage(target: string, dest: string): Promise<unknown> {
  return gsEval(`${target}.export`, [dest]);
}
