// #438: after the browser lost the WebGPU device, every Resume put the
// Voodoo2 back on WebGPU and failed the same way.  A loss is remembered for
// the tab (sessionStorage), and later page loads do not offer the GPU.
import { describe, it, expect, vi, beforeEach } from 'vitest';
import { GPU_LOST_KEY, gpuLostEarlier, offerGpu, rememberGpuLost } from '@/gpu/gpuLost';
import { toasts, _resetForTests } from '@/state/toasts.svelte';

const toastText = () => [...toasts.active, ...toasts.queued].map((t) => t.msg);

beforeEach(() => {
  sessionStorage.clear();
  localStorage.clear();
  _resetForTests();
  vi.restoreAllMocks();
});

describe('offerGpu', () => {
  it('offers a device when none was lost in this tab, without a word', () => {
    expect(offerGpu(true)).toBe(true);
    expect(toastText()).toEqual([]);
  });

  it('offers nothing when the worker has no device', () => {
    rememberGpuLost('destroyed');
    expect(offerGpu(false)).toBe(false);
    expect(toastText()).toEqual([]);
  });

  it('withholds a device after a loss in this tab, and says why', () => {
    vi.spyOn(console, 'info').mockImplementation(() => {});
    rememberGpuLost('destroyed: Device was destroyed.');
    expect(offerGpu(true)).toBe(false);
    expect(toastText().some((m) => /WebGPU stays off in this tab/.test(m))).toBe(true);
    expect(console.info).toHaveBeenCalledWith(
      expect.stringContaining('destroyed: Device was destroyed.'),
    );
  });
});

describe('rememberGpuLost', () => {
  it('keeps the loss for the tab only: sessionStorage, not localStorage', () => {
    rememberGpuLost('');
    expect(gpuLostEarlier()).toBe('lost');
    expect(sessionStorage.getItem(GPU_LOST_KEY)).toBe('lost');
    expect(localStorage.getItem(GPU_LOST_KEY)).toBeNull();
  });

  it('a new tab (empty sessionStorage) tries WebGPU again', () => {
    rememberGpuLost('destroyed');
    sessionStorage.clear();
    expect(offerGpu(true)).toBe(true);
  });
});
