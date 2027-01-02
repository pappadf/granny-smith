<script lang="ts">
  import { askText, askConfirm } from '@/state/dialogs.svelte';
  import { validateName } from '@/components/panel-views/filesystem/RenameDialog.svelte';
  import Hint from '@/components/ui/Hint.svelte';
  import CollapsibleSection from '@/components/common/CollapsibleSection.svelte';
  import ImageRow from './ImageRow.svelte';
  import { openContextMenu, type ContextMenuItem } from '@/components/common/ContextMenu.svelte';
  import { CATEGORY_LABELS, iconForCategory } from '@/lib/iconForFsEntry';
  import { opfs } from '@/bus/opfs';
  import { pickAndUploadAs, acceptFilesIntoCategory } from '@/bus/upload';
  import {
    insertFloppy,
    detectFdDriveCount,
    ejectMedia,
    imageInUseUnder,
    usedByOtherTab,
    OTHER_TAB_REFUSAL,
    releaseAdvice,
    romInUseUnder,
    HD_UNMOUNT_REFUSAL,
    ROM_IN_USE_REFUSAL,
    mountImage,
    machineDevices,
    deviceLabel,
    fdDrivePresent,
    romIdentity,
    cardRomIdentity,
    convertImage,
    type MachineDevice,
  } from '@/bus/media';
  import { pathSize, pathExists, rmPath } from '@/bus/vfs';
  import { savedMacsNeeding, savedMacsText, saveWithoutEjected } from '@/bus/savedUse';
  import { moveRecentFile } from '@/state/recent.svelte';
  import { showNotification } from '@/state/toasts.svelte';
  import type { OpfsEntry, ImageCategory } from '@/bus/types';
  import { LARGE_IMPORT_BYTES, type MediaTypeId } from '@/lib/media';
  import { formatSize } from '@/lib/format';
  import { savedStateText, saveFiles, saveRawImage } from '@/bus/saveAttached';
  import { storedDmgName } from '@/bus/importImage';
  import { startActivity, endActivity, setActivityDetail } from '@/state/activity.svelte';
  import { machine } from '@/state/machine.svelte';
  import IconButton from '@/components/ui/IconButton.svelte';
  import {
    images,
    setMounted,
    isMounted as isPathMounted,
    mountBadge,
    bumpImagesRevision,
  } from '@/state/images.svelte';

  // Map the OpfsEntry category to the upload pipeline's MediaTypeId.
  // The only mismatch is 'cd' (here) vs 'cdrom' (media id).
  function mediaIdFor(cat: ImageCategory): MediaTypeId {
    return cat === 'cd' ? 'cdrom' : (cat as MediaTypeId);
  }

  interface Props {
    cat: ImageCategory;
    open: boolean;
    onToggle: () => void;
    onMountedChange?: () => void;
  }
  let { cat, open, onToggle, onMountedChange }: Props = $props();

  let entries = $state<OpfsEntry[]>([]);
  let loading = $state(false);

  async function refresh() {
    loading = true;
    try {
      entries = await opfs.scanImages(cat);
    } finally {
      loading = false;
    }
    void describeRoms();
  }

  // What each stored ROM is ("Macintosh IIci", "mdc_8_24"): ROMs are stored
  // under their checksum, which was all the list showed.  Asked once per
  // file and kept.
  let romDesc = $state<Record<string, string>>({});
  async function describeRoms() {
    if (cat !== 'rom' && cat !== 'vrom' && cat !== 'prom') return;
    for (const e of entries) {
      if (e.path in romDesc) continue;
      let desc = '';
      if (cat === 'rom') {
        const r = await romIdentity(e.path).catch(() => null);
        if (r) desc = r.name; // the ROM's name already carries its revision
      } else {
        const r = await cardRomIdentity(cat, e.path).catch(() => null);
        if (r) desc = r.cardId;
      }
      romDesc[e.path] = desc;
    }
  }

  // Re-scan when the section opens and whenever anything changes the image
  // store (images.revision): an upload from the Welcome page, the New
  // Machine dialog or the Filesystem tab would otherwise leave an open
  // section showing its old listing.  Closed sections are scanned too (one
  // directory listing): their header shows the count, which read 0 for a
  // section with images until it was opened.
  $effect(() => {
    void images.revision;
    void open;
    void refresh();
  });

  // Media of this category a drive holds from outside the store (a CD
  // inserted from an archive in /opfs/upload through the Filesystem tab):
  // listed too, so they can be ejected here.  Only Eject is offered: the
  // file is not the store's to rename or delete.
  const outside = $derived(
    Object.entries(images.mounted)
      .filter(([p, info]) => info.kind === cat && !entries.some((e) => e.path === p))
      .map(([p]): OpfsEntry => ({ name: p.split('/').pop() ?? p, path: p, kind: 'file' })),
  );

  // Where a medium from outside the store lies: the folder or archive that
  // holds it, as the row's description.
  function outsideDesc(entry: OpfsEntry): string {
    return `in ${entry.path.split('/').slice(-2, -1)[0] ?? ''}`;
  }

  // Mounted-state mirror, kept in state/images.svelte.ts. This view's own
  // insert/eject actions set it, and the core's floppy event clears a
  // floppy badge when the guest ejects the disk on its own.
  function isMounted(entry: OpfsEntry): boolean {
    return isPathMounted(entry.path);
  }

  // Removable media (floppy / CD) is "inserted" / "ejected"; a fixed hard
  // disk is "mounted" / "unmounted".
  const isRemovable = $derived(cat === 'fd' || cat === 'cd');

  async function onUploadClick(ev: MouseEvent) {
    ev.stopPropagation();
    // Category-strict picker: the user is in a specific category
    // section, so we won't auto-route to a different one if the file's
    // size happens to match another type.  No extension filter: the
    // category's validator identifies the file by content, and media come
    // with any name (.vrom, .dmg, .qcow2, no extension at all).
    await pickAndUploadAs(mediaIdFor(cat));
    await refresh();
  }

  // Drop target — accepts external file drops anywhere on the section.
  // Validates AS this category and rejects (with a toast) on mismatch.
  //
  // dragenter / dragleave fire when the pointer crosses into ANY
  // descendant of .drop-host (the header chevron, action button, each
  // row, etc.), so a naive boolean would flicker on/off as the user
  // dragged across the section. Use a depth counter and treat the
  // visible state as `depth > 0`.
  let dragDepth = $state(0);
  const dropActive = $derived(dragDepth > 0);

  function isFileDrag(ev: DragEvent): boolean {
    const types = ev.dataTransfer?.types;
    if (!types) return false;
    return Array.from(types).includes('Files');
  }

  function onDragEnter(ev: DragEvent) {
    if (!isFileDrag(ev)) return;
    ev.preventDefault();
    dragDepth++;
  }
  function onDragOver(ev: DragEvent) {
    if (!isFileDrag(ev)) return;
    ev.preventDefault();
    ev.dataTransfer!.dropEffect = 'copy';
  }
  function onDragLeave(ev: DragEvent) {
    if (!isFileDrag(ev)) return;
    if (dragDepth > 0) dragDepth--;
  }
  async function onDrop(ev: DragEvent) {
    dragDepth = 0;
    if (!ev.dataTransfer?.files?.length) return;
    ev.preventDefault();
    const files = Array.from(ev.dataTransfer.files);
    if (await acceptFilesIntoCategory(files, mediaIdFor(cat))) await refresh();
  }

  async function onRowContext(entry: OpfsEntry, ev: MouseEvent) {
    ev.preventDefault();
    // Its menu is closed until the operation on it finishes.
    if (images.busy[entry.path]) {
      openContextMenu(
        [{ label: images.busy[entry.path], disabled: true, action: () => {} }],
        ev.clientX,
        ev.clientY,
      );
      return;
    }
    const mounted = isMounted(entry);
    // A running machine's hard disk stays in, and its ROM stays where it is:
    // greyed, with the reason.
    const live = machine.status === 'running' || machine.status === 'paused';
    const pinnedDisk = live && cat === 'hd' && mounted;
    const pinnedRom = cat === 'rom' && live && (await romInUseUnder([entry.path])) !== null;
    if (outside.some((e) => e.path === entry.path)) {
      openContextMenu(
        [{ label: isRemovable ? 'Eject' : 'Unmount', action: () => unmount(entry) }],
        ev.clientX,
        ev.clientY,
      );
      return;
    }
    const elsewhere = (await usedByOtherTab([entry.path])) !== null;
    const items: ContextMenuItem[] = [];
    if (cat === 'fd' || cat === 'hd' || cat === 'cd') {
      const verb = isRemovable ? (mounted ? 'Eject' : 'Insert') : mounted ? 'Unmount' : 'Mount';
      items.push({
        label: verb,
        action: () => (mounted ? unmount(entry) : mount(entry)),
        ...(pinnedDisk ? { disabled: true, title: HD_UNMOUNT_REFUSAL } : {}),
      });
      // With several devices that take it, each one by name.
      const devices = !mounted && cat !== 'fd' ? await machineDevices(cat) : [];
      if (devices.length > 1)
        for (const d of devices)
          items.push({
            label: `${verb} into ${deviceLabel(d)}`,
            disabled: d.present,
            action: () => mount(entry, d),
          });
      // With several floppy drives, each one by number (as the badge names it).
      const drives = !mounted && cat === 'fd' ? await detectFdDriveCount(true) : 0;
      if (drives > 1)
        for (let d = 0; d < drives; d++)
          items.push({
            label: `Insert into drive ${d + 1}`,
            disabled: await fdDrivePresent(d),
            action: () => mount(entry, undefined, d),
          });
      items.push({ sep: true });
    }
    items.push({ label: 'Save to computer…', action: () => doDownload(entry) });
    if ((cat === 'hd' || cat === 'cd') && /\.dmg$/i.test(entry.name))
      items.push({ label: 'Export as raw image…', action: () => doDownloadRaw(entry) });
    if ((cat === 'hd' || cat === 'cd') && !/\.dmg$/i.test(entry.name) && !mounted)
      items.push({
        label: 'Compact (store as .dmg)',
        action: () => doCompact(entry),
        ...(elsewhere ? { disabled: true, title: OTHER_TAB_REFUSAL } : {}),
      });
    // The running ROM, or an image a machine (this tab's or another's) has
    // inserted or mounted, is not renamed or deleted: greyed, with the reason (refuseInUse says the
    // same when it is reached another way).
    const romPin = pinnedRom
      ? { disabled: true, title: ROM_IN_USE_REFUSAL }
      : elsewhere
        ? { disabled: true, title: OTHER_TAB_REFUSAL }
        : mounted
          ? {
              disabled: true,
              title: `In use by the machine. ${releaseAdvice(entry.path)}`,
            }
          : {};
    items.push({ label: 'Rename', action: () => doRename(entry), ...romPin });
    items.push({ label: 'Delete', action: () => doDelete(entry), danger: true, ...romPin });
    openContextMenu(items, ev.clientX, ev.clientY);
  }

  // Mount / insert and unmount / eject through the one attach helper
  // (bus/media.ts): a floppy into `drive` (by default the first empty drive
  // the machine has), a hard disk or a CD into `device`, or the running machine's first empty
  // device that takes it (find by bay role: the devices its configuration
  // built, on whatever bus).  Every result is checked; an unmount ejects from
  // where the mount put it.
  async function mount(entry: OpfsEntry, device?: MachineDevice, drive?: number) {
    const r =
      cat === 'fd'
        ? await insertFloppy(entry.path, null, drive)
        : await mountImage(cat === 'hd' ? 'hd' : 'cd', entry.path, device);
    if (!r.ok) {
      showNotification(
        `Couldn't ${isRemovable ? 'insert' : 'mount'} '${entry.name}': ${r.reason}`,
        r.full ? 'warning' : 'error',
      );
      return;
    }
    setMounted(entry.path, r.mount);
    showNotification(`${isRemovable ? 'Inserted' : 'Mounted'} '${entry.name}'`, 'info');
    onMountedChange?.();
  }

  async function unmount(entry: OpfsEntry) {
    if (!images.mounted[entry.path]) return;
    if (cat === 'hd' && (machine.status === 'running' || machine.status === 'paused')) {
      showNotification(`Can't unmount '${entry.name}'. ${HD_UNMOUNT_REFUSAL}.`, 'warning');
      return;
    }
    // A floppy in a running (or paused) machine is one the Mac has mounted:
    // pulling it out here loses what the Mac has not yet written to it, and
    // the Mac goes on showing it.  Asked first.
    if (cat === 'fd' && (machine.status === 'running' || machine.status === 'paused')) {
      // A Lisa (its segment MMU) is no Mac, and has no ⌘E.
      const lisa = machine.mmuKind === 'lisa_segment';
      const who = lisa ? 'Lisa' : 'Mac';
      const how = lisa
        ? 'eject it in the Lisa'
        : 'eject it in the Mac (drag it to the Trash or press ⌘E)';
      const ok = await askConfirm({
        title: 'Eject',
        message: `The ${who} may be using '${entry.name}'. Ejecting it here pulls it out of the drive: anything the ${who} has not yet written to it is lost, and the ${who} may go on showing the disk. To eject it safely, ${how}.`,
        confirmText: 'Eject',
        danger: true,
      });
      if (!ok) return;
    }
    // Where it is now: the Mac may have ejected it while the question was up.
    const where = images.mounted[entry.path];
    if (!where) return;
    const r = await ejectMedia(where);
    if (!r.ok) {
      showNotification(
        `Couldn't ${isRemovable ? 'eject' : 'unmount'} '${entry.name}': ${r.reason}`,
        'error',
      );
      return;
    }
    setMounted(entry.path, null);
    showNotification(`${isRemovable ? 'Ejected' : 'Unmounted'} '${entry.name}'`, 'info');
    onMountedChange?.();
  }

  // How far a save is, in the status bar.
  function showProgress(done: number, total: number) {
    if (total > 0) setActivityDetail(`${Math.round((100 * done) / total)} %`);
  }

  async function doDownload(entry: OpfsEntry) {
    startActivity(entry.name, 'Saving');
    try {
      const r = await saveFiles([entry.path], undefined, showProgress);
      if (r.failures.length)
        showNotification(
          `Could not save '${entry.name}'${r.firstError ? `: ${r.firstError}` : ''}`,
          'error',
        );
      else if (savedStateText(r))
        showNotification(`Saving '${entry.name}'${savedStateText(r)}`, 'info');
    } finally {
      endActivity();
    }
  }

  async function doDownloadRaw(entry: OpfsEntry) {
    startActivity(entry.name, 'Saving');
    try {
      const r = await saveRawImage(entry.path, showProgress);
      if (r.ok)
        showNotification(
          `Exported '${entry.name}' as a raw image${r.live ? savedStateText({ live: [entry.name], ejected: [] }) : ''}`,
          'info',
        );
      else if (r.error !== 'cancelled')
        showNotification(`Could not export '${entry.name}' as a raw image: ${r.error}`, 'error');
    } finally {
      endActivity();
    }
  }

  // Store a raw image the compact way: convert it to a UDIF beside it (the
  // core checks the result decodes to the same bytes), then remove the raw
  // file.  A saved state that used the raw file by name no longer finds it,
  // so the user is asked first.
  async function doCompact(entry: OpfsEntry) {
    const size = await pathSize(entry.path);
    if (size !== null && size <= LARGE_IMPORT_BYTES) {
      showNotification(`'${entry.name}' is small already`, 'info');
      return;
    }
    const ok = await askConfirm({
      title: 'Compact image',
      message: `Store '${entry.name}' compressed as a .dmg and remove the raw file? Saved states that use this disk will no longer find it.`,
      confirmText: 'Compact',
    });
    if (!ok || (await refuseInUse(entry, 'compact'))) return;
    const dir = entry.path.replace(/\/[^/]+$/, '');
    let dest = `${dir}/${storedDmgName(entry.name)}`;
    for (let i = 2; await pathExists(dest); i++)
      dest = `${dir}/${storedDmgName(entry.name).replace(/\.dmg$/, `_${i}.dmg`)}`;
    startActivity(entry.name, 'Compacting');
    images.busy[entry.path] = 'Compacting…';
    images.busy[dest] = 'Being written…';
    try {
      const r = await convertImage(entry.path, dest, (done, total) => {
        if (total <= 0) return;
        const pct = `${Math.round((100 * done) / total)} %`;
        images.busy[entry.path] = `Compacting · ${pct}`;
        setActivityDetail(pct);
      });
      if (typeof r === 'string') {
        showNotification(`Could not compact '${entry.name}': ${r}`, 'error');
        return;
      }
      // A machine may have taken the raw file meanwhile (New Machine, another
      // tab): it keeps it, and the copy goes.
      if (await refuseInUse(entry, 'compact')) {
        await rmPath(dest);
        return;
      }
      const st = r;
      await rmPath(entry.path);
      moveRecentFile(entry.path, dest);
      showNotification(
        `'${entry.name}' compacted: ${formatSize(st.bytes_in ?? size ?? 0)} disk in ${formatSize(st.stored_bytes ?? 0)}`,
        'info',
      );
    } finally {
      delete images.busy[entry.path];
      delete images.busy[dest];
      endActivity();
      // This view may be gone by now: whichever shows the images re-reads them
      bumpImagesRevision();
    }
  }

  // A mounted image keeps its name and its file: the machine reads and writes
  // it by path, and its checkpoints name it, so a rename or delete under it
  // made every later checkpoint, Save State and Resume fail.
  async function refuseInUse(entry: OpfsEntry, what: string): Promise<boolean> {
    if (await romInUseUnder([entry.path])) {
      showNotification(`Can't ${what} '${entry.name}'. ${ROM_IN_USE_REFUSAL}.`, 'warning');
      return true;
    }
    if (await usedByOtherTab([entry.path])) {
      showNotification(`Can't ${what} '${entry.name}'. ${OTHER_TAB_REFUSAL}.`, 'warning');
      return true;
    }
    if (!(await imageInUseUnder([entry.path]))) return false;
    showNotification(
      `Can't ${what} '${entry.name}' while the machine is using it. ${releaseAdvice(entry.path)}.`,
      'warning',
    );
    return true;
  }

  async function doRename(entry: OpfsEntry) {
    if (await refuseInUse(entry, 'rename')) return;
    const next = await askText({
      title: 'Rename',
      label: 'New name',
      initial: entry.name,
      submitText: 'Rename',
      validate: (v) =>
        validateName(v) ||
        (v !== entry.name && entries.some((e) => e.name === v) ? `'${v}' already exists` : ''),
    });
    if (!next || next === entry.name) return;
    // Asked again: the machine may have taken the image while the dialog was open.
    if (await refuseInUse(entry, 'rename')) return;
    const savedMacs = savedMacsText(await savedMacsNeeding([entry.path]), 'renamed');
    if (
      savedMacs &&
      !(await askConfirm({
        title: 'Rename',
        message: `Rename '${entry.name}'?${savedMacs}`,
        confirmText: 'Rename',
        danger: true,
      }))
    )
      return;
    await saveWithoutEjected();
    try {
      await opfs.rename(entry.path, next);
      await refresh();
      bumpImagesRevision();
      showNotification(`Renamed to '${next}'`, 'info');
    } catch (err) {
      showNotification(`Rename failed: ${err instanceof Error ? err.message : err}`, 'error');
    }
  }

  async function doDelete(entry: OpfsEntry) {
    if (await refuseInUse(entry, 'delete')) return;
    const ok = await askConfirm({
      title: 'Delete',
      message: `Delete '${entry.name}'?${savedMacsText(await savedMacsNeeding([entry.path]), 'deleted')}`,
      confirmText: 'Delete',
      danger: true,
    });
    if (!ok || (await refuseInUse(entry, 'delete'))) return;
    await saveWithoutEjected();
    try {
      await opfs.delete(entry.path);
      await refresh();
      bumpImagesRevision();
      showNotification(`Deleted '${entry.name}'`, 'info');
    } catch {
      showNotification('Delete failed', 'error');
    }
  }
