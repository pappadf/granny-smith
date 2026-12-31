import { describe, it, expect, beforeEach, afterEach } from 'vitest';
import { holdFiles, filesHeldElsewhere } from '@/lib/fileLocks';

// A browser's shared locks: every grant is an entry until its callback's
// promise settles.
let held: { name: string }[] = [];
const locks = {
  async request(name: string, _opts: unknown, cb: (l: { name: string }) => unknown) {
    const entry = { name };
    held.push(entry);
    try {
      return await cb(entry);
    } finally {
      held = held.filter((e) => e !== entry);
    }
  },
  async query() {
    return { held: [...held] };
  },
};

const names = () => held.map((e) => e.name);

beforeEach(() => {
  held = [];
  Object.defineProperty(navigator, 'locks', { value: locks, configurable: true });
});
afterEach(async () => {
  holdFiles([]);
  await new Promise((r) => setTimeout(r, 0));
  // @ts-expect-error test cleanup of the stub
  delete navigator.locks;
});

describe('fileLocks', () => {
  it('holds a lock per file, and releases the ones no longer in use', async () => {
    holdFiles(['/opfs/a', '/opfs/b']);
    holdFiles(['/opfs/b', '/opfs/c']);
    await new Promise((r) => setTimeout(r, 0));
    expect(names()).toEqual(['gs-file:/opfs/b', 'gs-file:/opfs/c']);
    expect(await filesHeldElsewhere()).toEqual([]);
  });

  it("names the other tabs' files, one this tab uses as well included", async () => {
    holdFiles(['/opfs/mine', '/opfs/both']);
    held.push({ name: 'gs-file:/opfs/both' }, { name: 'gs-file:/opfs/theirs' }, { name: 'other' });
    expect(await filesHeldElsewhere()).toEqual(['/opfs/both', '/opfs/theirs']);
  });

  it('knows of no other tab in a browser without Web Locks', async () => {
    // @ts-expect-error no such API
    delete navigator.locks;
    holdFiles(['/opfs/a']);
    expect(await filesHeldElsewhere()).toEqual([]);
  });
});
