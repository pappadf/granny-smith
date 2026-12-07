<script lang="ts">
  // The Logs panel's settings: levels by class, by role and by path (the
  // core's `log.set`), and the store's budgets and streams (emitted,
  // stored, dropped; count-only).
  import Modal from '@/components/common/Modal.svelte';
  import Hint from '@/components/ui/Hint.svelte';
  import Checkbox from '@/components/ui/Checkbox.svelte';
  import NumberInput from '@/components/ui/NumberInput.svelte';
  import Button from '@/components/ui/Button.svelte';
  import Select from '@/components/ui/Select.svelte';
  import TextInput from '@/components/ui/TextInput.svelte';
  import SegmentedControl from '@/components/ui/SegmentedControl.svelte';
  import {
    logSettings,
    refreshLogSettings,
    roleLevels,
    setLogLevel,
    setLogStdout,
    type LogTarget,
  } from '@/state/logSettings.svelte';
  import { logStore, setLogCountOnly, setLogStoreSettings } from '@/state/logStore.svelte';
  import { LogStore } from '@/logstore/store';

  interface Props {
    open: boolean;
    onClose: () => void;
  }
  let { open, onClose }: Props = $props();

  type Tab = 'class' | 'role' | 'path' | 'store';
  let tab = $state<Tab>('class');
  const TABS = [
    { value: 'class' as const, label: 'Classes' },
    { value: 'role' as const, label: 'Roles' },
    { value: 'path' as const, label: 'Path' },
    { value: 'store' as const, label: 'Store' },
  ];

  $effect(() => {
    if (open) void refreshLogSettings();
  });

  let classFilter = $state('');
  const gates = $derived(
    logSettings.gates.filter(
      (g) =>
        !classFilter ||
        g.gate.includes(classFilter) ||
        g.classes.some((c) => c.includes(classFilter)) ||
        (g.role ?? '').includes(classFilter),
    ),
  );
  const roles = $derived(roleLevels(logSettings.gates));

  // A typed level: a whole number from 0 up; anything else is refused
  async function onLevel(target: LogTarget, ev: Event, current: number): Promise<void> {
    const t = ev.target as HTMLInputElement;
    const v = Number(t.value);
    if (t.value.trim() === '' || !Number.isInteger(v) || v < 0) {
      t.value = String(current);
      return;
    }
    if (!(await setLogLevel(target, v))) t.value = String(current);
  }

  let pathText = $state('');
  let pathLevel = $state(3);
  let pathError = $state('');
  async function applyPath(): Promise<void> {
    pathError = '';
    if (!pathText.trim()) return;
    if (!(await setLogLevel({ path: pathText.trim() }, pathLevel)))
      pathError = `log.set refused the path ${pathText.trim()}`;
  }

  // --- Store ------------------------------------------------------------
  const meta = $derived(logStore.meta);
  const MB = 1048576;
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
          name: `${src?.path || src?.cls || site?.cls || '?'} ${site?.event || '(text)'}`,
          key: site ? LogStore.siteKey(site) : '',
        };
      })
      .sort((a, b) => b.st.emitted - a.st.emitted);
  });
</script>

