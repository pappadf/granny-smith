// Shared TypeScript shapes for the bus layer. Anything that crosses the
// bus seam (UI <-> emulator / OPFS) goes through one of these types.

import type { ConfigDocument } from './profile';

// One image for one storage position of the configuration: the bay it goes
// in, by its path as the tree's units name it.
export interface MediaImage {
  bay: string; // "machine.scsi.bus.device[0]", "machine.disk"
  type: string; // "hd" | "cd"
  path: string;
}

export interface MachineConfig {
  /** Model id as accepted by `machine.boot` (e.g. "plus", "se30", "iici"). */
  model: string;
  /** ROM image path (under /opfs/images/rom/).  machine.boot requires it:
   *  the boot inherits nothing. */
  rom?: string;
  /** The configuration document (bus/profile.ts ConfigDocument), sent as
   *  machine.boot's config=.  Omitted: the model's default configuration.
   *  Card ROMs are not configuration: the core resolves each card's ROM
   *  from the files the platform offers, or boots its substitute. */
  config?: ConfigDocument;
  /** Floppy images by drive, the drive's path ("machine.floppy.drive[0]"). */
  floppies?: Record<string, string>;
  /** Images for the configuration's hard disks and CD-ROM drives, each by
   *  its bay (which takes it: bus/media.ts attachMedia). */
  media?: MediaImage[];
}

export interface RomInfo {
  name: string;
  path: string;
  size: number;
}

export interface OpfsEntry {
  name: string;
  path: string;
  kind: 'file' | 'directory';
  // A file the core can descend into (an image or archive), from files.list:
  // null when only a decode can tell (a compressed archive member), which
  // opening it probes.
  expandable?: boolean | null;
  // A file's size in bytes, when known (a Mac file's data fork).
  size?: number;
  // A Mac file's resource fork in bytes (inside a disk image), when it has one.
  rsrcSize?: number;
  // Modification time in Unix seconds; 0 or absent when unknown.
  mtime?: number;
}

export type ImageCategory = 'rom' | 'vrom' | 'prom' | 'fd' | 'hd' | 'cd';

// One checkpoint as surfaced by opfs.scanCheckpoints(). The dir name is
// `<machine_id>-<created>` per docs/checkpointing.md; `label` and `machine`
// come from the dir's manifest.json when present (best-effort).
export interface CheckpointEntry {
  /** OPFS path of the checkpoint directory (e.g. /opfs/checkpoints/abc…-…) */
  path: string;
  /** Directory basename — `<id>-<created>` */
  dirName: string;
  /** 16 hex chars from the dir name */
  id: string;
  /** Compact ISO 8601 from the dir name */
  created: string;
  /** Human label (manifest.json `label`, else the formatted timestamp) */
  label: string;
  /** The machine's model id (manifest.json `machine.model`), null if unknown */
  model: string | null;
  /** Its RAM in bytes (manifest.json `machine.ram_bytes`), 0 if unknown */
  ramBytes: number;
  /** Sum of file sizes inside the dir; 0 if unreadable */
  sizeBytes: number;
  /** A checkpoint the user created (self-contained, under saved/), not a
   *  machine's own background checkpoint */
  saved: boolean;
  /** The checkpoint file itself, for one saved loose in the checkpoints
   *  folder (`checkpoint.save "/opfs/checkpoints/<name>"`); absent for a
   *  directory, whose file is `<path>/state.checkpoint` (checkpointFile) */
  file?: string;
  /** When its file was last written (compact ISO 8601 UTC), when known: an
   *  autosave's date is its latest save, not its directory's creation */
  savedAt?: string;
}

/** The checkpoint file of a Checkpoints-tab row */
export function checkpointFile(row: CheckpointEntry): string {
  return row.file ?? `${row.path}/state.checkpoint`;
}
