<script lang="ts">
  import LogsView from '@/components/panel-views/logs/LogsView.svelte';
  import { pushLogRecord, flushLogRecords } from '@/state/logStore.svelte';
  import { logViews, type LogViewName } from '@/state/logViews.svelte';
  import { logSettings, type GateRow } from '@/state/logSettings.svelte';
  import { demoMessages } from '@/logstore/demo';
  import type { StoryProps } from '../registry';

  let { variant }: StoryProps = $props();

  // svelte-ignore state_referenced_locally
  const v = variant;
  if (v !== 'empty') {
    for (const m of demoMessages(2)) pushLogRecord(m);
    flushLogRecords();
  }
  if (v === 'timeline' || v === 'sequence' || v === 'pivot') logViews.view = v as LogViewName;
  else logViews.view = 'table';
  logViews.settingsOpen = v === 'levels';
  // The core's settings as log.levels would give them on a Plus
  const gate = (
    cls: string,
    role: string | null,
    level: number,
    from: GateRow['from'],
  ): GateRow => ({
    gate: cls,
    classes: [cls],
    role,
    level,
    from,
    stdout: true,
    file: 'off',
    filtered: false,
    present: true,
  });
  logSettings.gates = [
    gate('scsi_bus', 'scsi_bus', 3, 'class'),
    gate('scsi', 'scsi_controller', 3, 'role'),
    gate('via6522', 'via', 0, 'default'),
    gate('iwm', 'floppy_controller', 0, 'default'),
    gate('z8530', 'serial', 0, 'default'),
    gate('m68000', null, 0, 'default'),
  ];
  logSettings.roles = [{ role: 'scsi_controller', level: 3, stdout: null }];
  logSettings.loaded = true;
</script>

<LogsView />
