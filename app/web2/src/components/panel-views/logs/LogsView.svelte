<script lang="ts">
  // The Logs panel's body: one record store (state/logStore) and four views
  // of it (the Table, the Timeline, the Sequence view and the Pivot).  On
  // top, the view switcher, the loaded profile and Levels…, and the
  // filters every view follows (LogFilterBar): one row in a wide panel,
  // two otherwise; the view; and the status line (LogStatusLine).  The
  // Levels drawer docks on the right.  The panel-wide actions (the scope,
  // Export, ⋯) are in the panel's tab strip (LogsHeaderActions).  Narrow,
  // the switcher becomes a select, the pickers go behind Filter ▾ and the
  // drawer covers the views (over a scrim; the whole width below
  // FULL_BELOW).
  import Button from '@/components/ui/Button.svelte';
  import Badge from '@/components/ui/Badge.svelte';
  import SegmentedControl from '@/components/ui/SegmentedControl.svelte';
  import Select from '@/components/ui/Select.svelte';
  import Toolbar from '@/components/ui/Toolbar.svelte';
  import Icon from '@/components/common/Icon.svelte';
  import type { ContextMenuItem } from '@/components/common/ContextMenu.svelte';
  import { logSettings, refreshLogSettings } from '@/state/logSettings.svelte';
  import { machine } from '@/state/machine.svelte';
  import { logViews, type LogViewName } from '@/state/logViews.svelte';
  import {
    dropProfile,
    saveProfile,
    useBuiltinProfile,
    useProfileFile,
  } from '@/state/logProfiles.svelte';
  import { builtinProfiles } from '@/logstore/profile';
  import LogTable from './LogTable.svelte';
  import LogTimeline from './LogTimeline.svelte';
  import LogSequence from './LogSequence.svelte';
  import LogPivot from './LogPivot.svelte';
  import LogFilterBar from './LogFilterBar.svelte';
  import LogStatusLine from './LogStatusLine.svelte';
  import LogLevelsDrawer from './LogLevelsDrawer.svelte';
  import LogStorageDialog from './LogStorageDialog.svelte';
  import { closeStorage, logPanel, menuAt } from './logPanel.svelte';

  const VIEWS = [
    { value: 'table' as const, label: 'Table' },
    { value: 'timeline' as const, label: 'Timeline' },
    { value: 'sequence' as const, label: 'Sequence' },
    { value: 'pivot' as const, label: 'Pivot' },
  ];
  // Below this width (px) of the views' column, the switcher is a select
  // and the pickers go behind Filter ▾
  const COMPACT_BELOW = 560;
  // From this width (px) of the views' column, the top row and the filters
  // share one row
  const ONE_ROW_FROM = 960;
  // Below this width (px) of the body, the drawer covers the views
  const OVERLAY_BELOW = 700;
  // Below this width (px) of the body, the covering drawer takes it whole
  const FULL_BELOW = 520;

  let fileInput = $state<HTMLInputElement | null>(null);
  let levelsBtn = $state<HTMLElement | null>(null);
  let bodyEl = $state<HTMLElement | null>(null);
  let mainEl = $state<HTMLElement | null>(null);
  let bodyW = $state(Infinity);
  let mainW = $state(Infinity);
  const overlay = $derived(bodyW < OVERLAY_BELOW);
  const fullWidth = $derived(bodyW < FULL_BELOW);
  const compact = $derived(mainW < COMPACT_BELOW);
  const oneRow = $derived(mainW >= ONE_ROW_FROM);

  // The body's and the views' column's widths
  $effect(() => {
    if (!bodyEl || !mainEl || typeof ResizeObserver === 'undefined') return;
    const body = bodyEl;
    const main = mainEl;
    const ro = new ResizeObserver(() => {
      bodyW = body.getBoundingClientRect().width;
      mainW = main.getBoundingClientRect().width;
    });
    ro.observe(body);
    ro.observe(main);
    return () => ro.disconnect();
  });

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

  // Classes of the running machine raised by a setting, their own or their
  // part's (the logpoint class records by default, which is not a raise);
  // a gate several classes share counts each of them
  const raised = $derived(
    logSettings.gates
      .filter((g) => g.present && g.level > 0 && g.from !== 'default')
      .reduce((n, g) => n + Math.max(1, g.classes.length), 0),
  );
  const profileName = $derived(logViews.loaded?.profile.name ?? null);

  // Shows another view: what it holds is unknown until it says
  function setView(v: LogViewName): void {
    if (v === logViews.view) return;
    logViews.inView = null;
    logViews.view = v;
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

  // Closes the Levels drawer, the focus back on its button
  function closeLevels(): void {
    logViews.settingsOpen = false;
    levelsBtn?.querySelector('button')?.focus();
  }

  // Loads the profile file the user picked
  async function onFile(ev: Event): Promise<void> {
    const input = ev.currentTarget as HTMLInputElement;
    const f = input.files?.[0];
    input.value = '';
    if (f) await useProfileFile(f);
  }
</script>

<div class="logs-view" bind:this={bodyEl}>
  <div class="logs-main" bind:this={mainEl}>
    <div class="logs-head" class:one-row={oneRow}>
      <Toolbar label="Logs" variant="inline" class="logs-bar">
        {#if compact}
          <Select
            size="sm"
            value={logViews.view}
            onchange={(e) => setView((e.currentTarget as HTMLSelectElement).value as LogViewName)}
            aria-label="Logs view"
          >
            {#each VIEWS as o (o.value)}<option value={o.value}>{o.label}</option>{/each}
          </Select>
        {:else}
          <SegmentedControl
            options={VIEWS}
            value={logViews.view}
            onChange={setView}
            label="Logs view"
            size="sm"
            roving
          />
        {/if}
        <Button
          size="sm"
          onclick={profileMenu}
          aria-haspopup="menu"
          aria-label={`Profile: ${profileName ?? 'none'}`}
          title="Load a ready-made setup for one question: levels, logpoints and view rules"
        >
          {compact ? (profileName ?? 'Profile') : `Profile: ${profileName ?? 'none'}`}<Icon
            name="chevron"
            size="xs"
            class="caret"
          />
        </Button>
        <span class="anchor" class:on={logViews.settingsOpen} bind:this={levelsBtn}>
          <Button
            size="sm"
            onclick={() => (logViews.settingsOpen = !logViews.settingsOpen)}
            aria-expanded={logViews.settingsOpen}
            aria-controls="logs-levels"
            aria-label={raised ? `Levels, ${raised} raised` : 'Levels'}
            title="How much each part of the machine records"
          >
            Levels…{#if raised}<Badge variant="pill" intent="info" class="levels-count">
                {raised}
              </Badge>{/if}
          </Button>
        </span>
        <input
          type="file"
          accept=".json,application/json"
          hidden
          bind:this={fileInput}
          onchange={onFile}
        />
      </Toolbar>
      <LogFilterBar {compact} />
    </div>
    <div class="logs-body">
      {#if logViews.view === 'table'}<LogTable />
      {:else if logViews.view === 'timeline'}<LogTimeline />
      {:else if logViews.view === 'sequence'}<LogSequence />
      {:else}<LogPivot />
      {/if}
    </div>
    <LogStatusLine />
  </div>
  {#if logViews.settingsOpen}
    {#if overlay && !fullWidth}
      <!-- The scrim: a click beside the covering drawer closes it -->
      <div class="scrim" aria-hidden="true" onclick={closeLevels}></div>
    {/if}
    <div id="logs-levels" class="drawer-slot" class:overlay class:full={fullWidth}>
      <LogLevelsDrawer {overlay} onClose={closeLevels} />
    </div>
  {/if}
</div>

<LogStorageDialog open={logPanel.storageOpen} onClose={() => void closeStorage()} />

<style>
  .logs-view {
    width: 100%;
    height: 100%;
    display: flex;
    min-height: 0;
    position: relative;
  }
  .logs-main {
    flex: 1 1 auto;
    min-width: 0;
    display: flex;
    flex-direction: column;
    min-height: 0;
  }
  /* Exactly the drawer's width, so no strip of the slot shows beside it */
  .drawer-slot {
    flex: 0 0 auto;
    width: min(340px, 100%);
    display: flex;
    min-height: 0;
  }
  .drawer-slot.overlay {
    position: absolute;
    inset: 0 0 0 auto;
    max-width: 100%;
    z-index: 2;
  }
  .drawer-slot.overlay.full {
    width: 100%;
  }
  .scrim {
    position: absolute;
    inset: 0;
    z-index: 2;
    background: var(--gs-backdrop);
  }
  .logs-main :global(.logs-bar) {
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
  .anchor :global(.levels-count) {
    margin-left: var(--gs-space-1-5);
  }
  /* Wide: the top row and the filters side by side, one border under both */
  .logs-head.one-row {
    display: flex;
    align-items: stretch;
    border-bottom: var(--gs-border-width) solid var(--gs-border);
  }
  .logs-head.one-row :global(.logs-bar) {
    flex: none;
    flex-wrap: nowrap;
    border-bottom: none;
  }
  .logs-head.one-row :global(.log-filters) {
    flex: 1 1 auto;
    min-width: 0;
    border-bottom: none;
    border-left: var(--gs-border-width) solid var(--gs-border);
  }
  /* The drawer open: an accent bar under Levels… (its text keeps the
     text colour) */
  .anchor {
    position: relative;
  }
  .anchor.on::after {
    content: '';
    position: absolute;
    left: var(--gs-space-1);
    right: var(--gs-space-1);
    bottom: -3px;
    height: 2px;
    border-radius: var(--gs-radius-xs);
    background: var(--gs-link-fg);
    pointer-events: none;
  }
  .logs-main :global(.caret) {
    margin-left: var(--gs-space-1);
  }
  .logs-body {
    flex: 1 1 auto;
    min-height: 0;
    position: relative;
  }
</style>
