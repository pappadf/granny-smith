<script lang="ts">
  import { onMount } from 'svelte';
  import type { DriveActivity } from '@/state/machine.svelte';
  import { readToken, onAppearanceChange } from '@/lib/tokens';
  import Icon from '@/components/common/Icon.svelte';
  import type { IconName } from '@/lib/icons';

  // The icon each drive shows in the icon style.
  const ICONS: Record<string, IconName> = { HD: 'hd', FD: 'floppy', CD: 'cd', CP: 'clock' };

  // A status-bar drive light: the drive's short name (HD, FD, CD, CP), dim
  // when idle and lit in the read or write colour.  A skin may switch the
  // look with --gs-statusbar-drive-style (text, icon or led), exposed as
  // data-style.  Legacy hooks: sb-item, sb-drive, drive-ico.
  interface Props {
    label: string;
    title: string;
    activity: DriveActivity;
    // Lit in the danger colour while true (the CP light: autosaves failing)
    failed?: boolean;
  }
  let { label, title, activity, failed = false }: Props = $props();

  let style = $state('text');
  // The skin's chosen style, read again when the skin changes.
  onMount(() => {
    const read = () => (style = readToken('--gs-statusbar-drive-style') || 'text');
    read();
    return onAppearanceChange(read);
  });
</script>

<div
  class="gs-drive gs-statusbar__item sb-item sb-drive"
  class:active-read={activity === 'read'}
  class:active-write={activity === 'write'}
  data-activity={activity}
  data-failed={failed ? 'true' : undefined}
  data-style={style}
  {title}
>
  {#if style === 'icon' && ICONS[label]}
    <Icon name={ICONS[label]} size="sm" class="gs-drive__glyph" />
    <span class="gs-drive__icon drive-ico gs-visually-hidden">{label}</span>
  {:else}
    <span class="gs-drive__icon drive-ico">{label}</span>
  {/if}
</div>

<style>
  .gs-drive {
    display: flex;
    align-items: center;
    padding: 0 var(--gs-space-2);
    opacity: var(--gs-statusbar-drive-idle-opacity);
    transition:
      opacity var(--gs-duration-fast),
      color var(--gs-duration-fast);
  }
  .gs-drive[data-activity='read'] {
    opacity: 1;
    color: var(--gs-statusbar-drive-read);
  }
  .gs-drive[data-activity='write'] {
    opacity: 1;
    color: var(--gs-statusbar-drive-write);
  }
  .gs-drive__icon {
    display: inline-block;
    font-family: var(--gs-font-mono);
    font-size: var(--gs-font-size-xs);
    font-weight: var(--gs-font-weight-semibold);
  }
  /* The led style: a lamp in place of the name (kept for screen readers). */
  /* The name stays for screen readers; the text itself is not drawn. */
  .gs-drive[data-style='led'] .gs-drive__icon {
    width: var(--gs-size-dot);
    height: var(--gs-size-dot);
    border-radius: var(--gs-radius-round);
    background: currentColor;
    overflow: hidden;
    font-size: 0;
  }
  .gs-drive[data-style='led'][data-activity='idle'] {
    color: var(--gs-text-subtle);
  }
  /* Failing (the CP light): after the idle rules, so it wins in every style. */
  .gs-drive[data-failed='true'][data-activity] {
    opacity: 1;
    color: var(--gs-danger-fg);
  }
</style>
