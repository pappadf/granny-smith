import { describe, it, expect } from 'vitest';
import {
  parseCheckpointDirName,
  formatCheckpointLabel,
  checkpointCreatedToDate,
  manifestMachine,
  describeMachine,
  droppedPointsText,
} from '@/lib/checkpointMeta';

describe('parseCheckpointDirName', () => {
  it('parses a canonical dir name', () => {
    const r = parseCheckpointDirName('0123456789abcdef-20260516T143000Z');
    expect(r).not.toBeNull();
    expect(r!.id).toBe('0123456789abcdef');
    expect(r!.created).toBe('20260516T143000Z');
  });

  it('rejects names with non-hex id', () => {
    expect(parseCheckpointDirName('0123456789abcdeg-20260516T143000Z')).toBeNull();
  });

  it('rejects names with wrong-length id', () => {
    expect(parseCheckpointDirName('abc-20260516T143000Z')).toBeNull();
  });

  it('rejects names without the timestamp segment', () => {
    expect(parseCheckpointDirName('0123456789abcdef')).toBeNull();
  });
});

describe('formatCheckpointLabel', () => {
  it('formats a valid timestamp as "Checkpoint YYYY-MM-DD HH:MM"', () => {
    expect(formatCheckpointLabel('20260516T143000Z')).toBe('Checkpoint 2026-05-16 14:30');
  });

  it('falls back to raw input on malformed timestamp', () => {
    expect(formatCheckpointLabel('nope')).toBe('Checkpoint nope');
  });

  it('is in local time, as the names a user creates are', () => {
    const tz = process.env.TZ;
    process.env.TZ = 'Europe/Stockholm';
    try {
      expect(formatCheckpointLabel('20261018T080700Z')).toBe('Checkpoint 2026-10-18 10:07');
    } finally {
      process.env.TZ = tz;
    }
  });
});

describe('checkpointCreatedToDate', () => {
  it('round-trips to a Date in UTC', () => {
    const d = checkpointCreatedToDate('20260516T143000Z');
    expect(d).not.toBeNull();
    expect(d!.toISOString()).toBe('2026-05-16T14:30:00.000Z');
  });

  it('returns null on malformed input', () => {
    expect(checkpointCreatedToDate('bogus')).toBeNull();
  });
});

describe('manifestMachine', () => {
  it('reads the core manifest object', () => {
    expect(manifestMachine({ model: 'plus', ram_bytes: 4194304 })).toEqual({
      model: 'plus',
      ramBytes: 4194304,
    });
  });
  it('reads an older string manifest', () => {
    expect(manifestMachine('plus')).toEqual({ model: 'plus', ramBytes: 0 });
  });
  it('rejects anything else', () => {
    expect(manifestMachine(undefined)).toBeNull();
    expect(manifestMachine({})).toBeNull();
    expect(manifestMachine(42)).toBeNull();
  });
  it('describes the machine with its RAM', () => {
    expect(describeMachine('Macintosh Plus', 4194304)).toBe('Macintosh Plus · 4 MB');
    expect(describeMachine('Macintosh Plus', 0)).toBe('Macintosh Plus');
    expect(describeMachine('Macintosh Plus', 2.5 * 1024 * 1024)).toBe('Macintosh Plus · 2.5 MB');
  });
});

// E3-12: what a checkpoint load removed with the machine it replaced
describe('droppedPointsText', () => {
  it('is empty when there was nothing', () => {
    expect(droppedPointsText({ breakpoints: 0, watchpoints: 0, logpoints: 0 })).toBe('');
  });
  it('names each kind with its count', () => {
    expect(droppedPointsText({ breakpoints: 1, watchpoints: 0, logpoints: 0 })).toBe(
      '1 breakpoint',
    );
    expect(droppedPointsText({ breakpoints: 2, watchpoints: 1, logpoints: 0 })).toBe(
      '2 breakpoints and 1 watchpoint',
    );
    expect(droppedPointsText({ breakpoints: 2, watchpoints: 1, logpoints: 3 })).toBe(
      '2 breakpoints, 1 watchpoint and 3 logpoints',
    );
  });
});
