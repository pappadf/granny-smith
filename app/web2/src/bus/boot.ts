// Booting a machine from the UI: the boot document, the media, and the
// reconciliation after it (capabilities, the status bar's identity).  Kept
// out of emulator.ts, the bridge, because it is built on bus/profile.ts and
// bus/media.ts, which are built on the bridge.

import {
  CORE_MODE,
  gsEval,
  gsErrorText,
  gsOk,
  gsReason,
  onCoreEvent,
  setRunStateMirror,
} from './emulator';
import { routePrintLine } from './logSink';
import { getProfile } from './profile';
import { attachMedia, insertFloppy, readMounts, type MediaResult } from './media';
import type { MachineConfig } from './types';
import {
  machine,
  resetDriveActivity,
  resetCheckpointState,
  defaultSchedulerMode,
  isSchedulerChosen,
  setSchedulerMode,
  type MmuKind,
  type AuxCpu,
} from '@/state/machine.svelte';
import { images, setMounted, clearMounts } from '@/state/images.svelte';
import { forgetPrinter } from '@/state/printer.svelte';
import { reapplyCameraSource } from '@/state/camera.svelte';
import { reapplyMicrophoneSource } from '@/state/microphone.svelte';
import { showNotification } from '@/state/toasts.svelte';
import { debug, resetDebugSections } from '@/state/debug.svelte';
import { logViews } from '@/state/logViews.svelte';
import { refreshLogSettings } from '@/state/logSettings.svelte';
import { formatRamKb } from '@/lib/machine';
import { machineIsLive } from '@/lib/screenKeys';
import { recentDetail, recentLabel } from '@/lib/recentMachines';
import { addRecentMachine } from '@/state/recent.svelte';

// Read a model's capability probe from `catalog.profile().capabilities` and
// apply it to the shared machine state (no guessing from the display name).
// `mmuKind` is the full typed kind the core exports (all six), and
// `mmuEnabled` means "has an MMU of any kind" — every kind answers the same
// machine.cpu.mmu.translate/peek (bus/mmu.ts).  `fpu` gates the FPU panel;
// `auxCpus` lists the auxiliary cores the Debug view renders.
export async function applyCapabilities(model: string): Promise<void> {
  let kind: MmuKind = 'none';
  let fpu = false;
  let videoIn = false;
  let audioIn = false;
  let auxCpus: AuxCpu[] = [];
  let drives = { hd: false, fd: false, cd: false };
  try {
    const parsed = await getProfile(model);
    if (parsed) {
      // What the model's storage can take, from its tree.
      const accepts = (t: string) => parsed.storage.some((b) => b.accepts.some((a) => a.id === t));
      drives = { hd: accepts('hd'), fd: parsed.floppies.length > 0, cd: accepts('cd') };
      const k = parsed.capabilities?.mmu?.kind;
      const KINDS: readonly MmuKind[] = [
        '68030_pmmu',
        '68851',
        '68040',
        'ppc_601',
        'ppc_604',
        'lisa_segment',
      ];
      if (KINDS.includes(k as MmuKind)) kind = k as MmuKind;
      fpu = parsed.capabilities?.cpu?.fpu === true;
      videoIn = parsed.capabilities?.video_in === true;
      audioIn = parsed.capabilities?.audio_in === true;
      auxCpus = parseAuxCpus(parsed.capabilities?.aux_cpus);
    }
  } catch {
    /* leave kind = 'none', fpu = false, videoIn/audioIn = false */
  }
  machine.mmuKind = kind;
  machine.mmuEnabled = kind !== 'none';
  machine.fpu = fpu;
  machine.videoIn = videoIn;
  machine.audioIn = audioIn;
  machine.auxCpus = auxCpus;
  machine.drives = drives;
  resetDriveActivity();
}

