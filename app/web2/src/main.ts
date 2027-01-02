import './styles/index.css';
import './skins/registry';
import './styles/preferences.css';
import { mount, unmount } from 'svelte';
import App from './App.svelte';
import { loadPersistedState } from '@/state/persist.svelte';
import { applyAppearance, applyUrlSkin } from '@/state/appearance.svelte';
import { autoPickPanelPos, layout, setActiveTab } from '@/state/layout.svelte';
import { setOpfsBackend, BrowserOpfs } from '@/bus/opfs';
import { maybeOfferBackgroundCheckpoint } from '@/bus/checkpoint';
import { followMachineChanges } from '@/bus/boot';
import {
  processUrlMedia,
  parseUrlMediaParams,
  hasUrlMedia,
  urlSchedulerMode,
} from '@/bus/urlMedia';
import {
  whenModuleReady,
  onEmulatorCrash,
  onEmulatorStall,
  onEmulatorResume,
  onPerfEvery,
  onRendererFailure,
  applySchedulerMode,
} from '@/bus/emulator';
import {
  applyPerfFromUrl,
  dumpDiagnostics,
  ensureLagProbe,
  setPageMonitor,
  stallTrace,
} from '@/bus/diagnostics';
import { routePrintLine } from '@/bus/logSink';
import { emulatorHealth } from '@/state/emulatorHealth.svelte';
import { claimScratch, removeUnfinishedCheckpoints } from '@/bus/scratch';
import { installRemoteAfp } from '@/bus/remoteAfp';
import { checkStoragePersistence, keepStorageInUse } from '@/bus/storageHealth';
import {
  defaultSchedulerMode,
  markSchedulerChosen,
  setSchedulerMode,
} from '@/state/machine.svelte';
import { beginUrlBoot } from '@/state/urlBoot.svelte';
import { showNotification } from '@/state/toasts.svelte';
import { installEvalHookForAutomation, installUiHookForAutomation } from '@/bus/testHook';
import { diagnoseGraphics, rendererFailure } from '@/lib/gpuDiagnostics';
import { renderWebGLErrorPage, renderStartupErrorPage } from '@/lib/webglErrorPage';
import { KEYS } from '@/lib/storage';

// A deploy replaces every hashed file.  A page still running the previous
// build (its script cached) then asks for files that are gone -- a skin's
// stylesheet, say -- and would show the skin half drawn.  Load the new build
// instead, once: a reload within a minute of the last is not repeated, so a
// file that is really missing cannot loop.
window.addEventListener('vite:preloadError', (ev) => {
  try {
    const last = Number(sessionStorage.getItem('gs-stale-reload') ?? 0);
    if (Date.now() - last < 60_000) return;
    sessionStorage.setItem('gs-stale-reload', String(Date.now()));
  } catch {
    return;
  }
  ev.preventDefault();
  location.reload();
});

// Synchronous before-mount work: the appearance (index.html's pre-paint
// script already set it; this corrects it against the registry) and the
// auto-picked layout.
loadPersistedState();
applyUrlSkin(new URLSearchParams(window.location.search));
applyAppearance();

try {
  if (!localStorage.getItem(KEYS.panelPos)) {
    layout.panelPos = autoPickPanelPos(window.innerWidth, window.innerHeight);
  }
} catch {
  // localStorage unavailable — fall through with default.
}

const target = document.getElementById('app');
if (!target) throw new Error('#app mount point missing from index.html');

// The UI gallery (`?gallery`) exists only on the dev server: the constant
// DEV check lets the production build drop the import entirely.
if (import.meta.env.DEV && new URLSearchParams(window.location.search).has('gallery')) {
  void import('./gallery/main').then((m) => m.startGallery(target));
} else {
  void bootApp(target);
}

// The browser's origin-private file system holds every ROM, disk image and
// checkpoint, and the core mounts it as /opfs: without it nothing can boot.
// It is missing in some private-browsing modes and when site storage is
// blocked, so probe for it rather than read every failure as an empty list.
async function probeOpfs(): Promise<string | null> {
  try {
    if (!navigator.storage?.getDirectory) return 'navigator.storage.getDirectory is not available';
    await navigator.storage.getDirectory();
    return null;
  } catch (e) {
    return e instanceof Error ? `${e.name}: ${e.message}` : String(e);
  }
}

