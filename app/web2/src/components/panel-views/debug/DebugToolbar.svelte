<script lang="ts">
  import Toolbar from '@/components/ui/Toolbar.svelte';
  import IconButton from '@/components/ui/IconButton.svelte';
  import { machine } from '@/state/machine.svelte';
  import { continueExec, pauseExec, stepInto, stepOver, stopMachine, restart } from '@/bus/debug';
  import { confirmThen } from '@/state/powerConfirm';

  const isRunning = $derived(machine.status === 'running');
  const isPaused = $derived(machine.status === 'paused');
  // A machine that switched itself off executes nothing until Restart.
  const stepDisabled = $derived(!isPaused || machine.poweredOff);
  // Continue, Stop and Restart need a machine.
  const noMachine = $derived(!isRunning && !isPaused);

  async function onContinueOrPause() {
    if (isRunning) await pauseExec();
    else await continueExec();
  }
</script>

<Toolbar class="debug-toolbar" variant="inline" label="Debug actions">
  {#if isRunning}
    <IconButton
      class="tb-btn"
      tone="panel"
      icon="pause"
      iconSize="md"
      label="Pause"
      onclick={onContinueOrPause}
    />
  {:else}
    <IconButton
      class="tb-btn"
      tone="panel"
      icon="play"
      iconSize="md"
      label="Continue"
      disabled={noMachine || machine.poweredOff}
      onclick={onContinueOrPause}
    />
  {/if}
  <IconButton
    class="tb-btn"
    tone="panel"
    icon="step-into"
    iconSize="md"
    label="Step Into"
    disabled={stepDisabled}
    onclick={() => stepInto(1)}
  />
  <IconButton
    class="tb-btn"
    tone="panel"
    icon="step-over"
    iconSize="md"
    label="Step Over"
    disabled={stepDisabled}
    onclick={() => stepOver()}
  />
  <IconButton
    class="tb-btn"
    tone="panel"
    icon="stop"
    iconSize="md"
    label="Stop"
    disabled={noMachine}
    onclick={() => void confirmThen('shutdown', stopMachine)}
  />
  <IconButton
    class="tb-btn"
    tone="panel"
    icon="restart"
    iconSize="md"
    label="Restart"
    disabled={noMachine}
    onclick={() => void confirmThen('restart', restart)}
  />
</Toolbar>