// capabilities.aux_cpus -> AuxCpu[].  A name becomes a path segment
// (machine.<name>.frame), so only a plain identifier is accepted.
export function parseAuxCpus(raw: unknown): AuxCpu[] {
  if (!Array.isArray(raw)) return [];
  const out: AuxCpu[] = [];
  for (const e of raw) {
    if (!e || typeof e !== 'object') continue;
    const { name, arch, freq } = e as { name?: unknown; arch?: unknown; freq?: unknown };
    if (typeof name !== 'string' || !/^[a-z][a-z0-9_]*$/.test(name)) continue;
    out.push({
      name,
      arch: typeof arch === 'string' ? arch : '',
      freq: typeof freq === 'number' ? freq : 0,
    });
  }
  return out;
}

// The status bar's identity, read from the running machine after a boot or
// a resume: machine.name and machine.ram, so every entry point —
// the dialog, a URL, a dropped ROM, a checkpoint — shows the same thing.
export async function syncMachineIdentity(): Promise<void> {
  const name = await gsEval('machine.name');
  const ram = await gsEval('machine.ram');
  machine.model = typeof name === 'string' && name ? name : null;
  machine.ram = typeof ram === 'number' && ram > 0 ? formatRamKb(ram) : null;
}

// A machine replaced behind the page's back -- `machine.boot` or
// `checkpoint.load` typed in the Terminal -- goes through none of the
// page's flows, so nothing reconciled with it: the status bar kept the
// first machine's name and RAM and the Debug view its MMU.
// The core says when a machine was installed (state:machine_booted, on
// every boot and restore), so the machine-derived state the views show --
// the identity and the capabilities -- follows that event, whoever asked.
// Both are plain reads of the running machine, so on the page's own paths,
// whose reconcileUiWithMachine reads them again, the second read changes
// nothing.  A later change supersedes an earlier one still reading.
let followGen = 0;
export async function followMachineChange(): Promise<void> {
  const gen = ++followGen;
  const id = await gsEval('machine.id');
  const model = typeof id === 'string' && id ? id : null;
  if (gen !== followGen) return;
  await syncMachineIdentity();
  if (gen !== followGen || !model) return;
  await applyCapabilities(model);
}

// A line typed in the Terminal put a machine in: the page shows it, paused
// or running, also where it showed none before, and the Debug sections open
// now are that machine's (a Resume after a reload keeps them).
export async function adoptTypedMachine(): Promise<void> {
  const id = await gsEval('machine.id');
  if (typeof id !== 'string' || !id) return;
  debug.sectionsModel = id;
  if (machineIsLive()) return;
  const running = (await gsEval('machine.scheduler.running')) === true;
  setRunStateMirror(running);
  machine.status = running ? 'running' : 'paused';
}

// Subscribe followMachineChange to the core's machine_booted event, once,
// at startup.  Returns the unsubscribe.
export function followMachineChanges(): () => void {
  return onCoreEvent((ev) => {
    if (ev.kind === 'state' && ev.event === 'machine_booted') void followMachineChange();
  });
}

// Record where a boot-time medium went (the Images panel's badge), or say
// that it did not go in.
function reportMount(path: string, r: MediaResult, what: string): void {
  if (r.ok) setMounted(path, r.mount);
  else showNotification(`${what} not attached: ${r.reason}`, 'error');
}

