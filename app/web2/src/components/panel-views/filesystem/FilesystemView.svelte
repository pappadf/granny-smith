<script lang="ts">
  import { onMount, untrack } from 'svelte';
  import Tree, { type TreeNode, type SelectMods } from '@/components/common/Tree.svelte';
  import { openContextMenu, type ContextMenuItem } from '@/components/common/ContextMenu.svelte';
  import RenameDialog from './RenameDialog.svelte';
  import ConfirmDialog from '@/components/dialogs/ConfirmDialog.svelte';
  import { opfs } from '@/bus/opfs';
  import { clearRemoteCache } from '@/bus/remoteAfp';
  import { listDir, makeDir, uniquePath } from '@/bus/vfs';
  import { acceptFilesRaw } from '@/bus/upload';
  import {
    adSidecarPath,
    copyOutOfImage,
    moveItems,
    deleteItems,
    downloadMacBinary,
    unpackArchive,
    type BulkResult,
    type ProgressFn,
  } from '@/bus/fsOps';
  import { saveFiles, saveRawImage } from '@/bus/saveAttached';
  import { isExpandable, isInImageSpace, listViaVfs } from '@/lib/diskImage';
  import {
    mountImage,
    insertFloppy,
    imageInUseUnder,
    usedByOtherTab,
    OTHER_TAB_REFUSAL,
    releaseAdvice,
    romInUseUnder,
    ROM_IN_USE_REFUSAL,
    pathsInUse,
    machineCreated,
    identifyFloppy,
    validateMedium,
  } from '@/bus/media';
  import {
    CD_DIR,
    CHECKPOINT_DIR,
    FDHD_DIR,
    FD_DIR,
    HD_DIR,
    PROMS_DIR,
    ROMS_DIR,
    SAVED_CHECKPOINT_DIR,
    SCRATCH_DIR,
    UPLOAD_DIR,
    VROMS_DIR,
    AFP_REMOTE_DIR,
  } from '@/lib/opfsPaths';
  import { askConfirm } from '@/state/dialogs.svelte';
  import { savedMacsNeeding, savedMacsText, saveWithoutEjected } from '@/bus/savedUse';
  import { heldByAnotherTab } from '@/lib/machineId';
  import { showNotification } from '@/state/toasts.svelte';
  import { exportActionState, openExportDialog, probeExportSupport } from '@/recorder/mp4Export';
  import { mp4Export } from '@/state/mp4Export.svelte';
  import { images, bumpImagesRevision, busyUnder, setMounted } from '@/state/images.svelte';
  import { machine } from '@/state/machine.svelte';
  import { startActivity, endActivity, setActivityDetail } from '@/state/activity.svelte';
  import {
    filesystem,
    toggleFsExpanded,
    setFsExpanded,
    setFsDragSource,
    selectOnly,
    toggleSelected,
    setFsSelection,
    clearFsSelection,
    opfsTreePath,
  } from '@/state/filesystem.svelte';
  import { iconForFsEntry } from '@/lib/iconForFsEntry';
  import { formatMtime } from '@/lib/fileInfo';
  import { fileSizeCell } from '@/lib/format';
  import type { OpfsEntry } from '@/bus/types';
  import { pathIsAncestorOrSelf, pathKey, pathKeyToArray } from '@/lib/treePath';

  const DRAG_MIME = 'application/x-gs-tree-path';

  // The folders the app itself keeps things in.  Moving or renaming one
  // emptied the Images tab (it lists these by path) or left half a copy
  // behind; deleting one removed a whole store.  Their contents can still be
  // moved, renamed and deleted.
  const APP_FOLDERS = new Set([
    '/opfs/images',
    ROMS_DIR,
    VROMS_DIR,
    PROMS_DIR,
    FD_DIR,
    FDHD_DIR,
    HD_DIR,
    CD_DIR,
    CHECKPOINT_DIR,
    SAVED_CHECKPOINT_DIR,
    UPLOAD_DIR,
    SCRATCH_DIR,
    '/opfs/shared',
    '/opfs/recordings',
    AFP_REMOTE_DIR,
  ]);

  // Whether `paths` may be renamed, moved or deleted (`verb`); when not, the
  // user is told why.  An app folder is refused, and so is anything that is
  // or holds an image the running machine is using: the machine keeps
  // writing to that path, so a change under it made every later
  // checkpoint, Save State and Resume fail.
  async function refuseChange(paths: string[], verb: string): Promise<boolean> {
    // The file server keeps open files in it, and an index of all the rest
    if (paths.some((p) => p.startsWith(`${AFP_REMOTE_DIR}/`))) {
      showNotification(
        `Can't ${verb} what the Internet Archive server keeps. To free the space, delete '${AFP_REMOTE_DIR}' itself.`,
        'warning',
      );
      return true;
    }
    const folder = paths.find((p) => APP_FOLDERS.has(p));
    if (folder) {
      showNotification(
        folder === AFP_REMOTE_DIR
          ? `Can't ${verb} '${folder}': the app keeps its files there.`
          : `Can't ${verb} '${folder}': the app keeps its files there. Its contents can be changed.`,
        'warning',
      );
      return true;
    }
    const rom = await romInUseUnder(paths);
    if (rom) {
      showNotification(
        `Can't ${verb} '${rom.split('/').pop()}'. ${ROM_IN_USE_REFUSAL}.`,
        'warning',
      );
      return true;
    }
    const busy = busyUnder(paths);
    if (busy) {
      showNotification(
        `Can't ${verb} '${busy.split('/').pop()}' while it is being compacted`,
        'warning',
      );
      return true;
    }
    const elsewhere = await usedByOtherTab(paths);
    if (elsewhere) {
      showNotification(
        `Can't ${verb} '${elsewhere.split('/').pop()}'. ${OTHER_TAB_REFUSAL}.`,
        'warning',
      );
      return true;
    }
    // A machine's saved state, its directory or a file of it
    for (const p of paths) {
      if (!p.startsWith(`${CHECKPOINT_DIR}/`)) continue;
      const dir = p.slice(CHECKPOINT_DIR.length + 1).split('/')[0];
      if (!(await heldByAnotherTab(dir))) continue;
      showNotification(
        `Can't ${verb} '${p.split('/').pop()}'. ${OTHER_TAB_REFUSAL}.`,
        'warning',
      );
      return true;
    }
    const used = await imageInUseUnder(paths);
    if (used) {
      showNotification(
        `Can't ${verb} '${used.split('/').pop()}' while the machine is using it. ${releaseAdvice(used)}.`,
        'warning',
      );
      return true;
    }
    return false;
  }

  // Asks before a rename or a move takes files from a saved Mac; true to go on.
  async function confirmForSavedMacs(paths: string[], verb: 'rename' | 'move'): Promise<boolean> {
    const savedMacs = savedMacsText(await savedMacsNeeding(paths), `${verb}d`);
    if (!savedMacs) return true;
    const what = paths.length === 1 ? `'${paths[0].split('/').pop()}'` : `${paths.length} items`;
    const label = verb === 'rename' ? 'Rename' : 'Move';
    return askConfirm({
      title: label,
      message: `${label} ${what}?${savedMacs}`,
      confirmText: label,
      danger: true,
    });
  }

  // Cache: pathKey → loaded children. Cleared on user-initiated mutations.
  const childrenCache = $state<Record<string, TreeNode[]>>({});

  // Path arrays of the node(s) currently being dragged — one, or the whole
  // multi-selection. Kept verbatim (not re-derived from the space-joined
  // pathKey) because in-image names routinely contain spaces, which would
  // corrupt the path and the copy-vs-move drop effect.
  let draggedPaths: string[][] | null = null;

  // /opfs is the root.
  let rootNodes = $state<TreeNode[]>([
    { id: '/opfs', label: '/opfs', icon: 'folder', draggable: false },
  ]);

  let dropTargetKey = $state<string | null>(null);
  let renameOpen = $state(false);
  let renameTarget = $state<string | null>(null);

  // Delete-confirmation dialog state.
  let confirmOpen = $state(false);
  let confirmMessage = $state('');
  let pendingDelete = $state<string[][]>([]);

  // Bumped by refresh() to remount the tree after a mutation. The Tree
  // shares childrenCache (below), so a remount re-reads whatever keys we
  // invalidated and leaves untouched ones cached.
  let treeKey = $state(0);

  // OPFS files listed with an AppleDouble "._" sidecar beside them: Mac files
  // whose resource fork and Finder info are there (Save as MacBinary).
  // eslint-disable-next-line svelte/prefer-svelte-reactivity -- read by the menu only
  const sidecarOf = new Set<string>();

  function entriesToNodes(entries: OpfsEntry[]): TreeNode[] {
    // Hide AppleDouble sidecars ("._<name>") whose data file is present in the
    // same listing: the pair is one logical Mac file. An orphaned "._x" (no
    // sibling "x") stays visible so it can be cleaned up.
    const present = new Set(entries.map((e) => e.name));
    for (const e of entries)
      if (e.name.startsWith('._') && present.has(e.name.slice(2)))
        sidecarOf.add(e.path.replace(/\/\._([^/]*)$/, '/$1'));
    return (
      entries
        .filter((e) => !(e.name.startsWith('._') && present.has(e.name.slice(2))))
        // The importer's scratch area: files on their way somewhere else, each
        // tab's in a folder of its own while it lives (bus/scratch.ts).
        .filter((e) => e.path !== SCRATCH_DIR)
        .slice()
        .sort((a, b) => {
          if (a.kind !== b.kind) return a.kind === 'directory' ? -1 : 1;
          return a.name.localeCompare(b.name);
        })
        .map((e) => {
          // A file the core recognises as an image or archive is expandable --
          // at any depth: expanding it lists its partitions or members via
          // the VFS.  One it left unknown (a compressed archive member) is
          // offered too, and expanding it asks the core first (listDir).
          // A file inside one with a resource fork opens to its resources.
          const expandableFile =
            e.kind === 'file' &&
            (e.expandable === true || e.expandable === null || (e.rsrcSize ?? 0) > 0);
          // A Mac file's size counts its resource fork too
          const sizeCell =
            e.kind === 'file' && e.size !== undefined ? fileSizeCell(e.size, e.rsrcSize) : null;
          return {
            id: e.path,
            label: e.name,
            icon: iconForFsEntry(e),
            leaf: e.kind === 'file' && !expandableFile,
            // Keep the true kind: `leaf` is repurposed for expandable files, so
            // it can't tell us whether a node is downloadable / needs -r.
            kind: e.kind,
            // Every entry is draggable. An OPFS node moves; a node inside a
            // (read-only) image is instead copied out to the drop target.
            draggable: true,
            // Size and Date modified; a directory has no size, and an unknown
            // date (0) is blank.
            columns: [sizeCell?.text ?? '', formatMtime(e.mtime ?? 0)],
            columnTitles: [sizeCell?.title],
          };
        })
    );
  }

  // Why a folder or image could not be listed, by its pathKey: shown once,
  // in place of "(empty)" under the node.  A toast here fired again on every
  // tree rebuild (an add in the Images tab, a delete, an unpack elsewhere)
  // while the node stayed open.
  const listErrors = $state<Record<string, string>>({});

  async function loadChildren(path: string[]): Promise<TreeNode[]> {
    const dir = path[path.length - 1];
    const k = pathKey(path);
    if (childrenCache[k]) return childrenCache[k];
    let entries;
    try {
      entries = await listDir(dir);
    } catch (err) {
      // Not cached here: the tree keeps the empty answer for this mount
      // only, and any rebuild, mount or eject lists the node again (an image
      // expanded before the module was ready is not pinned empty).
      listErrors[k] = listErrorText(err instanceof Error ? err.message : String(err));
      return [];
    }
    delete listErrors[k];
    const nodes = entriesToNodes(entries);
    childrenCache[k] = nodes;
    return nodes;
  }

  // A listing failure in plain words, for the row under the node.
  function listErrorText(raw: string): string {
    // The image is attached writable: the core will not serve its stale base
    // (image_vfs.c, mount_busy).
    if (/resource busy/i.test(raw))
      return 'In use by the running machine: eject or unmount it to look inside';
    // A partition with no file system the core reads (a driver, the map).
    if (/not a directory/i.test(raw)) return 'No file system Granny Smith can read';
    // The core's reason without its call prefix and the path the row names.
    return raw.replace(/^files\.list: cannot open directory '[^']*': /, '');
  }

  // A mount, an eject or a new machine changes which images can be listed:
  // list the nodes that failed again (the busy one may be free now).
  let seenMounts = '';
  $effect(() => {
    const mounts = Object.keys(images.mounted).sort().join('\n') + `|${machine.status}`;
    if (mounts === seenMounts) return;
    seenMounts = mounts;
    untrack(() => {
      const failed = Object.keys(listErrors);
      if (!failed.length) return;
      for (const k of failed) delete childrenCache[k];
      treeKey++;
    });
  });

  // Force the tree to re-read its (shared) children cache. Callers delete
  // the affected dir keys from childrenCache first; remounting then refetches
  // exactly those, so an upload / move / delete / unpack shows up live
  // instead of only after a tab switch or reload.
  async function refresh(): Promise<void> {
    treeKey++;
    // A Filesystem-tab mutation can add/remove/rename anything under
    // /opfs/images/ (e.g. copying a disk into /opfs/images/fd/). Signal the
    // image-catalog watchers — the New Machine dialog and the Images tab —
    // so their dropdowns re-scan instead of staying stale until a reload.
    bumpImagesRevision();
    await Promise.resolve();
  }

  onMount(() => {
    void loadChildren(['/opfs']);
  });

  // A file revealed from elsewhere (a finished recording's "Show in Files"):
  // its folders may be cached from before it existed, so drop those listings
  // and remount.  The store has already opened the folders and selected it.
  $effect(() => {
    const path = filesystem.reveal;
    if (!path) return;
    untrack(() => {
      const tp = opfsTreePath(path);
      for (let i = 1; i < tp.length; i++) delete childrenCache[pathKey(tp.slice(0, i))];
      filesystem.reveal = null;
      treeKey++;
    });
  });

  // Folders also change without this view being told: the Mac writes to Shared,
  // a recording or an MP4 is finished, another tab adds a file.  While the
  // view is up, the open folders are looked at every so often and one whose
  // names changed is listed again.
  const WATCH_MS = 2000;
  // The names last seen in each folder, by its pathKey
  const seenNames: Record<string, string> = {};
  const namesOf = (names: string[]) => names.sort().join('/');
  async function watchFolders(): Promise<void> {
    if (document.hidden || draggedPaths) return;
    let changed = false;
    for (const [k, listed] of Object.entries(childrenCache)) {
      const dir = pathKeyToArray(k).pop() ?? '';
      if (!filesystem.expanded[k] || listViaVfs(dir)) continue;
      const names = namesOf(entriesToNodes(await opfs.list(dir)).map((n) => n.label));
      const before = seenNames[k] ?? namesOf(listed.map((n) => n.label));
      seenNames[k] = names;
      // Listed anew by someone else meanwhile: nothing left to do
      if (names === before || childrenCache[k] !== listed) continue;
      delete childrenCache[k];
      changed = true;
    }
    if (changed) treeKey++;
  }
  onMount(() => {
    let timer = 0;
    const next = () => {
      timer = window.setTimeout(() => void watchFolders().finally(() => timer && next()), WATCH_MS);
    };
    next();
    return () => {
      clearTimeout(timer);
      timer = 0;
    };
  });

  // An upload elsewhere (the Welcome page, the New Machine dialog, the Images
  // tab) changes /opfs/images/ behind this tree's cache and bumps
  // images.revision.  Drop the cached listings under /opfs/images and remount,
  // so the new file shows without a tab switch.  (refresh() bumps the same
  // counter for this view's own mutations; the extra remount is harmless.)
  const imagesPath = ['/opfs', '/opfs/images'];
  let seenRevision = images.revision;
  $effect(() => {
    const rev = images.revision;
    if (rev === seenRevision) return;
    seenRevision = rev;
    untrack(() => {
      for (const k of Object.keys(childrenCache)) {
        if (pathIsAncestorOrSelf(imagesPath, pathKeyToArray(k))) delete childrenCache[k];
      }
      treeKey++;
    });
  });

  function handleDragStart(path: string[], ev: DragEvent) {
    if (!ev.dataTransfer) return;
    const key = pathKey(path);
    // Dragging a row that's part of a multi-selection drags the whole set;
    // dragging anything else drags just that row.
    const sources =
      filesystem.selected.has(key) && filesystem.selected.size > 1
        ? effectiveTargets(path)
        : [path];
    draggedPaths = sources;
    ev.dataTransfer.setData(DRAG_MIME, JSON.stringify(sources));
    // Sources share a parent, so they're uniformly in-image or not: a
    // read-only image source copies out, an OPFS source moves.
    ev.dataTransfer.effectAllowed = isInImageSpace(path[path.length - 1]) ? 'copy' : 'move';
    setFsDragSource(key);
  }

  function handleDragOver(path: string[], ev: DragEvent) {
    if (!ev.dataTransfer) return;
    const types = ev.dataTransfer.types;
    const isInternal = !!types && Array.from(types).includes(DRAG_MIME);
    const isExternalFile = !!types && Array.from(types).includes('Files');
    if (!isInternal && !isExternalFile) return;
    // Target must be a folder for either kind of drop.
    const parentKey = pathKey(path.slice(0, -1));
    const cached = childrenCache[parentKey];
    const node = cached?.find((n) => n.id === path[path.length - 1]);
    const isFolder = node && node.leaf === false;
    if (!isFolder) return;
    // Disk images and their contents are read-only — refuse drops onto an
    // image file node or anything inside it (would otherwise write bogus
    // OPFS entries under the image path).
    if (listViaVfs(path[path.length - 1])) return;
    if (isInternal) {
      const sources = draggedPaths;
      if (!sources || !sources.length) return;
      // Don't drop into the dragged subtree, or back into the sources' parent.
      for (const s of sources) if (pathIsAncestorOrSelf(s, path)) return;
      if (pathKey(sources[0].slice(0, -1)) === pathKey(path)) return;
      ev.preventDefault();
      // Copy out of an image; move within OPFS. dropEffect MUST agree with the
      // effectAllowed set at dragstart, or the browser silently rejects the
      // drop (this is what broke dragging out files with spaces in the name).
      ev.dataTransfer.dropEffect = isInImageSpace(sources[0][sources[0].length - 1])
        ? 'copy'
        : 'move';
      dropTargetKey = pathKey(path);
    } else {
      // External file drop — copy into the folder, no validation.
      ev.preventDefault();
      ev.dataTransfer.dropEffect = 'copy';
      dropTargetKey = pathKey(path);
    }
  }

  function handleDragLeave(path: string[]) {
    if (dropTargetKey === pathKey(path)) dropTargetKey = null;
  }

  function handleDragEnd() {
    setFsDragSource(null);
    dropTargetKey = null;
    draggedPaths = null;
  }

  async function handleDrop(path: string[], ev: DragEvent) {
    ev.preventDefault();
    const data = ev.dataTransfer?.getData(DRAG_MIME);
    const externalFiles = !data ? Array.from(ev.dataTransfer?.files ?? []) : [];
    if (!data && externalFiles.length === 0) {
      handleDragEnd();
      return;
    }
    const dstParent = path[path.length - 1];
    // Never write into a disk image (read-only) — drop into its OPFS parent.
    if (listViaVfs(dstParent)) {
      handleDragEnd();
      return;
    }

    if (data) {
      // Internal tree-to-tree drag — the payload is always an array of source
      // path arrays (one element for a single drag, more for a selection).
      let sources: string[][];
      try {
        sources = JSON.parse(data) as string[][];
      } catch {
        handleDragEnd();
        return;
      }
      if (!Array.isArray(sources) || !sources.length) {
        handleDragEnd();
        return;
      }
      // Sources share a parent, so they're uniformly in-image (copy out) or
      // OPFS (move).
      const fromImage = isInImageSpace(sources[0][sources[0].length - 1]);
      if (
        !fromImage &&
        (await refuseChange(
          sources.map((s) => s[s.length - 1]),
          'move',
        ))
      ) {
        handleDragEnd();
        return;
      }
      if (!fromImage) {
        const moving = sources.map((s) => s[s.length - 1]);
        if (!(await confirmForSavedMacs(moving, 'move'))) {
          handleDragEnd();
          return;
        }
        await saveWithoutEjected();
      }
      const verb = fromImage ? 'Copying' : 'Moving';
      const progress: ProgressFn = (name, i, total) =>
        startActivity(total > 1 ? `${name} (${i + 1}/${total})` : name, verb);
      try {
        const result = fromImage
          ? await copyOutOfImage(
              sources.map((s) => ({
                path: s[s.length - 1],
                isDir: nodeForPath(s)?.kind === 'directory',
              })),
              dstParent,
              progress,
            )
          : await moveItems(
              sources.map((s) => s[s.length - 1]),
              dstParent,
              progress,
            );
        if (!fromImage) delete childrenCache[pathKey(sources[0].slice(0, -1))];
        delete childrenCache[pathKey(path)];
        clearFsSelection();
        await refresh();
        bulkToast(fromImage ? 'Copied' : 'Moved', dstParent, result);
      } finally {
        endActivity();
        handleDragEnd();
      }
      return;
    }

    // External-file drop. The Filesystem view is the low-level OPFS
    // browser, so we deliberately skip media-type validation here —
    // the user can put any file anywhere. Use Path 2 (Display drop)
    // or Path 4 (Images-tab category drop) if you want validation.
    try {
      await acceptFilesRaw(externalFiles, dstParent);
      delete childrenCache[pathKey(path)];
      await refresh();
    } finally {
      handleDragEnd();
    }
  }

  // The cached tree node for a path, looked up from its parent's listing.
  function nodeForPath(path: string[]): TreeNode | undefined {
    const id = path[path.length - 1];
    return childrenCache[pathKey(path.slice(0, -1))]?.find((n) => n.id === id);
  }

  // True when the row at `path` is a file (has bytes). Note a disk-image node
  // is a file even though it renders expandable, so this reads the node's
  // `kind`, not `leaf`.
  function isFile(path: string[]): boolean {
    return nodeForPath(path)?.kind === 'file';
  }

  // --- Multi-selection (siblings only) ---------------------------------
  //
  // Selection state lives in filesystem.selected (a Set of pathKeys) with
  // filesystem.anchor as the shift-range anchor. All selected nodes share a
  // parent, so they can be reconstructed from any one of them plus the
  // parent's cached child list.

  // Full path arrays for the rows an action should affect: the whole
  // selection when `path` is part of a multi-selection, else just `path`.
  function effectiveTargets(path: string[]): string[][] {
    const key = pathKey(path);
    if (!filesystem.selected.has(key) || filesystem.selected.size <= 1) return [path];
    const parentArr = path.slice(0, -1);
    const siblings = childrenCache[pathKey(parentArr)] ?? [];
    const targets = siblings
      .filter((n) => filesystem.selected.has(pathKey([...parentArr, n.id])))
      .map((n) => [...parentArr, n.id]);
    return targets.length ? targets : [path];
  }

  // True when every selected key is a sibling of `path` — keeps Cmd/Ctrl
  // toggling within one level.
  function sameParentAsSelection(path: string[]): boolean {
    if (filesystem.selected.size === 0) return true;
    const parentArr = path.slice(0, -1);
    const siblings = childrenCache[pathKey(parentArr)];
    if (!siblings) return false;
    const siblingKeys = new Set(siblings.map((n) => pathKey([...parentArr, n.id])));
    for (const k of filesystem.selected) if (!siblingKeys.has(k)) return false;
    return true;
  }

  // Mouse selection: plain = single; Cmd/Ctrl = toggle (same level only);
  // Shift = contiguous sibling range from the anchor.
  function handleSelect(path: string[], mods?: SelectMods) {
    const key = pathKey(path);
    if (mods?.shift && filesystem.anchor) {
      const parentArr = path.slice(0, -1);
      const siblings = childrenCache[pathKey(parentArr)];
      if (siblings) {
        const keys = siblings.map((n) => pathKey([...parentArr, n.id]));
        const a = keys.indexOf(filesystem.anchor);
        const b = keys.indexOf(key);
        if (a >= 0 && b >= 0) {
          const [lo, hi] = a <= b ? [a, b] : [b, a];
          setFsSelection(keys.slice(lo, hi + 1), filesystem.anchor);
          return;
        }
      }
      selectOnly(key); // anchor isn't a sibling → fresh single selection
    } else if (mods?.meta) {
      if (sameParentAsSelection(path)) toggleSelected(key);
      else selectOnly(key);
    } else {
      selectOnly(key);
    }
  }

  async function handleContextMenu(path: string[], ev: MouseEvent) {
    ev.preventDefault();
    // The '/opfs' root is the storage mount itself — never offer Rename or
    // Delete on it (the C side refuses too); a new folder is all it offers.
    if (path.length <= 1) {
      openContextMenu(
        [{ label: 'New Folder', action: () => void doNewFolder(path) }],
        ev.clientX,
        ev.clientY,
      );
      return;
    }
    // Right-clicking outside the selection selects just that row; right-
    // clicking within it keeps the multi-selection.
    if (!filesystem.selected.has(pathKey(path))) selectOnly(pathKey(path));
    const targets = effectiveTargets(path);
    const multi = targets.length > 1;

    // Inside a disk image or archive everything is read-only — Download
    // applies, to file targets, and a single medium can go into a drive.
    // (Targets share a parent, so they're uniformly in-image or not.)
    if (isInImageSpace(path[path.length - 1])) {
      const files = targets.filter((t) => isFile(t));
      if (!files.length) return;
      const { clientX, clientY } = ev;
      const items: ContextMenuItem[] = [
        {
          label: files.length > 1 ? `Save ${files.length} files…` : 'Save to computer…',
          action: () => doDownload(targets),
        },
      ];
      if (!multi && isFile(path))
        items.push({
          label: 'Save as MacBinary…',
          action: () => doDownloadMacBinary(path[path.length - 1]),
        });
      if (!multi) items.push(...(await mediaItems(path[path.length - 1])));
      openContextMenu(items, clientX, clientY);
      return;
    }

    // Plain OPFS nodes.  A folder can take a new folder.
    const items: ContextMenuItem[] = [];
    if (!multi && !isFile(path))
      items.push({ label: 'New Folder', action: () => void doNewFolder(path) }, { sep: true });
    // The running machine's ROM (or a folder holding it) is not renamed,
    // moved or deleted: greyed, with the reason.
    const romPin = (await romInUseUnder(targets.map((t) => t[t.length - 1])))
      ? { disabled: true, title: ROM_IN_USE_REFUSAL }
      : {};
    if (!multi) items.push({ label: 'Rename', action: () => beginRename(path), ...romPin });
    if (targets.some((t) => isFile(t)))
      items.push({
        label: multi ? 'Save files…' : 'Save to computer…',
        action: () => doDownload(targets),
      });
    // A Mac file kept in OPFS: its resource fork is in the "._" sidecar.
    if (!multi && isFile(path) && sidecarOf.has(path[path.length - 1]))
      items.push({
        label: 'Save as MacBinary…',
        action: () => doDownloadMacBinary(path[path.length - 1]),
      });
    if (!multi && isFile(path) && /\.dmg$/i.test(path[path.length - 1]))
      items.push({
        label: 'Export as raw image…',
        action: () => doDownloadRaw(path[path.length - 1]),
      });
    if (!multi && isFile(path) && isExpandable(path[path.length - 1]))
      items.push({ label: 'Unpack', action: () => doUnpack(path) });
    // An image file anywhere in OPFS (a floppy in /opfs/upload) goes into a
    // drive as one inside an image or archive does.
    if (!multi && isFile(path) && isExpandable(path[path.length - 1]))
      items.push(...(await mediaItems(path[path.length - 1])));
    // Recordings (.mkv) convert to MP4 -- disabled, with the reason, where
    // this browser cannot encode H.264
    const recordings = targets.filter((t) => isFile(t) && /\.mkv$/i.test(t[t.length - 1]));
    const { clientX, clientY } = ev;
    if (recordings.length && recordings.length === targets.length) {
      if (!mp4Export.support) await probeExportSupport();
      const exp = exportActionState();
      items.push({
        label: multi ? `Export ${recordings.length} files as MP4…` : 'Export MP4…',
        action: () => void openExportDialog(recordings.map((t) => t[t.length - 1])),
        disabled: exp.disabled,
        title: exp.title,
      });
    }
    items.push({ sep: true });
    items.push({
      label: multi ? `Delete ${targets.length} items` : 'Delete',
      action: () => doDelete(targets),
      danger: true,
      ...romPin,
    });
    openContextMenu(items, clientX, clientY);
  }

  // Drive actions for a file inside an image or archive that the core
  // identifies as a medium -- the core attaches it by that path, decoding
  // through the archive, so nothing is copied out first.  Only with a
  // machine to attach to -- asked of the core, since a machine booted from
  // the terminal exists before it first runs.  A floppy is what the
  // machine's floppy controller identifies (a Disk Copy 4.2 image with tag
  // data included, which the size-only upload check does not know); it is
  // offered as a floppy only.  Anything else, as each of hard disk and CD
  // the core accepts.
  async function mediaItems(target: string): Promise<ContextMenuItem[]> {
    if (busyUnder([target]) || !(await machineCreated())) return [];
    // In a drive already: a second drive would write the same disk twice over
    if ((await pathsInUse()).has(target)) return [];
    const density = await identifyFloppy(target);
    const valid = (id: 'hd' | 'cdrom') => validateMedium(id, target);
    const items: ContextMenuItem[] = [];
    if (typeof density === 'string' && density) {
      items.push({ label: 'Insert into floppy drive', action: () => attachMedium(target, 'fd') });
    } else {
      if (await valid('hd'))
        items.push({ label: 'Attach as hard disk', action: () => attachMedium(target, 'hd') });
      if (await valid('cdrom'))
        items.push({ label: 'Insert into CD-ROM drive', action: () => attachMedium(target, 'cd') });
    }
    return items.length ? [{ sep: true }, ...items] : [];
  }

  async function attachMedium(target: string, kind: 'fd' | 'hd' | 'cd') {
    const name = target.split('/').pop() ?? target;
    const r = kind === 'fd' ? await insertFloppy(target, null) : await mountImage(kind, target);
    const verb = kind === 'hd' ? 'attach' : 'insert';
    if (!r.ok) {
      showNotification(`Couldn't ${verb} '${name}': ${r.reason}`, r.full ? 'warning' : 'error');
      return;
    }
    setMounted(target, r.mount);
    showNotification(`${kind === 'hd' ? 'Attached' : 'Inserted'} '${name}'`, 'info');
  }

  // Toast for a bulk move/copy, naming the items that failed (if any) and the
  // first failure's reason.
  function bulkToast(verb: string, dst: string, { total, failures, firstError }: BulkResult) {
    if (failures.length) {
      const ok = total - failures.length;
      const list = failures.slice(0, 3).join(', ') + (failures.length > 3 ? '…' : '');
      const why = firstError ? ` (${firstError})` : '';
      showNotification(
        `${verb} ${ok}/${total} to '${dst}'. Failed: ${list}${why}`,
        ok ? 'warning' : 'error',
      );
    } else {
      showNotification(`${verb} ${total} item${total === 1 ? '' : 's'} to '${dst}'`, 'info');
    }
  }

  // Extract a peeler-recognised archive into a sibling "<name>_unpacked"
  // folder, then reveal it in the tree.
  async function doUnpack(path: string[]) {
    const target = path[path.length - 1];
    const name = target.split('/').pop() ?? '';
    startActivity(name, 'Unpacking');
    let result: { ok: boolean; base: string };
    try {
      result = await unpackArchive(target);
    } finally {
      endActivity();
    }
    if (!result.ok) {
      // The core's reason does not reach here; the usual one is an image the
      // machine has attached writable, which it will not read under it.
      const used = [...(await pathsInUse())].find(
        (u) => target === u || target.startsWith(`${u}/`),
      );
      showNotification(
        used
          ? `Couldn't unpack '${name}': the running machine is using it. ${releaseAdvice(used)}.`
          : `Failed to unpack '${name}'`,
        'error',
      );
      return;
    }
    // Reveal the new folder: invalidate the parent listing and refresh.
    delete childrenCache[pathKey(path.slice(0, -1))];
    await refresh();
    showNotification(`Unpacked '${name}' to '${result.base}_unpacked'`, 'info');
  }

  // New Folder (decision 29): an "untitled folder" in the folder at `dirPath`
  // ("untitled folder 2" when that is taken, the Finder's way), shown open
  // in the tree, selected, and offered for rename at once.
  async function doNewFolder(dirPath: string[]) {
    const dir = dirPath[dirPath.length - 1];
    const { path } = await uniquePath(dir, 'untitled folder');
    const res = await makeDir(path);
    if (res !== true) {
      showNotification(`Couldn't create a folder in '${dir}': ${res}`, 'error');
      return;
    }
    const dirKey = pathKey(dirPath);
    delete childrenCache[dirKey];
    setFsExpanded(dirKey, true);
    await refresh();
    const folder = [...dirPath, path];
    selectOnly(pathKey(folder));
    renameTarget = path;
    renameParentKey = dirKey;
    renameOpen = true;
  }

  // The empty area below the rows: a new folder at the top, in /opfs.
  function handleAreaContextMenu(ev: MouseEvent) {
    if (ev.defaultPrevented) return; // a row's own menu
    ev.preventDefault();
    openContextMenu(
      [{ label: 'New Folder', action: () => void doNewFolder(['/opfs']) }],
      ev.clientX,
      ev.clientY,
    );
  }

  // Cache key of the renamed node's parent dir, captured at begin so commit
  // can invalidate exactly the listing the tree rendered. Must be the
  // cumulative-path key (same as every other mutation), not pathKey([parent]).
  let renameParentKey = '';

  async function beginRename(path: string[]) {
    if (await refuseChange([path[path.length - 1]], 'rename')) return;
    renameTarget = path[path.length - 1];
    renameParentKey = pathKey(path.slice(0, -1));
    renameOpen = true;
  }

  async function commitRename(newName: string) {
    if (!renameTarget) return;
    const old = renameTarget;
    renameOpen = false;
    renameTarget = null;
    // Unchanged name is a no-op, not an error (files.mv would refuse it as
    // an existing destination).
    if (newName === (old.split('/').pop() ?? '')) return;
    if (!(await confirmForSavedMacs([old], 'rename'))) return;
    await saveWithoutEjected();
    try {
      await opfs.rename(old, newName);
      // Keep the AppleDouble sidecar paired with its data file.
      try {
        await opfs.rename(adSidecarPath(old), `._${newName}`);
      } catch {
        // No sidecar — the common case; not an error.
      }
      delete childrenCache[renameParentKey];
      await refresh();
      showNotification(`Renamed to '${newName}'`, 'info');
    } catch (err) {
      showNotification(`Rename failed: ${err instanceof Error ? err.message : err}`, 'error');
    }
  }

  // The tree's own keys, as the context menu offers them: Delete removes the
  // selection, F2 renames the one selected item.  Nothing inside an image or
  // archive (read-only), and not the /opfs root.
  function onTreeKey(ev: KeyboardEvent) {
    if (ev.key !== 'Delete' && ev.key !== 'F2') return;
    if (ev.altKey || ev.ctrlKey || ev.metaKey || ev.shiftKey) return;
    let last: string | null = null;
    for (const k of filesystem.selected) last = k;
    if (!last) return;
    const path = pathKeyToArray(last);
    if (path.length <= 1 || isInImageSpace(path[path.length - 1])) return;
    ev.preventDefault();
    if (ev.key === 'Delete') void doDelete(effectiveTargets(path));
    else if (filesystem.selected.size === 1) void beginRename(path);
  }

  // Whether `targets` is the Internet Archive server's cache folder, whose
  // Delete empties it: the core does that, with its files closed.
  function isRemoteCache(targets: string[][]): boolean {
    return targets.length === 1 && targets[0][targets[0].length - 1] === AFP_REMOTE_DIR;
  }

  // Open the styled confirmation; the actual delete runs on confirm.
  async function doDelete(targets: string[][]) {
    if (!targets.length) return;
    if (isRemoteCache(targets)) {
      confirmMessage =
        "Empty 'afp-remote'? What the Mac opened from the Internet Archive is downloaded again when it is needed.";
      pendingDelete = targets;
      confirmOpen = true;
      return;
    }
    if (
      await refuseChange(
        targets.map((t) => t[t.length - 1]),
        'delete',
      )
    )
      return;
    const names = targets.map((t) => t[t.length - 1].split('/').pop() ?? '');
    const savedMacs = savedMacsText(
      await savedMacsNeeding(targets.map((t) => t[t.length - 1])),
      'deleted',
    );
    confirmMessage =
      (targets.length === 1
        ? `Delete '${names[0]}'? This can't be undone.`
        : `Delete these ${targets.length} items? This can't be undone.`) + savedMacs;
    pendingDelete = targets;
    confirmOpen = true;
  }

  async function performDelete(targets: string[][]) {
    confirmOpen = false;
    if (!targets.length) return;
    if (isRemoteCache(targets)) {
      const why = await clearRemoteCache();
      clearFsSelection();
      await refresh();
      if (why) showNotification(`Could not empty 'afp-remote': ${why}`, 'error');
      else showNotification("Emptied 'afp-remote'", 'info');
      return;
    }
    const label =
      targets.length === 1
        ? `'${targets[0][targets[0].length - 1].split('/').pop()}'`
        : `${targets.length} items`;
    let result: BulkResult;
    await saveWithoutEjected();
    try {
      result = await deleteItems(
        targets.map((t) => t[t.length - 1]),
        (name, i, total) =>
          startActivity(total > 1 ? `${name} (${i + 1}/${total})` : name, 'Deleting'),
      );
    } finally {
      endActivity();
    }
    delete childrenCache[pathKey(targets[0].slice(0, -1))];
    clearFsSelection();
    await refresh();
    const ok = result.total - result.failures.length;
    if (result.failures.length)
      showNotification(
        `Deleted ${ok}/${result.total}; ${result.failures.length} failed`,
        ok ? 'warning' : 'error',
      );
    else showNotification(`Deleted ${label}`, 'info');
  }

  // How far a save is, in the status bar.
  function showProgress(done: number, total: number) {
    if (total > 0) setActivityDetail(`${Math.round((100 * done) / total)} %`);
  }

  // Download a stored .dmg as the flat raw disk it holds (bus/saveAttached.ts).
  async function doDownloadRaw(target: string) {
    const name = target.split('/').pop() ?? target;
    startActivity(name, 'Saving');
    try {
      const r = await saveRawImage(target, showProgress);
      if (r.ok)
        showNotification(
          `Exported '${name}' as a raw image${r.live ? ', as the machine has it now' : ''}`,
          'info',
        );
      else if (r.error !== 'cancelled')
        showNotification(`Could not export '${name}' as a raw image: ${r.error}`, 'error');
    } finally {
      endActivity();
    }
  }

  // Save one Mac file as MacBinary: both forks and its Finder info.
  async function doDownloadMacBinary(target: string) {
    const name = target.split('/').pop() ?? target;
    startActivity(name, 'Saving');
    try {
      if (await downloadMacBinary(target))
        showNotification(`Saving '${name}.bin' (MacBinary: both forks)`, 'info');
      else showNotification(`Could not save '${name}' as MacBinary`, 'error');
    } finally {
      endActivity();
    }
  }

  // Download the file targets to the host (folders/partitions are skipped).
  async function doDownload(targets: string[][]) {
    const files = targets.filter((t) => isFile(t)).map((t) => t[t.length - 1]);
    if (!files.length) {
      showNotification('Only files can be saved', 'warning');
      return;
    }
    let result: Awaited<ReturnType<typeof saveFiles>>;
    try {
      result = await saveFiles(
        files,
        (name, i, total) =>
          startActivity(total > 1 ? `${name} (${i + 1}/${total})` : name, 'Saving'),
        showProgress,
      );
    } finally {
      endActivity();
    }
    const ok = result.total - result.failures.length;
    if (result.failures.length) {
      const why = result.firstError ? `: ${result.firstError}` : '';
      showNotification(`Saved ${ok}/${result.total}${why}`, ok ? 'warning' : 'error');
    } else if (files.length === 1) {
      const live = result.live.length ? ' as the machine has it now' : '';
      showNotification(`Saving '${files[0].split('/').pop()}'${live}`, 'info');
    } else {
      showNotification(`Saving ${files.length} files`, 'info');
    }
    // A browser download holds one fork: an application inside an image
    // came out as an empty file, with nothing said.
    if (result.forkless.length) {
      const names =
        result.forkless.slice(0, 3).join("', '") + (result.forkless.length > 3 ? '…' : '');
      showNotification(
        `Saved the data fork only: '${names}' also has a resource fork, which a browser download cannot hold (a 68K application keeps all its code there). Save as MacBinary… keeps both.`,
        'warning',
      );
    }
  }
