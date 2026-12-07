<script lang="ts">
  // The Logs panel: one record store (state/logStore) and four views of it
  // (the table, the Timeline, the Sequence view and the Pivot), the log
  // settings, the loaded profile and the exports.  The views share the
  // Timeline's window and the selection (state/logViews).
  import Button from '@/components/ui/Button.svelte';
  import Checkbox from '@/components/ui/Checkbox.svelte';
  import SegmentedControl from '@/components/ui/SegmentedControl.svelte';
  import { openContextMenu, type ContextMenuItem } from '@/components/common/ContextMenu.svelte';
  import { logStore, clearLogStore } from '@/state/logStore.svelte';
  import { logViews, followLive, type LogViewName } from '@/state/logViews.svelte';
  import {
    dropProfile,
    exportLogs,
    saveProfile,
    useBuiltinProfile,
    useProfileFile,
  } from '@/state/logProfiles.svelte';
  import { builtinProfiles } from '@/logstore/profile';
  import { logFilter, filteredStreams } from './logFilter.svelte';
  import LogTable from './LogTable.svelte';
  import LogTimeline from './LogTimeline.svelte';
  import LogSequence from './LogSequence.svelte';
  import LogPivot from './LogPivot.svelte';
  import LogSettingsPopover from './LogSettingsPopover.svelte';

  const VIEWS = [
    { value: 'table' as const, label: 'Table' },
    { value: 'timeline' as const, label: 'Timeline' },
    { value: 'sequence' as const, label: 'Sequence' },
    { value: 'pivot' as const, label: 'Pivot' },
  ];

  let fileInput = $state<HTMLInputElement | null>(null);

  function menuAt(ev: MouseEvent, items: ContextMenuItem[]): void {
    const r = (ev.currentTarget as HTMLElement).getBoundingClientRect();
    openContextMenu(items, r.left, r.bottom);
  }

  function profileMenu(ev: MouseEvent): void {
    const loaded = logViews.loaded?.profile.name;
    const items: ContextMenuItem[] = builtinProfiles().map((p) => ({
      label: p.name,
      title: p.doc,
      checked: p.name === loaded,
      action: () => void useBuiltinProfile(p.name),
    }));
    items.push(
      { sep: true },
      { label: 'Load from file…', action: () => fileInput?.click() },
      { label: 'Save loaded profile…', disabled: !loaded, action: () => saveProfile() },
      { label: 'Unload', disabled: !loaded, action: () => void dropProfile() },
    );
    menuAt(ev, items);
  }

  function exportMenu(ev: MouseEvent): void {
    const streams = logStore.meta ? filteredStreams(logStore.meta) : [];
    menuAt(ev, [
      { label: 'CSV', icon: 'download', action: () => void exportLogs('csv', streams) },
      { label: 'JSON lines', icon: 'download', action: () => void exportLogs('jsonl', streams) },
      {
        label: 'Perfetto trace',
        icon: 'download',
        action: () => void exportLogs('perfetto', streams),
      },
    ]);
  }

  async function onFile(ev: Event): Promise<void> {
    const input = ev.currentTarget as HTMLInputElement;
    const f = input.files?.[0];
    input.value = '';
    if (f) await useProfileFile(f);
  }
</script>

<div class="logs-view">
  <div class="logs-bar" role="toolbar" aria-label="Logs">
    <SegmentedControl
      options={VIEWS}
      value={logViews.view}
      onChange={(v: LogViewName) => (logViews.view = v)}
      label="Logs view"
      size="sm"
    />
    <Button
      size="sm"
      onclick={() => (logViews.settingsOpen = true)}
      title="Levels by class, role and path; the store"
    >
      Levels
    </Button>
    <Button
      size="sm"
      onclick={profileMenu}
      aria-haspopup="menu"
      title="Load a profile: logpoints, levels and view rules"
    >
      {logViews.loaded ? logViews.loaded.profile.name : 'Profile'} ▾
    </Button>
    <span class="grow"></span>
    {#if !logViews.live}
      <Button size="sm" onclick={followLive} title="Follow the newest records">Live</Button>
    {/if}
    <Checkbox
      size="sm"
      title="Hold the table still; records go on collecting"
      checked={logFilter.paused}
      onchange={(v: boolean) => (logFilter.paused = v)}
      label="pause"
    />
    <Button size="sm" onclick={exportMenu} aria-haspopup="menu" title="Save the records shown">
      Export ▾
    </Button>
    <Button size="sm" onclick={() => clearLogStore()} title="Empty the record store">Clear</Button>
    <input
      type="file"
      accept=".json,application/json"
      hidden
      bind:this={fileInput}
      onchange={onFile}
    />
  </div>
  <div class="logs-body">
    {#if logViews.view === 'table'}<LogTable />
    {:else if logViews.view === 'timeline'}<LogTimeline />
    {:else if logViews.view === 'sequence'}<LogSequence />
    {:else}<LogPivot />
    {/if}
  </div>
</div>

<LogSettingsPopover open={logViews.settingsOpen} onClose={() => (logViews.settingsOpen = false)} />

<style>
  .logs-view {
    width: 100%;
    height: 100%;
    display: flex;
    flex-direction: column;
    min-height: 0;
  }
  .logs-bar {
    display: flex;
    align-items: center;
    flex-wrap: wrap;
    gap: var(--gs-space-1-5);
    padding: var(--gs-space-1) var(--gs-space-2);
    border-bottom: var(--gs-border-width) solid var(--gs-border);
    font-size: var(--gs-font-size-xs);
  }
  .grow {
    flex: 1 1 auto;
  }
  .logs-body {
    flex: 1 1 auto;
    min-height: 0;
    position: relative;
  }
</style>