// Boot a machine from a config.  The configuration travels as ONE
// machine.boot argument, the configuration document (config=, JSON): the
// core validates all of it, builds the new machine from it -- its options,
// drives, cards and their ROMs, the connected display, the startup device --
// and only then replaces the running one.  Only the images are imperative
// calls after the boot, each into the device the document placed.  False
// (said) when the core refused it and nothing was started.
export async function initEmulator(config: MachineConfig): Promise<boolean> {
  const args: Record<string, unknown> = { model: config.model };
  // rom is required by machine.boot (it inherits nothing); a missing one is
  // rejected by the core with a clear error.
  if (config.rom) args.rom = config.rom;
  if (config.config) args.config = JSON.stringify(config.config);
  const ok = await gsEval('machine.boot', args);
  if (ok !== true) {
    // The notice in the UI's words; the core's text in the terminal.
    const name = (await getProfile(config.model).catch(() => null))?.name ?? config.model;
    routePrintLine(`machine.boot refused: ${gsErrorText(ok)}`);
    showNotification(
      `Could not start the ${name}: ${gsReason(ok, { [config.model]: name })}`,
      'error',
    );
    return false;
  }
  clearMounts();
  // Media, through the one attach helper (bus/media.ts); a failure is
  // reported rather than booting the machine without it and no hint.  The
  // boot itself still proceeds.  The startup device is the document's, so
  // nothing here records one.
  // A floppy goes in the drive its key names (the drive's path), the
  // profile's position that many drives in.
  const profile = await getProfile(config.model).catch(() => null);
  for (const [bay, path] of Object.entries(config.floppies ?? {})) {
    const drive = profile?.floppies.findIndex((f) => f.path === bay) ?? -1;
    if (!path || drive < 0) continue;
    reportMount(path, await insertFloppy(path, null, drive), `Floppy disk ${drive + 1}`);
  }
  for (const m of config.media ?? []) {
    const what = m.type === 'cd' ? 'CD-ROM' : 'Hard disk';
    reportMount(m.path, await attachMedia(m.bay, m.path), what);
  }

  await reconcileUiWithMachine('boot');
  await recordRecentBoot(config);
  await prepareFreshMachine();
  showNotification('Machine started', 'info');
  return true;
}

// Put a machine that just booted on the Welcome page's Recent list, labelled
// from the running machine (its name and RAM, after reconciliation) and the
// profile's card names, with the whole configuration as its tooltip.
// Recorded: New Machine (and a Recent relaunch, which moves it to the top),
// both through initEmulator, a dropped ROM's default boot (bus/upload.ts)
// and a machine started from a link (bus/urlMedia.ts: the link's media are
// stored in Images, never attached from the scratch area, so the entry
// starts the machine again from them).  Not recorded: checkpoint loads,
// which restore a saved state rather than boot a configuration (the
// Checkpoints panel keeps those).
export async function recordRecentBoot(config: MachineConfig): Promise<void> {
  const profile = await getProfile(config.model).catch(() => null);
  const cards = (config.config?.cards ?? []).map(
    (c) => profile?.cards.find((p) => p.id === c.card)?.label ?? c.card,
  );
  // Every option the document sets but memory (the RAM is on the first
  // line), by the labels the dialog shows.
  const options = Object.entries(config.config?.options ?? {})
    .filter(([id]) => id !== 'memory')
    .map(([id, v]) => {
      const o = profile?.options.find((p) => p.id === id);
      const value = o?.values.find((c) => c.id === v)?.label ?? v;
      return `${o?.label ?? id}: ${value}`;
    });
  const name = machine.model ?? profile?.name ?? config.model;
  addRecentMachine(
    config,
    recentLabel({ name, ram: machine.ram, cards, config }),
    recentDetail({ name, ram: machine.ram, options, cards, config }),
  );
}

// --- After a machine appears: one reconciliation, every path --------------
//
// Six paths leave a NEW machine running: the dialog, a URL, a dropped ROM,
// and three checkpoint loads (the resume prompt, Checkpoints ▸ Load, a
// dropped .checkpoint).  Each did its own subset of the follow-up — the
// checkpoint loads almost none of it, so a restored machine kept the
// previous model's name, RAM, MMU panels, drive count and pacing.  Now every
// path calls reconcileUiWithMachine, and the fresh ones then
// prepareFreshMachine.  Neither touches PRAM.  Restart is not among them: it
// power-cycles the SAME machine, so there is nothing new to reconcile with.

// How the machine came to be running.  Pacing is the page's, not the
// machine's: once the user has chosen one (the toolbar, ?speed=) neither
// origin touches it; until then each machine gets its model's default.
export type MachineOrigin = 'boot' | 'restore';

