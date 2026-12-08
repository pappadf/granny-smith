<script lang="ts">
  // How much of the run the Logs panel keeps: the store's budgets for raw
  // records and for rollups, which records go when it is full, and each
  // stream's counts (emitted, stored, dropped under the budget, counted
  // only) with its count-only switch.
  import Modal from '@/components/common/Modal.svelte';
  import Hint from '@/components/ui/Hint.svelte';
  import Checkbox from '@/components/ui/Checkbox.svelte';
  import Button from '@/components/ui/Button.svelte';
  import Select from '@/components/ui/Select.svelte';
  import { logStore, setLogCountOnly, setLogStoreSettings } from '@/state/logStore.svelte';
  import { LogStore } from '@/logstore/store';
  import { KIND_END } from '@/logstore/types';
  import { formatCount } from './logFilter.svelte';

  interface Props {
    open: boolean;
    onClose: () => void;
  }
  let { open, onClose }: Props = $props();

  const meta = $derived(logStore.meta);
  const MB = 1048576;
  // The most characters of a free-text stream's place shown; past it the
  // middle is cut, keeping the file's name and line
  const PLACE_MAX = 26;

  // A long text cut in its middle: "src/core/…/scsi_bus.c:123"
  function cutMiddle(text: string, max: number): string {
    if (text.length <= max) return text;
    const head = Math.ceil((max - 1) / 3);
    return `${text.slice(0, head)}…${text.slice(text.length - (max - 1 - head))}`;
  }
  const streamRows = $derived.by(() => {
    if (!meta) return [];
    const sites = new Map(meta.sites.map((s) => [s.id, s]));
    const sources = new Map(meta.sources.map((s) => [s.id, s]));
    return meta.streams
      .map((st) => {
        const site = sites.get(st.site);
        const src = sources.get(st.source);
        return {
          st,
          source: src?.path || site?.cls || '?',
          // A free-text stream is named by its LOG call's place in the
          // source, marked as text; a span's end has its begin's name: mark
          // it apart
          event: site?.event
            ? `${site.event}${site.kind === KIND_END ? ' (end)' : ''}`
            : site
              ? `(text) ${cutMiddle(`${site.file}:${site.line}`, PLACE_MAX)}`
              : '?',
          eventTitle: site?.event
            ? site.event
            : site
              ? `Free text, logged at ${site.file}:${site.line}`
              : '',
          key: site ? LogStore.streamKey(site, src?.path ?? '') : '',
        };
      })
      .sort((a, b) => b.st.emitted - a.st.emitted);
  });

  // A budget chosen in megabytes
  function budget(ev: Event): number {
    return Number((ev.currentTarget as HTMLSelectElement).value) * MB;
  }
</script>