<Modal {open} variant="popover" title="Log Settings" label="Log settings" closeButton {onClose}>
  <SegmentedControl
    options={TABS}
    value={tab}
    onChange={(v) => (tab = v)}
    label="Settings"
    size="sm"
  />

  {#if tab === 'class'}
    <Hint as="p" class="ls-hint">
      Level 0 is off; higher records more. A class's own level overrides its role's. Tick
      <strong>Terminal</strong> to print its records there too.
    </Hint>
    <TextInput
      size="sm"
      placeholder="Find a class or role"
      bind:value={classFilter}
      aria-label="Find a class"
    />
    {#if !logSettings.loaded}
      <Hint as="p" class="ls-hint">The emulator has not started yet.</Hint>
    {/if}
    <ul class="ls-list">
      {#each gates as g (g.gate)}
        <li class="ls-row">
          <span class="ls-name" title={g.classes.join(', ')}>
            {g.classes.join(', ') || g.gate}
            {#if g.role}<span class="ls-role">{g.role}</span>{/if}
          </span>
          <span class="ls-from" title="Where the level comes from">{g.from}</span>
          <Checkbox
            size="sm"
            checked={g.stdout}
            onchange={(v: boolean) => void setLogStdout({ class: g.classes[0] ?? g.gate }, v)}
            label="Terminal"
          />
          <NumberInput
            min="0"
            step="1"
            style="width: 56px"
            value={g.level}
            onchange={(e) => onLevel({ class: g.classes[0] ?? g.gate }, e, g.level)}
            aria-label={`Level for ${g.gate}`}
          />
          {#if g.from === 'class'}
            <Button
              size="sm"
              title="Clear this class's own level; it follows its role again"
              onclick={() => void setLogLevel({ class: g.classes[0] ?? g.gate }, 'inherit')}
            >
              ×
            </Button>
          {/if}
        </li>
      {/each}
    </ul>
  {:else if tab === 'role'}
    <Hint as="p" class="ls-hint">
      A role names the same part on every model (the SCSI controller, whichever chip it is). Its
      level holds for every class with that role that has no level of its own.
    </Hint>
    <ul class="ls-list">
      {#each roles as r (r.role)}
        <li class="ls-row">
          <span class="ls-name">{r.role} <span class="ls-role">{r.gates} classes</span></span>
          <NumberInput
            min="0"
            step="1"
            style="width: 56px"
            value={r.level}
            onchange={(e) => onLevel({ role: r.role }, e, r.level)}
            aria-label={`Level for role ${r.role}`}
          />
        </li>
      {/each}
    </ul>
  {:else if tab === 'path'}
    <Hint as="p" class="ls-hint">
      Every class with an object under this path of the running machine, e.g.
      <code>machine.scsi</code>. Use <code>log.filter</code> in the terminal to keep only that subtree's
      records.
    </Hint>
    <div class="ls-path">
      <TextInput size="sm" placeholder="machine.…" bind:value={pathText} aria-label="Object path" />
      <NumberInput min="0" step="1" style="width: 56px" bind:value={pathLevel} aria-label="Level" />
      <Button size="sm" onclick={() => void applyPath()}>Set</Button>
    </div>
    {#if pathError}<Hint as="p" class="ls-hint">{pathError}</Hint>{/if}
    {#if logSettings.filters.length}
      <Hint as="p" class="ls-hint">Filters: {logSettings.filters.join(', ')}</Hint>
    {/if}
  {:else}
    {#if meta}
      <div class="ls-store">
        <label>
          Raw records
          <Select
            size="inline"
            value={String(meta.settings.rawBudget / MB)}
            onchange={(e) =>
              setLogStoreSettings({
                rawBudget: Number((e.currentTarget as HTMLSelectElement).value) * MB,
              })}
            aria-label="Raw budget"
          >
            {#each [32, 64, 128, 256, 512, 1024] as n (n)}<option value={String(n)}>
                {n} MB
              </option>{/each}
          </Select>
        </label>
        <label>
          Rollups
          <Select
            size="inline"
            value={String(meta.settings.rollupBudget / MB)}
            onchange={(e) =>
              setLogStoreSettings({
                rollupBudget: Number((e.currentTarget as HTMLSelectElement).value) * MB,
              })}
            aria-label="Rollup budget"
          >
            {#each [8, 16, 32, 64, 128] as n (n)}<option value={String(n)}>{n} MB</option>{/each}
          </Select>
        </label>
        <label>
          When full keep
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
      <Hint as="p" class="ls-hint">
        {(meta.rawBytes / MB).toFixed(1)} MB raw, {(meta.rollupBytes / MB).toFixed(1)} MB rollups ·
        {meta.records} records this run{meta.lost ? ` · ${meta.lost} unreadable` : ''}. A count-only
        stream keeps its counts in the rollups and no records.
      </Hint>
      <table class="ls-streams">
        <thead>
          <tr><th>stream</th><th>emitted</th><th>stored</th><th>dropped</th><th>count only</th></tr>
        </thead>
        <tbody>
          {#each streamRows as s (s.st.id)}
            <tr>
              <td class="ls-name">{s.name}</td>
              <td>{s.st.emitted}</td>
              <td>{s.st.stored}</td>
              <td>{s.st.dropped}</td>
              <td>
                <Checkbox
                  size="sm"
                  checked={s.st.countOnly}
                  onchange={(v: boolean) => setLogCountOnly([s.key], v)}
                  title="Count only: keep this stream's counts, not its records"
                />
              </td>
            </tr>
          {/each}
        </tbody>
      </table>
    {:else}
      <Hint as="p" class="ls-hint">No records yet.</Hint>
    {/if}
  {/if}
</Modal>

<style>
  .ls-list {
    list-style: none;
    margin: var(--gs-space-1) 0 0;
    padding: 0;
    max-height: 50vh;
    overflow-y: auto;
  }
  .ls-row {
    display: flex;
    align-items: center;
    gap: var(--gs-space-2);
    padding: var(--gs-space-0-5) 0;
    font-size: var(--gs-font-size-sm);
  }
  .ls-name {
    flex: 1 1 auto;
    min-width: 0;
    font-family: var(--gs-font-mono);
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
  }
  .ls-role,
  .ls-from {
    color: var(--gs-text-muted);
    font-size: var(--gs-font-size-xs);
    margin-left: var(--gs-space-1);
  }
  .ls-path,
  .ls-store {
    display: flex;
    flex-wrap: wrap;
    gap: var(--gs-space-2);
    align-items: center;
    font-size: var(--gs-font-size-sm);
  }
  .ls-streams {
    width: 100%;
    font-size: var(--gs-font-size-xs);
    border-collapse: collapse;
    display: block;
    max-height: 40vh;
    overflow-y: auto;
  }
  .ls-streams td,
  .ls-streams th {
    text-align: right;
    padding: 0 var(--gs-space-1);
  }
  .ls-streams td:first-child,
  .ls-streams th:first-child {
    text-align: left;
  }
  :global(.ls-hint) {
    font-size: var(--gs-font-size-sm);
    margin: var(--gs-space-1) 0;
    line-height: var(--gs-line-height-relaxed);
  }
</style>
