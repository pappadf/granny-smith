<script lang="ts">
  // The Logs panel: one record store (state/logStore) and four views of it
  // (the Table, the Timeline, the Sequence view and the Pivot), the loaded
  // profile, the levels, the exports and the store.  The views share the
  // Timeline's window and the selection (state/logViews); the bar shows
  // which stretch of time they cover (Live, or the window) and, outside the
  // Table, the Table's filters that the exports (and the Pivot) follow.
  import Button from '@/components/ui/Button.svelte';
  import IconButton from '@/components/ui/IconButton.svelte';
  import Badge from '@/components/ui/Badge.svelte';
  import Separator from '@/components/ui/Separator.svelte';
  import SegmentedControl from '@/components/ui/SegmentedControl.svelte';
  import Toolbar from '@/components/ui/Toolbar.svelte';
  import { openContextMenu, type ContextMenuItem } from '@/components/common/ContextMenu.svelte';
  import { logStore, clearLogStore } from '@/state/logStore.svelte';
  import { logSettings, refreshLogSettings } from '@/state/logSettings.svelte';
  import { machine } from '@/state/machine.svelte';
  import { logViews, followLive, type LogViewName } from '@/state/logViews.svelte';
  import { askConfirm } from '@/state/dialogs.svelte';
  import {
    dropProfile,
    saveProfile,
    useBuiltinProfile,
    useProfileFile,
  } from '@/state/logProfiles.svelte';
  import { exportLogs } from '@/state/logExport.svelte';
  import { builtinProfiles } from '@/logstore/profile';
  import { formatTime } from '@/logstore/render';
  import { filteredStreams, filterParts, formatCount, resetLogFilter } from './logFilter.svelte';
  import LogTable from './LogTable.svelte';
  import LogTimeline from './LogTimeline.svelte';
  import LogSequence from './LogSequence.svelte';
  import LogPivot from './LogPivot.svelte';
  import LogLevelsPopover from './LogLevelsPopover.svelte';
  import LogStorageDialog from './LogStorageDialog.svelte';

  const VIEWS = [
    { value: 'table' as const, label: 'Table' },
    { value: 'timeline' as const, label: 'Timeline' },
    { value: 'sequence' as const, label: 'Sequence' },
    { value: 'pivot' as const, label: 'Pivot' },
  ];

  let fileInput = $state<HTMLInputElement | null>(null);
  let levelsBtn = $state<HTMLElement | null>(null);
  let storageOpen = $state(false);

  // The core's settings, re-read when the machine changes and every few
  // seconds while the panel shows (a profile, a profile's unload or the
  // Terminal's log.set change them too)
  $effect(() => {
    void machine.status;
    void machine.model;
    void logViews.loaded;
    void refreshLogSettings();
    const timer = setInterval(() => void refreshLogSettings(), 5000);
    return () => clearInterval(timer);
  });

  // Classes of the running machine raised by a setting (the logpoint class
  // records by default, which is not a raise)
  const raised = $derived(
    logSettings.gates.filter((g) => g.present && g.level > 0 && g.from !== 'default').length,
  );
  const filters = $derived(filterParts());
  const profileName = $derived(logViews.loaded?.profile.name ?? null);
  // What follows the Table's filters outside the Table: the exports always,
  // the Pivot unless a profile chooses its records (the Timeline and the
  // Sequence view do not)
  const filteredFor = $derived(profileName ? 'Exports' : 'Exports & Pivot');
  const filteredTitle = $derived(
    `The Table's filters (${filters.join(' · ')}) select what ${
      profileName ? 'the exports save' : 'the exports save and the Pivot counts'
    }${logViews.view === 'pivot' && !profileName ? '' : '; this view does not follow them'}`,
  );

  // Opens a menu under the button that was clicked
  function menuAt(ev: MouseEvent, items: ContextMenuItem[]): void {
    const r = (ev.currentTarget as HTMLElement).getBoundingClientRect();
    openContextMenu(items, r.left, r.bottom);
  }

  // The Profile menu: the built-in profiles, a file, save and unload
  function profileMenu(ev: MouseEvent): void {
    const items: ContextMenuItem[] = builtinProfiles().map((p) => ({
      label: p.name,
      title: p.doc,
      checked: p.name === profileName,
      action: () => void useBuiltinProfile(p.name),
    }));
    items.push(
      { sep: true },
      { label: 'Load from file…', action: () => fileInput?.click() },
      { label: 'Save loaded profile…', disabled: !profileName, action: () => saveProfile() },
      { label: 'Unload', disabled: !profileName, action: () => void dropProfile() },
    );
    menuAt(ev, items);
  }

  // The Export menu: the Table's selection in each format
  function exportMenu(ev: MouseEvent): void {
    const streams = logStore.meta ? filteredStreams(logStore.meta) : [];
    const what = filters.length ? ' (filtered)' : '';
    menuAt(ev, [
      { label: `CSV${what}`, icon: 'download', action: () => void exportLogs('csv', streams) },
      {
        label: `JSON lines${what}`,
        icon: 'download',
        action: () => void exportLogs('jsonl', streams),
      },
      {
        label: `Perfetto trace${what}`,
        icon: 'download',
        action: () => void exportLogs('perfetto', streams),
      },
    ]);
  }

  // The ⋯ menu: storage and clearing
  function moreMenu(ev: MouseEvent): void {
    menuAt(ev, [
      { label: 'Storage…', action: () => (storageOpen = true) },
      { sep: true },
      { label: 'Clear records…', action: () => void clearRecords() },
    ]);
  }

  // Empties the store once the user agrees: the run's records cannot come back
  async function clearRecords(): Promise<void> {
    const n = logStore.meta?.records ?? 0;
    if (
      n > 0 &&
      !(await askConfirm({
        title: 'Clear Records',
        message: `Throw away the ${formatCount(n)} records collected so far? They cannot be brought back.`,
        confirmText: 'Clear',
        danger: true,
      }))
    )
      return;
    clearLogStore();
  }

  // Loads the profile file the user picked
  async function onFile(ev: Event): Promise<void> {
    const input = ev.currentTarget as HTMLInputElement;
    const f = input.files?.[0];
    input.value = '';
    if (f) await useProfileFile(f);
  }
