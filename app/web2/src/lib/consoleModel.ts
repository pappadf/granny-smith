// The console's output model: the records the core sends (Module.print /
// printErr lines, a job's output pieces, its annotation records) become the
// entries the Terminal's console renders.  Pure -- no DOM, no timers of its
// own (the caller supplies a frame scheduler and a clock), so
// tests/unit/consoleModel.test.ts drives it directly.
//
// Entries:
//   command  the submitted input
//   text     a job's printed text, or a Module.print line outside a job
//   stderr   a printErr line, or another client's error
//   value    the text a job printed between `value_begin` and `value`
//   error    an `error` annotation of this console's job
//   echo     a statement another surface ran on the user's behalf
//   trimmed  the first entry once the cap is passed: how many earlier
//            entries are no longer shown
//
// Values: after `value_begin` for a job, its text is held until the
// `value` annotation; the held text becomes one `value` entry.  If the job
// ends first, the held text becomes `text`.
//
// Errors: the core writes a job's error once, as an `error` annotation in
// the job's ordered record stream; it goes to stderr only when no record
// can carry it.  A `truncated` annotation (the shortened form of an error
// too large for a record) is such a case: its full text comes on stderr,
// so the annotation itself is not shown.
//
// New entries are buffered and handed to `onFlush` once per frame; at most
// `cap` entries are kept, the oldest dropped -- and said: the first entry is
// then a `trimmed` one counting them, so output that scrolled away is never
// taken for all there was.  After dispose() the model
// takes nothing more and its scheduled frame is cancelled.

import type { HlSpan } from '@/lib/highlight';

export type EntryKind = 'command' | 'text' | 'stderr' | 'value' | 'error' | 'echo' | 'trimmed';

export interface ConsoleEntry {
  readonly id: number;
  readonly kind: EntryKind;
  // The text as displayed (lines joined by '\n').
  readonly text: string;
  // The job whose output this is, when known.
  readonly job: number | null;
  // `value`: the tagged JSON of the value (absent when truncated).
  readonly json?: unknown;
  // `command`: its syntax colours when it was submitted (shell.highlight,
  // UTF-16 offsets into `text`).
  readonly spans?: readonly HlSpan[];
}

export type ConsoleRecord =
  // `log`: the Terminal copy of a log record, which a flood may drop
  | { kind: 'print'; line: string; log?: boolean }
  | { kind: 'stderr'; line: string }
  | { kind: 'output'; text: string; job: number | null }
  | { kind: 'value_begin'; job: number }
  | { kind: 'value'; job: number; json?: unknown }
  | { kind: 'error'; job: number; lines: string[]; truncated?: boolean }
  | { kind: 'job_start'; job: number }
  | { kind: 'job_end'; job: number };

export interface ConsoleModelOptions {
  cap?: number;
  // Runs `fn` once, at the next frame (requestAnimationFrame in the view);
  // returns a handle for `cancel`.
  schedule: (fn: () => void) => number;
  cancel?: (handle: number) => void;
  // The clock, in ms (performance.now()).
  now?: () => number;
  // Receives the entries to show after each frame's batch.
  onFlush: (entries: readonly ConsoleEntry[]) => void;
}

export const CONSOLE_CAP = 5000;

// Log lines drawn: a burst of so many at once, and so many a second after
// that.  Drawing more keeps the page from answering, and nobody can read it.
const LOG_BURST = 1000;
const LOG_PER_SECOND = 4000;

