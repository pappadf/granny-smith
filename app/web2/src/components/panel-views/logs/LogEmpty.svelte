<script lang="ts">
  // What every Logs view shows when it has nothing to show, in the UI font
  // with the same words and actions in each: with an empty store, how to
  // get records (or that raised classes wait for their first ones) and a
  // Levels… button; otherwise why nothing shows in the scope ("No records
  // match the filters in the last 10 s", "Nothing was recorded in this
  // window (21.5–23.4 s)", the store dropped records there) with Clear
  // filters, Back to live and Fit as they apply.  `noun` names what the
  // view draws ("messages"), `storeHint` adds a sentence for the empty
  // store, `note` a line of the view's own (the Pivot's profile), `scope`
  // replaces the scope's words ("in the last 10 s"), and `boxed` draws it as a card over a
  // canvas.
  import Button from '@/components/ui/Button.svelte';
  import { logSettings } from '@/state/logSettings.svelte';
  import { logStore } from '@/state/logStore.svelte';
  import { machine } from '@/state/machine.svelte';
  import { droppedIn } from '@/logstore/store';
  import { logViews, setLiveScope, shownWindow } from '@/state/logViews.svelte';
  import { filteredStreams, filterParts } from './logFilter.svelte';
  import { backToLive, clearFilters, formatWindowShort, liveScopeText } from './logPanel.svelte';

  interface Props {
    noun?: string;
    storeHint?: string;
    note?: string;
    scope?: string;
    boxed?: boolean;
  }
  let { noun = 'records', storeHint = '', note = '', scope, boxed = false }: Props = $props();

  const meta = $derived(logStore.meta);
  const empty = $derived(!meta || meta.records === 0);
  // The classes of the running machine set above 0, for the waiting hint
  const raisedGates = $derived(
    logSettings.gates.filter((g) => g.present && g.level > 0 && g.from !== 'default'),
  );
  const filtered = $derived(filterParts().length > 0);
  // The time shown, in words with their preposition
  const where = $derived.by(() => {
    if (scope) return scope;
    const w = logViews.window;
    if (w) return `in this window (${formatWindowShort(w.t0, w.t1)})`;
    if (logViews.liveFit) return 'among the records held';
    return `in the ${liveScopeText()}`;
  });
  // Whether the store dropped records of the streams shown in the time
  // shown: the store's own rule (droppedIn); keeping the oldest, a stream
  // drops its newest, so any window after its first record may lack some
  const dropped = $derived.by(() => {
    if (!meta) return false;
    const w = shownWindow(meta);
    return filteredStreams(meta).some((id) => {
      const st = meta.streams[id];
      if (!st || st.dropped <= 0) return false;
      if (!w) return true;
      if (meta.settings.keep === 'oldest') return w.t1 >= st.tmin;
      return droppedIn(st, w.t0, w.t1);
    });
  });
</script>

<div class="logs-empty" class:boxed>
  {#if empty}
    {#if raisedGates.length}
      <p>
        {raisedGates
          .slice(0, 3)
          .map((g) => `${g.classes[0] ?? g.gate} at level ${g.level}`)
          .join(', ')}{raisedGates.length > 3 ? ', …' : ''}: waiting for {raisedGates.length === 1
          ? 'its'
          : 'their'} first records.
      </p>
    {:else}
      <p>
        No records yet. {machine.status === 'no-machine' ? 'Boot a machine, then raise' : 'Raise'}
        a part's level in <strong>Levels…</strong> or load a profile, or type
        <code>log.set class=scsi_bus level=3</code> in the Terminal.{storeHint
          ? ` ${storeHint}`
          : ''}
      </p>
      {#if !logViews.settingsOpen}
        <div class="actions">
          <Button size="sm" onclick={() => (logViews.settingsOpen = true)}>Levels…</Button>
        </div>
      {/if}
    {/if}
  {:else}
    <p>
      {#if dropped}
        No {noun} are held {where}: the store dropped records here to stay within its budget.
      {:else if filtered}
        No {noun} match the filters {where}.
      {:else if noun === 'records'}
        Nothing was recorded {where}.
      {:else}
        No {noun} {where}.{storeHint ? ` ${storeHint}` : ''}
      {/if}
    </p>
    {#if note}<p class="note">{note}</p>{/if}
    <div class="actions">
      {#if filtered}
        <Button size="sm" onclick={clearFilters} title="Clear every filter">Clear filters</Button>
      {/if}
      {#if logViews.window}
        <Button size="sm" onclick={backToLive} title="Follow the newest records again">
          Back to live
        </Button>
      {/if}
      {#if !logViews.liveFit}
        <Button
          size="sm"
          onclick={() => setLiveScope(null)}
          title="Show every record held, following new ones"
        >
          Fit
        </Button>
      {/if}
    </div>
  {/if}
</div>

<style>
  .logs-empty {
    padding: var(--gs-hint-padding-view);
    color: var(--gs-hint-fg);
    font-family: var(--gs-font-ui);
    font-size: var(--gs-hint-font-size-view);
    line-height: var(--gs-line-height-relaxed);
    max-width: 60em;
  }
  .logs-empty p {
    margin: 0;
  }
  .logs-empty strong {
    color: var(--gs-text);
  }
  .logs-empty .note {
    margin-top: var(--gs-space-1);
  }
  .actions {
    display: flex;
    flex-wrap: wrap;
    gap: var(--gs-space-1-5);
    margin-top: var(--gs-space-2);
  }
  .actions:empty {
    display: none;
  }
  /* Over a canvas: a card in the middle of it */
  .boxed {
    position: absolute;
    left: 50%;
    top: 50%;
    transform: translate(-50%, -50%);
    max-width: calc(100% - 2 * var(--gs-space-4));
    padding: var(--gs-space-2) var(--gs-space-3);
    background: var(--gs-surface-app);
    border: var(--gs-border-width) solid var(--gs-border-subtle);
    border-radius: var(--gs-radius-sm);
    box-shadow: var(--gs-shadow-popup);
  }
</style>