<Modal {open} title="Storage" label="Log storage" closeButton {onClose}>
  <div class="st-body">
    {#if meta}
      <div class="st-settings">
        <label>
          Records
          <Select
            size="inline"
            value={String(meta.settings.rawBudget / MB)}
            onchange={(e) => setLogStoreSettings({ rawBudget: budget(e) })}
            aria-label="Budget for records"
          >
            {#each [32, 64, 128, 256, 512, 1024] as n (n)}<option value={String(n)}>
                {n} MB
              </option>{/each}
          </Select>
        </label>
        <label>
          Counts
          <Select
            size="inline"
            value={String(meta.settings.rollupBudget / MB)}
            onchange={(e) => setLogStoreSettings({ rollupBudget: budget(e) })}
            aria-label="Budget for counts"
          >
            {#each [8, 16, 32, 64, 128] as n (n)}<option value={String(n)}>{n} MB</option>{/each}
          </Select>
        </label>
        <label>
          When full, keep
          <Select
            size="inline"
            value={meta.settings.keep}
            onchange={(e) =>
              setLogStoreSettings({
                keep: (e.currentTarget as HTMLSelectElement).value as 'newest' | 'oldest',
              })}
            aria-label="Which records to keep when full"
          >
            <option value="newest">the newest</option>
            <option value="oldest">the oldest</option>
          </Select>
        </label>
      </div>
      <Hint as="p" class="st-hint">
        Holding {(meta.rawBytes / MB).toFixed(1)} MB of records and {(
          meta.rollupBytes / MB
        ).toFixed(1)} MB of counts; {formatCount(meta.records)} records this run{meta.lost
          ? `, ${formatCount(meta.lost)} unreadable`
          : ''}. The counts behind the Timeline's density and the Pivot's time bins cover the whole
        run after records are dropped. A count-only stream keeps its counts and no records.
      </Hint>
      {#if streamRows.length}
        <div class="st-scroll">
          <table class="st-streams">
            <thead>
              <tr>
                <th>Source</th>
                <th>Event</th>
                <th>Sent</th>
                <th>Held</th>
                <th title="Dropped when the store was full">Dropped</th>
                <th
                  class="st-only"
                  title="Keep only the stream's counts, not its records; the number is how many were counted and not kept"
                >
                  Keep counts only
                </th>
              </tr>
            </thead>
            <tbody>
              {#each streamRows as s (s.st.id)}
                <tr>
                  <td class="st-name st-src" title={s.source}><bdi>{s.source}</bdi></td>
                  <td class="st-name" title={s.eventTitle}>{s.event}</td>
                  <td>{formatCount(s.st.emitted)}</td>
                  <td>{formatCount(s.st.stored)}</td>
                  <td>{formatCount(s.st.dropped)}</td>
                  <td class="st-only">
                    <span class="st-only-cell">
                      <Checkbox
                        size="sm"
                        checked={s.st.countOnly}
                        onchange={(v: boolean) => setLogCountOnly([s.key], v)}
                        title={`Keep counts only: ${s.source} ${s.event}`}
                      />
                      {#if s.st.counted}<span
                          class="st-counted"
                          title={`${formatCount(s.st.counted)} counted, not kept`}
                        >
                          {formatCount(s.st.counted)}
                        </span>{/if}
                    </span>
                  </td>
                </tr>
              {/each}
            </tbody>
          </table>
        </div>
      {/if}
    {:else}
      <Hint as="p" class="st-hint">No records yet.</Hint>
    {/if}
  </div>
  {#snippet actions()}
    <Button onclick={onClose}>Done</Button>
  {/snippet}
</Modal>

<style>
  /* The dialog widens to fit the streams table (within the window) */
  :global(.gs-modal:has(> .gs-modal__body > .st-body)) {
    max-width: min(92vw, 720px);
  }
  .st-body {
    display: flex;
    flex-direction: column;
    min-width: 0;
  }
  .st-settings {
    display: flex;
    flex-wrap: wrap;
    gap: var(--gs-space-3);
    align-items: center;
    font-size: var(--gs-font-size-sm);
  }
  .st-settings label {
    display: inline-flex;
    align-items: center;
    gap: var(--gs-space-1);
  }
  .st-scroll {
    max-height: 40vh;
    overflow: auto;
  }
  .st-streams {
    width: 100%;
    font-size: var(--gs-font-size-xs);
    border-collapse: collapse;
    font-variant-numeric: tabular-nums;
  }
  .st-streams th {
    position: sticky;
    top: 0;
    background: var(--gs-modal-bg);
    color: var(--gs-text-muted);
    font-weight: normal;
  }
  .st-streams td,
  .st-streams th {
    text-align: right;
    padding: var(--gs-space-0-5) var(--gs-space-1);
    white-space: nowrap;
  }
  .st-streams td:nth-child(-n + 2),
  .st-streams th:nth-child(-n + 2) {
    text-align: left;
  }
  .st-streams th.st-only,
  .st-streams td.st-only {
    text-align: left;
  }
  .st-only-cell {
    display: inline-flex;
    align-items: center;
    gap: var(--gs-space-1);
  }
  .st-counted {
    color: var(--gs-text-muted);
  }
  .st-name {
    font-family: var(--gs-font-mono);
    max-width: 20em;
    overflow: hidden;
    text-overflow: ellipsis;
  }
  /* A source is cut at its start, so its distinguishing end shows */
  .st-src {
    direction: rtl;
    text-align: left;
  }
  :global(.st-hint) {
    font-size: var(--gs-font-size-sm);
    margin: var(--gs-space-1) 0;
    line-height: var(--gs-line-height-relaxed);
  }
</style>