export async function reconcileUiWithMachine(origin: MachineOrigin): Promise<void> {
  const id = await gsEval('machine.id');
  const model = typeof id === 'string' && id ? id : null;
  await syncMachineIdentity();
  if (model) await applyCapabilities(model);
  if (model && !isSchedulerChosen()) {
    const profile = await getProfile(model).catch(() => null);
    const mode = defaultSchedulerMode(profile?.capabilities.realtime_default === true);
    if (mode !== machine.scheduler && gsOk(await gsEval('pacing.mode', [CORE_MODE[mode]])))
      setSchedulerMode(mode);
  }
  // Per-machine caches go with the machine.  A boot cleared the mounts
  // before attaching its own media; a restore brings the checkpoint's media,
  // which the page did not attach, so its mounts are read back from the
  // machine's drives (none, if that fails: no badge may claim a drive it
  // cannot name).
  images.fdDriveCount = -1;
  // The last printed document was the previous machine's.
  forgetPrinter();
  if (origin === 'restore') {
    clearMounts();
    try {
      for (const [path, info] of Object.entries(await readMounts())) setMounted(path, info);
    } catch {
      clearMounts();
    }
  }
  // the digitizer / audioin nodes reset with the machine; re-assert the
  // user's camera and microphone toggles (or drop them if the new model has
  // no digitizer / no audio input).
  await reapplyCameraSource(origin === 'restore');
  await reapplyMicrophoneSource(origin === 'restore');
  // Every new machine starts with the Debug sections collapsed (a user
  // request: each new machine gets a clean debug layout); a restore of the
  // same model keeps the layout the user had (debug.sectionsModel, which
  // outlives a reload: a Resume after one keeps it too).
  if (origin === 'boot' || (origin === 'restore' && model !== debug.sectionsModel)) {
    resetDebugSections();
  }
  debug.sectionsModel = model;
  // Every restore entry point (background resume, Open Checkpoint, a drop,
  // the Checkpoints tab) brings the page's run state into line here.  The
  // core leaves a restored machine stopped; the checkpoint notes whether it
  // was running when saved (checkpoint.was_running, not machine state), and
  // the page, its caller, runs it again if it was.
  if (origin === 'restore' && model) {
    if ((await gsEval('checkpoint.was_running')) === true) {
      const run = await gsEval('machine.scheduler.run');
      if (!gsOk(run)) showNotification(`Could not run the machine: ${gsReason(run)}`, 'error');
    }
    const running = (await gsEval('machine.scheduler.running')) === true;
    setRunStateMirror(running);
    machine.status = running ? 'running' : 'paused';
  }
}

// A fresh machine (a boot) is ready to run.  The Caps Lock latch is
// host-keyboard state: a mechanically locking key is already down when the
// machine powers on, so latch it BEFORE the machine runs, so the ROM's ADB
// init finds the key down and reports it into KeyMap — that is the gate
// Copland D11E4's boot blocks test.  The mode events then flip
// machine.status to 'running' once the worker pushes the transition.
export async function prepareFreshMachine(): Promise<void> {
  if (machine.capsLock) await gsEval('machine.input.keyboard.down', ['capslock']);
  const run = await gsEval('machine.scheduler.run');
  if (!gsOk(run)) showNotification(`Could not run the machine: ${gsReason(run)}`, 'error');
}

// Shut the machine down.  machine.shutdown tears it down in the core, so no
// machine is left -- nothing a later Load ROM or Add can be inserted into --
// and its background checkpoint is discarded, so a reload offers no Resume:
// the Shut down dialog says so (state/powerConfirm.ts).  The
// page then shows no machine, as at its first load.
export async function shutdownEmulator(): Promise<void> {
  pageShutsDown = true;
  const res = await gsEval('machine.shutdown').finally(() => (pageShutsDown = false));
  if (res !== true) {
    showNotification(`Could not shut down: ${gsReason(res)}`, 'error');
    return;
  }
  // The autosave goes before the page forgets the machine, so a view that
  // re-reads the checkpoints on that (the Checkpoints tab) finds it gone.
  const cleared = await gsEval('checkpoint.clear');
  // The log settings are reset on the core's machine_shut_down event
  // (resetLogging below), as for a shut-down typed in the Terminal
  await forgetMachine();
  if (cleared === true) showNotification('Machine shut down', 'info');
  else
    showNotification(
      `Machine shut down, but its saved state could not be discarded: ${gsReason(cleared)}`,
      'warning',
    );
}

