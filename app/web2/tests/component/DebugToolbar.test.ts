import { render, fireEvent } from '@testing-library/svelte';
import { describe, it, expect, vi, beforeEach } from 'vitest';
import DebugToolbar from '@/components/panel-views/debug/DebugToolbar.svelte';
import { machine } from '@/state/machine.svelte';
import { dialogs, answerConfirm } from '@/state/dialogs.svelte';

// Mock the bus/debug surface — the toolbar should call these functions.
const calls: Record<string, number> = {};
vi.mock('@/bus/debug', () => ({
  continueExec: vi.fn(async () => {
    calls.continueExec = (calls.continueExec ?? 0) + 1;
  }),
  pauseExec: vi.fn(async () => {
    calls.pauseExec = (calls.pauseExec ?? 0) + 1;
  }),
  stepInto: vi.fn(async () => {
    calls.stepInto = (calls.stepInto ?? 0) + 1;
  }),
  stepOver: vi.fn(async () => {
    calls.stepOver = (calls.stepOver ?? 0) + 1;
  }),
  stopMachine: vi.fn(async () => {
    calls.stopMachine = (calls.stopMachine ?? 0) + 1;
  }),
  restart: vi.fn(async () => {
    calls.restart = (calls.restart ?? 0) + 1;
  }),
}));

beforeEach(() => {
  for (const k of Object.keys(calls)) delete calls[k];
  machine.status = 'paused';
});

describe('DebugToolbar', () => {
  it('renders Continue when machine is paused', () => {
    machine.status = 'paused';
    const { container } = render(DebugToolbar);
    const btn = container.querySelector('button[title="Continue"]');
    expect(btn).not.toBeNull();
    expect(container.querySelector('button[title="Pause"]')).toBeNull();
  });

  it('renders Pause when machine is running', () => {
    machine.status = 'running';
    const { container } = render(DebugToolbar);
    expect(container.querySelector('button[title="Pause"]')).not.toBeNull();
    expect(container.querySelector('button[title="Continue"]')).toBeNull();
  });

  it('Continue, Step Into, Stop and Restart are disabled with no machine (S1018-76)', () => {
    for (const status of ['no-machine', 'stopped'] as const) {
      machine.status = status;
      const { container, unmount } = render(DebugToolbar);
      for (const label of ['Continue', 'Step Into', 'Step Over', 'Stop', 'Restart'])
        expect(
          (container.querySelector(`button[title="${label}"]`) as HTMLButtonElement).disabled,
        ).toBe(true);
      unmount();
    }
  });

  it('a machine that switched itself off offers only Stop and Restart', () => {
    machine.poweredOff = true;
    const { container } = render(DebugToolbar);
    const off = (label: string) =>
      (container.querySelector(`button[title="${label}"]`) as HTMLButtonElement).disabled;
    expect(['Continue', 'Step Into', 'Step Over'].map(off)).toEqual([true, true, true]);
    expect(['Stop', 'Restart'].map(off)).toEqual([false, false]);
    machine.poweredOff = false;
  });

  it('Step Into is disabled while running', () => {
    machine.status = 'running';
    const { container } = render(DebugToolbar);
    expect(
      (container.querySelector('button[title="Step Into"]') as HTMLButtonElement).disabled,
    ).toBe(true);
  });

  // Step Over runs over a call through a temporary breakpoint (bus/debug
  // stepOver); like Step Into it needs a paused machine.
  it('offers Step Over, disabled unless paused, and it calls stepOver', async () => {
    machine.status = 'running';
    const r1 = render(DebugToolbar);
    expect(
      (r1.container.querySelector('button[title="Step Over"]') as HTMLButtonElement).disabled,
    ).toBe(true);
    r1.unmount();
    machine.status = 'paused';
    const { container } = render(DebugToolbar);
    const btn = container.querySelector('button[title="Step Over"]') as HTMLButtonElement;
    expect(btn.disabled).toBe(false);
    await fireEvent.click(btn);
    expect(calls.stepOver).toBe(1);
  });

  it('Continue click invokes continueExec', async () => {
    machine.status = 'paused';
    const { container } = render(DebugToolbar);
    await fireEvent.click(container.querySelector('button[title="Continue"]') as HTMLElement);
    expect(calls.continueExec).toBe(1);
  });

  it('Stop click asks first, then invokes stopMachine', async () => {
    const { container } = render(DebugToolbar);
    await fireEvent.click(container.querySelector('button[title="Stop"]') as HTMLElement);
    expect(calls.stopMachine).toBeUndefined();
    expect(dialogs.current?.kind).toBe('confirm');
    answerConfirm(true);
    await vi.waitFor(() => expect(calls.stopMachine).toBe(1));
  });

  it('a cancelled Restart does nothing', async () => {
    const { container } = render(DebugToolbar);
    await fireEvent.click(container.querySelector('button[title="Restart"]') as HTMLElement);
    answerConfirm(false);
    await Promise.resolve();
    expect(calls.restart).toBeUndefined();
  });

  it('Stop on a stopped machine does not ask', async () => {
    machine.status = 'stopped';
    const { container } = render(DebugToolbar);
    await fireEvent.click(container.querySelector('button[title="Stop"]') as HTMLElement);
    await vi.waitFor(() => expect(calls.stopMachine).toBe(1));
    expect(dialogs.current).toBeNull();
  });
});
