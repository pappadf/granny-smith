<script lang="ts">
  // The Logs panel's levels: a popover under the Levels button that leaves
  // the records in view while it is open.  Parts (roles: the same job on
  // every model), Classes (each kind of chip or device) and Path (every
  // class under a place in the machine), each through the core's `log.set`.
  // Parts and Classes list what the running machine has unless "All
  // models" is ticked; raised levels come first.
  import Modal from '@/components/common/Modal.svelte';
  import { openContextMenu } from '@/components/common/ContextMenu.svelte';
  import Hint from '@/components/ui/Hint.svelte';
  import Checkbox from '@/components/ui/Checkbox.svelte';
  import Button from '@/components/ui/Button.svelte';
  import IconButton from '@/components/ui/IconButton.svelte';
  import Select from '@/components/ui/Select.svelte';
  import TextInput from '@/components/ui/TextInput.svelte';
  import SegmentedControl from '@/components/ui/SegmentedControl.svelte';
  import {
    logSettings,
    levelLabel,
    refreshLogSettings,
    roleLevels,
    setLogLevel,
    setLogStdout,
    type GateRow,
    type LogTarget,
  } from '@/state/logSettings.svelte';
  import { logStore } from '@/state/logStore.svelte';
  import { machine } from '@/state/machine.svelte';

  interface Props {
    open: boolean;
    anchor: HTMLElement | null;
    onClose: () => void;
  }
  let { open, anchor, onClose }: Props = $props();

  type Tab = 'role' | 'class' | 'path';
  let tab = $state<Tab>('role');
  const TABS = [
    { value: 'role' as const, label: 'Parts' },
    { value: 'class' as const, label: 'Classes' },
    { value: 'path' as const, label: 'Path' },
  ];
  // Levels offered: the named ones and a few past them
  const LEVELS = Array.from({ length: 10 }, (_, i) => i);

  $effect(() => {
    if (open) void refreshLogSettings();
  });

  let find = $state('');
  // The tab's search (or path) field: it takes the focus when it appears
  // while the popover itself has it (the rows arrive after it opens)
  let field = $state<HTMLInputElement | null>(null);
  $effect(() => {
    const el = field;
    if (!open || !el) return;
    const at = document.activeElement;
    if (at instanceof HTMLElement && at.classList.contains('gs-modal')) el.focus();
  });
  let allModels = $state(false);

  // Before any machine is booted only "All models" lists anything
  const noMachine = $derived(machine.status === 'no-machine' && !allModels);
  // The gates listed: the running machine's, or every one with All models
  const listed = $derived(
    noMachine ? [] : allModels ? logSettings.gates : logSettings.gates.filter((g) => g.present),
  );

  // Matches the search text
  function matches(...names: (string | null | undefined)[]): boolean {
    const q = find.trim().toLowerCase();
    return !q || names.some((n) => !!n && n.toLowerCase().includes(q));
  }

  // Raised first, then by name
  function byLevel<T extends { level: number | null; name: string }>(a: T, b: T): number {
    const la = a.level ?? 0;
    const lb = b.level ?? 0;
    if (la > 0 !== lb > 0) return la > 0 ? -1 : 1;
    return a.name.localeCompare(b.name);
  }

  const gates = $derived(
    listed
      .filter((g) => matches(g.gate, g.role, ...g.classes))
      .map((g) => ({ ...g, name: g.classes.join(', ') || g.gate }))
      .sort(byLevel),
  );
  const roles = $derived(
    roleLevels(noMachine ? [] : logSettings.gates, logSettings.roles, !allModels)
      .filter((r) => matches(r.role))
      .map((r) => ({ ...r, name: r.role }))
      .sort(byLevel),
  );

  // The class a gate's settings go to
  const target = (g: GateRow): LogTarget => ({ class: g.classes[0] ?? g.gate });

  // A level chosen in a row's select; 'inherit' drops the row's own level
  async function onLevel(t: LogTarget, ev: Event): Promise<void> {
    const v = (ev.currentTarget as HTMLSelectElement).value;
    await setLogLevel(t, v === 'inherit' ? 'inherit' : Number(v));
  }

  // A class row's other settings
  function rowMenu(ev: MouseEvent, g: GateRow): void {
    const r = (ev.currentTarget as HTMLElement).getBoundingClientRect();
    openContextMenu(
      [
        {
          label: 'Print in the Terminal',
          checked: g.stdout,
          action: () => void setLogStdout(target(g), !g.stdout),
        },
        {
          label: 'Follow its part again',
          disabled: g.from !== 'class',
          title: 'Clear this class’s own level, so its part’s level applies',
          action: () => void setLogLevel(target(g), 'inherit'),
        },
      ],
      r.left,
      r.bottom,
    );
  }

  // --- Path ---------------------------------------------------------------
  let pathText = $state('');
  let pathLevel = $state(3);
  let pathError = $state('');
  // Places to offer: every object path the store has seen, and its parents
  const pathChoices = $derived.by(() => {
    // A set built and dropped within the derivation, not reactive state
    // eslint-disable-next-line svelte/prefer-svelte-reactivity
    const out = new Set<string>();
    for (const s of logStore.meta?.sources ?? []) {
      const parts = (s.path ?? '').split('.');
      for (let i = 1; i <= parts.length; i++) if (parts[0]) out.add(parts.slice(0, i).join('.'));
    }
    for (const p of ['machine', 'machine.scsi', 'appletalk']) out.add(p);
    return [...out].sort();
  });

  async function applyPath(): Promise<void> {
    pathError = '';
    const p = pathText.trim();
    if (!p) {
      pathError = 'Type a place in the machine first, such as machine.scsi.';
      return;
    }
    if (machine.status === 'no-machine') {
      pathError = 'A path names a place in a running machine: boot one first.';
      return;
    }
    if (!(await setLogLevel({ path: p }, pathLevel)))
      pathError = `Nothing that logs is under ${p}.`;
  }
