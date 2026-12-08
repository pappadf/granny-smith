<script lang="ts">
  // The Sequence view: the messages of the Timeline's window as a ladder
  // (sequence.ts builds it, sequenceDraw.ts draws it through app/draw).
  // A depth control chooses how deep in the span nesting to draw; clicking
  // an arrow selects it (linked with the Timeline) and expands or folds
  // its children alone.  Time is to scale or compressed.  Past ARROW_LIMIT
  // arrows it draws the newest ARROW_LIMIT and says how many it left out.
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
  import LogEmpty from './LogEmpty.svelte';
  import SegmentedControl from '@/components/ui/SegmentedControl.svelte';
  import { openContextMenu } from '@/components/common/ContextMenu.svelte';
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
    liveHeight,
    sequenceWidth,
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
  let viewW = $state(600);
  let viewH = $state(300);
  let geom = $state<SequenceGeom | null>(null);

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
  const size = $derived.by(() => {
    if (!model) return { w: 0, h: 0 };
    const body = bodyHeight(model, mode, Math.max(100, viewH - liveHeight(0, 0)));
    return { w: sequenceWidth(model, viewW), h: liveHeight(body, 0) };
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
    // One drawing per frame, of the state then: a pending one is never
    // put off again, so changes faster than frames cannot starve it
    if (frame) return;
    frame = requestAnimationFrame(() => {
      frame = 0;
      if (!canvas || !drawable) return;
      const s = surfaceForCanvas(canvas, size.w, size.h);
      s.clear(theme.background);
      geom = drawSequence(s, scene(), { theme, legend: false });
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

  // --- Pointer ----------------------------------------------------------------

  let hover = $state<{ x: number; y: number; item: SeqItem } | null>(null);

  // The item under the pointer
  function at(ev: MouseEvent): SeqItem | null {
    if (!geom || !canvas) return null;
    const r = canvas.getBoundingClientRect();
    return hitTest(geom.marks, ev.clientX - r.left, ev.clientY - r.top)?.datum ?? null;
  }

  // Pans, grows the range, or updates the hover
  function onMove(ev: MouseEvent): void {
    const it = at(ev);
    const r = scroller!.getBoundingClientRect();
    hover = it ? { x: ev.clientX - r.left, y: ev.clientY - r.top, item: it } : null;
  }

  // Selects an item and expands or folds its span's children
  function onClick(ev: MouseEvent): void {
    const it = at(ev);
    if (!it) {
      selectRecord(null);
      return;
    }
    // A span with its begin record, when drawn (else the record clicked)
    if (it.span && (it.begin || it.end))
      selectSpan(
        it.span,
        it.stream,
        model?.items.find((q) => q.begin && q.span === it.span)?.seq ?? it.seq,
      );
    else selectRecord(it.seq, it.stream, it.span || null);
    // Expand or fold the children of this span alone
    if (it.begin && (it.hidden || it.expanded)) {
      // eslint-disable-next-line svelte/prefer-svelte-reactivity -- replaced whole, not mutated in place
      const next = new Set(expanded);
      if (next.has(it.span)) next.delete(it.span);
      else next.add(it.span);
      settings.expanded = next;
    }
  }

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

  // The image menu: the formats and the export options
  function exportMenu(ev: MouseEvent): void {
    const r = (ev.currentTarget as HTMLElement).getBoundingClientRect();
    openContextMenu(
      [
        { label: 'SVG', icon: 'download', disabled: !drawable, action: () => void save('svg') },
        { label: 'PNG', icon: 'download', disabled: !drawable, action: () => void save('png') },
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
      ],
      r.left,
      r.bottom,
    );
  }

  const TIME_MODES = [
    { value: 'compressed' as const, label: 'Compressed' },
    { value: 'scaled' as const, label: 'To scale' },
  ];
</script>

<div class="log-sequence">
  <div class="seq-bar" role="toolbar" aria-label="Sequence">
    <span class="seq-label">Depth</span>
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
    <span class="seq-depth" aria-label="Nesting depth">{model?.depth ?? depth}</span>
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
    <SegmentedControl
      options={TIME_MODES}
      value={mode}
      onChange={(v: 'scaled' | 'compressed') => (settings.mode = v)}
      label="Time"
      size="sm"
    />
    <span class="grow"></span>
    <Button size="sm" onclick={exportMenu} aria-haspopup="menu" title="Save the ladder as an image">
      Image&nbsp;<span aria-hidden="true">▾</span>
    </Button>
  </div>
  {#if model && model.items.length && (model.tooMany || widened)}
    <div class="seq-note" role="status">
      {#if widened}
        <div>
          None in the live window: the newest {LIVE_MESSAGES} messages, {formatTime(widened.t0)} –
          {formatTime(widened.t1)} s
        </div>
      {/if}
      {#if model.tooMany}
        <div>
          {formatCount(model.drawn)} of {formatCount(model.arrows)}{truncated ? '+' : ''} · earlier ↑
          — narrow the window to see more{model.depth > model.minDepth
            ? ', or reduce the depth'
            : ''}
        </div>
      {/if}
    </div>
  {/if}
  <div class="seq-body" bind:this={scroller}>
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
      <canvas
        class="plot-surface"
        bind:this={canvas}
        aria-label="Sequence of messages"
        onclick={onClick}
        onmousemove={onMove}
        onmouseleave={() => (hover = null)}
      ></canvas>
    {/if}
    {#if hover}
      <div
        class="seq-tip"
        role="tooltip"
        style="left: {Math.min(
          hover.x + 12 + (scroller?.scrollLeft ?? 0),
          viewW - 260,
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
    display: flex;
    flex-direction: column;
    height: 100%;
    min-height: 0;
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