// The line that stands for log lines not shown: the core's own, for those
// its event ring had no room for (mailbox.c), and the model's
const LOG_DROPPED = /^\[(\d+) log lines? dropped: /;
const logDropped = (n: number): string =>
  `[${n} log line${n === 1 ? '' : 's'} dropped: more output than the Terminal could take; the Logs panel still has the records]`;

interface JobState {
  tail: string; // a partial line not yet ended
  holding: boolean; // between value_begin and value
  held: string; // the value's text so far
}

export class ConsoleModel {
  private entries: ConsoleEntry[] = [];
  private pending: ConsoleEntry[] = [];
  // The pending entries that are log lines, by id, and how many more may be
  // drawn as of `creditAt`
  private logIds = new Set<number>();
  private logCredit = LOG_BURST;
  private creditAt = 0;
  private readonly now: () => number;
  // The scheduled frame's handle, while one is pending.
  private frame: number | null = null;
  private disposed = false;
  private nextId = 1;
  private readonly cap: number;
  // Entries dropped past the cap since the last clear
  private trimmed = 0;
  private jobs = new Map<number, JobState>();
  private loose: JobState = { tail: '', holding: false, held: '' };
  // This console's running job.
  private active: number | null = null;

  constructor(private readonly opts: ConsoleModelOptions) {
    this.cap = opts.cap ?? CONSOLE_CAP;
    this.now = opts.now ?? (() => performance.now());
  }

  // What is committed (the view's list).
  list(): readonly ConsoleEntry[] {
    return this.entries;
  }

  // The id the next entry will get: with errorsSince, what a job reported.
  mark(): number {
    return this.nextId;
  }

  // The text of the `error` entries added from id `from` on, committed or
  // not yet flushed ('' when none).
  errorsSince(from: number): string {
    return this.entries
      .concat(this.pending)
      .filter((e) => e.id >= from && e.kind === 'error')
      .map((e) => e.text)
      .join('\n');
  }

  command(text: string, spans?: readonly HlSpan[]): void {
    this.add('command', text, null, undefined, spans);
  }

  echo(text: string): void {
    this.add('echo', text, null);
  }

  clear(): void {
    if (this.disposed) return;
    this.entries = [];
    this.pending = [];
    this.logIds.clear();
    this.trimmed = 0;
    this.opts.onFlush(this.entries);
  }

  // Drops what is pending and cancels the scheduled frame.
  dispose(): void {
    this.disposed = true;
    if (this.frame !== null) this.opts.cancel?.(this.frame);
    this.frame = null;
    this.pending = [];
    this.jobs.clear();
  }

  push(r: ConsoleRecord): void {
    switch (r.kind) {
      case 'print':
        if (r.log) this.logIds.add(this.nextId);
        this.add('text', r.line, null);
        return;
      case 'stderr':
        this.add('stderr', r.line, null);
        return;
      case 'output':
        this.output(r.job, r.text);
        return;
      case 'value_begin': {
        const s = this.job(r.job);
        this.endLine(s, r.job);
        s.holding = true;
        s.held = '';
        return;
      }
      case 'value': {
        const s = this.job(r.job);
        if (!s.holding) return;
        s.holding = false;
        const text = s.held.endsWith('\n') ? s.held.slice(0, -1) : s.held;
        s.held = '';
        this.add('value', text, r.job, r.json);
        return;
      }
      case 'error': {
        if (r.truncated) return; // the full text comes on stderr
        const s = this.job(r.job);
        this.endLine(s, r.job);
        this.add(r.job === this.active ? 'error' : 'stderr', r.lines.join('\n'), r.job);
        return;
      }
      case 'job_start':
        this.active = r.job;
        return;
      case 'job_end':
        this.endJob(r.job);
        return;
    }
  }

  // --- internals ---------------------------------------------------------

  // This console's job has its own state; everything else (request
  // captures, other clients' jobs) shares one whose lines end each frame.
  private job(id: number | null): JobState {
    if (id === null || id !== this.active) return this.loose;
    let s = this.jobs.get(id);
    if (!s) {
      s = { tail: '', holding: false, held: '' };
      this.jobs.set(id, s);
    }
    return s;
  }

  private output(job: number | null, text: string): void {
    const s = this.job(job);
    if (s.holding) {
      s.held += text;
      return;
    }
    const all = s.tail + text;
    const lines = all.split('\n');
    s.tail = lines.pop() ?? '';
    for (const line of lines) this.add('text', line, job);
    // A request's capture (job null) is complete in itself.
    if (job === null) this.endLine(s, null);
  }

  // Ends a partial line (at a value/error boundary, or the job's end).
  private endLine(s: JobState, job: number | null): void {
    if (s.tail) {
      this.add('text', s.tail, job);
      s.tail = '';
    }
  }

  private endJob(id: number): void {
    if (id !== this.active) return;
    const s = this.job(id);
    if (s.holding) {
      // No `value` came: what was held is plain text.
      s.holding = false;
      const text = s.held.endsWith('\n') ? s.held.slice(0, -1) : s.held;
      s.held = '';
      if (text) for (const line of text.split('\n')) this.add('text', line, id);
    }
    this.endLine(s, id);
    this.jobs.delete(id);
    this.active = null;
  }

  private add(
    kind: EntryKind,
    text: string,
    job: number | null,
    json?: unknown,
    spans?: readonly HlSpan[],
  ) {
    if (this.disposed) return;
    const e: ConsoleEntry = { id: this.nextId++, kind, text, job };
    if (json !== undefined) (e as { json?: unknown }).json = json;
    if (spans?.length) (e as { spans?: readonly HlSpan[] }).spans = spans;
    this.pending.push(e);
    this.frame ??= this.opts.schedule(() => this.flush());
  }

  // Leaves out the oldest pending log lines past the credit, one line
  // saying how many in their place.
  private dropLogFlood(): void {
    const at = this.now();
    const earned = ((at - this.creditAt) / 1000) * LOG_PER_SECOND;
    this.logCredit = Math.min(LOG_BURST, this.logCredit + Math.floor(earned));
    this.creditAt = at;
    const over = this.logIds.size - this.logCredit;
    this.logCredit = Math.max(0, -over);
    if (over > 0) {
      const drop = new Set([...this.logIds].slice(0, over));
      let n = 0;
      let last = -1;
      this.pending.forEach((e, i) => {
        if (!drop.has(e.id)) return;
        // The core's own such line counts for the lines it stands for
        n += Number(LOG_DROPPED.exec(e.text)?.[1] ?? 1);
        last = i;
      });
      this.pending[last] = { ...this.pending[last], text: logDropped(n) };
      drop.delete(this.pending[last].id);
      this.pending = this.pending.filter((e) => !drop.has(e.id));
    }
    this.logIds.clear();
  }

  // Once per frame: append the batch, drop the oldest beyond the cap.  The
  // count of what was dropped takes the place of the oldest entry kept, so
  // the list stays `cap` long and in id order.
  flush(): void {
    // A job not run by this console (no job_end will come) ends its lines
    // with the batch.
    if (this.disposed) {
      this.frame = null;
      return;
    }
    this.endLine(this.loose, null);
    this.frame = null;
    if (!this.pending.length) return;
    this.dropLogFlood();
    let next = this.entries.concat(this.pending);
    this.pending = [];
    if (next.length > this.cap) {
      const cut = next.length - this.cap + 1;
      // The previous count is among the dropped; it is not an entry itself
      this.trimmed += next.slice(0, cut).filter((e) => e.kind !== 'trimmed').length;
      const n = this.trimmed;
      next = next.slice(cut);
      next.unshift({
        id: next[0].id - 1,
        kind: 'trimmed',
        text: `[${n} earlier line${n === 1 ? '' : 's'} no longer shown: the Terminal keeps the last ${this.cap}]`,
        job: null,
      });
    }
    this.entries = next;
    this.opts.onFlush(this.entries);
  }
}

// --- Lookup and copy helpers --------------------------------------------------

// Entries in runs of up to CHUNK, by id: what the view draws as one block.
export interface ConsoleChunk {
  readonly key: number;
  readonly entries: readonly ConsoleEntry[];
}

const CHUNK = 100;

// `entries` as chunks.  A chunk of `prev` whose entries are the same is
// handed on itself, so a flush redraws only the first (trimmed) and the last
// (growing) ones, not all 5 000 entries.
export function chunkEntries(
  entries: readonly ConsoleEntry[],
  prev: readonly ConsoleChunk[] = [],
): ConsoleChunk[] {
  const old = new Map(prev.map((c) => [c.key, c]));
  const out: ConsoleChunk[] = [];
  for (let i = 0; i < entries.length;) {
    const key = Math.floor(entries[i].id / CHUNK);
    let n = 1;
    while (i + n < entries.length && Math.floor(entries[i + n].id / CHUNK) === key) n++;
    const was = old.get(key);
    // Entries never change and only leave at the front or join at the back:
    // the same ends mean the same run.
    const same =
      was?.entries.length === n &&
      was.entries[0] === entries[i] &&
      was.entries[n - 1] === entries[i + n - 1];
    out.push(same ? was : { key, entries: entries.slice(i, i + n) });
    i += n;
  }
  return out;
}

// The entry with `id` (entries are in id order: binary search).
export function entryById(entries: readonly ConsoleEntry[], id: number): ConsoleEntry | undefined {
  let lo = 0;
  let hi = entries.length - 1;
  while (lo <= hi) {
    const mid = (lo + hi) >> 1;
    const e = entries[mid];
    if (e.id === id) return e;
    if (e.id < id) lo = mid + 1;
    else hi = mid - 1;
  }
  return undefined;
}

// The statements of `command` entries, one per line.
export function commandsText(entries: readonly ConsoleEntry[]): string {
  return entries
    .filter((e) => e.kind === 'command')
    .map((e) => e.text)
    .join('\n');
}

// All text/value/error entries of one job.
export function jobOutputText(entries: readonly ConsoleEntry[], job: number | null): string {
  if (job === null) return '';
  return entries
    .filter((e) => e.job === job && (e.kind === 'text' || e.kind === 'value' || e.kind === 'error'))
    .map((e) => e.text)
    .join('\n');
}

// Paste normalisation: CRLF → LF, trailing whitespace per line removed, a
// leading "› " or "> " removed from each line.
export function normalisePaste(text: string): string {
  return text
    .replace(/\r\n?/g, '\n')
    .split('\n')
    .map((l) => l.replace(/\s+$/, '').replace(/^(›|>) /, ''))
    .join('\n')
    .replace(/\n+$/, '');
}
