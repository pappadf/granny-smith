// A WebGPU device lost in this tab is remembered for the tab's session
// (#438).  The loss usually means the browser's GPU process crashed or was
// reset; a reload restores the machine from its checkpoint, the card picks
// the WebGPU rasteriser again (raster=webgpu is in the checkpoint), and the
// same failure follows within seconds -- on every Resume.  So once a device
// has been lost, the page answers "no GPU" to the core on later page loads
// of this tab too: a Voodoo2 or Rage 128 restored then falls back to its
// software rasteriser at creation, as it does on a host without WebGPU.
//
// sessionStorage, not localStorage: it survives a reload but not the tab,
// so a new tab, or a browser restart (which is what clears a stuck GPU
// process), tries WebGPU again.

import { showNotification } from '@/state/toasts.svelte';

// The sessionStorage key: the loss's reason, as the worker reported it.
export const GPU_LOST_KEY = 'gs-webgpu-lost';

// Remember that the WebGPU device was lost in this tab.
export function rememberGpuLost(reason: string): void {
  try {
    sessionStorage.setItem(GPU_LOST_KEY, reason || 'lost');
  } catch {
    // sessionStorage unavailable: the loss is still handled for this page.
  }
}

// The reason a WebGPU device was lost earlier in this tab, or null.
export function gpuLostEarlier(): string | null {
  try {
    return sessionStorage.getItem(GPU_LOST_KEY);
  } catch {
    return null;
  }
}

// Whether to tell the core a WebGPU device exists, given whether the GPU
// worker has one now: not when one was lost earlier in this tab, and the
// user is told why the 3D cards draw in software.
export function offerGpu(deviceReady: boolean): boolean {
  if (!deviceReady) return false;
  const lost = gpuLostEarlier();
  if (lost === null) return true;
  console.info(`[gpu] WebGPU not offered: the device was lost earlier in this tab (${lost})`);
  showNotification(
    'WebGPU stays off in this tab: the GPU was lost earlier, so 3D cards draw in software. Open the emulator in a new tab, or restart the browser, to try WebGPU again',
    'info',
  );
  return false;
}