</script>

<Modal {open} {anchor} variant="popover" title="Levels" closeButton {onClose}>
  <div class="lv-top">
    <SegmentedControl
      options={TABS}
      value={tab}
      onChange={(v) => (tab = v)}
      label="Set levels by"
      size="sm"
    />
    {#if tab !== 'path'}
      <Checkbox size="sm" bind:checked={allModels} label="All models" />
    {/if}
  </div>

  {#if !logSettings.loaded}
    <Hint as="p" class="lv-hint">The emulator has not started yet.</Hint>
  {:else if tab === 'role'}
    <Hint as="p" class="lv-hint">
      A part is a job a machine's chip does, whichever chip it is: the SCSI controller is the 53C96
      on a Quadra and the MESH on a Power Mac. A class with a level of its own keeps it.
    </Hint>
    <TextInput
      size="sm"
      placeholder="Find a part"
      bind:value={find}
      aria-label="Find a part"
      data-autofocus
      bind:ref={field}
    />
    <ul class="lv-list">
      {#each roles as r (r.role)}
        {@const meta = `${r.gates === 1 ? '1 class' : `${r.gates.toLocaleString()} classes`}${
          r.differ ? ` · ${r.differ.toLocaleString()} with its own level` : ''
        }`}
        <li class="lv-row">
          <span class="lv-name" title={`${r.role}: ${meta}`}>
            <span class="lv-key">{r.role}</span>
            <span class="lv-meta">{meta}</span>
          </span>
          <Select
            size="inline"
            value={r.level === null ? 'inherit' : String(r.level)}
            onchange={(e) => void onLevel({ role: r.role }, e)}
            aria-label={`Level for ${r.role}`}
            title={`Its classes without a level of their own are at ${
              r.level === null ? 'the default, 0' : levelLabel(r.effective)
            }`}
          >
            <option value="inherit">Default (0)</option>
            {#if r.level !== null && !LEVELS.includes(r.level)}
              <option value={String(r.level)}>{levelLabel(r.level)}</option>
            {/if}
            {#each LEVELS as l (l)}<option value={String(l)}>{levelLabel(l)}</option>{/each}
          </Select>
        </li>
      {:else}
        <li class="lv-empty">
          {noMachine ? 'Boot a machine, or tick All models to see every part.' : 'No part matches.'}
        </li>
      {/each}
    </ul>
  {:else if tab === 'class'}
    <Hint as="p" class="lv-hint">
      Each kind of chip or device. Its level holds for every one of it in the machine.
    </Hint>
    <TextInput
      size="sm"
      placeholder="Find a class"
      bind:value={find}
      aria-label="Find a class"
      data-autofocus
      bind:ref={field}
    />
    <ul class="lv-list">
      {#each gates as g (g.gate)}
        {@const meta = [
          g.role && g.role !== g.name ? `part ${g.role}` : '',
          g.from === 'role' ? 'level from its part' : g.from === 'class' ? 'own level' : '',
        ]
          .filter(Boolean)
          .join(' · ')}
        <li class="lv-row">
          <span class="lv-name" title={meta ? `${g.name}: ${meta}` : g.name}>
            <span class="lv-key">{g.name}</span>
            {#if meta}<span class="lv-meta">{meta}</span>{/if}
          </span>
          <Select
            size="inline"
            value={String(g.level)}
            onchange={(e) => void onLevel(target(g), e)}
            aria-label={`Level for ${g.name}`}
          >
            {#if !LEVELS.includes(g.level)}
              <option value={String(g.level)}>{levelLabel(g.level)}</option>
            {/if}
            {#each LEVELS as l (l)}<option value={String(l)}>{levelLabel(l)}</option>{/each}
          </Select>
          <IconButton
            size="sm"
            tone="panel"
            icon="ellipsis"
            label={`More for ${g.name}`}
            aria-haspopup="menu"
            onclick={(e: MouseEvent) => rowMenu(e, g)}
          />
        </li>
      {:else}
        <li class="lv-empty">
          {noMachine
            ? 'Boot a machine, or tick All models to see every class.'
            : 'No class matches.'}
        </li>
      {/each}
    </ul>
  {:else}
    <Hint as="p" class="lv-hint">
      Sets the level of every class that has an object under this place in the running machine, such
      as <code>machine.scsi</code>. To keep only that place's records, type
      <code>log.filter machine.scsi</code> in the Terminal.
    </Hint>
    <div class="lv-path">
      <TextInput
        size="sm"
        placeholder="machine.…"
        list="lv-paths"
        bind:value={pathText}
        aria-label="Object path"
        data-autofocus
        bind:ref={field}
      />
      <datalist id="lv-paths">
        {#each pathChoices as p (p)}<option value={p}></option>{/each}
      </datalist>
      <Select
        size="inline"
        value={String(pathLevel)}
        onchange={(e) => (pathLevel = Number((e.currentTarget as HTMLSelectElement).value))}
        aria-label="Level"
      >
        {#each LEVELS as l (l)}<option value={String(l)}>{levelLabel(l)}</option>{/each}
      </Select>
      <Button size="sm" onclick={() => void applyPath()}>Set</Button>
    </div>
    {#if pathError}<Hint as="p" class="lv-hint">{pathError}</Hint>{/if}
  {/if}
  {#if logSettings.filters.length}
    <Hint as="p" class="lv-hint">
      Only records from under {logSettings.filters.join(', ')} (<code>log.filter</code>).
    </Hint>
  {/if}
</Modal>

<style>
  .lv-top {
    display: flex;
    align-items: center;
    justify-content: space-between;
    gap: var(--gs-space-2);
  }
  /* Shrinks first when the popover is capped to the room beside its
     button, scrolling inside */
  .lv-list {
    list-style: none;
    margin: var(--gs-space-1) 0 0;
    padding: 0;
    flex: 1 1 auto;
    min-height: 4em;
    max-height: 50vh;
    overflow-y: auto;
  }
  .lv-row {
    display: flex;
    align-items: center;
    gap: var(--gs-space-2);
    padding: var(--gs-space-0-5) 0;
    font-size: var(--gs-font-size-sm);
  }
  /* The name, and under it what the row's count or origin is: the second
     line wraps rather than being cut */
  .lv-name {
    flex: 1 1 auto;
    min-width: 0;
    display: flex;
    flex-direction: column;
  }
  .lv-key {
    font-family: var(--gs-font-mono);
    overflow: hidden;
    text-overflow: ellipsis;
    white-space: nowrap;
  }
  .lv-meta {
    color: var(--gs-text-muted);
    font-family: var(--gs-font-ui);
    font-size: var(--gs-font-size-xs);
    line-height: var(--gs-line-height-base);
  }
  .lv-empty {
    color: var(--gs-text-muted);
    font-size: var(--gs-font-size-sm);
    padding: var(--gs-space-1) 0;
  }
  .lv-path {
    display: flex;
    flex-wrap: wrap;
    gap: var(--gs-space-2);
    align-items: center;
  }
  :global(.lv-hint) {
    font-size: var(--gs-font-size-sm);
    margin: var(--gs-space-1) 0;
    line-height: var(--gs-line-height-relaxed);
  }
</style>