</script>

<!-- svelte-ignore a11y_no_static_element_interactions -->
<div
  class="drop-host"
  class:drop-active={dropActive}
  ondragenter={onDragEnter}
  ondragover={onDragOver}
  ondragleave={onDragLeave}
  ondrop={onDrop}
>
  <CollapsibleSection
    title={CATEGORY_LABELS[cat]}
    {open}
    {onToggle}
    count={entries.length + outside.length}
  >
    {#snippet actions()}
      <IconButton
        class="upload-btn"
        icon="upload"
        iconSize="md"
        tone="panel"
        rest="faded"
        label="Add {CATEGORY_LABELS[cat]} image"
        onclick={onUploadClick}
      />
    {/snippet}
    {#if loading && entries.length === 0}
      <Hint class="empty" inset="list">Loading…</Hint>
    {:else if entries.length === 0 && outside.length === 0}
      <Hint class="empty" inset="list">
        No {CATEGORY_LABELS[cat]} images. Drop a file here, or use the add button.
      </Hint>
    {:else}
      {#each entries as entry (entry.path)}
        <ImageRow
          name={entry.name}
          desc={romDesc[entry.path] || undefined}
          icon={iconForCategory(cat)}
          badge={images.busy[entry.path] ?? mountBadge(entry.path)}
          onContextMenu={(ev) => onRowContext(entry, ev)}
        />
      {/each}
      {#each outside as entry (entry.path)}
        <ImageRow
          name={entry.name}
          desc={outsideDesc(entry)}
          icon={iconForCategory(cat)}
          badge={mountBadge(entry.path)}
          onContextMenu={(ev) => onRowContext(entry, ev)}
        />
      {/each}
    {/if}
  </CollapsibleSection>
</div>

<style>
  /* Always-visible action affordance — drag-and-drop is the slick
     path but click-to-upload still matters for touch / accessibility,
     so the button shouldn't be hover-gated. Muted by default so it
     doesn't compete with the section title; brightens on hover. */
  /* Drop-target affordance — subtle inset border while a file is
     being dragged over the section so the user sees which category
     will accept the drop. */
  .drop-host {
    transition: background var(--gs-duration-instant) var(--gs-ease-out);
  }
  .drop-host.drop-active {
    background: var(--gs-drop-bg);
    outline: 1px dashed var(--gs-drop-border);
    outline-offset: -2px;
  }
</style>