</script>

<div class="logs-view">
  <Toolbar label="Logs" variant="inline" class="logs-bar">
    <SegmentedControl
      options={VIEWS}
      value={logViews.view}
      onChange={(v: LogViewName) => (logViews.view = v)}
      label="Logs view"
      size="sm"
    />
    <Separator />
    <Button
      size="sm"
      onclick={profileMenu}
      aria-haspopup="menu"
      aria-label={`Profile: ${profileName ?? 'none'}`}
      title="Load a ready-made setup for one question: levels, logpoints and view rules"
    >
      Profile: {profileName ?? 'none'}<span class="caret" aria-hidden="true">▾</span>
    </Button>
    <span class="anchor" bind:this={levelsBtn}>
      <Button
        size="sm"
        onclick={() => (logViews.settingsOpen = !logViews.settingsOpen)}
        aria-haspopup="dialog"
        aria-expanded={logViews.settingsOpen}
        aria-label={raised ? `Levels, ${raised} raised` : 'Levels'}
        title="How much each part of the machine records"
      >
        Levels…{#if raised}<Badge variant="count" intent="info">{raised}</Badge>{/if}
      </Button>
    </span>
    <span class="grow"></span>
    {#if filters.length && logViews.view !== 'table'}
      <span class="chip filtered" title={filteredTitle}>
        <span class="chip-text">{filteredFor}: {filters.join(' · ')}</span>
        <IconButton
          size="sm"
          tone="panel"
          icon="close"
          label="Clear the filters"
          onclick={resetLogFilter}
        />
      </span>
    {/if}
    {#if logViews.window}
      <span class="chip" title="Every view shows this stretch of guest time">
        {formatTime(logViews.window.t0)}–{formatTime(logViews.window.t1)} s
        <IconButton
          size="sm"
          tone="panel"
          icon="close"
          label="Follow the newest records"
          onclick={followLive}
        />
      </span>
    {:else}
      <span class="chip live" title="Every view follows the newest records">
        <span class="dot" aria-hidden="true"></span>Live
      </span>
    {/if}
    <Button
      size="sm"
      onclick={exportMenu}
      aria-haspopup="menu"
      aria-label="Export"
      title="Save the records the Table's filters select, over the time shown"
    >
      Export<span class="caret" aria-hidden="true">▾</span>
    </Button>
    <IconButton
      size="sm"
      tone="panel"
      icon="ellipsis"
      label="More"
      aria-haspopup="menu"
      onclick={moreMenu}
    />
    <input
      type="file"
      accept=".json,application/json"
      hidden
      bind:this={fileInput}
      onchange={onFile}
    />
  </Toolbar>
  <div class="logs-body">
    {#if logViews.view === 'table'}<LogTable onstorage={() => (storageOpen = true)} />
    {:else if logViews.view === 'timeline'}<LogTimeline />
    {:else if logViews.view === 'sequence'}<LogSequence />
    {:else}<LogPivot />
    {/if}
  </div>
</div>

<LogLevelsPopover
  open={logViews.settingsOpen}
  anchor={levelsBtn}
  onClose={() => (logViews.settingsOpen = false)}
/>
<LogStorageDialog open={storageOpen} onClose={() => (storageOpen = false)} />

<style>
  .logs-view {
    width: 100%;
    height: 100%;
    display: flex;
    flex-direction: column;
    min-height: 0;
  }
  .logs-view :global(.logs-bar) {
    display: flex;
    align-items: center;
    flex-wrap: wrap;
    gap: var(--gs-space-1-5);
    padding: var(--gs-space-1) var(--gs-space-2);
    border-bottom: var(--gs-border-width) solid var(--gs-border);
    font-size: var(--gs-font-size-xs);
  }
  .anchor {
    display: inline-flex;
  }
  .anchor :global(.gs-badge) {
    margin-left: var(--gs-space-1);
  }
  .caret {
    margin-left: var(--gs-space-1);
  }
  .grow {
    flex: 1 1 auto;
  }
  .chip {
    display: inline-flex;
    align-items: center;
    gap: var(--gs-space-1);
    min-height: var(--gs-chip-height);
    padding: 0 var(--gs-space-0-5) 0 var(--gs-chip-padding-x);
    border: var(--gs-border-width) solid var(--gs-border);
    border-radius: var(--gs-radius-pill);
    color: var(--gs-text);
    font-variant-numeric: tabular-nums;
    white-space: nowrap;
  }
  /* Only the text is cut: the ✕ stays in view */
  .chip.filtered :global(button) {
    flex: 0 0 auto;
  }
  .chip.filtered {
    max-width: 40ch;
    min-width: 0;
  }
  .chip-text {
    min-width: 0;
    overflow: hidden;
    text-overflow: ellipsis;
  }
  .chip.live {
    padding-right: var(--gs-chip-padding-x);
    color: var(--gs-accent);
    border-color: var(--gs-accent);
  }
  .dot {
    width: 0.5em;
    height: 0.5em;
    border-radius: var(--gs-radius-round);
    background: var(--gs-accent);
  }
  .logs-body {
    flex: 1 1 auto;
    min-height: 0;
    position: relative;
  }
</style>
