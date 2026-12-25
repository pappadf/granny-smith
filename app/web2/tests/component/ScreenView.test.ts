import { render, fireEvent } from '@testing-library/svelte';
import { describe, it, expect, beforeEach, vi } from 'vitest';
import { tick } from 'svelte';
import ScreenView from '@/components/display/ScreenView.svelte';
import { machine, setZoom } from '@/state/machine.svelte';

beforeEach(() => {
  machine.screen.width = 512;
  machine.screen.height = 342;
  machine.screen.present = true;
  machine.screen.why = '';
  setZoom(200);
});

describe('ScreenView', () => {
  it('renders a canvas with the machine intrinsic dimensions', () => {
    const { container } = render(ScreenView);
    const canvas = container.querySelector('canvas') as HTMLCanvasElement;
    expect(canvas).not.toBeNull();
    expect(canvas.width).toBe(512);
    expect(canvas.height).toBe(342);
  });

  it('CSS width/height scale with the zoom level', () => {
    const { container } = render(ScreenView);
    const canvas = container.querySelector('canvas') as HTMLCanvasElement;
    expect(canvas.style.width).toBe('1024px'); // 512 * 2.0
    expect(canvas.style.height).toBe('684px'); // 342 * 2.0
  });

  it('only the primary button grabs the pointer of a running machine', async () => {
    const { container } = render(ScreenView);
    const canvas = container.querySelector('canvas') as HTMLCanvasElement;
    const lock = vi.fn();
    canvas.requestPointerLock = lock;
    machine.status = 'running';
    try {
      await fireEvent.mouseDown(canvas, { button: 2 });
      expect(lock).not.toHaveBeenCalled();
      await fireEvent.mouseDown(canvas, { button: 0 });
      expect(lock).toHaveBeenCalledTimes(1);
    } finally {
      machine.status = 'no-machine';
    }
  });

  // E2-14: a machine with no display shows a placeholder, not a black frame
  // of the last machine's shape, and a click on it does not grab the pointer.
  it('a running machine with no display shows a placeholder and does not grab', async () => {
    const { container, getByTestId } = render(ScreenView);
    const canvas = container.querySelector('canvas') as HTMLCanvasElement;
    const lock = vi.fn();
    canvas.requestPointerLock = lock;
    machine.status = 'running';
    machine.screen.present = false;
    machine.screen.why =
      'NuBus slot $9: Macintosh II Video Card: the declaration ROM could not be loaded, so the slot is left empty';
    try {
      await tick();
      const ph = getByTestId('no-display');
      expect(ph.textContent).toContain('No display');
      expect(ph.textContent).toContain('declaration ROM could not be loaded');
      expect(canvas.hidden).toBe(true);
      await fireEvent.mouseDown(canvas, { button: 0 });
      expect(lock).not.toHaveBeenCalled();
      // The display back (a later machine): the canvas again, no placeholder.
      machine.screen.present = true;
      machine.screen.why = '';
      await tick();
      expect(container.querySelector('[data-testid="no-display"]')).toBeNull();
      expect(canvas.hidden).toBe(false);
    } finally {
      machine.status = 'no-machine';
    }
  });

  it('shows no placeholder without a machine', async () => {
    const { container } = render(ScreenView);
    machine.screen.present = false;
    await tick();
    expect(container.querySelector('[data-testid="no-display"]')).toBeNull();
  });
});
