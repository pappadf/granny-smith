// URL-media addressing: how a `?rom=` / `?hd0=` / ... value becomes the
// request to make and, when the value continues through a container file,
// the member to take out of it.  Pure, so it is unit-tested directly
// (tests/unit/mediaUrl.test.ts).  bus/urlMedia.ts does the fetching.
//
// The URL is fetched as given, whatever the host: no host gets routing of
// its own.  A link that needs a particular endpoint (a CORS-enabled one, a
// server-side extraction) names that endpoint itself.
//
// A value is a URL whose PATH may continue through a container:
//
//   https://host/roms.zip/Mac%20IIci.ROM          zip member
//   https://host/disks/Games.sit/Dark%20Castle.img Mac-archive member
//
// Splitting rule, applied to the path only (never the query or fragment):
// the first segment with a container extension that is NOT the last segment
// ends the container URL; the rest, percent-decoded, is the member path.  A
// container as the last segment is just the file.

import { pad2 } from './time';
import { safeFileName } from './fileName';

// Extensions that end a container segment when a member path follows.
const CONTAINER_EXT = /\.(zip|sit|sea|cpt|hqx|bin)$/i;
const ZIP_EXT = /\.zip$/i;

// A value that cannot be turned into a request (the message is user-facing).
export class MediaUrlError extends Error {}

// How to fetch one URL-media value.
export interface MediaFetchPlan {
  // The URL to GET.
  fetchUrl: string;
  // Member to take out of the fetched container, or null when the response
  // is the file itself.
  member: string | null;
  // The container's kind when `member` is set.
  container: 'zip' | 'mac' | null;
  // The file's own name (the member's base name, or the URL's last segment),
  // decoded: what error messages call it, the import's hint for a streamed
  // UDIF (.dmg), and what the file is stored and shown as (urlMediaFileName).
  fileName: string;
  // The container's file name when the value named a member, for messages.
  containerName: string | null;
}

// Canonical parameter names: case-insensitive, `hd` / `fd` meaning the
// first bay / drive.  Returns null for names that are not URL-media keys.
export function canonicalParamName(name: string): string | null {
  const n = name.toLowerCase();
  if (n === 'hd') return 'hd0';
  if (n === 'fd') return 'fd0';
  if (/^(rom|vrom|model|speed|cd|config)$/.test(n) || /^(fd|hd)\d+$/.test(n)) return n;
  return null;
}

// Decode one path segment, keeping it as typed when it is not valid
// percent-encoding (a literal '%' a user left unencoded).
function decodeSegment(seg: string): string {
  try {
    return decodeURIComponent(seg);
  } catch {
    return seg;
  }
}

// Split a URL's path at the first container segment that has more path
// after it.  Returns null when the URL names a plain file.
export function splitContainer(url: URL): { containerPath: string[]; memberPath: string[] } | null {
  const segs = url.pathname.split('/').slice(1);
  for (let i = 0; i < segs.length - 1; i++) {
    if (CONTAINER_EXT.test(decodeSegment(segs[i])) && segs.slice(i + 1).some((s) => s !== '')) {
      return { containerPath: segs.slice(0, i + 1), memberPath: segs.slice(i + 1) };
    }
  }
  return null;
}

// The plan for a URL: the URL itself, or its container and the member path.
function planUrl(url: URL): MediaFetchPlan {
  const split = splitContainer(url);
  if (!split) {
    const last = url.pathname.split('/').pop() ?? '';
    return {
      fetchUrl: url.href,
      member: null,
      container: null,
      fileName: decodeSegment(last),
      containerName: null,
    };
  }
  const container = new URL(url.href);
  container.pathname = '/' + split.containerPath.join('/');
  const containerName = decodeSegment(split.containerPath[split.containerPath.length - 1]);
  const member = split.memberPath.filter((s) => s !== '').map(decodeSegment);
  return {
    fetchUrl: container.href,
    member: member.join('/'),
    container: ZIP_EXT.test(containerName) ? 'zip' : 'mac',
    fileName: member[member.length - 1],
    containerName,
  };
}

// Turn a URL-media value into its fetch plan.  `base` is the page's URL
// (relative values resolve against it).  Throws MediaUrlError when the value
// cannot work: not a URL, or http on an https page (the browser blocks mixed
// content).
export function planMediaFetch(value: string, base: string): MediaFetchPlan {
  let url: URL;
  try {
    url = new URL(value.trim(), base);
  } catch {
    throw new MediaUrlError(`not a valid URL: ${value}`);
  }
  if (url.protocol !== 'https:' && url.protocol !== 'http:')
    throw new MediaUrlError(`unsupported URL scheme ${url.protocol} in ${value}`);
  const page = new URL(base);
  if (url.protocol === 'http:' && page.protocol === 'https:')
    throw new MediaUrlError(
      `${url.href} is http:, and this page is https: — the browser blocks that download (mixed content); use an https: URL`,
    );
  return planUrl(url);
}

