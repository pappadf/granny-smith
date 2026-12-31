<script lang="ts">
  import { onMount } from 'svelte';
  import { machine, fitZoom } from '@/state/machine.svelte';
  import { bootstrap } from '@/bus/emulator';
  import { showNotification } from '@/state/toasts.svelte';
  import { startVoodooGpu, gpuOverlay } from '@/gpu/voodoo2Gpu.svelte';
  import { registerRage128Canvas, rage128Overlay } from '@/gpu/rage128Gpu.svelte';
  import { screenRendering } from '@/lib/screenScale';

  let canvas: HTMLCanvasElement | undefined = $state(undefined);
  // The scroll area the screen sits in, and its size, for fitting the zoom.
  let view: HTMLDivElement | undefined = $state(undefined);
  let viewW = $state(0);
  let viewH = $state(0);
  // The Voodoo2 WebGPU takeover's overlay: transferred to the GPU worker
  // once at mount and shown exactly while the card drives the monitor in
  // GPU mode, so the pass-through switch is literally which canvas is on
  // top.  It takes no pointer events — input stays on #screen, where
  // Emscripten's proxied handlers live.
  let canvas3d: HTMLCanvasElement | undefined = $state(undefined);
  // The Rage 128's takeover overlay, the same arrangement; its worker starts
  // only when the card first attaches (rage128Gpu.svelte.ts).
  let canvasR128: HTMLCanvasElement | undefined = $state(undefined);

  // CSS-driven scaling. The canvas's intrinsic resolution (width/height
  // attributes) stays at the emulator's framebuffer dimensions; the CSS
  // width/height scale by zoom percentage. image-rendering: pixelated keeps
  // pixels sharp where each source pixel covers a whole number of device
  // pixels; at any other scale (150 %, a 1.25x display) nearest-neighbour
  // bands fine patterns, so the browser's smooth scaling is used there
  // (lib/screenScale.ts).
  //
  // Non-square pixels: the core reports a pixel aspect ratio (parW:parH = the
  // display pixel's width:height). Horizontal scale stays at the zoom factor;
  // the vertical scale is multiplied by parH/parW so each source pixel occupies
  // its true shape. Square pixels (1:1) leave height unchanged; the Lisa 2 (2:3)
  // renders each pixel 1.5x taller — an exact 2x3 host block at the 200% default.
  const cssWidth = $derived(Math.round(machine.screen.width * (machine.zoom / 100)));
  const cssHeight = $derived(
    Math.round(
      machine.screen.height * (machine.zoom / 100) * (machine.screen.parH / machine.screen.parW),
    ),
  );

  // The device pixel ratio, followed as it changes (browser zoom, a move to
  // another display): a resolution query that matches only the current
  // ratio fires once when it stops matching.
  let dpr = $state(typeof window === 'undefined' ? 1 : window.devicePixelRatio || 1);
  $effect(() => {
    if (typeof window === 'undefined' || typeof window.matchMedia !== 'function') return;
    const mq = window.matchMedia(`(resolution: ${dpr}dppx)`);
    const update = () => (dpr = window.devicePixelRatio || 1);
    mq.addEventListener?.('change', update);
    return () => mq.removeEventListener?.('change', update);
  });
  // The machine has no display at all (no display card seated, none
  // connected): a placeholder says so in the canvas's place, and nothing
  // grabs the pointer.  Only for a live machine -- with none, Welcome covers
  // the area anyway.
  const noDisplay = $derived(
    !machine.screen.present && (machine.status === 'running' || machine.status === 'paused'),
  );

  const smooth = $derived(
    screenRendering(cssWidth, cssHeight, machine.screen.width, machine.screen.height, dpr) ===
      'auto',
  );

  // Fit the zoom to the display area until the user picks one (state/
  // machine.svelte.ts fitZoom): on every new screen size and every resize of
  // the area.  The frame's bezel (padding) is room the picture cannot use.
  let wrap: HTMLDivElement | undefined = $state(undefined);
  // The area's size, followed with a ResizeObserver where there is one
  // (not under the unit tests' jsdom).
  $effect(() => {
    if (!view) return;
    const el = view;
    // With the scrollbars' room: a fit that makes them appear must not
    // measure less area and fit again.
    const measure = () => {
      viewW = el.offsetWidth;
      viewH = el.offsetHeight;
    };
    measure();
    if (typeof ResizeObserver === 'undefined') return;
    const ro = new ResizeObserver(measure);
    ro.observe(el);
    return () => ro.disconnect();
  });
  $effect(() => {
    const w = machine.screen.width;
    const h = machine.screen.height;
    const aspect = machine.screen.parH / machine.screen.parW;
    // Read here so that choosing Fit refits at once.
    const auto = machine.zoomFit;
    // Only a machine's screen is fitted: with none, the display is the
    // Welcome view's and the zoom stays as it is.
    const live = machine.status === 'running' || machine.status === 'paused';
    if (!view || !wrap || !live || !auto) return;
    const cs = getComputedStyle(wrap);
    const padX = parseFloat(cs.paddingLeft) + parseFloat(cs.paddingRight);
    const padY = parseFloat(cs.paddingTop) + parseFloat(cs.paddingBottom);
    fitZoom(w, h, aspect, viewW - padX, viewH - padY);
  });

  // Input handling lives entirely on the worker side via Emscripten's
  // built-in proxied callbacks (emscripten_set_mousemove_callback("#screen",
  // …) etc., registered after transferControlToOffscreen). We deliberately
  // do NOT attach JS-side handlers that talk to the core — every such
  // handler would issue a gsEval round-trip per event and saturate the
  // bridge queue, starving the worker's render tick. See app/web-legacy
  // for the same pattern.
  //
  // The one exception is the grab itself.  Pointer lock needs the click's
  // user gesture, and Safari honours it only on the main thread, while the
  // click is being handled (or in a message the worker posts while handling
  // the one that carried it -- which Emscripten's batched proxying does not
  // guarantee).  A request made from the worker's mousedown callback is
  // refused there, so the click asks here; the core follows the lock through
  // its pointerlockchange callback.  A paused or stopped machine reads no
  // deltas, so it is not grabbed.  Only the primary button grabs: a
  // right-click on the unlocked screen is the browser's (its context menu),
  // and does not take the pointer.
  function grab(e: MouseEvent): void {
    if (e.button !== 0 || noDisplay) return;
    if (!canvas || machine.status !== 'running' || document.pointerLockElement === canvas) return;
    try {
      // A promise where the browser has one; a refusal also fires
      // pointerlockerror, and the click simply does not grab.
      const p = canvas.requestPointerLock() as unknown as Promise<void> | undefined;
      p?.catch?.(() => undefined);
    } catch {
      // Not supported: nothing to grab with.
    }
  }

  onMount(() => {
    if (!canvas) return;
    // The GPU worker starts before the module so its answer (a device or
    // not) is in the bridge before any machine can boot.
    if (canvas3d) void startVoodooGpu(canvas3d);
    if (canvasR128) registerRage128Canvas(canvasR128);
    // Boot the Module on first canvas mount. Subsequent mounts (component
    // re-render via DisplayContent routing) are no-ops thanks to the
    // moduleReady guard.
    void bootstrap(canvas).catch((err) => {
      console.error('emulator bootstrap failed', err);
      showNotification(
        `Emulator failed to start: ${err instanceof Error ? err.message : err}`,
        'error',
      );
    });
  });
