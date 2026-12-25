<script lang="ts">
  import TreeItem from '@/components/ui/TreeItem.svelte';
  import Tree from './Tree.svelte';
  import { tick } from 'svelte';
  import { pathKey } from '@/lib/treePath';
  import { cycleListSelection, listKeyFromEvent } from '@/lib/keyboardNav';
  import type { IconName } from '@/lib/icons';

  export interface TreeNode {
    id: string;
    label: string;
    icon?: IconName;
    desc?: string;
    /** True for non-expandable rows; children won't be requested. */
    leaf?: boolean;
    /** Underlying entry kind, when distinct from `leaf` (e.g. a disk image is
     *  a file yet rendered expandable). Optional; consumers that don't need it
     *  leave it unset. */
    kind?: 'file' | 'directory';
    draggable?: boolean;
    /** Trailing column cells (e.g. a file's size and date), rendered at the
     *  row's right edge as `.tree-col.tree-col-<i>` for the consumer to
     *  size and style. */
    columns?: string[];
    /** Hover text of the column cells, by index (absent: none). */
    columnTitles?: (string | undefined)[];
    /** Pre-computed children (static mode). When omitted + !leaf, children
     *  are fetched lazily via loadChildren on first expand. */
    children?: TreeNode[];
  }

  /** Modifier keys carried to onSelect so a consumer can implement
   *  multi-select (shift = range, meta = toggle). */
  export interface SelectMods {
    shift: boolean;
    meta: boolean;
  }

  interface Props {
    nodes: TreeNode[];
    expanded: Record<string, boolean>;
    /** Single-selection key (legacy single-select consumers). */
    selectedKey?: string | null;
    /** Multi-selection set of pathKeys. When provided it takes precedence
     *  over selectedKey for highlighting, and a modified click (shift/meta)
     *  selects rather than expanding/activating. */
    selectedKeys?: Set<string> | null;
    dragSourceKey?: string | null;
    dropTargetKey?: string | null;
    /** Parent path of this Tree instance (root passes []; recursion appends). */
    parentPath?: string[];
    depth?: number;
    /** Shared lazy-children cache. The root Tree creates one; recursive
     *  instances receive it via prop so the root can walk the flat
     *  visible list for keyboard navigation. */
    lazyCache?: Record<string, TreeNode[]>;
    onToggle: (path: string[]) => void;
    onSelect?: (path: string[], mods?: SelectMods) => void;
    onActivate?: (path: string[]) => void;
    onContextMenu?: (path: string[], ev: MouseEvent) => void;
    onDragStart?: (path: string[], ev: DragEvent) => void;
    onDragOver?: (path: string[], ev: DragEvent) => void;
    onDragLeave?: (path: string[], ev: DragEvent) => void;
    onDragEnd?: (path: string[], ev: DragEvent) => void;
    onDrop?: (path: string[], ev: DragEvent) => void;
    /** Lazy children loader; result is cached in `lazyCache`. */
    loadChildren?: (path: string[]) => Promise<TreeNode[]>;
    /** What an open branch with no children says, by its pathKey: why it
     *  could not be listed, shown in place of "(empty)".  Undefined: "(empty)". */
    emptyNote?: (key: string) => string | undefined;
  }
  let {
    nodes,
    expanded,
    selectedKey = null,
    selectedKeys = null,
    dragSourceKey = null,
    dropTargetKey = null,
    parentPath = [],
    depth = 0,
    lazyCache,
    onToggle,
    onSelect,
    onActivate,
    onContextMenu,
    onDragStart,
    onDragOver,
    onDragLeave,
    onDragEnd,
    onDrop,
    loadChildren,
    emptyNote,
  }: Props = $props();

  // Root creates its own cache via $state; recursive children receive
  // the root's cache via `lazyCache` and use that. Mutations through
  // `cache[k] = ...` are reactive in either case (root: directly on
  // its own $state object; child: the prop is a reactive object owned
  // by the root). The lazyCache prop is captured once at mount —
  // a child Tree's cache reference doesn't switch out from under it.
  const localCache: Record<string, TreeNode[]> = $state({});
  // svelte-ignore state_referenced_locally
  const cache = lazyCache ?? localCache;
  const loading = $state<Record<string, boolean>>({});

  function pathOf(node: TreeNode): string[] {
    return [...parentPath, node.id];
  }

  function childrenOf(node: TreeNode): TreeNode[] | null {
    if (node.children) return node.children;
    if (node.leaf) return null;
    const k = pathKey(pathOf(node));
    return cache[k] ?? null;
  }

  function hasChildren(node: TreeNode): boolean {
    if (node.leaf) return false;
    if (node.children?.length) return true;
    if (!loadChildren) return false;
    return true;
  }

  // `p` is the node's full path; the keyboard handler passes it for rows
  // deeper than this instance's own nodes.
  async function maybeLoadChildren(node: TreeNode, p = pathOf(node)): Promise<void> {
    if (node.leaf || !loadChildren) return;
    if (node.children) return;
    const k = pathKey(p);
    if (cache[k] || loading[k]) return;
    loading[k] = true;
    try {
      const kids = await loadChildren(p);
      cache[k] = kids;
    } finally {
      loading[k] = false;
    }
  }

  function isOpen(node: TreeNode): boolean {
    return !!expanded[pathKey(pathOf(node))];
  }

  function isSelected(k: string): boolean {
    return selectedKeys ? selectedKeys.has(k) : selectedKey === k;
  }

  function handleRowClick(node: TreeNode, ev?: MouseEvent, p = pathOf(node)) {
    const mods: SelectMods | undefined = ev
      ? { shift: ev.shiftKey, meta: ev.metaKey || ev.ctrlKey }
      : undefined;
    onSelect?.(p, mods);
    // In multi-select mode a modified click only adjusts the selection —
    // it must not also expand/collapse or activate the row.
    if (selectedKeys && mods && (mods.shift || mods.meta)) return;
    if (hasChildren(node)) {
      const wasOpen = !!expanded[pathKey(p)];
      onToggle(p);
      if (!wasOpen) void maybeLoadChildren(node, p);
    } else {
      onActivate?.(p);
    }
  }

  $effect(() => {
    for (const node of nodes) {
      if (!loadChildren) continue;
      if (node.leaf || node.children) continue;
      if (!isOpen(node)) continue;
      void maybeLoadChildren(node);
    }
  });

  function handleTwistieClick(node: TreeNode, ev: MouseEvent) {
    ev.stopPropagation();
    if (!hasChildren(node)) return;
    const p = pathOf(node);
    if (!isOpen(node)) void maybeLoadChildren(node);
    onToggle(p);
  }

  // ---- Keyboard navigation (root only) -----------------------------
  //
  // Walks the visible rows depth-first via childrenOf() — which consults
  // the shared cache — to give ↑/↓ a flat-list feel even across
  // lazy-loaded subtrees. ←/→ collapse/expand the selected branch;
  // Enter activates. Home/End jump to the first/last visible row.

  function flatten(): Array<{ path: string[]; node: TreeNode; branch: boolean; open: boolean }> {
    const out: Array<{ path: string[]; node: TreeNode; branch: boolean; open: boolean }> = [];
    const walk = (ns: TreeNode[], parent: string[]) => {
      for (const n of ns) {
        const p = [...parent, n.id];
        const branch = hasChildren(n);
        const open = !!expanded[pathKey(p)];
        out.push({ path: p, node: n, branch, open });
        if (branch && open) {
          const kids = n.children ?? cache[pathKey(p)];
          if (kids) walk(kids, p);
        }
      }
    };
    walk(nodes, parentPath);
    return out;
  }

  // The row keyboard navigation starts from. Single-select consumers pass
  // selectedKey; multi-select consumers pass only the selectedKeys set, where
  // the most recently inserted key is the click/toggle/range-end the user
  // touched last — the natural focus row.
  function currentNavKey(): string | null {
    if (selectedKey) return selectedKey;
    if (!selectedKeys || selectedKeys.size === 0) return null;
    let last: string | null = null;
    for (const k of selectedKeys) last = k;
    return last;
  }

  // A key that closes a branch can take away the row that holds focus (a
  // clicked row keeps it while ↑/↓ move only the selection). Focus then
  // falls to <body> and every later key goes nowhere, so hand it back to
  // the tree itself.
  async function keepFocus(tree: HTMLElement): Promise<void> {
    await tick();
    if (!tree.contains(document.activeElement)) tree.focus();
  }

  function onRootKey(ev: KeyboardEvent) {
    if (depth !== 0) return;
    const tree = ev.currentTarget as HTMLElement;
    const flat = flatten();
    if (!flat.length) return;
    const navKey = currentNavKey();
    const currentIdx = navKey ? flat.findIndex((r) => pathKey(r.path) === navKey) : -1;

    // ←/→: collapse/expand the current row.
    if (ev.key === 'ArrowLeft' || ev.key === 'ArrowRight') {
      if (currentIdx < 0) return;
      const row = flat[currentIdx];
      if (!row.branch) {
        // On a leaf, ← jumps to the parent row (if any).
        if (ev.key === 'ArrowLeft' && row.path.length > parentPath.length + 1) {
          ev.preventDefault();
          const parentP = row.path.slice(0, -1);
          onSelect?.(parentP);
        }
        return;
      }
      const wantOpen = ev.key === 'ArrowRight';
      // ← on a closed branch goes to its parent, as on a leaf.
      if (!wantOpen && !row.open) {
        if (row.path.length > parentPath.length + 1) {
          ev.preventDefault();
          onSelect?.(row.path.slice(0, -1));
        }
        return;
      }
      if (row.open !== wantOpen) {
        ev.preventDefault();
        onToggle(row.path);
        if (wantOpen) void maybeLoadChildren(row.node, row.path);
        else void keepFocus(tree);
      }
      return;
    }

    // Enter activates / toggles.
    if (ev.key === 'Enter') {
      if (currentIdx < 0) return;
      ev.preventDefault();
      const row = flat[currentIdx];
      // The row's own path: pathOf() here would leave out the ancestors of
      // a row that a nested Tree draws.
      handleRowClick(row.node, undefined, row.path);
      void keepFocus(tree);
      return;
    }

    // ↑/↓/Home/End/PgUp/PgDn navigate.
    const k = listKeyFromEvent(ev);
    if (!k) return;
    if (k === 'ArrowLeft' || k === 'ArrowRight') return;
    const next = cycleListSelection(flat.length, currentIdx, k, { wrap: false });
    if (next === currentIdx) return;
    ev.preventDefault();
    onSelect?.(flat[next].path);
  }
