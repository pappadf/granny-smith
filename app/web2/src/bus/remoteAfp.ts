// The page's file server on the emulated AppleTalk network: "Internet
// Archive", its own Chooser entry beside the Shared Folders server, its
// volumes remote trees the core caches in OPFS
// (src/core/network/afp_remote.h).  The core asks for a folder's listing or
// a file's data when the guest needs it, with an `afp_remote_request` event;
// the provider here fetches it, writes it to the request's `dest`, and answers
// with appletalk.remote.complete.  What a URI names, and how each answer is
// built, is lib/remoteAfp.ts.

import { gsEval, gsErrorText, gsOk, setRemoteRequestHandler } from './emulator';
import { streamToOpfs } from './upload';
import { AFP_REMOTE_DIR } from '@/lib/opfsPaths';
import {
  collectionListing,
  iaFetchUrl,
  iaFilesUrl,
  iaSearchUrl,
  iaUri,
  iaZipViewUrl,
  itemListing,
  parseIaUri,
  parseZipView,
  toListing,
  zipListing,
  type IaDoc,
  type IaFile,
  type RemoteEntry,
  type ZipMember,
} from '@/lib/remoteAfp';
import { slug } from '@/lib/fileName';
import { KEYS, readLS } from '@/lib/storage';
import { showNotification, toastShown } from '@/state/toasts.svelte';

interface VolumeSpec {
  name: string; // as the Chooser lists it (max 27 characters)
  uri: string;
}

interface ServerSpec {
  name: string;
  volumes: VolumeSpec[];
}

// archive.org's Macintosh collections that hold software one can run, each a
// volume.
export const INTERNET_ARCHIVE: ServerSpec = {
  name: 'Internet Archive',
  volumes: [
    {
      name: 'Software Library',
      uri: iaUri({ kind: 'collection', collection: 'softwarelibrary_mac' }),
    },
    {
      name: 'Shareware Games',
      uri: iaUri({ kind: 'collection', collection: 'MacintoshSharewareGames' }),
    },
    { name: 'HyperCard Stacks', uri: iaUri({ kind: 'collection', collection: 'hypercardstacks' }) },
    {
      name: 'Macintosh Garden',
      uri: iaUri({ kind: 'collection', collection: 'Macintosh_Garden_Collection' }),
    },
  ],
};

// The user's settings, in localStorage under SETTINGS_KEY (JSON):
//   { "disabled": true }   no remote server
export const SETTINGS_KEY = KEYS.remoteAfp;

interface Settings {
  disabled?: boolean;
}

function readSettings(): Settings {
  try {
    const raw = readLS(SETTINGS_KEY);
    const s = raw ? (JSON.parse(raw) as unknown) : null;
    return s && typeof s === 'object' ? (s as Settings) : {};
  } catch {
    return {};
  }
}

let unpackLimit = 64 << 20;
const inFlight = new Set<number>();

async function addServer(spec: ServerSpec): Promise<void> {
  const servers = await gsEval('appletalk.remote.servers');
  if (!(Array.isArray(servers) && servers.includes(spec.name))) {
    const r = await gsEval('appletalk.remote.add_server', [spec.name]);
    if (!gsOk(r)) {
      console.warn(`remote AFP: cannot add ${spec.name}: ${gsErrorText(r)}`);
      return;
    }
  }
  for (const v of spec.volumes) {
    const cache = `${AFP_REMOTE_DIR}/${slug(spec.name, 'volume')}/${slug(v.name, 'volume')}`;
    const r = await gsEval('appletalk.remote.add_volume', [spec.name, v.name, v.uri, cache]);
    if (!gsOk(r))
      console.warn(`remote AFP: cannot add ${spec.name} / ${v.name}: ${gsErrorText(r)}`);
  }
}

// Put the server on the network, and answer whatever the core already asked
// (a request made before this page was listening).  Once, after the module is
// ready.
export async function installRemoteAfp(): Promise<void> {
  if (readSettings().disabled) return;
  setRemoteRequestHandler(onRemoteRequest);
  const limit = await gsEval('appletalk.remote.unpack_limit');
  if (typeof limit === 'number' && limit >= 0) unpackLimit = limit;
  await addServer(INTERNET_ARCHIVE);
  const pending = await gsEval('appletalk.remote.requests');
  if (Array.isArray(pending))
    for (const r of pending)
      if (r && typeof r === 'object') onRemoteRequest(r as Record<string, unknown>);
}

// Empty AFP_REMOTE_DIR: the core deletes what it cached there and publishes the
// volumes anew.  Null, or why not (the Mac has one mounted).
export async function clearRemoteCache(): Promise<string | null> {
  const r = await gsEval('appletalk.remote.clear_cache');
  return gsOk(r) ? null : gsErrorText(r);
}

// The core's `afp_remote_request` event (bus/emulator.ts routes it here).
export function onRemoteRequest(d: Record<string, unknown>): void {
  const id = typeof d.id === 'number' ? d.id : Number(d.id);
  const op = d.op;
  const uri = d.uri;
  const dest = d.dest;
  if (!Number.isInteger(id) || typeof uri !== 'string' || typeof dest !== 'string') return;
  if (op !== 'list' && op !== 'fetch') return;
  if (inFlight.has(id)) return; // the event and the startup sweep both saw it
  inFlight.add(id);
  void serve(id, op, uri, dest).finally(() => inFlight.delete(id));
}

