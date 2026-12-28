<script lang="ts">
  import { machine, checkpointAutoOffText, type MachineStatus } from '@/state/machine.svelte';
  import { activity, bridgeBusy } from '@/state/activity.svelte';
  import { printer, reopenPrintedDocument } from '@/state/printer.svelte';
  import { setCapsLock, setCpuEngine } from '@/bus/emulator';
  import { shortModel } from '@/lib/machine';
  import { formatSize } from '@/lib/format';
  import Icon from '../common/Icon.svelte';
  import ToggleChip from '../ui/ToggleChip.svelte';
  import DriveLight from '../ui/DriveLight.svelte';
  import StatusDot from '../ui/StatusDot.svelte';
  import ActivityDot from '../ui/ActivityDot.svelte';
  import { openContextMenu } from '../common/ContextMenu.svelte';
  import { revealInSystem } from '@/state/system.svelte';
  import { recorder, formatRecordedTime } from '@/state/recorder.svelte';

  // Hidden before first machine start. Also surfaces during
  // pre-boot uploads so the user can see large-file progress in the
  // status bar.
  const visible = $derived(machine.status !== 'no-machine' || activity.current !== null);

  const stateLabel: Record<MachineStatus, string> = {
    'no-machine': '',
    running: 'Running',
    paused: 'Paused',
    stopped: 'Stopped',
    crashed: 'Crashed',
  };

  // A machine that switched itself off (machine.poweredOff) says so.
  const POWERED_OFF = 'Powered off';
  const shownLabel = $derived(machine.poweredOff ? POWERED_OFF : stateLabel[machine.status]);

  // Every non-empty label, laid invisibly under the shown one to size the field.
  const stateSizers = [...Object.values(stateLabel).filter((l) => l), POWERED_OFF];

  const desc = $derived(
    machine.model && machine.ram ? `${shortModel(machine.model)} · ${machine.ram}` : '',
  );

  // Speed readout: how fast the machine runs against the original, as the
  // core reports it (docs/internals/core/scheduler/scheduler.md §3.8.6).
  // Shown while the machine runs, 1× included, so the MIPS figure beside it
  // always has its reference; like that figure, not for a paused or stopped
  // machine, which runs at no speed.  In Real and Faster it is the CPU
  // multiplier: the governor's ladder gives eighths below 1× (0.25 … 0.875)
  // and 1.5/2/3/4/6/8× above — one decimal above 1×, two below (0.38×, not
  // 0.4×), dropping trailing zeros.  In Max it is the measured ratio of
  // emulated to real time, a tenth below 10× and whole numbers above.
  const showSpeed = $derived(machine.status === 'running' && machine.cpuSpeed > 0);
  const speedLabel = $derived(
    Number.isInteger(machine.cpuSpeed)
      ? `${machine.cpuSpeed}×`
      : machine.cpuSpeed < 1
        ? `${machine.cpuSpeed.toFixed(2).replace(/0$/, '')}×`
        : `${machine.cpuSpeed.toFixed(1)}×`,
  );
  const speedTitle = $derived(
    machine.scheduler === 'turbo'
      ? `Running at ${speedLabel} the original Mac's speed (Max mode): everything, the clock and sound included, runs that much faster`
      : machine.cpuSpeed < 1
        ? `CPU slowed to ${speedLabel} the original Mac's speed because this computer cannot keep up; the clock, sound and animation stay real-time`
        : machine.cpuSpeed === 1
          ? `CPU running at the original Mac's speed; the clock, sound and animation are real-time`
          : `CPU running at ${speedLabel} the original Mac's speed (Faster mode); games, sound and animation stay real-time`,
  );

  // Background-checkpoint heartbeat — same flash idiom as the drive
  // lights; each core push (state/machine setCheckpointSaved stores a
  // fresh object, so identity re-fires the effect) lights the glyph for
  // the drive lights' 180 ms. The tooltip carries the time + duration,
  // which would spam the terminal.
  let cpFlash = $state(false);
  $effect(() => {
    if (!machine.checkpoint) return;
    cpFlash = true;
    const t = setTimeout(() => (cpFlash = false), 180);
    return () => clearTimeout(t);
  });
  // The printer (LaserWriter or ImageWriter): what it is doing while a job runs (the core's
  // status, state/printer), then a button that reopens the last document.
  const printerJob = $derived(printer.job ? ` “${printer.job}”` : '');
  const printerLabel = $derived(
    printer.activity === 'starting'
      ? 'Printer starting up'
      : printer.activity === 'busy'
        ? `Printing${printerJob}`
        : printer.activity === 'printing'
          ? `Printing${printerJob} · page ${printer.page}`
          : printer.activity === 'error'
            ? `Print failed: ${printer.error}`
            : '',
  );
  // Right-click on an ImageWriter's item: its settings, in the SYSTEM tab
  // (the serial printer's, or the AppleTalk ImageWriter's).
  function printerMenu(ev: MouseEvent, name: string): void {
    const path = name.startsWith('ImageWriter')
      ? 'machine.printer'
      : name === 'AppleTalk ImageWriter'
        ? 'machine.appletalk.printer'
        : '';
    if (!path) return;
    ev.preventDefault();
    openContextMenu(
      [{ label: 'Printer settings', action: () => revealInSystem(path) }],
      ev.clientX,
      ev.clientY,
    );
  }
  const printerBusy = $derived(
    printer.activity === 'starting' ||
      printer.activity === 'busy' ||
      printer.activity === 'printing',
  );

  // The CPU engine (the core names it with each perf push, em_main.c): the
  // switch interpreter, the predecoded one, or the PowerPC translation tier
  // with the share of the last second's instructions that ran translated.
  // A click (or right-click, or Enter/Space) opens a menu that switches it.
  const engineLabel = $derived(
    machine.engine === 'jit'
      ? `JIT ${Math.round(machine.jitPct)}%`
      : machine.engine === 'predecoded'
        ? 'Predecoded'
        : machine.engine === 'interpreter'
          ? 'Interpreter'
          : '',
  );
  const engineTitle = $derived(
    machine.engine === 'jit'
      ? `CPU engine: predecoded interpreter + PowerPC JIT (${machine.jitSupervisor ? 'kernel code included' : 'user code only'}). ${machine.jitPct.toFixed(0)}% of the last second's instructions ran as translated code (${machine.jitRegions} regions, ${formatSize(machine.jitKb * 1024)} compiled). Click to change.`
      : machine.engine === 'predecoded'
        ? `CPU engine: predecoded interpreter${machine.ppc ? ' (the PowerPC JIT is off)' : ''}. Click to change.`
        : 'CPU engine: the plain interpreter (predecoding off). Click to change.',
  );
  function engineMenu(ev: MouseEvent): void {
    ev.preventDefault();
    // Open the menu off the chip itself, like a select; at the bottom bar
    // there is no room below, so it opens upward from the chip's top edge.
    const el = ev.currentTarget as HTMLElement;
    const r = el.getBoundingClientRect();
    const jitOn = machine.engine === 'jit';
    openContextMenu(
      [
        {
          label: 'Interpreter',
          checked: machine.engine === 'interpreter',
          action: () => void setCpuEngine('interpreter'),
        },
        {
          label: 'Predecoded',
          checked: machine.engine === 'predecoded',
          action: () => void setCpuEngine('predecoded'),
        },
        ...(machine.ppc
          ? [
              {
                label: 'JIT (user code)',
                checked: jitOn && !machine.jitSupervisor,
                action: () => void setCpuEngine('jit'),
              },
              {
                label: 'JIT + kernel code',
                checked: jitOn && machine.jitSupervisor,
                action: () => void setCpuEngine('jit-kernel'),
              },
            ]
          : []),
      ],
      r.left,
      r.bottom,
      { minWidth: r.width, returnFocus: el, above: r.top },
    );
  }

  // The recording indicator: a red dot, the recorded time -- emulated, so it
  // stands still while the machine is paused, and says so -- the file size,
  // and the frames dropped because the recorder fell behind, when any.
  const recPaused = $derived(recorder.active && machine.status !== 'running');
  const recTitle = $derived(
    `Recording to ${recorder.path}: ${recorder.frames} frames, ${formatRecordedTime(recorder.seconds)} of emulated time, ${formatSize(recorder.bytes)}` +
      (recorder.dropped
        ? `; ${recorder.dropped} frames repeated because the recorder fell behind`
        : '') +
      (recorder.external
        ? '; this card is presented by the GPU, so it is recorded at half rate at most'
        : '') +
      (recPaused ? '. The machine is paused: nothing is recorded until it runs' : ''),
  );

  // The bar's state: no machine reads as idle.
  const barState = $derived(machine.status === 'no-machine' ? 'idle' : machine.status);

  const cpLast = $derived(
    machine.checkpoint
      ? `Last background checkpoint ${new Date(machine.checkpoint.at).toLocaleTimeString()} (${machine.checkpoint.ms.toFixed(1)} ms)`
      : 'Background checkpoint: none yet this session',
  );
  // A failed autosave stays visible here after its toast has gone.
  const cpOff = $derived(checkpointAutoOffText(machine.checkpointAuto));
  const cpTitle = $derived(
    machine.checkpointFailed
      ? `Automatic checkpoints are failing (${machine.checkpointFailed}): a reload resumes an older state. ${cpLast}`
      : cpOff
        ? `${cpOff} ${cpLast}`
        : cpLast,
  );
