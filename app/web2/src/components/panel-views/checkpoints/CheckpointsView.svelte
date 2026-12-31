<script lang="ts">
  import { askText, askConfirm } from '@/state/dialogs.svelte';
  import { onMount } from 'svelte';
  import Table, { type TableColumn } from '@/components/common/Table.svelte';
  import { openContextMenu, type ContextMenuItem } from '@/components/common/ContextMenu.svelte';
  import { opfs } from '@/bus/opfs';
  import { reconcileUiWithMachine } from '@/bus/boot';
  import { showNotification } from '@/state/toasts.svelte';
  import {
    checkpoints,
    setCheckpointSort,
    selectCheckpoint,
    type CheckpointSortColumn,
  } from '@/state/checkpoints.svelte';
  import { checkpointsView } from './checkpointsViewState.svelte';
  import {
    checkpointCreatedToDate,
    describeMachine,
    droppedPointsText,
    formatCheckpointLabel,
    formatLocalStamp,
  } from '@/lib/checkpointMeta';
  import { formatSize } from '@/lib/format';
  import { getProfile } from '@/bus/profile';
  import { checkpointFile, type CheckpointEntry } from '@/bus/types';
  import { saveBlob } from '@/bus/download';
  import { confirmLoadCheckpoint } from '@/state/powerConfirm';
  import { saveCheckpoint, loadCheckpointFile, debugPointCounts } from '@/bus/checkpoint';
  import { storeCarriedRom, carriedRomText } from '@/bus/upload';
  import { getOrCreateMachine, heldByAnotherTab } from '@/lib/machineId';
  import { sanitizeName } from '@/lib/fileName';
  import { machine } from '@/state/machine.svelte';

  let rows = $state<CheckpointEntry[]>([]);

  // Model id -> its name, looked up once the rows name a model.
  let modelNames = $state<Record<string, string>>({});

  async function refresh() {
    rows = await opfs.scanCheckpoints();
    for (const m of new Set(rows.map((r) => r.model))) {
      if (!m || modelNames[m]) continue;
      const p = await getProfile(m).catch(() => null);
      if (p?.name) modelNames[m] = p.name;
    }
  }

  // "Macintosh Plus · 4 MB", or "unknown" when the manifest names no model.
  function machineOf(row: CheckpointEntry): string {
    return row.model
      ? describeMachine(modelNames[row.model] ?? row.model, row.ramBytes)
      : 'unknown';
  }

  onMount(() => {
    void refresh();
    // Expose refresh to the panel-header button.
    checkpointsView.refresh = refresh;
    return () => {
      if (checkpointsView.refresh === refresh) checkpointsView.refresh = null;
    };
  });

  // Each background checkpoint the core reports (machine.checkpoint) can be
  // a new autosave row, or a new size for one: re-scan, as Create
  // Checkpoint does, without waiting for the tab to reopen.
  $effect(() => {
    if (machine.checkpoint) void refresh();
  });

  // A machine that goes away (Shut down deletes its autosave) changes the
  // list too.
  let wasLive = false;
  $effect(() => {
    const live = machine.status === 'running' || machine.status === 'paused';
    if (wasLive && !live) void refresh();
    wasLive = live;
  });

  // Local time, like the names.
  function formatDate(created: string): string {
    const d = checkpointCreatedToDate(created);
    return d ? formatLocalStamp(d) : created;
  }

  const columns: TableColumn<CheckpointEntry>[] = [
    {
      key: 'name',
      label: 'Name',
      width: '1fr',
      cmp: (a, b) => a.label.localeCompare(b.label),
      text: (row) => row.label || formatCheckpointLabel(row.created),
    },
    {
      key: 'machine',
      label: 'Machine',
      width: 'var(--gs-checkpoints-col-machine)',
      cmp: (a, b) => machineOf(a).localeCompare(machineOf(b)),
      text: (row) => machineOf(row),
    },
    {
      key: 'date',
      label: 'Date',
      width: 'var(--gs-checkpoints-col-date)',
      cmp: (a, b) => (a.savedAt ?? a.created).localeCompare(b.savedAt ?? b.created),
      text: (row) => formatDate(row.savedAt ?? row.created),
    },
    {
      key: 'size',
      label: 'Size',
      width: 'var(--gs-checkpoints-col-size)',
      cmp: (a, b) => a.sizeBytes - b.sizeBytes,
      text: (row) => formatSize(row.sizeBytes),
    },
  ];

  // An autosave another tab is writing is that tab's running machine
  async function inUseElsewhere(row: CheckpointEntry, what: string): Promise<boolean> {
    if (row.saved || !(await heldByAnotherTab(row.dirName))) return false;
    showNotification(
      `'${row.label}' is the machine running in another tab of this browser: ${what} there, or close that tab first`,
      'warning',
    );
    return true;
  }

  async function loadCheckpoint(row: CheckpointEntry) {
    if (await inUseElsewhere(row, 'use it')) return;
    if (!(await confirmLoadCheckpoint(row.label))) return;
    // The debug points belong to the machine a load replaces, so they go
    // with it: count them first, to say so afterwards.
    const dropped = await debugPointCounts();
    const ok = await loadCheckpointFile(checkpointFile(row));
    if (ok !== true) {
      showNotification(`Could not load the checkpoint '${row.label}': ${ok}`, 'error');
      return;
    }
    await reconcileUiWithMachine('restore');
    // A checkpoint file copied in from elsewhere may carry a ROM this
    // browser does not hold
    const rom = await storeCarriedRom();
    const gone = droppedPointsText(dropped);
    showNotification(
      `Loaded checkpoint '${row.label}'${carriedRomText(rom)}${gone ? `. Removed with the machine it replaced: ${gone}` : ''}`,
      'info',
    );
  }

  function onContext(key: string, ev: MouseEvent) {
    ev.preventDefault();
    const row = rows.find((r) => r.path === key);
    if (!row) return;
    selectCheckpoint(key);
    const items: ContextMenuItem[] = [
      { label: 'Load', action: () => loadCheckpoint(row) },
      { sep: true },
      { label: 'Rename', action: () => doRename(row) },
      { label: 'Save to computer…', action: () => doDownload(row) },
      { label: 'Delete', action: () => doDelete(row), danger: true },
    ];
    openContextMenu(items, ev.clientX, ev.clientY);
  }

  async function doRename(row: CheckpointEntry) {
    const next = await askText({
      title: 'Rename checkpoint',
      label: 'Checkpoint label',
      initial: row.label,
      submitText: 'Rename',
    });
    if (!next || next === row.label) return;
    try {
      if (row.file) {
        // A file saved loose in the folder has no manifest: its name is its label
        const name = sanitizeName(next);
        if (!name) throw new Error('empty name');
        await opfs.rename(row.path, name);
        await refresh();
        showNotification(`Renamed checkpoint to '${name}'`, 'info');
        return;
      }
      // Only the label changes: the rest of the manifest is the core's.
      const path = `${row.path}/manifest.json`;
      const manifest = (await opfs.readJson<Record<string, unknown>>(path)) ?? {};
      await opfs.writeJson(path, { ...manifest, label: next });
      await refresh();
      showNotification(`Renamed checkpoint to '${next}'`, 'info');
    } catch {
      showNotification('Rename failed', 'error');
    }
  }

  // A checkpoint the user created is self-contained: its file is the
  // download.  A machine's background checkpoint refers to disk deltas that
  // only make sense in this browser, so for the running machine the
  // download is a Save State (a self-contained copy made now); any other
  // machine has to be resumed first.
  async function doDownload(row: CheckpointEntry) {
    if (row.saved) {
      try {
        const blob = await opfs.readFile(checkpointFile(row));
        saveBlob(blob, `${sanitizeName(row.label) || 'checkpoint'}.bin`);
      } catch {
        showNotification(`Could not read '${row.label}'`, 'error');
      }
      return;
    }
    const me = getOrCreateMachine();
    const running = machine.status === 'running' || machine.status === 'paused';
    if (!running || row.dirName !== `${me.id}-${me.created}`) {
      showNotification(
        `Load '${row.label}' first, then use Save State to save it to your computer`,
        'warning',
      );
      return;
    }
    const res = await saveCheckpoint();
    if (res.ok) showNotification(`State saved (${res.name})`, 'info');
    else showNotification(`Save State failed (${res.step}): ${res.message}`, 'error');
  }

  async function doDelete(row: CheckpointEntry) {
    if (await inUseElsewhere(row, 'shut it down')) return;
    const ok = await askConfirm({
      title: 'Delete',
      message: `Delete checkpoint '${row.label}'?`,
      confirmText: 'Delete',
      danger: true,
    });
    if (!ok) return;
    try {
      await opfs.delete(row.path);
      await refresh();
      showNotification(`Deleted checkpoint '${row.label}'`, 'info');
    } catch {
      showNotification('Delete failed', 'error');
    }
  }
</script>

<div class="checkpoints-view">
  <Table
    {columns}
    {rows}
    rowKey={(r) => r.path}
    sortColumn={checkpoints.sortColumn}
    sortDir={checkpoints.sortDir}
    onSort={(c) => setCheckpointSort(c as CheckpointSortColumn)}
    selectedKey={checkpoints.selectedDir}
    onSelect={(k) => selectCheckpoint(k)}
    onActivate={(k) => {
      const row = rows.find((r) => r.path === k);
      if (row) void loadCheckpoint(row);
    }}
    onContextMenu={onContext}
  >
    {#snippet empty()}
      No checkpoints yet. Use the <strong>Save State</strong> button or the panel-header
      <strong>Create Checkpoint</strong> action to capture one.
    {/snippet}
  </Table>
</div>

<style>
  .checkpoints-view {
    width: 100%;
    height: 100%;
    min-height: 0;
    display: flex;
    flex-direction: column;
  }
</style>
