import { describe, it, expect, beforeEach } from 'vitest';
import {
  machine,
  noteCheckpointFailed,
  resetCheckpointState,
  setCheckpointSaved,
  setCheckpointAuto,
  checkpointAutoOffText,
  CHECKPOINT_FAILURE_REPEAT_MS,
} from '@/state/machine.svelte';
import { toasts, _resetForTests } from '@/state/toasts.svelte';

// An autosave the core could not write (notify:checkpoint_failed)
// is said, once per run of failures, not once per attempt.
describe('autosave failure toast', () => {
  beforeEach(() => {
    _resetForTests();
    // End any run left by an earlier test.
    setCheckpointSaved(0);
  });

  it('says the first failure, with its reason', () => {
    expect(noteCheckpointFailed('out of memory', 1000)).toBe(true);
    expect(toasts.active).toHaveLength(1);
    expect(toasts.active[0].severity).toBe('error');
    expect(toasts.active[0].msg).toMatch(/Automatic save failed \(out of memory\)/);
  });

  it('says that the storage is full when the write was refused', () => {
    noteCheckpointFailed('write failed at 0 of 8650701: I/O error', 1000);
    expect(toasts.active[0].msg).toMatch(/storage is full: delete images or checkpoints/);
  });

  it('stays quiet while the failures repeat, and speaks again after a while', () => {
    expect(noteCheckpointFailed('x', 1000)).toBe(true);
    expect(noteCheckpointFailed('x', 6000)).toBe(false);
    expect(noteCheckpointFailed('x', 1000 + CHECKPOINT_FAILURE_REPEAT_MS - 1)).toBe(false);
    expect(noteCheckpointFailed('x', 1000 + CHECKPOINT_FAILURE_REPEAT_MS)).toBe(true);
  });

  it('a save that works ends the run: the next failure is said at once', () => {
    expect(noteCheckpointFailed('x', 1000)).toBe(true);
    setCheckpointSaved(12);
    expect(noteCheckpointFailed('x', 2000)).toBe(true);
  });

  // The toast goes; the failure stays on the CP light until a save
  // works, and a machine that goes takes its checkpoint state with it.
  it('keeps the failure until a save works, even when the toast is quiet', () => {
    noteCheckpointFailed('out of memory', 1000);
    expect(machine.checkpointFailed).toBe('out of memory');
    expect(noteCheckpointFailed('the file could not be written', 2000)).toBe(false);
    expect(machine.checkpointFailed).toBe('the file could not be written');
    setCheckpointSaved(3);
    expect(machine.checkpointFailed).toBeNull();
  });

  it('a machine that goes takes its last save and its failure with it', () => {
    setCheckpointSaved(3);
    noteCheckpointFailed('x', 1000);
    resetCheckpointState();
    expect(machine.checkpoint).toBeNull();
    expect(machine.checkpointFailed).toBeNull();
    // and the next machine's first failure is said
    expect(noteCheckpointFailed('x', 2000)).toBe(true);
  });
});

// A machine with more RAM than the core's limit starts with its
// automatic checkpoints off; the page says so once, when it starts, and the
// CP light's tooltip keeps saying so.
describe('automatic checkpoints off for a large machine', () => {
  beforeEach(() => {
    _resetForTests();
    setCheckpointAuto(true, false, 128, true);
  });

  it('says it once when such a machine starts', () => {
    setCheckpointAuto(false, true, 128, true);
    expect(toasts.active).toHaveLength(1);
    expect(toasts.active[0].msg).toMatch(/off for this machine: it has more than 128 MB/);
    expect(checkpointAutoOffText(machine.checkpointAuto)).toMatch(/more than 128 MB of memory/);
  });

  it('is quiet for a small machine, and when the setting changes', () => {
    setCheckpointAuto(false, false, 128, false);
    expect(toasts.active).toHaveLength(0);
    expect(checkpointAutoOffText(machine.checkpointAuto)).toMatch(
      /^Automatic checkpoints are off \(/,
    );
    setCheckpointAuto(true, false, 128, false);
    expect(checkpointAutoOffText(machine.checkpointAuto)).toBeNull();
  });
});
