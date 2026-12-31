<script lang="ts">
  // The Logs panel's levels, a drawer docked on the right of the panel
  // body: the views stay in sight (pushed aside, or covered in a narrow
  // panel) while levels change.  One list grouped by part (a role: the same
  // job on every model), each part with its own level and its classes
  // under it, each with its level and its Terminal copy; classes of no part
  // under Other; a part whose one class has its name is one row, the
  // class's.  Raised parts first, and raised classes first in a part.
  // Each row is one line: the name, the Terminal toggle (classes), the
  // level and ⋯; a level taken from the part or the default is drawn
  // muted and underlined, an own level filled.  The running machine's
  // only unless All models is ticked.  One row on top: the search, a
  // Raised filter, ⋯ (All models, Reset all…) and close; Set by path
  // (every class under a place in the machine) folded at the foot.
  // Everything through `log.set`.
  import { type ContextMenuItem } from '@/components/common/ContextMenu.svelte';
  import Disclosure from '@/components/ui/Disclosure.svelte';
  import Hint from '@/components/ui/Hint.svelte';
  import Button from '@/components/ui/Button.svelte';
  import IconButton from '@/components/ui/IconButton.svelte';
  import Select from '@/components/ui/Select.svelte';
  import TextInput from '@/components/ui/TextInput.svelte';
  import ToggleChip from '@/components/ui/ToggleChip.svelte';
  import {
    logSettings,
    levelLabel,
    refreshLogSettings,
    resetLogLevels,
    roleLevels,
    setLogLevel,
    setLogStdout,
    type GateRow,
    type LogTarget,
  } from '@/state/logSettings.svelte';
  import { logStore } from '@/state/logStore.svelte';
  import { machine } from '@/state/machine.svelte';
  import { askConfirm } from '@/state/dialogs.svelte';
  import LevelPicker from './LevelPicker.svelte';
  import { menuAt } from './logPanel.svelte';

  interface Props {
    // Over the views rather than beside them (a narrow panel)
    overlay?: boolean;
    onClose: () => void;
  }
  let { overlay = false, onClose }: Props = $props();

  // Levels offered by the Path row: the named ones and a few past them
  const LEVELS = Array.from({ length: 10 }, (_, i) => i);
  // The name of the group of classes that belong to no part
  const OTHER = 'Other';

  let find = $state('');
  let allModels = $state(false);
  let raisedOnly = $state(false);
  // Groups the user opened or closed; the rest follow raisedOrSearched
  let toggled = $state<Record<string, boolean>>({});
  let field = $state<HTMLInputElement | null>(null);

  // Fresh settings, and the search field ready for typing, as it opens
  $effect(() => {
    void refreshLogSettings();
    field?.focus();
  });

  // Before any machine is booted only "All models" lists anything
  const noMachine = $derived(machine.status === 'no-machine' && !allModels);
  // The gates listed: the running machine's, or every one with All models
  const listed = $derived(
    noMachine ? [] : allModels ? logSettings.gates : logSettings.gates.filter((g) => g.present),
  );
  // A class set above 0 by a setting (the logpoint class records by
  // default, which is not a raise)
  const isRaised = (g: GateRow) => g.level > 0 && g.from !== 'default';
  // The classes raised (a gate several share counts each), as the Levels…
  // badge counts them
  const raisedCount = $derived(
    listed.filter(isRaised).reduce((n, g) => n + Math.max(1, g.classes.length), 0),
  );

  // The name a gate shows: the classes that share it
  const nameOf = (g: GateRow) => g.classes.join(', ') || g.gate;
  // A name in pieces, each ending after a `_` or `.`, so a long one wraps
  // there first
  const pieces = (name: string): string[] => name.match(/[^_.,]*[_.,]?\s*/g)!.filter(Boolean);

  // The class a gate's settings go to
  const target = (g: GateRow): LogTarget => ({ class: g.classes[0] ?? g.gate });

  const query = $derived(find.trim().toLowerCase());
  // Matches the search text
  function matches(...names: (string | null | undefined)[]): boolean {
    return !query || names.some((n) => !!n && n.toLowerCase().includes(query));
  }

  interface Group {
    role: string; // OTHER for the classes of no part
    level: number | null; // the part's own level (null: none)
    effective: number;
    count: number; // its classes
    differ: number; // of them with a level of their own
    raised: boolean;
    classes: GateRow[]; // those shown
  }

  // The parts and their classes, as filtered: raised parts first, then by name
  const groups = $derived.by((): Group[] => {
    const roles = roleLevels(noMachine ? [] : logSettings.gates, logSettings.roles, !allModels);
    const out: Group[] = [];
    const build = (role: string, level: number | null, gates: GateRow[], differ: number) => {
      const own = role !== OTHER && matches(role);
      const classes = gates
        .filter((g) => own || matches(g.gate, ...g.classes))
        .filter((g) => !raisedOnly || isRaised(g))
        .sort((a, b) =>
          isRaised(a) !== isRaised(b) ? (isRaised(a) ? -1 : 1) : nameOf(a).localeCompare(nameOf(b)),
        );
      const raised = (level ?? 0) > 0 || gates.some(isRaised);
      if (raisedOnly && !raised) return;
      if (!classes.length && !(own && !raisedOnly)) return;
      out.push({
        role,
        level,
        effective: level ?? 0,
        count: gates.length,
        differ,
        raised,
        classes,
      });
    };
    for (const r of roles)
      build(
        r.role,
        r.level,
        listed.filter((g) => g.role === r.role),
        r.differ,
      );
    const other = listed.filter((g) => !g.role);
    if (other.length) build(OTHER, null, other, 0);
    return out.sort((a, b) =>
      a.raised !== b.raised
        ? a.raised
          ? -1
          : 1
        : a.role === OTHER
          ? 1
          : b.role === OTHER
            ? -1
            : a.role.localeCompare(b.role),
    );
  });

  // The class a part is alone with, when it has the part's name: one row
  // shows both
  function soleClass(g: Group): GateRow | null {
    if (g.role === OTHER || g.count !== 1 || g.classes.length !== 1) return null;
    const c = g.classes[0];
    return nameOf(c) === g.role ? c : null;
  }

  // Whether a group shows its classes: as the user left it, else open when
  // raised or while searching or filtering
  function isOpen(g: Group): boolean {
    if (query) return true;
    return toggled[g.role] ?? (g.raised || raisedOnly);
  }

  // Opens or closes a group
  function toggle(g: Group): void {
    toggled[g.role] = !isOpen(g);
  }

  // A part's other settings
  function partMenu(ev: MouseEvent, g: Group): void {
    menuAt(ev, [
      {
        label: 'Back to default (0)',
        disabled: g.level === null,
        title: 'Clear the part’s level: its classes without one of their own go back to 0',
        action: () => void setLogLevel({ role: g.role }, 'inherit'),
      },
    ]);
  }

  // A class's other settings, and its part's too when one row shows both
  function classMenu(ev: MouseEvent, g: GateRow, part: Group | null = null): void {
    const partItems: ContextMenuItem[] = part
      ? [
          {
            label: 'Clear the part’s level',
            disabled: part.level === null,
            title: 'Clear the part’s level: the class follows its own level, or the default (0)',
            action: () => void setLogLevel({ role: part.role }, 'inherit'),
          },
        ]
      : [];
    menuAt(ev, [
      ...partItems,
      {
        label: g.role ? 'Follow its part again' : 'Back to default (0)',
        disabled: g.from !== 'class',
        title: g.role
          ? 'Clear this class’s own level, so its part’s level applies'
          : 'Clear this class’s own level',
        action: () => void setLogLevel(target(g), 'inherit'),
      },
    ]);
  }

  // What a chosen level sets on a class or part.  0 where nothing else
  // raises it clears the setting: an own 0 would do the same now, and later
  // silently win over a profile's or the part's level.
  const levelToSet = (l: number, above: number | null): number | 'inherit' =>
    l === 0 && !above ? 'inherit' : l;

  // The level a class's part has of its own
  const partLevel = (c: GateRow): number | null =>
    logSettings.roles.find((r) => r.role === c.role)?.level ?? null;

  // The drawer's own ⋯: every model's classes, and Reset all
  function drawerMenu(ev: MouseEvent): void {
    menuAt(ev, [
      {
        label: 'All models',
        checked: allModels,
        title: 'List the classes of every model, not only the running machine’s',
        action: () => (allModels = !allModels),
      },
      { sep: true },
      {
        label: 'Reset all…',
        title: 'Every level back to its default (log.reset)',
        action: () => void resetAll(),
      },
    ]);
  }

  // Puts every level back to its default, once the user agrees
  async function resetAll(): Promise<void> {
    if (
      !(await askConfirm({
        title: 'Reset all levels',
        message:
          'Put every class and part back to its default level, turn the Terminal copy back on and clear the log.filter paths?',
        confirmText: 'Reset',
      }))
    )
      return;
    await resetLogLevels();
  }

  // Esc closes the drawer (not while a menu opened from it is up)
  function onKey(ev: KeyboardEvent): void {
    if (ev.key !== 'Escape' || ev.defaultPrevented || document.querySelector('.context-menu'))
      return;
    ev.preventDefault();
    onClose();
  }

  // --- Path ---------------------------------------------------------------
  let pathOpen = $state(false);
  let pathText = $state('');
  let pathLevel = $state(3);
  let pathError = $state('');
  // An edit, or an emptied field, takes the last error away
  $effect(() => {
    void pathText;
    pathError = '';
  });
  // Places to offer: every object path the store has seen, and its parents
  const pathChoices = $derived.by(() => {
    // A set built and dropped within the derivation, not reactive state
    // eslint-disable-next-line svelte/prefer-svelte-reactivity
    const out = new Set<string>();
    for (const s of logStore.meta?.sources ?? []) {
      const parts = (s.path ?? '').split('.');
      for (let i = 1; i <= parts.length; i++) if (parts[0]) out.add(parts.slice(0, i).join('.'));
    }
    // Indexed places (machine.scsi.bus.device[0]) come from the records'
    // sources as they are; a few common roots besides
    for (const p of ['machine', 'machine.scsi', 'appletalk']) out.add(p);
    return [...out].sort();
  });

  // Sets the chosen level on every class under the typed path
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
      pathError = `Nothing that logs is under ${p}, or it names no place in this machine.`;
  }