</script>

<div class="screen-view" bind:this={view}>
  <div class="screen-wrap" bind:this={wrap}>
    <!--
      Intrinsic width/height attributes are static (Plus default). The
      worker owns canvas resolution via emscripten_set_canvas_element_size
      ("#screen", w, h) after transferControlToOffscreen runs; once that
      transfer has happened the canvas's `width`/`height` properties can
      no longer be assigned from the main thread (InvalidStateError).
      Letting Svelte rebind them reactively from `machine.screen.*`
      throws when the worker reports a resize, which aborts the rest of
      that reactive batch — including the `style="…"` update below — so
      CSS scaling stops following the actual screen size. The CSS
      (style.width / style.height) is what drives layout and is safe
      to update reactively.
    -->
    <!-- role="application": a focusable surface that passes every key and
         pointer event to the emulated machine, so assistive tech should not
         intercept them; it is named for what it is. -->
    <!-- svelte-ignore a11y_no_interactive_element_to_noninteractive_role -->
    <canvas
      id="screen"
      bind:this={canvas}
      tabindex="0"
      role="application"
      aria-label="Emulated machine screen"
      onmousedown={grab}
      width="512"
      height="342"
      hidden={noDisplay}
      style="width: {cssWidth}px; height: {cssHeight}px"
      class:smooth
    ></canvas>
    {#if noDisplay}
      <div class="no-display" role="status" data-testid="no-display">
        <p class="no-display-title">No display</p>
        <p>This machine is running without a screen: it has no display card or built-in video.</p>
        {#if machine.screen.why}
          <p class="no-display-why">{machine.screen.why}</p>
        {/if}
      </div>
    {/if}
    <canvas
      id="screen3d"
      class="overlay"
      aria-hidden="true"
      bind:this={canvas3d}
      width="640"
      height="480"
      hidden={!gpuOverlay.visible}
      style="width: {cssWidth}px; height: {cssHeight}px"
      class:smooth
    ></canvas>
    <canvas
      id="screen3d-r128"
      class="overlay"
      aria-hidden="true"
      bind:this={canvasR128}
      width="640"
      height="480"
      hidden={!rage128Overlay.visible}
      style="width: {cssWidth}px; height: {cssHeight}px"
      class:smooth
    ></canvas>
  </div>
</div>

<style>
  /* Inset by the skin's --gs-display-inset, so a rounded display never cuts
     into a screen too large to fit (it scrolls within straight edges).
     The frame is centred by its own auto margins, not by the flex
     container's alignment: centring an oversized child puts half its
     overflow at negative offsets, above and left of the scroll origin,
     where scrolling never reaches.  Auto margins centre while it
     fits and collapse to 0 once it does not. */
  .screen-view {
    position: absolute;
    inset: var(--gs-display-inset);
    display: flex;
    overflow: auto;
  }
  /* The frame around the picture: a skin may give it a bezel (padding),
     rounded corners and its own shadow.  The canvases themselves are never
     styled (lint L-9). */
  .screen-wrap {
    position: relative;
    margin: auto;
    flex: none;
    background: var(--gs-screen-frame-bg);
    box-shadow: var(--gs-screen-frame-shadow);
    padding: var(--gs-screen-frame-padding);
    border-radius: var(--gs-screen-frame-radius);
  }
  canvas {
    display: block;
    image-rendering: pixelated;
    image-rendering: crisp-edges;
    /* Prevent OS touch-pan + page bounce on touch devices. */
    touch-action: none;
  }
  /* A scale that is not a whole number of device pixels per source pixel
     (lib/screenScale.ts). */
  canvas.smooth {
    image-rendering: auto;
  }
  /* Keyboard focus on the emulated screen shows on its frame, not as a
     ring drawn over the picture. */
  canvas:focus-visible {
    outline: none;
  }
  .screen-wrap:has(canvas:focus-visible) {
    outline: var(--gs-focus-width) solid var(--gs-focus-ring);
    outline-offset: var(--gs-focus-width);
  }
  canvas.overlay {
    position: absolute;
    left: var(--gs-screen-frame-padding);
    top: var(--gs-screen-frame-padding);
    pointer-events: none;
  }
  canvas[hidden] {
    display: none;
  }
  /* In the screen's place on a machine with no display. */
  .no-display {
    max-width: 36em;
    padding: var(--gs-space-6);
    text-align: center;
    color: var(--gs-text-muted);
    font-size: var(--gs-font-size-sm);
  }
  .no-display p {
    margin: 0 0 var(--gs-space-2);
  }
  .no-display .no-display-title {
    color: var(--gs-text-strong);
    font-size: var(--gs-font-size-lg);
    font-weight: var(--gs-font-weight-semibold);
  }
</style>
