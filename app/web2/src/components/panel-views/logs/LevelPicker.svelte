<script lang="ts">
  // A compact level control for the Levels drawer: 0 1 2 3 and 4+ as one
  // segmented row (each level named in its tooltip, "3 · Commands"); 4+
  // opens a menu of 4 to 9.  `level` null shows none chosen (a part with no
  // level of its own); `inherited` draws the chosen one faded (a class that
  // takes its part's level).
  import SegmentedControl from '@/components/ui/SegmentedControl.svelte';
  import { openContextMenu } from '@/components/common/ContextMenu.svelte';
  import { levelLabel } from '@/state/logSettings.svelte';

  interface Props {
    level: number | null;
    label: string; // the accessible name of the group ("Level for scsi_bus")
    inherited?: boolean;
    onChange: (level: number) => void;
  }
  let { level, label, inherited = false, onChange }: Props = $props();

  // The levels past 3, offered by 4+
  const MORE = [4, 5, 6, 7, 8, 9];
  let el = $state<HTMLElement | null>(null);

  const options = $derived([
    ...[0, 1, 2, 3].map((l) => ({ value: String(l), label: String(l), title: levelLabel(l) })),
    {
      value: 'more',
      label: level !== null && level >= 4 ? String(level) : '4+',
      title:
        level !== null && level >= 4
          ? `${levelLabel(level)} (click for more levels)`
          : 'More detail: levels 4 to 9',
    },
  ]);
  const value = $derived(level === null ? '' : level >= 4 ? 'more' : String(level));

  // A segment chosen: 0–3 set at once, 4+ asks which
  function choose(v: string): void {
    if (v !== 'more') {
      onChange(Number(v));
      return;
    }
    const r = (el ?? document.body).getBoundingClientRect();
    openContextMenu(
      MORE.map((l) => ({ label: levelLabel(l), checked: l === level, action: () => onChange(l) })),
      r.left,
      r.bottom,
    );
  }
</script>

<span class="lv-picker" class:inherited bind:this={el}>
  <SegmentedControl {options} {value} onChange={choose} {label} size="sm" />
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
  /* A level taken from the part: shown, but not as the class's own */
  .lv-picker.inherited :global(.gs-segmented__option[aria-pressed='true']) {
    background: transparent;
    color: var(--gs-accent);
    box-shadow: inset 0 0 0 var(--gs-border-width) var(--gs-accent);
  }
</style>
