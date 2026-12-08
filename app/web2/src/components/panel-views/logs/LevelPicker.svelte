<script lang="ts">
  // A compact level control for the Levels drawer: 0 1 2 3 and 4+ as one
  // segmented row, one tab stop with the arrow keys moving inside it (each
  // level named in its tooltip, "3 · Commands"); 4+ opens a menu of 4 to 9.
  // `level` null shows none chosen (a part with no level of its own);
  // `inherited` shows the level as taken from elsewhere (a class that takes
  // its part's level, or the default): muted and underlined, not pressed,
  // `inheritedNote` read after it.  An own level is the pressed, filled one.
  import SegmentedControl from '@/components/ui/SegmentedControl.svelte';
  import { openContextMenu } from '@/components/common/ContextMenu.svelte';
  import { levelLabel } from '@/state/logSettings.svelte';

  interface Props {
    level: number | null;
    label: string; // the accessible name of the group ("Level for scsi_bus")
    inherited?: boolean;
    inheritedNote?: string;
    onChange: (level: number) => void;
  }
  let { level, label, inherited = false, inheritedNote = '', onChange }: Props = $props();

  // The levels past 3, offered by 4+
  const MORE = [4, 5, 6, 7, 8, 9];
  let el = $state<HTMLElement | null>(null);

  const options = $derived([
    ...[0, 1, 2, 3].map((l) => ({ value: String(l), label: String(l), title: levelLabel(l) })),
    {
      value: 'more',
      label: level !== null && level >= 4 ? String(level) : '4+',
      popup: true,
      title:
        level !== null && level >= 4
          ? `${levelLabel(level)} (click for more levels)`
          : 'More detail: levels 4 to 9',
    },
  ]);
  const value = $derived(level === null ? '' : level >= 4 ? 'more' : String(level));

  // A segment chosen: 0–3 set at once, 4+ asks which (Esc back on 4+)
  function choose(v: string): void {
    if (v !== 'more') {
      onChange(Number(v));
      return;
    }
    const btn = el?.querySelector<HTMLElement>('[aria-haspopup="menu"]') ?? null;
    const r = (btn ?? el ?? document.body).getBoundingClientRect();
    openContextMenu(
      MORE.map((l) => ({ label: levelLabel(l), checked: l === level, action: () => onChange(l) })),
      r.left,
      r.bottom,
      { returnFocus: btn ?? undefined },
    );
  }
</script>

<span class="lv-picker" class:inherited bind:this={el}>
  <SegmentedControl
    {options}
    {value}
    onChange={choose}
    {label}
    size="sm"
    roving
    implied={inherited}
    impliedNote={inheritedNote}
  />
</span>

<style>
  .lv-picker {
    display: inline-flex;
    flex: none;
  }
  .lv-picker :global(.gs-segmented .gs-segmented__option) {
    min-width: 1.6em;
    padding: 0 var(--gs-space-0-5);
    font-size: var(--gs-font-size-xs);
    font-variant-numeric: tabular-nums;
  }
  /* A level of its own: the selected fill, bold and an accent bar under
     it, clearly stronger than an inherited one (a skin with its own
     pressed segment, a bevel or a gel, draws that instead) */
  .lv-picker :global(.gs-segmented__option[aria-pressed='true']) {
    font-weight: var(--gs-font-weight-semibold);
    box-shadow: inset 0 calc(-2 * var(--gs-border-width)) 0 var(--gs-link-fg);
  }
</style>