// The log settings go with the machine, as its other settings do: the next
// machine starts at the defaults (a setting made before a first boot still
// holds on it).  The core's settings go back to their defaults and the Logs
// panel forgets the loaded profile (its logpoints went with the machine),
// then re-reads its copy of the settings
export async function resetLogging(): Promise<void> {
  await gsEval('log.reset');
  logViews.loaded = null;
  await refreshLogSettings();
}

// shutdownEmulator is at work: it forgets the machine itself, and says so.
let pageShutsDown = false;

// A machine that went without the page asking: machine.shutdown typed in the
// Terminal does what the toolbar's Shut down does, its autosave discarded
// too; a replacement that could not be built (`failed`) keeps the autosave,
// the only copy left of the machine it replaced.  A machine started since
// (the next line of a script) has its own events, and keeps its autosave.
async function machineGone(failed: boolean): Promise<void> {
  if ((await gsEval('machine.created')) === true) return;
  if (!failed) await gsEval('checkpoint.clear');
  await forgetMachine();
}

// Every way a machine goes (the toolbar's Shut down, machine.shutdown typed
// in the Terminal or a script, a replacement that could not be built) ends
// in the core's machine_shut_down event: the logging is reset there, once.
// (A unit test's partial mock of the bridge may lack onCoreEvent: then
// nothing is watched.)
try {
  onCoreEvent((ev) => {
    if (ev.kind !== 'state' || ev.event !== 'machine_shut_down') return;
    void resetLogging();
    if (!pageShutsDown) void machineGone(ev.data.failed === true);
  });
} catch {
  // no core events to watch
}

// The page's copy of a machine that is gone: what reconcileUiWithMachine set,
// back to the no-machine state of a first load.  Pacing and the Caps Lock
// latch are the host's and stay.
export async function forgetMachine(): Promise<void> {
  setRunStateMirror(false);
  machine.status = 'no-machine';
  machine.poweredOff = false;
  machine.model = null;
  machine.ram = null;
  machine.mmuKind = 'none';
  machine.mmuEnabled = false;
  machine.fpu = false;
  machine.videoIn = false;
  machine.audioIn = false;
  machine.auxCpus = [];
  machine.drives = { hd: false, fd: false, cd: false };
  resetDriveActivity();
  resetCheckpointState();
  clearMounts();
  images.fdDriveCount = -1;
  forgetPrinter();
  // No digitizer and no audio input any more: the host camera and
  // microphone streams stop.
  await reapplyCameraSource();
  await reapplyMicrophoneSource();
}

// Power-cycle the running machine.  machine.restart tears nothing down: the
// core resets the same machine with its RAM cold, so the PRAM/NVRAM (the
// startup disk with it), the mounted media, the Caps Lock latch, the camera
// and microphone sources and the pacing all survive because nothing
// destroyed them.  There is nothing to re-assert; only run it.
export async function restartEmulator(): Promise<void> {
  if (await powerCycleAndRun('Restart', 'Restarted')) showNotification('Machine restarted', 'info');
}

// Switch on a machine that switched itself off (machine.poweredOff: the
// guest's Shut Down on a soft-power model, the Lisa's Office System): the
// power key, which is the same power cycle as Restart.  The toolbar's Run
// button offers it in place of Run; nothing is lost, so it does not ask.
export async function powerOnEmulator(): Promise<void> {
  await powerCycleAndRun('Power on', 'Switched on');
}

// machine.restart, then run; false (with the reason shown) on a failure.
async function powerCycleAndRun(what: string, done: string): Promise<boolean> {
  const ok = await gsEval('machine.restart');
  if (!gsOk(ok)) {
    showNotification(`Could not ${what.toLowerCase()}: ${gsReason(ok)}`, 'error');
    return false;
  }
  const run = await gsEval('machine.scheduler.run');
  if (!gsOk(run)) {
    showNotification(`${done}, but could not run: ${gsReason(run)}`, 'error');
    return false;
  }
  return true;
}