</script>

{#if visible}
  <div class="gs-statusbar" data-state={barState} role="status">
    <div class="statusbar-left">
      <!-- Fixed width (the widest label sizes it) so the indicators that
           follow never shift when the state changes. -->
      <div class="gs-statusbar__item sb-item sb-state" title="Machine state">
        <span class="glyph">
          {#if barState === 'crashed'}<Icon name="error" size="sm" />{:else}<StatusDot
              class="dot"
              state={barState}
            />{/if}
        </span><span class="text">
          <span class="label">{shownLabel}</span>{#each stateSizers as s (s)}<span
              class="sizer"
              aria-hidden="true"
            >
              {s}
            </span>{/each}
        </span>
      </div>
      {#if recorder.active}
        <div class="gs-statusbar__item sb-item sb-rec" title={recTitle} data-testid="recording">
          <span class="rec-dot" aria-hidden="true">
            <Icon name="circle-filled" size="sm" />
          </span><span class="label rec-time">{formatRecordedTime(recorder.seconds)}</span><span
            class="rec-size"
          >
            {formatSize(recorder.bytes)}
          </span>
          {#if recPaused}<span class="rec-paused">paused</span>{/if}
          {#if recorder.dropped > 0}<span class="rec-dropped">{recorder.dropped} dropped</span>{/if}
        </div>
      {/if}
      {#if machine.drives.hd}
        <DriveLight label="HD" title="Hard disk" activity={machine.driveActivity.hd} />
      {/if}
      {#if machine.drives.fd}
        <DriveLight label="FD" title="Floppy disk" activity={machine.driveActivity.fd} />
      {/if}
      {#if machine.drives.cd}
        <DriveLight label="CD" title="CD-ROM" activity={machine.driveActivity.cd} />
      {/if}
      <!-- The bar also shows with no machine (an upload on Home): then there
           is no checkpoint and no CPU engine to show. -->
      {#if machine.status !== 'no-machine'}
        <DriveLight
          label="CP"
          title={cpTitle}
          activity={cpFlash ? 'write' : 'idle'}
          failed={machine.checkpointFailed !== null}
        />
      {/if}
      <ToggleChip
        class="gs-statusbar__item sb-item sb-caps"
        pressed={machine.capsLock}
        label="Caps Lock"
        title="Caps Lock latch — a mechanically locking key, kept down across restarts. Latch it and Restart to boot Mac OS 8 (Copland) from a volume that has it installed."
        icon="arrow-up"
        onToggle={() => void setCapsLock(!machine.capsLock)}
      />
      {#if showSpeed}
        <div class="gs-statusbar__item sb-item sb-speed" title={speedTitle}>
          <Icon name="chip" size="sm" /><span class="label">{speedLabel}</span>
        </div>
      {/if}
      {#if machine.status === 'running' && machine.mips > 0}
        <div
          class="gs-statusbar__item sb-item sb-mips"
          title="This computer emulates {machine.mips.toFixed(
            1,
          )} million instructions per second while the processor is awake (time it sleeps waiting for an interrupt is not counted). The speed factor beside it says how that compares with the original Mac: in Real mode the processor is held to the original's rate, so this is how fast it could go. {machine.ticksPerSecond.toFixed(
            0,
          )} ticks/s; tick {machine.tickP50Ms.toFixed(1)} ms typical, {machine.tickMaxMs.toFixed(
            1,
          )} ms worst; bridge request {machine.pollMaxMs.toFixed(1)} ms worst"
        >
          <span class="label">{machine.mips.toFixed(1)} MIPS</span>
        </div>
      {/if}
      {#if engineLabel && machine.status !== 'no-machine'}
        <button
          type="button"
          class="gs-statusbar__item gs-statusbar__button sb-item sb-engine"
          data-engine={machine.engine}
          title={engineTitle}
          aria-haspopup="menu"
          onclick={engineMenu}
          oncontextmenu={engineMenu}
        >
          <span class="label">{engineLabel}</span>
        </button>
      {/if}
    </div>
    <div class="statusbar-right">
      {#if bridgeBusy.path}
        <div
          class="gs-statusbar__item sb-item sb-busy"
          title="The emulator is still working on a request"
        >
          <span class="label">Busy: {bridgeBusy.path} ({bridgeBusy.seconds} s)</span>
        </div>
      {/if}
      {#if printerLabel}
        <div
          class="gs-statusbar__item sb-item sb-printer"
          class:error={printer.activity === 'error'}
          data-state={printer.activity === 'error' ? 'error' : undefined}
          title="{printer.name} — {printer.status}"
          role="status"
          oncontextmenu={(ev) => printerMenu(ev, printer.name)}
        >
          {#if printerBusy}<ActivityDot
              class="upload-spinner"
            />{:else if printer.activity === 'error'}<Icon name="error" size="sm" />{/if}
          <span class="printer-label">{printerLabel}</span>
        </div>
      {:else if printer.document}
        <button
          class="gs-statusbar__item gs-statusbar__button sb-item sb-printer sb-printed"
          title="Show the last printed document ({printer.document.name})"
          onclick={reopenPrintedDocument}
          oncontextmenu={(ev) => printer.document && printerMenu(ev, printer.document.printer)}
        >
          <Icon name="file" size="sm" /><span class="printer-label">
            {printer.document.title || printer.document.name}
          </span>
        </button>
      {/if}
      {#if activity.current}
        <div class="gs-statusbar__item sb-item sb-upload" title="{activity.verb} in progress">
          <ActivityDot class="upload-spinner" />
          <span class="upload-label">{activity.verb}: {activity.current}</span>
          {#if activity.detail}<span class="upload-detail">{activity.detail}</span>{/if}
          {#if activity.cancel}
            <button
              type="button"
              class="gs-statusbar__button upload-cancel"
              title="Cancel"
              aria-label="Cancel {activity.verb.toLowerCase()}"
              onclick={() => activity.cancel?.()}
            >
              &times;
            </button>
          {/if}
        </div>
      {/if}
      <div class="gs-statusbar__item sb-item sb-desc">{desc}</div>
    </div>
  </div>
{/if}

<style>
  .gs-statusbar {
    flex: 0 0 var(--gs-statusbar-height);
    height: var(--gs-statusbar-height);
    display: flex;
    align-items: stretch;
    background: var(--gs-statusbar-bg-idle);
    color: var(--gs-statusbar-fg-idle);
    font-size: var(--gs-statusbar-font-size);
    line-height: var(--gs-statusbar-height);
    border-top: var(--gs-border-width) solid var(--gs-border);
    transition:
      background-color var(--gs-duration-quick) var(--gs-ease-out),
      color var(--gs-duration-quick) var(--gs-ease-out);
    padding: 0 var(--gs-space-1);
    user-select: none;
  }
  .gs-statusbar:not([data-state='idle']) {
    color: var(--gs-statusbar-fg-active);
  }
  .gs-statusbar[data-state='running'] {
    background: var(--gs-statusbar-bg-running);
  }
  .gs-statusbar[data-state='paused'] {
    background: var(--gs-statusbar-bg-paused);
  }
  .gs-statusbar[data-state='stopped'] {
    background: var(--gs-statusbar-bg-stopped);
  }
  .gs-statusbar[data-state='crashed'] {
    background: var(--gs-statusbar-bg-crashed);
  }
  .statusbar-left,
  .statusbar-right {
    display: flex;
    align-items: stretch;
  }
  /* A narrow window cuts the bar's tail off rather than wrapping its items
     into lines that stick out above and below it. */
  .statusbar-left {
    flex: 1 1 auto;
    min-width: 0;
    overflow: hidden;
  }
  .statusbar-right {
    flex-direction: row-reverse;
    min-width: 0;
    overflow: hidden;
  }
  /* Items are plain text; only the buttons (the caps chip, the printed
     document) light up under the pointer. */
  .gs-statusbar__item {
    display: flex;
    align-items: center;
    gap: var(--gs-space-1);
    padding: 0 var(--gs-space-2);
    flex-shrink: 0;
    white-space: nowrap;
  }
  /* The description gives way first, with an ellipsis. */
  .sb-desc {
    display: block;
    flex-shrink: 1;
    min-width: 0;
    overflow: hidden;
    text-overflow: ellipsis;
  }
  .gs-statusbar__button {
    cursor: pointer;
  }
  .gs-statusbar__button:hover {
    background: var(--gs-statusbar-item-hover);
  }
  .gs-statusbar__button:focus-visible {
    outline: var(--gs-focus-width) solid var(--gs-focus-ring);
    outline-offset: var(--gs-focus-offset);
  }
  .sb-state .glyph {
    display: inline-flex;
    justify-content: center;
    width: var(--gs-size-icon-sm);
  }
  .sb-state .text {
    display: inline-grid;
  }
  .sb-state .text > * {
    grid-area: 1 / 1;
  }
  .sb-state .sizer {
    visibility: hidden;
  }
  .sb-speed {
    font-variant-numeric: var(--gs-numeric);
  }
  .sb-speed :global(.icon) {
    opacity: var(--gs-statusbar-icon-opacity);
  }
  .sb-rec {
    font-variant-numeric: var(--gs-numeric);
  }
  .rec-dot {
    display: inline-flex;
    color: var(--gs-danger-solid);
  }
  .rec-size,
  .rec-paused {
    opacity: var(--gs-statusbar-meta-opacity);
  }
  .rec-dropped {
    color: var(--gs-statusbar-printer-error);
  }
  .sb-mips {
    font-variant-numeric: var(--gs-numeric);
    opacity: var(--gs-statusbar-meta-opacity);
  }
  .sb-engine {
    background: none;
    border: none;
    color: inherit;
    font: inherit;
    line-height: inherit;
    font-variant-numeric: var(--gs-numeric);
    opacity: var(--gs-statusbar-meta-opacity);
  }
  .sb-upload {
    gap: var(--gs-space-1-5);
    font-size: var(--gs-font-size-xs);
  }
  .sb-printer {
    gap: var(--gs-space-1-5);
    font-size: var(--gs-font-size-xs);
  }
  .sb-printer[data-state='error'] {
    color: var(--gs-statusbar-printer-error);
  }
  .sb-printed {
    background: none;
    border: none;
    color: inherit;
    font: inherit;
    font-size: var(--gs-font-size-xs);
    line-height: inherit;
  }
  .upload-detail {
    opacity: var(--gs-statusbar-meta-opacity);
    white-space: nowrap;
  }
  .upload-cancel {
    border: 0;
    background: none;
    color: inherit;
    font: inherit;
    cursor: pointer;
    padding: 0 var(--gs-space-1);
  }
  .printer-label,
  .upload-label {
    max-width: 28ch;
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
  }
</style>
