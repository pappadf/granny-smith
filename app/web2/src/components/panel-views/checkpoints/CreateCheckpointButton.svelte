<script lang="ts" module>
  import { saveLabelledCheckpoint } from '@/bus/checkpoint';
  import { opfs } from '@/bus/opfs';
  import { getOrCreateMachine, nowStamp } from '@/lib/machineId';
  import { CHECKPOINT_DIR, SAVED_CHECKPOINT_DIR } from '@/lib/opfsPaths';
  import { startActivity, endActivity } from '@/state/activity.svelte';
  import { machine } from '@/state/machine.svelte';
  import { showNotification } from '@/state/toasts.svelte';
  import { checkpointsView } from './checkpointsViewState.svelte';
  import { formatLocalStamp } from '@/lib/checkpointMeta';

  // Save a checkpoint of the running machine (also the panel header's
  // overflow menu's "Create Checkpoint"): a self-contained copy of the whole
  // machine, disks included, in a directory of its own under
  // SAVED_CHECKPOINT_DIR, listed in the panel next to the machines' own
  // background checkpoints.  Not checkpoint.snapshot, which only refreshes
  // the machine's single background checkpoint and keeps no second point in
  // time.
  // One at a time: a second click while one is being saved does nothing.
  let creating = $state(false);

  export async function createCheckpoint(): Promise<void> {
    if (creating) return;
    if (machine.status !== 'running' && machine.status !== 'paused') {
      showNotification('Start a machine before creating a checkpoint', 'warning');
      return;
    }
    const label = autoLabel();
    const me = getOrCreateMachine();
    const dir = `${SAVED_CHECKPOINT_DIR}/${me.id}-${nowStamp()}`;
    creating = true;
    startActivity(label, 'Saving');
    try {
      // The machine's own checkpoint (its autosave), then the copy in dir.
      const saved = await saveLabelledCheckpoint(label, SAVED_CHECKPOINT_DIR, dir);
      if (!saved.ok) {
        showNotification(
          saved.reason === undefined
            ? 'Checkpoint creation failed'
            : `Checkpoint creation failed: ${saved.reason}`,
          'error',
        );
        return;
      }
      // The machine's own manifest (model, RAM, build, images), labelled.
      const own =
        (await opfs.readJson<Record<string, unknown>>(
          `${CHECKPOINT_DIR}/${me.id}-${me.created}/manifest.json`,
        )) ?? {};
      await opfs.writeJson(`${dir}/manifest.json`, { ...own, label, saved: true });
      showNotification(`Checkpoint '${label}' created`, 'info');
      await checkpointsView.refresh?.();
    } catch {
      showNotification('Checkpoint creation failed', 'error');
    } finally {
      creating = false;
      endActivity();
    }
  }

  // To the second, so checkpoints made within one minute do not share a name.
  function autoLabel(): string {
    return `Checkpoint ${formatLocalStamp(new Date(), true)}`;
  }
</script>

<script lang="ts">
  import Button from '@/components/ui/Button.svelte';
</script>

<Button
  class="action-btn"
  disabled={creating}
  onclick={createCheckpoint}
  title="Save a checkpoint of the current machine"
>
  Create Checkpoint
</Button>
