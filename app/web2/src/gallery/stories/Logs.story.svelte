<script lang="ts">
  import LogsView from '@/components/panel-views/logs/LogsView.svelte';
  import { pushLogRecord, flushLogRecords } from '@/state/logStore.svelte';
  import { logViews, type LogViewName } from '@/state/logViews.svelte';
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
</script>

<LogsView />