async function bootApp(target: HTMLElement): Promise<unknown> {
  // Check the graphics before mounting: WebGL 2 on the page and in a worker,
  // alive and drawing (lib/gpuDiagnostics.ts).  The emulator worker can't
  // recover from a missing or dead GPU context — show a full-page block that
  // names the failure and says what to do (usually: restart the browser), so
  // the user isn't stuck in a half-broken UI or a cryptic crash.
  const graphics = await diagnoseGraphics();
  if (!graphics.ok) {
    renderWebGLErrorPage(target, graphics);
    return null;
  }

  // The emulator's threads share their memory; a page that is not isolated
  // fails elsewhere, with its own message.
  if (crossOriginIsolated && typeof SharedArrayBuffer === 'undefined') {
    renderStartupErrorPage(
      target,
      'SharedArrayBuffer is not available',
      'This browser cannot run the emulator',
      'The emulator needs shared memory (SharedArrayBuffer), which this browser lacks or has switched off; reloading does not help. Use a current Chrome, Edge or another Chromium browser.',
    );
    return null;
  }

  const opfsFailure = await probeOpfs();
  if (opfsFailure) {
    renderStartupErrorPage(
      target,
      opfsFailure,
      'Browser storage is unavailable',
      'The emulator keeps ROMs, disk images and saved states in this site’s browser storage (OPFS). Allow site data for this page, or leave private browsing, then reload.',
    );
    return null;
  }

  // The real browser OPFS (tests install MockOpfs via tests/setup.ts).
  setOpfsBackend(new BrowserOpfs());

  const mounted = mount(App, { target });

  // Post-mount async orchestration. ScreenView's onMount runs Module
  // bootstrap; we wait for the bridge's ready signal before probing for a
  // checkpoint or processing URL media. No polling — bootstrap() resolves
  // `whenModuleReady()` exactly when the bridge is live.
  const urlParams = new URLSearchParams(window.location.search);
  const mediaParams = parseUrlMediaParams(urlParams);
  // ?speed= is the toolbar's pacing preference from the start, and a choice:
  // no machine's default overrides it.  The core's
  // pacing is the host's setting, there with or without a machine, so it is
  // pushed as soon as the core is up (below) and every machine the page then
  // boots or restores runs under it.
  const urlMode = urlSchedulerMode(mediaParams.speed);
  if (urlMode) {
    setSchedulerMode(urlMode);
    markSchedulerChosen();
  } else if (mediaParams.speed !== null)
    // An unknown value (`max`, `realtime` and `hardware` included) is
    // reported, not dropped without a word.
    showNotification(
      `speed=${mediaParams.speed}: speed is one of paced, accelerated, turbo; ignoring it`,
      'warning',
    );
  // A ROM in the URL means the page boots a machine by itself: it shows the
  // download progress instead of Welcome and asks nothing (no preview notice,
  // no resume prompt).  Media without a ROM only goes into a running machine.
  const urlBoots = !!mediaParams.rom;
  if (urlBoots) beginUrlBoot(mediaParams.model);

  void (async () => {
    try {
      await whenModuleReady();
    } catch (e) {
      // The emulator cannot start: replace the half-alive UI with a blocking
      // page that says why, as the WebGL probe does before mount.
      void unmount(mounted);
      renderStartupErrorPage(target, e instanceof Error ? e.message : String(e));
      return;
    }

    // A worker that dies later (a wasm trap, an abort) cannot be recovered in
    // this page: every request now fails at once.  The page stays up under a
    // banner (EmulatorHealthBanner) with the console in view, and dumps what
    // it can read about the emulator there (bus/diagnostics.ts).  A stall --
    // the heartbeat still with requests pending -- is the same without the
    // failing: the core may come back, and the banner goes when it does.
    // A renderer failure still replaces the UI.
    let failed = false;
    const showConsole = () => {
      if (document.pointerLockElement) document.exitPointerLock();
      if (document.fullscreenElement) void document.exitFullscreen().catch(() => {});
      setActiveTab('terminal');
    };
    let stallTimer: ReturnType<typeof setInterval> | null = null;
    onEmulatorCrash((reason) => {
      failed = true; // (a renderer failure after it must not take the console away)
      if (stallTimer) clearInterval(stallTimer);
      stallTimer = null;
      emulatorHealth.stalled = false;
      emulatorHealth.crashed = true;
      emulatorHealth.crashReason = reason;
      showConsole();
      void dumpDiagnostics('crash', reason);
    });
    // A stall while only known-long requests are pending (a checkpoint
    // load, a file copy) is most likely a busy core: it gets the banner and
    // the dump, but the page keeps pointer lock, full screen and the panel
    // it shows until the stall has lasted STALL_TAKEOVER_LONG_S.
    const STALL_TAKEOVER_LONG_S = 30;
    onEmulatorStall((reason, longOnly) => {
      emulatorHealth.stalled = true;
      emulatorHealth.stallSince = performance.now() - 3_000;
      emulatorHealth.stallReason = reason;
      emulatorHealth.stalls++;
      ensureLagProbe();
      let tookOver = !longOnly;
      if (tookOver) showConsole();
      void dumpDiagnostics('stall', reason);
      // While it lasts: where the emulator thread is, every 5 s
      if (stallTimer) clearInterval(stallTimer);
      stallTimer = setInterval(() => {
        const s = Math.round((performance.now() - emulatorHealth.stallSince) / 1000);
        routePrintLine(`diag: still stalled after ${s} s: ${stallTrace()}`);
        if (!tookOver && s >= STALL_TAKEOVER_LONG_S) {
          tookOver = true;
          showConsole();
        }
      }, 5_000);
    });
    onEmulatorResume((ms) => {
      if (stallTimer) clearInterval(stallTimer);
      stallTimer = null;
      emulatorHealth.stalled = false;
      routePrintLine(
        `diag: the emulator answers again, after ${(ms / 1000).toFixed(1)} s without a heartbeat`,
      );
    });
    onPerfEvery((seconds) => setPageMonitor(seconds));
    // The status bar and the Debug view follow the running machine, however
    // it was replaced (the Terminal's machine.boot / checkpoint.load too).
    followMachineChanges();

    // The renderer gave up (no context, a lost one, shaders the driver would
    // not build): the screen is dead even though the core runs on, so say why.
    onRendererFailure((status, detail) => {
      const diagnosis = rendererFailure(status, detail);
      if (!diagnosis || failed) return;
      failed = true;
      void unmount(mounted);
      renderWebGLErrorPage(target, diagnosis);
    });

    // Expose a single boolean flag for the headless diagnostic harness
    // (scripts/ui2-diag.mjs) and other automation to wait on. Cheaper /
    // more explicit than scraping the terminal for the prompt.
    (window as unknown as { __gsReady?: boolean }).__gsReady = true;

    // Under automation only, let specs read core state without typing into
    // the terminal (bus/testHook.ts).
    installEvalHookForAutomation();
    installUiHookForAutomation();

    // ?perf=N: the core's perf lines and the page monitor from the start
    void applyPerfFromUrl(urlParams);

    // Before anything else: if the worker had to put /opfs on memory, say
    // so now and keep saying so (the banner), before the user adds anything.
    await checkStoragePersistence();
    keepStorageInUse();

    // This tab's scratch area, before anything writes to it.
    await claimScratch();
    void removeUnfinishedCheckpoints();
    // The Internet Archive file server, beside Shared Folders;
    // not awaited: a slow network must not hold up the page.
    void installRemoteAfp();
    // Without one, the toolbar shows -- and the core runs -- the pacing the
    // next machine gets unless its model asks otherwise: Faster
    // (reconcileUiWithMachine moves a Real-default model, the Lisa, on boot).
    // The state's initial 'live' mirrors the core's paced default, which
    // showed Real on Home although every machine then started in Faster.
    if (urlMode) await applySchedulerMode(urlMode);
    else await applySchedulerMode(defaultSchedulerMode(false));

    // The machine the URL names wins over the one this browser saved: the
    // saved checkpoint is left as it is, unoffered.
    // A link without a ROM still offers the saved machine; its media then go
    // into whichever machine is running (the resumed one), or are stored and
    // said to be unused -- never dropped silently.
    if (!urlBoots) await maybeOfferBackgroundCheckpoint();

    // Any media parameter starts URL processing, ?cd= or ?vrom= alone included.
    if (hasUrlMedia(mediaParams)) await processUrlMedia(urlParams);
    // Otherwise the Welcome view stays up and waits for the user.
  })();

  return mounted;
}
