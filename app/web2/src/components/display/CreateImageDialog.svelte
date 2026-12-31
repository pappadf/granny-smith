<script lang="ts">
  import { untrack } from 'svelte';
  import Modal from '@/components/common/Modal.svelte';
  import Button from '@/components/ui/Button.svelte';
  import Hint from '@/components/ui/Hint.svelte';
  import RadioGroup from '@/components/ui/RadioGroup.svelte';
  import Field from '@/components/ui/Field.svelte';
  import TextInput from '@/components/ui/TextInput.svelte';
  import { createBlankImage } from '@/bus/media';
  import { uniquePath } from '@/bus/vfs';
  import { blankDiskDefaultName, safeFileName } from '@/lib/fileName';
  import type { BlankDisk } from '@/bus/profile';
  import { floppyFitRefusal } from '@/lib/media';
  import { FD_DIR, HD_DIR } from '@/lib/opfsPaths';

  interface Props {
    open: boolean;
    /** 'hd' creates a blank hard disk; 'fd' creates a blank floppy. */
    kind: 'hd' | 'fd';
    /**
     * For kind==='hd': the blank disks the target device's bus takes, from
     * the machine's storage tree (bus/profile.ts StorageBus.blank_disks) --
     * the core knows each bus's image format and sizes.
     */
    disks?: BlankDisk[];
    /** For kind==='fd': the drive's type in the machine's profile ("400k",
     *  "800k", "hd"); only the sizes it reads are offered. */
    drive?: string;
    onClose: () => void;
    /** Called with the bare filename of the newly created image. */
    onCreated: (name: string) => void;
  }
  let { open, kind, disks = [], drive = '', onClose, onCreated }: Props = $props();

  let diskIndex = $state(0); // the chosen entry of `disks`
  // The blank floppies: files.create's size, its bytes and its layout.
  const FLOPPIES = [
    { value: '400K', bytes: 400 * 1024, layout: 'gcr400', label: '400 KB (single-sided)' },
    { value: '800K', bytes: 800 * 1024, layout: 'gcr800', label: '800 KB (double density)' },
    { value: '1440K', bytes: 1440 * 1024, layout: 'mfm1440', label: '1.4 MB (high density)' },
  ];
  // Those the drive reads; 400 KB only where nothing larger fits.
  const floppies = $derived.by(() => {
    const fit = FLOPPIES.filter((f) => !floppyFitRefusal(f.layout, drive));
    return fit.length > 1 ? fit.filter((f) => f.value !== '400K') : fit;
  });
  let fdSize = $state('800K');
  let creating = $state(false);
  let error = $state('');

  // A new list (another device) starts at its first size.
  $effect(() => {
    void disks;
    diskIndex = 0;
  });
  // A drive is never left asking for a size it does not read.
  $effect(() => {
    if (!floppies.some((f) => f.value === fdSize)) fdSize = floppies[0].value;
  });

  // The disk's name (decision 28): prefilled with a readable default for
  // the chosen size ("Untitled 20 MB"), which follows the size until the
  // user types their own.  The stored file is this name plus the format's
  // extension, made OPFS-safe and unique in its folder ("Untitled 20 MB
  // 2.dmg", the Finder's scheme).
  const defaultName = $derived(
    kind === 'hd'
      ? disks[diskIndex]
        ? blankDiskDefaultName(disks[diskIndex].size, disks[diskIndex].label)
        : 'Untitled'
      : blankDiskDefaultName(FLOPPIES.find((f) => f.value === fdSize)!.bytes),
  );
  let name = $state('');
  let nameEdited = $state(false);
  $effect(() => {
    if (!nameEdited) name = defaultName;
  });
  // Each opening starts from the default again (the size the dialog opens
  // at is read, not followed: a size change keeps a typed name).
  $effect(() => {
    if (open)
      untrack(() => {
        nameEdited = false;
        name = defaultName;
      });
  });
  // The stored file's name: the typed name (its extension, if typed too,
  // not doubled) plus the format's.
  function fileName(ext: string): string {
    let stem = name.trim();
    if (stem.toLowerCase().endsWith(ext.toLowerCase())) stem = stem.slice(0, -ext.length);
    return `${safeFileName(stem.trim(), defaultName)}${ext}`;
  }
  const nameError = $derived(
    name.includes('/') || name.includes('\\') ? 'A name cannot contain slashes' : '',
  );

  async function create() {
    error = '';
    creating = true;
    try {
      let res: true | string;
      let path: string;
      if (kind === 'hd') {
        const disk = disks[diskIndex];
        if (!disk) {
          error = 'This device takes no hard disk.';
          return;
        }
        path = (await uniquePath(HD_DIR, fileName(disk.ext))).path;
        res = await createBlankImage(disk, path);
      } else {
        path = (await uniquePath(FD_DIR, fileName('.dsk'))).path;
        res = await createBlankImage({ kind: 'floppy', size: fdSize }, path);
      }
      if (res !== true) {
        error = `Failed to create the disk image: ${res}`;
        return;
      }
      onCreated(path.slice(path.lastIndexOf('/') + 1));
    } finally {
      creating = false;
    }
  }
</script>

<Modal {open} title={kind === 'hd' ? 'Create Blank Hard Disk' : 'Create Blank Floppy'} {onClose}>
  <div class="dlg-body">
    {#if kind === 'hd'}
      <Hint class="dlg-help">Choose a size for the new hard disk image.</Hint>
      {#if disks.length === 0}
        <Hint as="div" tone="error" class="dlg-error">This device takes no hard disk.</Hint>
      {:else}
        <RadioGroup
          name="hd-size"
          label="Hard disk size"
          bind:value={diskIndex}
          options={disks.map((d, i) => ({ value: i, label: d.label }))}
        />
      {/if}
    {:else}
      <Hint class="dlg-help">Choose a capacity for the new (unformatted) floppy image.</Hint>
      <RadioGroup
        name="fd-density"
        label="Floppy capacity"
        bind:value={fdSize}
        options={floppies.map(({ value, label }) => ({ value, label }))}
      />
    {/if}
    <Field label="Name" for="create-image-name" stacked class="dlg-name" error={nameError}>
      <TextInput
        id="create-image-name"
        size="lg"
        bind:value={name}
        invalid={!!nameError}
        oninput={() => (nameEdited = true)}
      />
    </Field>
    {#if error}<Hint as="div" tone="error" class="dlg-error">{error}</Hint>{/if}
  </div>

  {#snippet actions()}
    <Button size="lg" onclick={onClose} disabled={creating}>Cancel</Button>
    <Button
      size="lg"
      variant="primary"
      onclick={create}
      busy={creating}
      disabled={creating || !!nameError || (kind === 'hd' && disks.length === 0)}
    >
      {creating ? 'Creating…' : 'Create'}
    </Button>
  {/snippet}
</Modal>

<style>
  .dlg-body :global(.dlg-help) {
    margin: 0 0 var(--gs-space-3) 0;
  }
  .dlg-body :global(.dlg-name) {
    margin-top: var(--gs-space-3);
  }
  .dlg-body :global(.dlg-error) {
    margin-top: var(--gs-space-3);
  }
</style>
