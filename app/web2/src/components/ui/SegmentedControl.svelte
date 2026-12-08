<script lang="ts" generics="V extends string | boolean">
  // A row of mutually exclusive options (the scheduler's speed, Logical /
  // Physical, S / U).  The selected option is aria-pressed, and looks
  // different from a hovered one.  `framed` draws the group's outline.
  // Legacy option classes (sch-btn, mem-mode-btn, su-btn) come through
  // `optionClass` for the tests that select them.  `roving` makes the
  // group one tab stop (the selected option), ←/→ (↑/↓), Home and End
  // moving between its options.  `implied` shows the value as taken from
  // elsewhere rather than chosen (a level inherited from a part): drawn
  // muted and underlined, not aria-pressed, `impliedNote` read after it.
  interface Option {
    value: V;
    label: string;
    title?: string;
    // The option opens a menu (4+ in a level picker)
    popup?: boolean;
  }
  interface Props {
    options: readonly Option[];
    value: V;
    onChange: (value: V) => void;
    label: string;
    size?: 'sm' | 'md';
    framed?: boolean;
    disabled?: boolean;
    class?: string;
    optionClass?: string;
    roving?: boolean;
    implied?: boolean;
    impliedNote?: string;
  }
  let {
    options,
    value,
    onChange,
    label,
    size = 'md',
    framed = false,
    disabled = false,
    class: cls = '',
    optionClass = '',
    roving = false,
    implied = false,
    impliedNote = '',
  }: Props = $props();

  // The option that takes Tab (roving): the one focus last moved to while
  // inside the group, else the selected one, else the first
  let cursor = $state<number | null>(null);
  const selectedAt = $derived(options.findIndex((o) => o.value === value));
  const stop = $derived(cursor ?? Math.max(0, selectedAt));

  // Arrow keys, Home and End move focus between the options (roving); at
  // either end the key is left to a toolbar around the group
  function onKey(ev: KeyboardEvent): void {
    if (!roving) return;
    const group = ev.currentTarget as HTMLElement;
    const btns = Array.from(group.querySelectorAll<HTMLButtonElement>('button:not(:disabled)'));
    const at = btns.indexOf(ev.target as HTMLButtonElement);
    if (at < 0) return;
    let to: number;
    if (ev.key === 'ArrowLeft' || ev.key === 'ArrowUp') to = at - 1;
    else if (ev.key === 'ArrowRight' || ev.key === 'ArrowDown') to = at + 1;
    else if (ev.key === 'Home') to = 0;
    else if (ev.key === 'End') to = btns.length - 1;
    else return;
    if (to < 0 || to >= btns.length || to === at) return;
    ev.preventDefault();
    ev.stopPropagation();
    btns[to].focus();
  }

  // Leaving the group: Tab comes back to the selected option
  function onFocusOut(ev: FocusEvent): void {
    const group = ev.currentTarget as HTMLElement;
    if (!group.contains(ev.relatedTarget as Node | null)) cursor = null;
  }
</script>

<!-- The group hands its arrow keys to its options (roving) -->
<!-- svelte-ignore a11y_no_noninteractive_element_interactions -->
<div
  class="gs-segmented {cls}"
  role="group"
  aria-label={label}
  data-size={size}
  data-framed={framed || undefined}
  onkeydown={onKey}
  onfocusout={onFocusOut}
>
  {#each options as o, i (String(o.value))}
    {@const on = o.value === value}
    <button
      type="button"
      class="gs-segmented__option {optionClass}"
      class:active={on && !implied}
      aria-pressed={on && !implied}
      aria-haspopup={o.popup ? 'menu' : undefined}
      data-implied={(on && implied) || undefined}
      tabindex={roving ? (i === stop ? 0 : -1) : undefined}
      title={o.title}
      {disabled}
      onfocus={() => (cursor = i)}
      onclick={() => onChange(o.value)}
    >
      {o.label}{#if on && implied && impliedNote}<span class="gs-visually-hidden">
          {impliedNote}
        </span>{/if}
    </button>
  {/each}
</div>

<style>
  /* One line of labels, never squeezed into two: a toolbar short of room
     shrinks its gaps, not this. */
  .gs-segmented {
    display: inline-flex;
    flex: none;
    align-items: stretch;
    border-radius: var(--gs-segmented-radius);
    overflow: hidden;
  }
  .gs-segmented[data-framed] {
    border: var(--gs-border-width) solid var(--gs-border);
    border-radius: var(--gs-radius-xs);
    height: var(--gs-size-control);
  }
  .gs-segmented__option {
    padding: var(--gs-space-0-5) var(--gs-space-1-5);
    border: none;
    border-radius: var(--gs-segmented-radius);
    background: transparent;
    color: var(--gs-segmented-fg);
    font-size: var(--gs-segmented-font-size);
    white-space: nowrap;
    cursor: pointer;
  }
  .gs-segmented[data-framed] .gs-segmented__option {
    padding: 0 var(--gs-space-2);
    border-radius: 0;
  }
  /* Inside the option: the group clips what is outside, and a ring drawn
     inside reads apart from the selected option's own edge */
  .gs-segmented__option:focus-visible {
    outline-width: max(var(--gs-focus-width), 2px);
    outline-offset: -3px;
  }
  .gs-segmented__option:hover:not(:disabled) {
    color: var(--gs-segmented-fg-hover);
    background: var(--gs-segmented-bg-hover);
  }
  .gs-segmented__option[aria-pressed='true'] {
    color: var(--gs-segmented-fg-selected);
    background: var(--gs-segmented-bg-selected);
  }
  /* A value taken from elsewhere: shown, muted and underlined, but not as
     chosen (no selected fill) */
  .gs-segmented__option[data-implied] {
    color: var(--gs-text-muted);
    text-decoration: underline dotted;
    text-decoration-thickness: 1px;
    text-underline-offset: 3px;
  }
  .gs-segmented__option:disabled {
    opacity: var(--gs-opacity-disabled);
    cursor: default;
  }
  /* An unselected option has no fill, so it fades by its text colour: text
     faded through opacity alone is antialiased differently from one paint
     to the next. */
  .gs-segmented__option:disabled:not([aria-pressed='true']) {
    opacity: 1;
    color: var(--gs-segmented-fg-disabled);
  }
</style>
