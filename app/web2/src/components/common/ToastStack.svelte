<script lang="ts">
  import { toasts } from '@/state/toasts.svelte';
  import Toast from './Toast.svelte';
</script>

<div class="toast-container" aria-live="polite" aria-atomic="false">
  {#each toasts.active as t (t.id)}
    <Toast toast={t} />
  {/each}
</div>

<style>
  /* Placed in the display area (Workbench), at its bottom right: a toast
     never covers the panel, whichever side it is docked on. */
  .toast-container {
    position: absolute;
    right: var(--gs-toast-offset-right);
    bottom: var(--gs-toast-offset-bottom);
    display: flex;
    flex-direction: column;
    gap: var(--gs-space-1);
    z-index: var(--gs-z-toast);
    pointer-events: none;
    max-width: min(450px, calc(100% - 2 * var(--gs-toast-offset-right)));
  }
</style>
