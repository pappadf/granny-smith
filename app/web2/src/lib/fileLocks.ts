// Which stored files the machines of this browser's tabs are using.
//
// Every tab shares the files under /opfs, but a tab knows only its own
// machine.  So each tab holds a shared Web Lock named after every file its
// machine uses; the browser drops them when the tab goes, however it goes.
// A browser without Web Locks tells the tabs nothing about each other.

const PREFIX = 'gs-file:';

// This tab's locks: the ones it wants, with the way to give each back once
// it is granted, and how many of a name it holds right now.
const wanted = new Map<string, { release?: () => void }>();
const held = new Map<string, number>();

function lockManager(): LockManager | undefined {
  return (globalThis.navigator as Navigator | undefined)?.locks;
}

function count(path: string, by: number): void {
  held.set(path, (held.get(path) ?? 0) + by);
}

// Hold the locks of exactly `paths`: new ones are taken, the others released.
export function holdFiles(paths: Iterable<string>): void {
  const locks = lockManager();
  if (!locks?.request) return;
  const next = new Set(paths);
  for (const [path, w] of wanted) {
    if (next.has(path)) continue;
    wanted.delete(path);
    w.release?.();
  }
  for (const path of next) {
    if (wanted.has(path)) continue;
    const w: { release?: () => void } = {};
    wanted.set(path, w);
    let granted = false;
    locks
      .request(PREFIX + path, { mode: 'shared' }, () => {
        granted = true;
        count(path, 1);
        // Released before it was granted: nothing to hold
        if (wanted.get(path) !== w) return undefined;
        return new Promise<void>((resolve) => (w.release = resolve));
      })
      .catch(() => {}) // refused: the other tabs do not see this file
      .finally(() => {
        if (granted) count(path, -1);
      });
  }
}

// The files other tabs hold.
export async function filesHeldElsewhere(): Promise<string[]> {
  const locks = lockManager();
  if (!locks?.query) return [];
  const all = new Map<string, number>();
  try {
    for (const l of (await locks.query()).held ?? []) {
      if (!l.name?.startsWith(PREFIX)) continue;
      const path = l.name.slice(PREFIX.length);
      all.set(path, (all.get(path) ?? 0) + 1);
    }
  } catch {
    return [];
  }
  return [...all].filter(([path, n]) => n > (held.get(path) ?? 0)).map(([path]) => path);
}