async function serve(id: number, op: 'list' | 'fetch', uri: string, dest: string): Promise<void> {
  let status = 1;
  let message = '';
  try {
    const ok =
      op === 'list'
        ? await streamToOpfs(dest, new TextEncoder().encode(toListing(await list(uri))))
        : await fetchTo(uri, dest);
    if (ok) status = 0;
    else message = 'could not write the result';
  } catch (err) {
    message = err instanceof Error ? err.message : String(err);
    console.warn(`remote AFP: ${op} ${uri} failed: ${message}`);
  }
  if (status) notifyFailure(op, message);
  await gsEval('appletalk.remote.complete', [id, status, message]);
}

// The Finder may show a folder it was refused as an empty one, so the page
// says why.  One notice at a time: a Mac that tries again fails again.
let lastNotice = -1;
function notifyFailure(op: 'list' | 'fetch', message: string): void {
  if (toastShown(lastNotice)) return;
  const what = op === 'list' ? 'a folder' : 'a file';
  lastNotice = showNotification(
    `Internet Archive: ${what} could not be opened — ${message}`,
    'error',
  );
}

// How long archive.org may stay silent.  The Mac's command waits for the answer
// and the Finder with it, so a request that is not being answered is given up;
// one whose data keeps coming may take as long as it needs.
export const SILENCE_MS = 30_000;

// Fetch `url` and hand the response to `read`, giving up after SILENCE_MS
// without a byte.  Throws why it failed, in words for the user.
async function request<T>(url: string, read: (res: Response) => Promise<T>): Promise<T> {
  const host = new URL(url).host;
  const ac = new AbortController();
  let timer: ReturnType<typeof setTimeout> | undefined;
  let broken = false; // the connection failed, or was given up
  const heard = () => {
    clearTimeout(timer);
    timer = setTimeout(() => ac.abort(), SILENCE_MS);
  };
  heard();
  try {
    const res = await fetch(url, { signal: ac.signal }).catch((err: unknown) => {
      broken = true;
      throw err;
    });
    if (!res.ok) throw new Error(`${res.status} ${res.statusText} from ${host}`);
    heard();
    const reader = res.body?.getReader();
    if (!reader) return await read(res);
    const body = new ReadableStream<Uint8Array<ArrayBuffer>>({
      async pull(out) {
        try {
          const { done, value } = await reader.read();
          heard();
          if (done) out.close();
          else out.enqueue(value);
        } catch (err) {
          broken = true;
          out.error(err);
        }
      },
      cancel: (reason) => reader.cancel(reason),
    });
    const result = await read(new Response(body));
    if (broken) throw new Error('the connection broke'); // a reader that swallowed it
    return result;
  } catch (err) {
    if (ac.signal.aborted)
      throw new Error(`${host} did not answer for ${SILENCE_MS / 1000} seconds`, { cause: err });
    if (broken) throw new Error(`${host} cannot be reached`, { cause: err });
    throw err;
  } finally {
    clearTimeout(timer);
  }
}

// What has been read this session, for the folders below it: a collection's
// items, an item's files, a zip's members.
const docsCache = new Map<string, Promise<IaDoc[]>>();
const filesCache = new Map<string, Promise<IaFile[]>>();
const zipCache = new Map<string, Promise<ZipMember[]>>();

function once<T>(cache: Map<string, Promise<T>>, key: string, load: () => Promise<T>): Promise<T> {
  let p = cache.get(key);
  if (!p) {
    p = load();
    cache.set(key, p);
    p.catch(() => cache.delete(key)); // a failure is tried again next time
  }
  return p;
}

// The largest collection read whole (the search's row limit).
const MAX_ITEMS = 10000;

async function list(uri: string): Promise<RemoteEntry[]> {
  const u = parseIaUri(uri);
  if (!u) throw new Error(`not a URI this page serves: ${uri}`);
  switch (u.kind) {
    case 'collection': {
      const docs = await once(docsCache, u.collection, async () => {
        const json = (await request(iaSearchUrl(u.collection, MAX_ITEMS), (res) => res.json())) as {
          response?: { docs?: IaDoc[] };
        };
        return json.response?.docs ?? [];
      });
      return collectionListing(u.collection, docs, u.bucket);
    }
    case 'item': {
      const files = await once(filesCache, u.item, async () => {
        const json = (await request(iaFilesUrl(u.item), (res) => res.json())) as {
          result?: IaFile[];
        };
        return json.result ?? [];
      });
      return itemListing(u.item, files, u.folder, unpackLimit);
    }
    case 'zip': {
      const key = `${u.item}/${u.zip}`;
      const members = await once(zipCache, key, async () =>
        parseZipView(await request(iaZipViewUrl(u.item, u.zip), (res) => res.text())),
      );
      return zipListing(u.item, u.zip, members, u.folder);
    }
    default:
      throw new Error(`not a folder: ${uri}`);
  }
}

async function fetchTo(uri: string, dest: string): Promise<boolean> {
  const url = iaFetchUrlOf(uri);
  if (!url) throw new Error(`not a file URI: ${uri}`);
  return request(url, async (res) =>
    streamToOpfs(dest, res.body ?? new Uint8Array(await res.arrayBuffer())),
  );
}

function iaFetchUrlOf(uri: string): string | null {
  const u = parseIaUri(uri);
  return u ? iaFetchUrl(u) : null;
}