</script>

<!-- svelte-ignore a11y_no_static_element_interactions -->
<div class="fs-view" onkeydown={onTreeKey} oncontextmenu={handleAreaContextMenu}>
  <div class="fs-header" aria-hidden="true">
    <span class="fs-header-name">Name</span>
    <span class="tree-col tree-col-0">Size</span>
    <span class="tree-col tree-col-1">Date modified</span>
  </div>
  {#key treeKey}
    <Tree
      nodes={rootNodes}
      lazyCache={childrenCache}
      expanded={filesystem.expanded}
      selectedKeys={filesystem.selected}
      dragSourceKey={filesystem.dragSourcePath}
      {dropTargetKey}
      onToggle={(p) => toggleFsExpanded(pathKey(p))}
      onSelect={handleSelect}
      onContextMenu={handleContextMenu}
      onDragStart={handleDragStart}
      onDragOver={handleDragOver}
      onDragLeave={handleDragLeave}
      onDragEnd={handleDragEnd}
      onDrop={handleDrop}
      {loadChildren}
      emptyNote={(k) => listErrors[k]}
    />
  {/key}
</div>

<RenameDialog
  open={renameOpen}
  initial={renameTarget?.split('/').pop() ?? ''}
  onSubmit={commitRename}
  onClose={() => {
    renameOpen = false;
    renameTarget = null;
  }}
/>

<ConfirmDialog
  open={confirmOpen}
  title="Delete"
  message={confirmMessage}
  confirmText="Delete"
  danger
  onConfirm={() => void performDelete(pendingDelete)}
  onClose={() => (confirmOpen = false)}
/>

<style>
  .fs-view {
    width: 100%;
    height: 100%;
    overflow: auto;
    background: var(--gs-surface-app);
    padding: 0 0 var(--gs-space-1);
    /* The Size and Date columns fold away when the panel is too narrow. */
    container-type: inline-size;
  }
  .fs-header {
    position: sticky;
    top: 0;
    z-index: 1;
    display: flex;
    align-items: center;
    gap: var(--gs-row-gap);
    height: var(--gs-row-height);
    padding: 0 var(--gs-row-padding-x) 0 var(--gs-tree-indent-base);
    margin-bottom: var(--gs-space-1);
    background: var(--gs-surface-app);
    border-bottom: var(--gs-border-width) solid var(--gs-border);
    color: var(--gs-text-muted);
    font-size: var(--gs-font-size-sm);
  }
  .fs-header-name {
    flex: 1 1 auto;
  }
  .fs-view :global(.tree-col) {
    flex-shrink: 0;
    text-align: right;
    white-space: nowrap;
    font-variant-numeric: tabular-nums;
  }
  .fs-view :global(.gs-tree-item .tree-col) {
    color: var(--gs-text-muted);
  }
  .fs-view :global(.gs-tree-item[data-selected] .tree-col) {
    color: inherit;
  }
  .fs-view :global(.tree-col-0) {
    width: 7ch;
  }
  .fs-view :global(.tree-col-1) {
    width: 16ch;
  }
  @container (max-width: 420px) {
    .fs-view :global(.tree-col) {
      display: none;
    }
  }
</style>