</script>

{#snippet classRow(c: GateRow, part: Group | null)}
  {@const name = nameOf(c)}
  <div
    class="lv-row lv-class"
    class:lv-sole={!!part}
    role="listitem"
    data-raised={isRaised(c) || (part?.raised ?? false) || undefined}
  >
    <span
      class="lv-key"
      title={`${name}: ${c.from === 'class' ? 'own level' : c.from === 'role' ? 'from its part' : 'default'}`}
    >
      {#each pieces(name) as p, i (i)}{#if i}<wbr />{/if}{p}{/each}
    </span>
    <ToggleChip
      class="lv-term"
      pressed={c.stdout}
      label={`Print ${name} in the Terminal`}
      title="Also print its records in the Terminal"
      onToggle={() => void setLogStdout(target(c), !c.stdout)}
    >
      &gt;_
    </ToggleChip>
    <LevelPicker
      level={c.level}
      inherited={c.from !== 'class'}
      inheritedNote={c.from === 'role' ? ', from its part' : ', default'}
      label={`Level for ${name}`}
      onChange={(l) => void setLogLevel(target(c), levelToSet(l, partLevel(c)))}
    />
    <IconButton
      size="sm"
      tone="panel"
      icon="ellipsis"
      label={`More for ${name}`}
      aria-haspopup="menu"
      onclick={(e: MouseEvent) => classMenu(e, c, part)}
    />
  </div>
{/snippet}

<!-- svelte-ignore a11y_no_noninteractive_element_interactions -->
<aside class="lv-drawer" class:overlay aria-labelledby="lv-title" onkeydown={onKey}>
  <h2 id="lv-title" class="gs-visually-hidden">Levels</h2>
  <div class="lv-head">
    <TextInput
      size="sm"
      class="lv-find"
      placeholder="Find a part or class"
      aria-label="Find a part or class"
      bind:value={find}
      bind:ref={field}
    />
    <ToggleChip
      pressed={raisedOnly}
      label={`Raised only, ${raisedCount}`}
      title="Show only the parts and classes set above 0"
      onToggle={() => (raisedOnly = !raisedOnly)}
    >
      Raised ({raisedCount})
    </ToggleChip>
    <IconButton
      size="sm"
      tone="panel"
      icon="ellipsis"
      label="More level options"
      aria-haspopup="menu"
      onclick={drawerMenu}
    />
    <IconButton size="sm" tone="panel" icon="close" label="Close levels" onclick={onClose} />
  </div>

  <div class="lv-list" role="list" aria-label="Parts and classes">
    {#if !logSettings.loaded}
      <Hint as="p" class="lv-hint">The emulator has not started yet.</Hint>
    {:else}
      {#each groups as g (g.role)}
        {@const open = isOpen(g)}
        {@const meta = `${g.count === 1 ? '1 class' : `${g.count.toLocaleString()} classes`}${
          g.differ ? ` · ${g.differ.toLocaleString()} with its own level` : ''
        }`}
        {@const sole = soleClass(g)}
        <div class="lv-group" role="listitem">
          {#if sole}
            <div role="list" aria-label={g.role}>{@render classRow(sole, g)}</div>
          {:else}
            <div class="lv-row lv-part" data-raised={g.raised || undefined}>
              <button
                type="button"
                class="lv-toggle"
                aria-expanded={open}
                aria-label={g.role === OTHER ? OTHER : `${g.role}, ${meta}`}
                onclick={() => toggle(g)}
                title={g.role === OTHER ? 'Classes that belong to no part' : `${g.role}: ${meta}`}
              >
                <Disclosure {open} />
                <span class="lv-key" class:plain={g.role === OTHER}>
                  {#each pieces(g.role) as p, i (i)}{#if i}<wbr />{/if}{p}{/each}
                </span>
              </button>
              {#if g.role !== OTHER}
                <LevelPicker
                  level={g.level}
                  label={`Level for part ${g.role}`}
                  onChange={(l) => void setLogLevel({ role: g.role }, levelToSet(l, null))}
                />
                <IconButton
                  size="sm"
                  tone="panel"
                  icon="ellipsis"
                  label={`More for part ${g.role}`}
                  aria-haspopup="menu"
                  onclick={(e: MouseEvent) => partMenu(e, g)}
                />
              {/if}
            </div>
            {#if open}
              <div role="list" aria-label={g.role}>
                {#each g.classes as c (c.gate)}{@render classRow(c, null)}{/each}
              </div>
            {/if}
          {/if}
        </div>
      {:else}
        <p class="lv-empty">
          {noMachine
            ? 'Boot a machine, or choose All models under ⋯ to see every part.'
            : raisedOnly
              ? 'Nothing is raised.'
              : 'No part or class matches.'}
        </p>
      {/each}
    {/if}
  </div>

  {#if logSettings.filters.length}
    <Hint as="p" class="lv-hint">
      Only records from under {logSettings.filters.join(', ')} (<code>log.filter</code>).
    </Hint>
  {/if}

  <div class="lv-path">
    <button
      type="button"
      class="lv-toggle lv-path-toggle"
      aria-expanded={pathOpen}
      aria-controls="lv-path-row"
      onclick={() => (pathOpen = !pathOpen)}
      title="Set a level on every class with an object under one place in the machine"
    >
      <Disclosure open={pathOpen} />
      Set by path
    </button>
    {#if pathOpen}
      <div id="lv-path-row" class="lv-path-row" role="group" aria-label="Set by path">
        <TextInput
          size="sm"
          class="lv-path-field"
          placeholder="machine.scsi.bus.device[0]"
          list="lv-paths"
          bind:value={pathText}
          aria-label="Object path"
          aria-invalid={pathError ? true : undefined}
          title="Every class with an object under this place in the machine"
          onkeydown={(e: KeyboardEvent) => e.key === 'Enter' && void applyPath()}
        />
        <datalist id="lv-paths">
          {#each pathChoices as p (p)}<option value={p}></option>{/each}
        </datalist>
        <Select
          size="sm"
          class="lv-path-level"
          value={String(pathLevel)}
          onchange={(e) => (pathLevel = Number((e.currentTarget as HTMLSelectElement).value))}
          aria-label="Level for the path"
        >
          {#each LEVELS as l (l)}<option value={String(l)}>{levelLabel(l)}</option>{/each}
        </Select>
        <Button size="sm" class="lv-path-set" onclick={() => void applyPath()}>Set</Button>
      </div>
      {#if pathError}<Hint as="p" tone="error" class="lv-hint lv-path-error">{pathError}</Hint>{/if}
    {/if}
  </div>
</aside>

<style>
  .lv-drawer {
    flex: 1 1 auto;
    width: 100%;
    min-width: 0;
    height: 100%;
    min-height: 0;
    display: flex;
    flex-direction: column;
    border-left: var(--gs-border-width) solid var(--gs-border);
    background: var(--gs-surface-app);
    font-size: var(--gs-font-size-sm);
  }
  /* A narrow panel: over the views (LogsView places it) */
  .lv-drawer.overlay {
    /* Opaque over the views, where the skin's dialog fill is not */
    background: linear-gradient(var(--gs-modal-bg), var(--gs-modal-bg)), var(--gs-surface-app);
    box-shadow: var(--gs-shadow-modal);
  }
  /* One row: the search, Raised, ⋯ and close */
  .lv-head {
    display: flex;
    align-items: center;
    gap: var(--gs-space-1);
    padding: var(--gs-space-1) var(--gs-space-1) var(--gs-space-1) var(--gs-space-2);
    border-bottom: var(--gs-border-width) solid var(--gs-border);
  }
  .lv-head :global(.lv-find) {
    flex: 1 1 auto;
    min-width: 6em;
    width: 0;
  }
  .lv-head :global(.gs-chip) {
    flex: none;
    white-space: nowrap;
  }
  /* Raised (n) and >_ read as toggles that can be pressed, not faded ones */
  .lv-drawer :global(.gs-chip:not([aria-pressed='true'])) {
    opacity: 1;
    color: var(--gs-text-muted);
    box-shadow: inset 0 0 0 var(--gs-border-width) var(--gs-border);
  }
  .lv-list {
    flex: 1 1 auto;
    min-height: 0;
    overflow-y: auto;
    padding: var(--gs-space-0-5) 0;
  }
  /* A row, one line: the name, (a class's Terminal toggle,) its level
     and ⋯ */
  .lv-row {
    display: flex;
    align-items: center;
    column-gap: var(--gs-space-1);
    min-height: var(--gs-icon-button-size-sm);
    padding: var(--gs-space-0-5) var(--gs-space-1) var(--gs-space-0-5) var(--gs-space-2);
  }
  .lv-row > .lv-key,
  .lv-row > .lv-toggle {
    flex: 1 1 auto;
    min-width: 0;
  }
  .lv-class {
    padding-left: calc(var(--gs-space-2) + var(--gs-space-5));
  }
  /* A part alone with its namesake class: at the parts' indent, past where
     their disclosure triangle sits */
  .lv-class.lv-sole {
    padding-left: calc(var(--gs-space-2) + var(--gs-space-4));
  }
  .lv-sole .lv-key {
    font-weight: var(--gs-font-weight-semibold);
  }
  .lv-row :global(.lv-term) {
    flex: none;
    font-family: var(--gs-font-mono);
    font-size: var(--gs-font-size-xs);
  }
  .lv-toggle {
    display: flex;
    align-items: center;
    gap: var(--gs-space-1);
    padding: 0;
    border: none;
    background: none;
    color: inherit;
    font: inherit;
    text-align: left;
    cursor: pointer;
  }
  .lv-toggle:focus-visible {
    outline: var(--gs-focus-width) solid var(--gs-focus-ring);
  }
  /* A long name wraps (at its underscores if it must) rather than being cut */
  .lv-key {
    min-width: 0;
    font-family: var(--gs-font-mono);
    overflow-wrap: anywhere;
  }
  .lv-key.plain {
    font-family: var(--gs-font-ui);
  }
  .lv-part .lv-key {
    font-weight: var(--gs-font-weight-semibold);
  }
  .lv-empty {
    margin: 0;
    color: var(--gs-text-muted);
    padding: var(--gs-space-1) var(--gs-space-2);
  }
  .lv-path {
    display: flex;
    flex-direction: column;
    gap: var(--gs-space-1);
    padding: var(--gs-space-1) var(--gs-space-2);
    border-top: var(--gs-border-width) solid var(--gs-border);
  }
  .lv-path-toggle {
    align-self: flex-start;
    color: var(--gs-text-muted);
  }
  /* The field shrinks; the level and Set keep their one line */
  .lv-path-row {
    display: flex;
    align-items: center;
    gap: var(--gs-space-1-5);
  }
  .lv-path-row :global(.lv-path-field) {
    flex: 1 1 8em;
    min-width: 4em;
    width: 0;
  }
  .lv-path-row :global(.lv-path-level) {
    flex: 0 1 auto;
    min-width: 4.5em;
  }
  .lv-path-row :global(.lv-path-set) {
    flex: none;
  }
  .lv-drawer :global(.lv-hint) {
    font-size: var(--gs-font-size-xs);
    margin: var(--gs-space-1) var(--gs-space-2);
    line-height: var(--gs-line-height-relaxed);
  }
  .lv-path :global(.lv-hint) {
    margin: 0;
  }
</style>