</script>

{#snippet rows()}
  {#each nodes as node (node.id)}
    {@const p = pathOf(node)}
    {@const k = pathKey(p)}
    {@const open = isOpen(node)}
    {@const kids = childrenOf(node)}
    {@const branch = hasChildren(node)}
    <li>
      <TreeItem
        class="tree-row"
        role="treeitem"
        aria-selected={isSelected(k)}
        aria-expanded={branch ? open : undefined}
        aria-level={depth + 1}
        tabindex={-1}
        label={node.label}
        icon={node.icon}
        description={node.desc}
        {depth}
        hasChildren={branch}
        {open}
        loading={!!loading[k]}
        selected={isSelected(k)}
        draggable={!!node.draggable}
        dragSource={dragSourceKey === k}
        dropTarget={dropTargetKey === k}
        onclick={(ev) => handleRowClick(node, ev)}
        onDisclosureClick={(ev) => handleTwistieClick(node, ev)}
        oncontextmenu={onContextMenu ? (ev) => onContextMenu(p, ev) : undefined}
        ondblclick={onActivate ? () => onActivate(p) : undefined}
        ondragstart={onDragStart ? (ev) => onDragStart(p, ev) : undefined}
        ondragover={onDragOver ? (ev) => onDragOver(p, ev) : undefined}
        ondragleave={onDragLeave ? (ev) => onDragLeave(p, ev) : undefined}
        ondragend={onDragEnd ? (ev) => onDragEnd(p, ev) : undefined}
        ondrop={onDrop ? (ev) => onDrop(p, ev) : undefined}
      >
        {#snippet trailing()}
          {#each node.columns ?? [] as text, i (i)}
            <span class="tree-col tree-col-{i}" title={node.columnTitles?.[i]}>{text}</span>
          {/each}
        {/snippet}
      </TreeItem>
      {#if branch && open && kids?.length === 0}
        <ul class="tree" role="group">
          <li role="none">
            <TreeItem depth={depth + 1} variant="placeholder" label={emptyNote?.(k) ?? '(empty)'} />
          </li>
        </ul>
      {:else if branch && open && kids}
        <Tree
          nodes={kids}
          {expanded}
          {selectedKey}
          {selectedKeys}
          {dragSourceKey}
          {dropTargetKey}
          parentPath={p}
          depth={depth + 1}
          lazyCache={cache}
          {onToggle}
          {onSelect}
          {onActivate}
          {onContextMenu}
          {onDragStart}
          {onDragOver}
          {onDragLeave}
          {onDragEnd}
          {onDrop}
          {loadChildren}
          {emptyNote}
        />
      {/if}
    </li>
  {/each}
{/snippet}

{#if depth === 0}
  <ul class="tree" role="tree" tabindex="0" onkeydown={onRootKey}>
    {@render rows()}
  </ul>
{:else}
  <ul class="tree" role="group">
    {@render rows()}
  </ul>
{/if}

<style>
  .tree {
    list-style: none;
    margin: 0;
    padding: 0;
    user-select: none;
  }
  .tree:focus-visible {
    outline: var(--gs-focus-width) solid var(--gs-focus-ring);
    outline-offset: var(--gs-focus-offset);
  }
</style>