// The name a file fetched for URL slot `slot` is stored and shown under
// when its URL names no file (urlMediaFileName): the slot and the local date
// and time ("hd0_2026-10-04_17-42-05").  A ROM is stored under its own
// content id whatever it is called (lib/media.ts).
export function urlMediaName(slot: string, at: Date = new Date()): string {
  const date = `${at.getFullYear()}-${pad2(at.getMonth() + 1)}-${pad2(at.getDate())}`;
  const time = `${pad2(at.getHours())}-${pad2(at.getMinutes())}-${pad2(at.getSeconds())}`;
  return `${slot}_${date}_${time}`;
}

// A URL path segment that is the server's script, not the file it serves.
const SCRIPT_EXT = /\.(php\d?|cgi|aspx?|jsp|pl|py|cfm)$/i;

// What a file fetched for URL slot `slot` from `value` is stored and shown
// as: the file's own name from the URL ("System 7.5.3.img"; the member's,
// for a value that continues through a container), made safe for OPFS as
// an upload's is.  A URL whose last segment is a server script
// (…/view_archive.php?file=…), or names nothing, says nothing of the file:
// then the slot and the time (urlMediaName).
export function urlMediaFileName(
  slot: string,
  value: string,
  base: string,
  at: Date = new Date(),
): string {
  let name = '';
  try {
    name = planMediaFetch(value, base).fileName ?? '';
  } catch {
    // The fetch reports what is wrong with the URL.
  }
  // What OPFS or Windows reject, and trailing dots (lib/fileName.ts).
  name = safeFileName(name, '');
  if (!name || name.startsWith('.') || SCRIPT_EXT.test(name)) return urlMediaName(slot, at);
  return name;
}

// Find `member` among a container's entry names: the exact path, then the
// same path ignoring case, then a unique base-name match.  Returns the
// entry name or null.
export function findMember(names: string[], member: string): string | null {
  const want = member.replace(/^\/+/, '');
  if (names.includes(want)) return want;
  const lower = want.toLowerCase();
  const ci = names.filter((n) => n.toLowerCase() === lower);
  if (ci.length === 1) return ci[0];
  const base = lower.split('/').pop() ?? lower;
  const byBase = names.filter((n) => (n.split('/').pop() ?? '').toLowerCase() === base);
  return byBase.length === 1 ? byBase[0] : null;
}

// What a container's file is for the slot an archive was fetched for:
// 'fits' (a medium of the slot's kind), 'refused' (of that kind, but
// refused -- a damaged ROM dump, with the reason worth showing) or 'no'.
export type MemberFit = 'fits' | 'refused' | 'no';

// The file of a bare archive (no member named) a URL slot takes: the first,
// in name order, that `fit` says is of the slot's kind -- a read-me beside
// the disk is passed over.  When none is, the first one of the kind that is
// refused (its reason is then the one shown), else the first file, whose
// rejection says what was wrong.  "._" resource sidecars are never taken.
// Null for an archive with no file.
export async function pickArchiveFile(
  names: string[],
  fit: (name: string) => Promise<MemberFit>,
): Promise<string | null> {
  const files = names
    .filter((n) => !(n.split('/').pop() ?? '').startsWith('._'))
    .sort((a, b) => (a < b ? -1 : a > b ? 1 : 0));
  let refused: string | null = null;
  for (const n of files) {
    const f = await fit(n);
    if (f === 'fits') return n;
    if (f === 'refused') refused ??= n;
  }
  return refused ?? files[0] ?? null;
}

// Interleave two byte-wide ROM chips into one 16-bit image: `even` supplies
// bytes 0, 2, 4, … and `odd` bytes 1, 3, 5, … (equal lengths).
export function interleaveHalves(even: Uint8Array, odd: Uint8Array): Uint8Array {
  const out = new Uint8Array(even.length * 2);
  for (let i = 0; i < even.length; i++) {
    out[2 * i] = even[i];
    out[2 * i + 1] = odd[i];
  }
  return out;
}

// Decode ?config=: the configuration document as base64url-encoded JSON
// (RFC 4648 §5, padding optional).  Null when it is not that.
export function decodeConfigParam(value: string): Record<string, unknown> | null {
  try {
    const b64 = value.replace(/-/g, '+').replace(/_/g, '/');
    const padded = b64 + '='.repeat((4 - (b64.length % 4)) % 4);
    const bytes = Uint8Array.from(atob(padded), (c) => c.charCodeAt(0));
    const doc: unknown = JSON.parse(new TextDecoder().decode(bytes));
    return doc && typeof doc === 'object' && !Array.isArray(doc)
      ? (doc as Record<string, unknown>)
      : null;
  } catch {
    return null;
  }
}

// The inverse, for building a link to a configuration.
export function encodeConfigParam(doc: unknown): string {
  const bytes = new TextEncoder().encode(JSON.stringify(doc));
  let bin = '';
  for (const b of bytes) bin += String.fromCharCode(b);
  return btoa(bin).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '');
}
