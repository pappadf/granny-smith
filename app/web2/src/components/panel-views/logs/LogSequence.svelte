<script lang="ts">
  // The Sequence view: the messages of the Timeline's window as a ladder
  // (sequence.ts builds it, sequenceDraw.ts draws it through app/draw).
  // A depth control chooses how deep in the span nesting to draw; clicking
  // an arrow selects it (linked with the Timeline) and expands or folds
  // its children alone (↑/↓ and Enter do the same from the keyboard).  Time
  // is to scale or compressed.  Past ARROW_LIMIT arrows it draws the newest
  // ARROW_LIMIT, the status line saying how many it left out.  Only the rows
  // in sight are drawn, under a fixed header, with columns only for the
  // participants of the arrows in sight, sized to the view's width; live it
  // keeps the newest rows in sight unless scrolled away from them.  In a
  // short panel its toolbar floats over the time column's corner.
  // Guest calls (logpoint call spans, a contain rule's outer spans) are
  // messages on a column of their own, with the commands they contain
  // nested under them; a call directly followed by its return is one row
  // with its duration.  It covers the window every view shows (live, the
  // newest stretch of the scope control); live, a window holding no
  // message nor call widens to the newest LIVE_MESSAGES, said so above the
  // ladder.  The panel's filters apply: arrows only for the streams they
  // let through and the records their level and text match.  The arrows
  // drawn show in the panel's status line, the window in its scope control.
  import {
    darkTheme,
    downloadBlob,
    exportPng,
    exportSvg,
    hitTest,
    lightTheme,
    surfaceForCanvas,
    svgBlob,
    type Theme,
  } from '@granny-smith/draw';
  import Button from '@/components/ui/Button.svelte';
  import IconButton from '@/components/ui/IconButton.svelte';
  import LogEmpty from './LogEmpty.svelte';
  import SegmentedControl from '@/components/ui/SegmentedControl.svelte';
  import { openContextMenu, type ContextMenuItem } from '@/components/common/ContextMenu.svelte';
  import { logStore, logQuery } from '@/state/logStore.svelte';
  import {
    activeProfile,
    logViews,
    selectRecord,
    selectSpan,
    sequenceSettings as settings,
    noteStoreMeta,
    setInView,
    shownWindow,
  } from '@/state/logViews.svelte';
  import { filteredStreams, formatCount, rowFilter } from './logFilter.svelte';
  import { rowMatches } from '@/logstore/lanes';
  import { resolved } from '@/state/appearance.svelte';
  import { readToken } from '@/lib/tokens';
  import type { SequenceRow } from '@/logstore/store';
  import { formatTime } from '@/logstore/render';
  import {
    buildSequence,
    callRows,
    callStreams,
    formatGap,
    mergeRows,
    type SeqItem,
  } from '@/logstore/sequence';
  import {
    bodyHeight,
    drawSequence,
    exportSize,
    gutterWidth,
    HEAD,
    liveHeight,
    rowYs,
    sequenceWidth,
    visibleColumns,
    type SequenceGeom,
    type SequenceScene,
  } from './sequenceDraw';

  // What a message is, for the empty view
  const MESSAGES_HINT =
    'Messages are events that declare both ends (a SCSI command, an AppleTalk frame).';

  // The most arrows drawn
  const ARROW_LIMIT = 400;
  // The most records asked of the store
  const ROW_LIMIT = 20000;
  // Live, the newest messages shown when the live window holds none
  const LIVE_MESSAGES = 100;

  const meta = $derived(logStore.meta);
  const profile = $derived(activeProfile());
  // The panel's filters: the streams they let through, the level and text
  const streams = $derived(meta ? filteredStreams(meta) : []);
  const match = $derived(rowFilter());

  // The depth, time mode and expanded spans live in logViews' sequence
  // settings, so a switch to another view and back keeps them; a newly
  // loaded profile sets the depth and the time mode
  $effect(() => {
    const name = profile?.name ?? null;
    if (name === settings.profile) return;
    settings.profile = name;
    settings.depth = profile?.sequence?.depth ?? 0;
    settings.mode = profile?.sequence?.time ?? 'compressed';
    settings.expanded = new Set();
  });
  const depth = $derived(settings.depth);
  const mode = $derived(settings.mode);
  const expanded = $derived(settings.expanded);

  // The Timeline's window, live included (the same stretch of time)
  const win = $derived(shownWindow(meta));

  let rows = $state<SequenceRow[]>([]);
  let truncated = $state(false);
  // Live, the stretch drawn when it was widened to the newest messages
  let widened = $state<{ t0: number; t1: number } | null>(null);

  // A Clear while a window is held goes back to Live
  $effect(() => noteStoreMeta(meta));
  let querying = false;
  let again = false;
  let timer: ReturnType<typeof setTimeout> | null = null;
  let lastQuery = 0;

  $effect(() => {
    void meta?.generation;
    void win;
    void profile;
    void streams;
    void match;
    if (timer !== null) return;
    timer = setTimeout(
      () => {
        timer = null;
        void refresh();
      },
      Math.max(0, 150 - (Date.now() - lastQuery)),
    );
  });

  // Runs the window's queries, one at a time, the last change winning
  async function refresh(): Promise<void> {
    if (querying) {
      again = true;
      return;
    }
    querying = true;
    try {
      do {
        again = false;
        lastQuery = Date.now();
        const w = win;
        const m = meta;
        const only = streams;
        const f = match;
        if (!w || !m) {
          rows = [];
          widened = null;
          continue;
        }
        const allowed = new Set(only);
        const calls = callStreams(m, profile).filter((id) => allowed.has(id));
        // The newest records when the window holds more than asked for
        const ask = (t0: number, t1: number) =>
          logQuery.sequence({ t0, t1, limit: ROW_LIMIT, streams: only, ...f, anchor: 'end' });
        // The guest's calls in a stretch, as messages of their own (the
        // filters apply to a call by its stream, its level and the text of
        // its begin)
        const callsIn = async (t0: number, t1: number) => {
          const spans = calls.length
            ? await logQuery.spansIn({ t0, t1, streams: calls, limit: ROW_LIMIT, withValues: true })
            : [];
          return spans.filter((sp) => {
            const st = m.streams[sp.beginStream];
            const site = st ? m.sites.find((x) => x.id === st.site) : undefined;
            return !!site && rowMatches(f, site, site.level, sp.begin);
          });
        };
        let span = w;
        let r = await ask(w.t0, w.t1);
        let kept = await callsIn(w.t0, w.t1);
        let wide: { t0: number; t1: number } | null = null;
        // Live, a short window often holds no message (nor call): the
        // newest ones instead, said so above the ladder
        if (!r.rows.length && !kept.length && !logViews.window) {
          const ids = m.streams
            .filter((st) => {
              const site = m.sites.find((x) => x.id === st.site);
              return !!site && !!(site.from || site.to) && allowed.has(st.id);
            })
            .map((st) => st.id);
          const last = ids.length
            ? await logQuery.rows({ streams: ids, ...f, limit: LIVE_MESSAGES, anchor: 'end' })
            : [];
          if (last.length) {
            const times = last.map((x) => x.time);
            wide = { t0: Math.min(...times), t1: Math.max(w.t1, ...times) };
            span = wide;
            r = await ask(wide.t0, wide.t1);
            kept = await callsIn(wide.t0, wide.t1);
          }
        }
        rows = kept.length ? mergeRows(r.rows, callRows(kept, span.t1)) : r.rows;
        truncated = r.truncated;
        widened = wide;
      } while (again);
    } finally {
      querying = false;
    }
  }

  const model = $derived(
    meta ? buildSequence(rows, meta, profile, { depth, expanded, limit: ARROW_LIMIT }) : null,
  );

  // The status line: the arrows drawn, of how many the window holds when
  // only the newest are drawn ("400 of 791 arrows"; `+` when the store
  // held more records than asked for)
  $effect(() => {
    if (!model) return;
    const n = model.tooMany ? model.arrows : model.drawn;
    setInView(
      model.drawn,
      n === 1 ? 'arrow' : 'arrows',
      truncated,
      model.tooMany ? model.arrows : undefined,
    );
  });

  // --- Drawing ----------------------------------------------------------------

  let canvas = $state<HTMLCanvasElement | null>(null);
  let scroller = $state<HTMLDivElement | null>(null);
  let root = $state<HTMLDivElement | null>(null);
  let viewW = $state(600);
  let viewH = $state(300);
  let rootH = $state(400);
  let scrollY = $state(0);
  let geom = $state<SequenceGeom | null>(null);

  // A short panel (the default bottom panel's height): the toolbar floats
  // over the time column's corner instead of taking a row
  const COMPACT_HEIGHT = 250;
  // A narrow panel: the image menu folds into ⋯
  const NARROW_WIDTH = 440;
  const narrow = $derived(viewW > 0 && viewW < NARROW_WIDTH);
  // (not in a narrow one, whose time column cannot spare the room)
  const compact = $derived(rootH > 0 && rootH < COMPACT_HEIGHT && viewW >= 520);

  // The live view's colours: the skin's, over the light or dark chart theme
  function liveTheme(): Theme {
    void resolved.version;
    const base = readToken('--gs-color-scheme') === 'dark' ? darkTheme : lightTheme;
    const t = (name: `--gs-${string}`, fallback: string) => readToken(name) || fallback;
    return {
      ...base,
      background: t('--gs-surface-app', base.background),
      foreground: t('--gs-text', base.foreground),
      muted: t('--gs-text-muted', base.muted),
      axis: t('--gs-border', base.axis),
      grid: t('--gs-border-subtle', base.grid),
    };
  }
  const theme = $derived(liveTheme());
  const accent = $derived.by(() => {
    void resolved.version;
    return readToken('--gs-accent') || undefined;
  });

  const drawable = $derived(!!model && model.items.length > 0);
  // The time column: narrow in a narrow view, and wide enough for the
  // floating toolbar in a short one
  const gutter = $derived(Math.max(gutterWidth(viewW), compact ? 118 : 0));
  // The rows' height together (below the header)
  const body = $derived(
    model ? bodyHeight(model, mode, Math.max(100, viewH - liveHeight(0, 0))) : 0,
  );
  // Each row's y in the whole ladder (unscrolled, below the frame's padding)
  const rowsAt = $derived(model ? rowYs(model, mode, 8 + HEAD, body) : []);
  // The columns of the arrows in sight, and the width they need
  const columns = $derived(
    model ? visibleColumns(model, rowsAt, 8 + HEAD + scrollY, scrollY + viewH - 8).length : 0,
  );
  const size = $derived({
    w: model ? sequenceWidth(columns, viewW, gutter) : 0,
    h: model ? liveHeight(body, 0) : 0,
  });

  // What the next drawing shows
  function scene(): SequenceScene {
    return {
      model: model!,
      mode,
      selection: { span: logViews.selection.span, seq: logViews.selection.seq },
      accent,
    };
  }

  let frame = 0;
  $effect(() => {
    void model;
    void mode;
    void size;
    void theme;
    void logViews.selection;
    void canvas;
    void scrollY;
    void viewH;
    void gutter;
    // One drawing per frame, of the state then: a pending one is never
    // put off again, so changes faster than frames cannot starve it
    if (frame) return;
    frame = requestAnimationFrame(() => {
      frame = 0;
      if (!canvas || !drawable) return;
      // The canvas is the view's height, its rows drawn scrolled
      const s = surfaceForCanvas(canvas, size.w, Math.max(10, Math.min(size.h, viewH)));
      s.clear(theme.background);
      geom = drawSequence(s, scene(), {
        theme,
        legend: false,
        view: { scrollY, bodyH: body, gutter },
      });
    });
  });

  $effect(() => {
    if (!scroller || typeof ResizeObserver === 'undefined') return;
    const el = scroller;
    const ro = new ResizeObserver(() => {
      viewW = el.clientWidth;
      viewH = el.clientHeight;
    });
    ro.observe(el);
    return () => ro.disconnect();
  });

  $effect(() => {
    if (!root || typeof ResizeObserver === 'undefined') return;
    const el = root;
    const ro = new ResizeObserver(() => (rootH = el.clientHeight));
    ro.observe(el);
    return () => ro.disconnect();
  });

  // --- Following the newest rows ------------------------------------------------

  // Live, the newest rows stay in sight while the view is scrolled to its
  // end (as it starts); scrolled up, it stays where it was until scrolled
  // back down
  let follow = true;
  const live = $derived(!logViews.window);
  $effect(() => {
    if (live) follow = true;
  });

  // Notes the scroll, and whether the view is at its end
  function onScroll(): void {
    if (!scroller) return;
    scrollY = scroller.scrollTop;
    follow = scroller.scrollTop + scroller.clientHeight >= scroller.scrollHeight - 4;
  }

  $effect(() => {
    void size.h;
    void model;
    const el = scroller;
    if (!el || !live || !follow) return;
    // After the content's height is laid out
    queueMicrotask(() => {
      el.scrollTop = el.scrollHeight;
      scrollY = el.scrollTop;
    });
  });

  // --- Pointer ----------------------------------------------------------------

  let hover = $state<{ x: number; y: number; item: SeqItem } | null>(null);

  // The item under the pointer
  function at(ev: MouseEvent): SeqItem | null {
    if (!geom || !canvas) return null;
    const r = canvas.getBoundingClientRect();
    return hitTest(geom.marks, ev.clientX - r.left, ev.clientY - r.top)?.datum ?? null;
  }

  // Updates the hover
  function onMove(ev: MouseEvent): void {
    const it = at(ev);
    const r = scroller!.getBoundingClientRect();
    hover = it ? { x: ev.clientX - r.left, y: ev.clientY - r.top, item: it } : null;
  }

  // Selects an item (linked with the other views)
  function select(it: SeqItem | null): void {
    if (!it) {
      selectRecord(null);
      return;
    }
    // A span with its begin record, when drawn (else the record chosen)
    if (it.span && (it.begin || it.end))
      selectSpan(
        it.span,
        it.stream,
        model?.items.find((q) => q.begin && q.span === it.span)?.seq ?? it.seq,
      );
    else selectRecord(it.seq, it.stream, it.span || null);
  }

  // Expands or folds the children of an item's span alone
  function toggle(it: SeqItem): void {
    if (!it.begin || !(it.hidden || it.expanded)) return;
    // eslint-disable-next-line svelte/prefer-svelte-reactivity -- replaced whole, not mutated in place
    const next = new Set(expanded);
    if (next.has(it.span)) next.delete(it.span);
    else next.add(it.span);
    settings.expanded = next;
  }

  // Selects an item and expands or folds its span's children
  function onClick(ev: MouseEvent): void {
    canvas?.focus();
    const it = at(ev);
    select(it);
    if (it) toggle(it);
  }

  // --- Keyboard -----------------------------------------------------------------

  // The index of the selected item among those drawn, -1 for none
  const selectedIndex = $derived.by(() => {
    const sel = logViews.selection;
    if (!model) return -1;
    return model.items.findIndex(
      (it) =>
        (sel.seq !== null && (it.seq === sel.seq || it.endSeq === sel.seq)) ||
        (sel.seq === null && sel.span !== null && sel.span !== 0 && it.span === sel.span),
    );
  });

  // Scrolls item i into sight
  function reveal(i: number): void {
    const el = scroller;
    if (!el || i < 0 || i >= rowsAt.length) return;
    const y = rowsAt[i];
    const top = el.scrollTop + 8 + HEAD + 4;
    const bottom = el.scrollTop + el.clientHeight - 12;
    if (y < top) el.scrollTop = Math.max(0, y - 8 - HEAD - 12);
    else if (y > bottom) el.scrollTop = y - el.clientHeight + 24;
    onScroll();
  }

  // ↑/↓ move the selection (Home/End to the first or last row), Enter
  // expands or folds the selected span's children, Esc clears it
  function onKey(ev: KeyboardEvent): void {
    if (!model || !model.items.length) return;
    const n = model.items.length;
    const i = selectedIndex;
    let next: number;
    switch (ev.key) {
      case 'ArrowDown':
        next = i < 0 ? 0 : Math.min(n - 1, i + 1);
        break;
      case 'ArrowUp':
        next = i < 0 ? n - 1 : Math.max(0, i - 1);
        break;
      case 'Home':
        next = 0;
        break;
      case 'End':
        next = n - 1;
        break;
      case 'Enter':
      case ' ':
        if (i >= 0) toggle(model.items[i]);
        ev.preventDefault();
        return;
      case 'Escape':
        if (i < 0) return;
        select(null);
        ev.preventDefault();
        return;
      default:
        return;
    }
    ev.preventDefault();
    select(model.items[next]);
    reveal(next);
  }

  // What the canvas says to assistive technology: the messages, their
  // participants and their time
  const summary = $derived.by(() => {
    if (!model || !model.items.length) return 'Sequence of messages';
    const names = model.participants.map((p) => p.label);
    const who =
      names.length <= 1
        ? (names[0] ?? '')
        : names.length === 2
          ? `${names[0]} and ${names[1]}`
          : `${names.slice(0, -1).join(', ')} and ${names[names.length - 1]}`;
    const n = model.drawn;
    const span = `${(model.t0 / 1e9).toFixed(1)}–${(model.t1 / 1e9).toFixed(1)} s`;
    const where = names.length <= 1 ? `on ${who}` : `between ${who}`;
    return `Sequence: ${formatCount(n)} ${n === 1 ? 'message' : 'messages'} ${where}, ${span}. Up and down arrows select a message, Enter expands it.`;
  });

  // The selected row, read out as it changes
  const announce = $derived.by(() => {
    const i = selectedIndex;
    if (!model || i < 0) return '';
    const it = model.items[i];
    const more = it.hidden ? `, ${it.hidden} more below, Enter to expand` : '';
    return `${i + 1} of ${model.items.length}: ${it.text}, ${formatTime(it.time)} s${more}`;
  });

  // --- Export ------------------------------------------------------------------

  let exportDark = $state(false);
  let exportTransparent = $state(false);
  let exportGuides = $state(true);

  // Saves the drawing as SVG or PNG
  async function save(kind: 'svg' | 'png'): Promise<void> {
    const w = widened ?? win;
    if (!model || !drawable || !w) return;
    const sc: SequenceScene = { ...scene(), selection: { span: null, seq: null } };
    const t = exportDark ? darkTheme : lightTheme;
    const p = profile ? `${profile.name}: ` : '';
    const title = exportGuides
      ? `${p}sequence, ${formatTime(w.t0)} – ${formatTime(w.t1)} s of guest time`
      : undefined;
    const sz = exportSize(sc, { theme: t, title, legend: exportGuides, width: 800 });
    const opts = { ...sz, theme: t, transparent: exportTransparent, title, legend: exportGuides };
    const fn = (
      s: Parameters<typeof drawSequence>[0],
      ctx: { theme: Theme; title?: string; legend: boolean },
    ) => void drawSequence(s, sc, ctx);
    const name = `sequence-${Math.round(w.t0 / 1e6)}ms`;
    if (kind === 'svg') downloadBlob(svgBlob(exportSvg(fn, opts)), `${name}.svg`);
    else downloadBlob(await exportPng(fn, opts, 2), `${name}.png`);
  }

  // The image menu's items: the formats (named in full when `full`, in the
  // ⋯ menu) and the export options
  function imageItems(full = false): ContextMenuItem[] {
    return [
      {
        label: full ? 'Save image as SVG' : 'SVG',
        icon: 'download',
        disabled: !drawable,
        action: () => void save('svg'),
      },
      {
        label: full ? 'Save image as PNG' : 'PNG',
        icon: 'download',
        disabled: !drawable,
        action: () => void save('png'),
      },
      { sep: true },
      { label: 'Dark', checked: exportDark, action: () => (exportDark = !exportDark) },
      {
        label: 'Transparent background',
        checked: exportTransparent,
        action: () => (exportTransparent = !exportTransparent),
      },
      {
        label: 'Title and legend',
        checked: exportGuides,
        action: () => (exportGuides = !exportGuides),
      },
    ];
  }

  // The image menu: the formats and the export options
  function exportMenu(ev: MouseEvent): void {
    const el = ev.currentTarget as HTMLElement;
    const r = el.getBoundingClientRect();
    openContextMenu(imageItems(), r.left, r.bottom, { returnFocus: el });
  }

  // The ⋯ menu of a short or narrow panel: the image menu (short, the
  // time mode too)
  function moreMenu(ev: MouseEvent): void {
    const el = ev.currentTarget as HTMLElement;
    const r = el.getBoundingClientRect();
    openContextMenu(
      [
        ...(compact
          ? [
              ...TIME_MODES.map((t): ContextMenuItem => ({
                label: t.value === 'scaled' ? 'Time to scale' : 'Time compressed',
                checked: mode === t.value,
                action: () => (settings.mode = t.value),
              })),
              { sep: true } as const,
            ]
          : []),
        ...imageItems(true),
      ],
      r.left,
      r.bottom,
      { returnFocus: el },
    );
  }

  const TIME_MODES = [
    { value: 'compressed' as const, label: 'Compressed' },
    { value: 'scaled' as const, label: 'To scale' },
  ];
