// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Names the page makes for files and folders, one function per intent.
// Several end up as stored names (blank disks, checkpoint downloads, the
// AFP cache), so each rule is fixed: change one only with what it renames.
// (The LaserWriter's document name, printer/platenRing.ts documentName,
// mirrors the core's printer rule and stays beside it.)

// OPFS-safe, keeping the user's name: replace the characters OPFS or
// Windows reject (notably ':' which the HFS reader produces from an
// in-name '/') and trim trailing dots/spaces.  Spaces and leading dots
// are kept; `fallback` when nothing is left.
export function safeFileName(name: string, fallback = 'untitled'): string {
  return name.replace(/[\\/:*?"<>|]/g, '_').replace(/[ .]+$/g, '') || fallback;
}

// Conservative ASCII: keep alphanumerics, '.', '_' and '-'; everything else
// becomes '_', a run of it one '_' (or, with collapse false, one per
// character).  May return "".
export function sanitizeName(name: string, opts: { collapse?: boolean } = {}): string {
  return name.replace(opts.collapse === false ? /[^A-Za-z0-9._-]/g : /[^A-Za-z0-9._-]+/g, '_');
}

// A folder-name slug: runs of anything but letters and digits become one
// '-', none at either end; `fallback` when nothing is left.
export function slug(s: string, fallback: string): string {
  return s.replace(/[^A-Za-z0-9]+/g, '-').replace(/^-|-$/g, '') || fallback;
}

// The name the Create blank disk dialog offers for a new disk of `bytes`
// (decision 28): "Untitled 20 MB", "Untitled 800 KB", "Untitled 1.4 MB" --
// a readable default the user can change before Create.  The size is the
// one the size list's `label` starts with when it has one ("10 MB ProFile
// (19456 blocks)" is a 10 MB disk, though 9.5 binary megabytes), else the
// bytes in binary megabytes, rounded as that list rounds them; the 1.4 MB
// floppy keeps its familiar name.
export function blankDiskDefaultName(bytes: number, label = ''): string {
  const size = /^(\d+(?:\.\d+)?) ?([KMG]B)\b/.exec(label);
  if (size) return `Untitled ${size[1]} ${size[2]}`;
  const KB = 1024;
  const MB = 1024 * KB;
  if (bytes === 1440 * KB) return 'Untitled 1.4 MB';
  if (bytes < MB) return `Untitled ${Math.round(bytes / KB)} KB`;
  return `Untitled ${Math.round(bytes / MB)} MB`;
}