</script>

<div class="log-sequence" bind:this={root}>
  <div class="seq-bar" class:compact role="toolbar" aria-label="Sequence">
    <span class="seq-depth-group" role="group" aria-labelledby="seq-depth-label">
      <span id="seq-depth-label" class="seq-label" class:gs-visually-hidden={compact}>Depth</span>
      <Button
        size="sm"
        onclick={() => {
          settings.depth = Math.max(0, (model?.depth ?? depth) - 1);
          settings.expanded = new Set();
        }}
        disabled={!model || model.depth <= model.minDepth}
        aria-label="Fewer levels"
        title="Draw fewer nesting levels"
      >
        −
      </Button>
      <output class="seq-depth" aria-labelledby="seq-depth-label" title="Nesting depth drawn">
        {model?.depth ?? depth}
      </output>
      <Button
        size="sm"
        onclick={() => {
          settings.depth = (model?.depth ?? depth) + 1;
          settings.expanded = new Set();
        }}
        disabled={!model || model.depth >= model.maxDepth}
        aria-label="More levels"
        title="Draw one nesting level more"
      >
        +
      </Button>
    </span>
    {#if !compact}
      <SegmentedControl
        options={TIME_MODES}
        value={mode}
        onChange={(v: 'scaled' | 'compressed') => (settings.mode = v)}
        label="Time"
        size="sm"
      />
      <span class="grow"></span>
    {/if}
    {#if compact || narrow}
      <IconButton
        size="sm"
        tone="panel"
        icon="ellipsis"
        label="More sequence actions"
        title={compact
          ? 'Time to scale or compressed, save the ladder as an image'
          : 'Save the ladder as an image'}
        aria-haspopup="menu"
        onclick={moreMenu}
      />
    {:else}
      <Button
        size="sm"
        onclick={exportMenu}
        aria-haspopup="menu"
        title="Save the ladder as an image"
      >
        Image&nbsp;<span aria-hidden="true">▾</span>
      </Button>
    {/if}
  </div>
  {#if model && model.items.length && widened}
    <div class="seq-note" role="status">
      None in the live window: the newest {LIVE_MESSAGES} messages, {formatTime(widened.t0)} –
      {formatTime(widened.t1)} s
    </div>
  {/if}
  <div class="seq-body" bind:this={scroller} onscroll={onScroll}>
    {#if !meta || meta.records === 0}
      <LogEmpty storeHint={MESSAGES_HINT} />
    {:else if !model || model.items.length === 0}
      <!-- Live, the view looks back past the live window: none held at all -->
      <LogEmpty
        noun="messages"
        storeHint={MESSAGES_HINT}
        scope={logViews.window ? undefined : 'among the records held'}
      />
    {:else}
      <!-- The whole ladder's size, for the scrollbars; the canvas stays in
           sight and draws the rows scrolled -->
      <div class="seq-content" style="width: {size.w}px; height: {size.h}px">
        <!-- role="application": a focusable drawing that takes the arrow keys
             (selecting its marks) itself, named by a summary of what it
             shows; the selection is read out from a live region. -->
        <!-- svelte-ignore a11y_no_interactive_element_to_noninteractive_role -->
        <canvas
          class="plot-surface"
          bind:this={canvas}
          tabindex="0"
          role="application"
          aria-roledescription="sequence diagram"
          aria-label={summary}
          onclick={onClick}
          onkeydown={onKey}
          onmousemove={onMove}
          onmouseleave={() => (hover = null)}
        ></canvas>
      </div>
      <div class="gs-visually-hidden" aria-live="polite">{announce}</div>
    {/if}
    {#if hover}
      <div
        class="seq-tip"
        role="tooltip"
        style="left: {Math.min(
          hover.x + 12 + (scroller?.scrollLeft ?? 0),
          (scroller?.scrollLeft ?? 0) + viewW - 260,
        )}px; top: {hover.y + 14 + (scroller?.scrollTop ?? 0)}px"
      >
        <div class="tip-time">
          {formatTime(hover.item.time)} s{hover.item.index > 0
            ? ` (${formatGap(hover.item.gap)})`
            : ''}
        </div>
        <div>{hover.item.event || 'text'} · depth {hover.item.depth}</div>
        <div>{hover.item.text}</div>
        {#if hover.item.endText}<div>{hover.item.endText}</div>{/if}
        {#if hover.item.hidden}<div class="tip-more">
            Click to expand {hover.item.hidden} below
          </div>{/if}
      </div>
    {/if}
  </div>
</div>

<style>
  .log-sequence {
    position: relative;
    display: flex;
    flex-direction: column;
    height: 100%;
    min-height: 0;
  }
  /* A short panel: the toolbar floats over the time column's corner */
  .seq-bar.compact {
    position: absolute;
    z-index: 1;
    top: 0;
    left: 0;
    flex-wrap: nowrap;
    gap: var(--gs-space-1);
    padding: var(--gs-space-1) var(--gs-space-1-5);
    border-bottom: 0;
    background: var(--gs-surface-app);
  }
  .seq-depth-group {
    display: inline-flex;
    align-items: center;
    gap: var(--gs-space-1-5);
  }
  .compact .seq-depth-group {
    gap: var(--gs-space-1);
  }
  .seq-content {
    position: relative;
  }
  .seq-content .plot-surface {
    position: sticky;
    top: 0;
  }
  .plot-surface:focus-visible {
    outline: 2px solid var(--gs-focus-ring);
    outline-offset: -2px;
  }
  .seq-bar {
    display: flex;
    align-items: center;
    flex-wrap: wrap;
    gap: var(--gs-space-1-5);
    padding: var(--gs-space-1) var(--gs-space-2);
    border-bottom: var(--gs-border-width) solid var(--gs-border);
    font-size: var(--gs-font-size-xs);
  }
  .seq-label {
    color: var(--gs-text-muted);
  }
  .seq-depth {
    min-width: 1ch;
    text-align: center;
    font-family: var(--gs-font-mono);
  }
  .seq-note {
    padding: var(--gs-space-0-5) var(--gs-space-2);
    border-bottom: var(--gs-border-width) solid var(--gs-border-subtle);
    color: var(--gs-text-muted);
    font-size: var(--gs-font-size-xs);
  }
  .grow {
    flex: 1 1 auto;
  }
  .seq-body {
    position: relative;
    flex: 1 1 auto;
    min-height: 0;
    overflow: auto;
    background: var(--gs-surface-app);
  }
  .plot-surface {
    display: block;
  }
  .seq-tip {
    position: absolute;
    z-index: var(--gs-z-popover);
    max-width: 250px;
    padding: var(--gs-space-1) var(--gs-space-1-5);
    background: var(--gs-menu-bg);
    color: var(--gs-menu-fg);
    border: var(--gs-border-width) solid var(--gs-border);
    border-radius: var(--gs-radius-sm);
    box-shadow: var(--gs-shadow-popup);
    font-size: var(--gs-font-size-xs);
    pointer-events: none;
    overflow-wrap: anywhere;
  }
  .tip-time {
    font-family: var(--gs-font-mono);
    color: var(--gs-text-muted);
  }
  .tip-more {
    color: var(--gs-text-subtle);
  }
</style>
