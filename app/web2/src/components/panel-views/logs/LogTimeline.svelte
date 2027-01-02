<script lang="ts" module>
  import { startFrameCapture } from '@/state/logFrames.svelte';
  // Thumbnails are taken from the moment the Logs panel's code loads, so
  // the frame lane has them for times before the Timeline was opened
  startFrameCapture();
</script>

<script lang="ts">
  // The Timeline: the store's records on lanes over guest time (lanes.ts
  // decides the lanes and their marks, timelineDraw.ts draws them through
  // app/draw).  Live it follows the newest records (Fit while live shows
  // them all, still following); any zoom or pan sets the shared window
  // (paused).  Wheel zooms, drag or the arrow keys pan, shift-drag selects
  // a range for its totals, click selects a mark (linked with the other
  // views), hover shows the record and the screen at that time over a
  // mark, and the time on the axis anywhere.  Lanes with nothing in the
  // window (idle) are hidden unless asked for.  A drag never selects the
  // page's text.  The panel's filters apply: lanes only for the streams
  // the class, source and event filters let through, and under a level or
  // text filter only the matching raw records (never density from the
  // rollups, which cannot be filtered; past the rows asked for, the
  // earliest, with a note).  The window's time shows in the panel's scope
  // control and the records drawn in its status line; the legend folds
  // into Legend ▾, and in a narrow panel the idle lanes' toggle and the
  // image menu into ⋯; in a short one the toolbar floats over the label
  // column's corner, everything but the zoom in ⋯.  ↑/↓ select the marks
  // in time from the keyboard.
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
  import Checkbox from '@/components/ui/Checkbox.svelte';
  import LogEmpty from './LogEmpty.svelte';
  import IconButton from '@/components/ui/IconButton.svelte';
  import Modal from '@/components/common/Modal.svelte';
  import { openContextMenu, type ContextMenuItem } from '@/components/common/ContextMenu.svelte';
  import { logStore, logQuery } from '@/state/logStore.svelte';
  import {
    activeProfile,
    fitLive,
    logViews,
    MIN_SPAN,
    noteStoreMeta,
    selectRecord,
    selectSpan,
    setInView,
    setLogWindow,
    shownWindow,
  } from '@/state/logViews.svelte';
  import { filteredStreams, formatCount, rowFilter } from './logFilter.svelte';
  import { logFrames, frameAt } from '@/state/logFrames.svelte';
  import { resolved } from '@/state/appearance.svelte';
  import { readToken } from '@/lib/tokens';
  import {
    buildTimeline,
    drawnRecords,
    fetchTimeline,
    idleLanes,
    laneRows,
    planLanes,
    rangeTotals,
    type LaneRow,
    type TimelineModel,
    type TItem,
  } from '@/logstore/lanes';
  import { formatTime, renderText } from '@/logstore/render';
  import { formatGap } from '@/logstore/sequence';
  import {
    drawTimeline,
    exportHeight,
    legendOf,
    thumbPlacements,
    type HitDatum,
    type TimelineGeom,
    type TimelineScene,
  } from './timelineDraw';

  const meta = $derived(logStore.meta);
  const profile = $derived(activeProfile());
  // Lanes for the streams the panel's class, source and event filters let
  // through; the level and text filters choose the raw records drawn
  const plan = $derived(meta ? planLanes(meta, profile, filteredStreams(meta)) : null);
  const match = $derived(rowFilter());

  // The window: the shared one, every record held (Fit while live), or the
  // newest liveSpan of records (logViews.shownWindow, which the Sequence
  // view shares)
  const win = $derived(shownWindow(meta));

  // A Clear while a window is held goes back to Live
  $effect(() => noteStoreMeta(meta));

  let collapsed = $state(new Set<string>());
  // The marks of the last window queried
  let model = $state<TimelineModel | null>(null);
  // Lanes with nothing in the window show only when asked for
  let showIdle = $state(false);
  const idle = $derived(plan && model ? idleLanes(plan, model) : new Set<string>());

  // The rows from the plan and the window's marks alone (split values and
  // nesting included), so the same store and window lay out the same
  // whatever was shown before
  const rows = $derived.by((): LaneRow[] => {
    if (!plan) return [];
    return laneRows(plan, {
      splitValues: model?.splitValues ?? new Map(),
      nest: model?.nest ?? plan.nest,
      collapsed,
      hidden: showIdle ? undefined : idle,
    });
  });

  let modelWin = $state<{ t0: number; t1: number }>({ t0: 0, t1: 1 });
  let width = $state(600);
  let height = $state(300);
  let scrollY = $state(0);
  let range = $state<[number, number] | null>(null);
  let geom = $state<TimelineGeom | null>(null);

  // --- Queries ---------------------------------------------------------------

  let querying = false;
  let again = false;
  let lastQuery = 0;
  let timer: ReturnType<typeof setTimeout> | null = null;

  $effect(() => {
    void meta?.generation;
    void win;
    void plan;
    void match;
    void width;
    schedule();
  });

  // Coalesces queries: at most one every 100 ms while records stream in
  function schedule(): void {
    if (timer !== null) return;
    const wait = Math.max(0, 100 - (Date.now() - lastQuery));
    timer = setTimeout(() => {
      timer = null;
      void refresh();
    }, wait);
  }

  // Raw rows one window may hold, all lanes together (past it the busiest
  // lanes draw from their rollups): what the page builds and draws stays
  // bounded however many records the store holds
  const TOTAL_ROWS = 20000;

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
        const m = meta;
        const p = plan;
        const w = win;
        const f = match;
        if (!m || !p || !w || !(w.t1 > w.t0)) {
          model = null;
          continue;
        }
        const plotW = Math.max(100, width - 160);
        try {
          const input = await fetchTimeline(logQuery, p, w.t0, w.t1, m.tmax, {
            limit: Math.min(20000, Math.max(2000, plotW * 3)),
            binWidth: ((w.t1 - w.t0) / plotW) * 2,
            spanLimit: 20000,
            total: TOTAL_ROWS,
            match: f,
          });
          model = buildTimeline(p, input);
        } catch (e) {
          // The lanes and the axis still draw, without marks
          console.warn('[timeline] window query failed', e);
          model = buildTimeline(p, { t0: w.t0, t1: w.t1, now: m.tmax, windows: [], spans: [] });
        }
        modelWin = w;
      } while (again);
    } finally {
      querying = false;
    }
  }

  // --- Drawing ----------------------------------------------------------------

  let canvas = $state<HTMLCanvasElement | null>(null);
  let body = $state<HTMLDivElement | null>(null);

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
      marker: t('--gs-danger-fg', base.marker),
    };
  }
  const theme = $derived(liveTheme());
  const accent = $derived.by(() => {
    void resolved.version;
    return readToken('--gs-accent') || undefined;
  });

  // Before the first answer the lanes and the axis draw empty
  const EMPTY: TimelineModel = {
    items: [],
    counters: [],
    markers: [],
    frames: [],
    splitValues: new Map(),
    nest: new Map(),
    legend: new Map(),
    domain: { values: new Map(), lanes: [] },
  };

  // What the next drawing shows
  function scene(): TimelineScene {
    const w = model ? modelWin : (win ?? modelWin);
    return {
      rows,
      model: model ?? EMPTY,
      t0: w.t0,
      t1: w.t1,
      selection: { span: logViews.selection.span, seq: logViews.selection.seq },
      range,
      scrollY,
      accent,
    };
  }

  let frame = 0;
  let frameTimer: ReturnType<typeof setTimeout> | null = null;
  $effect(() => {
    void model;
    if (!model) void win; // the empty lanes follow the window until the first answer
    void rows;
    void logViews.selection;
    void range;
    void width;
    void height;
    void scrollY;
    void theme;
    void canvas;
    void legendOpen;
    void short;
    void barW;
    void barH;
    requestDraw();
  });

  // Draws at the next frame, of the state then.  A pending drawing is
  // never put off again (changes faster than frames, a busy store, must
  // not starve it), and one the browser holds back past 250 ms (frames
  // throttled under load) runs from a timer instead
  function requestDraw(): void {
    if (frame) return;
    const run = (): void => {
      if (frame) cancelAnimationFrame(frame);
      if (frameTimer !== null) clearTimeout(frameTimer);
      frame = 0;
      frameTimer = null;
      draw();
    };
    frame = requestAnimationFrame(run);
    frameTimer = setTimeout(run, 250);
  }

  $effect(() => () => {
    if (frame) cancelAnimationFrame(frame);
    if (frameTimer !== null) clearTimeout(frameTimer);
  });

  // Draws the canvas from the last answers
  function draw(): void {
    if (!canvas || width < 10 || height < 10) {
      geom = null;
      return;
    }
    const s = surfaceForCanvas(canvas, width, height);
    s.clear(theme.background);
    geom = drawTimeline(s, scene(), {
      theme,
      legend: legendOpen,
      full: false,
      minLabelW: short ? barW + 4 : undefined,
      minPlotY: short ? barH + 2 : undefined,
    });
  }

  // The records drawn in the window: under a level or text filter only
  // matching ones (no density is drawn then)
  const drawnCount = $derived(model ? drawnRecords(model, modelWin.t0, modelWin.t1) : 0);

  // The status line: the records drawn in the window, as each answer lands
  // (`+` when a filter matched more than were asked for)
  $effect(() => {
    if (model) setInView(drawnCount, drawnCount === 1 ? 'record' : 'records', !!model.capped);
    // Nothing to query (the records cleared, paused): no count to keep
    else if (!meta || meta.records === 0 || !win) setInView(0, 'records');
  });

  // A narrow panel: the idle lanes' toggle and the image menu fold into ⋯
  const COMPACT_WIDTH = 460;
  const compact = $derived(width > 0 && width < COMPACT_WIDTH);
  // A short panel (the default bottom panel's height): the toolbar floats
  // over the label column's corner, all but the zoom in ⋯
  const SHORT_HEIGHT = 250;
  let rootH = $state(400);
  let root = $state<HTMLDivElement | null>(null);
  let barW = $state(0);
  let barH = $state(0);
  // (not in a narrow one, whose label column cannot spare the room: there
  // the toolbar keeps its row, the idle lanes and the image in ⋯)
  const short = $derived(rootH > 0 && rootH < SHORT_HEIGHT && width >= 520);
  $effect(() => {
    if (!root || typeof ResizeObserver === 'undefined') return;
    const el = root;
    const ro = new ResizeObserver(() => (rootH = el.clientHeight));
    ro.observe(el);
    return () => ro.disconnect();
  });

  // --- Legend -------------------------------------------------------------------

  // The legend's entries: the colour keys the window's marks use
  const legendCount = $derived(model ? legendOf({ ...scene(), model }, theme).length : 0);
  // Folded when it has more entries than read at a glance, until chosen
  const LEGEND_OPEN_MAX = 8;
  let legendChoice = $state<boolean | null>(null);
  const legendOpen = $derived(legendChoice ?? legendCount <= LEGEND_OPEN_MAX);

  $effect(() => {
    if (!body || typeof ResizeObserver === 'undefined') return;
    const el = body;
    const ro = new ResizeObserver(() => {
      width = el.clientWidth;
      height = el.clientHeight;
    });
    ro.observe(el);
    return () => ro.disconnect();
  });

  // Rows scrolled: the content below the plot's height
  const overflow = $derived(geom ? Math.max(0, geom.contentHeight - geom.plot.h) : 0);
  $effect(() => {
    if (scrollY > overflow) scrollY = overflow;
  });

  // --- Window -----------------------------------------------------------------

  function setWin(t0: number, t1: number): void {
    if (t1 - t0 < MIN_SPAN) {
      const c = (t0 + t1) / 2;
      t0 = c - MIN_SPAN / 2;
      t1 = c + MIN_SPAN / 2;
    }
    setLogWindow(t0, t1);
  }

  // Zooms by a factor about a time (the middle when not given)
  function zoom(factor: number, at?: number): void {
    const w = win;
    if (!w) return;
    const c = at ?? (w.t0 + w.t1) / 2;
    setWin(c - (c - w.t0) * factor, c + (w.t1 - c) * factor);
  }

  // Moves the window by a fraction of its width
  function pan(frac: number): void {
    const w = win;
    if (!w) return;
    const d = (w.t1 - w.t0) * frac;
    setWin(w.t0 + d, w.t1 + d);
  }

  // Shows every record the store holds: live, still following new ones
  function fitAll(): void {
    if (!meta || !Number.isFinite(meta.tmin) || !(meta.tmax > meta.tmin)) return;
    if (logViews.window) setWin(meta.tmin, meta.tmax);
    else fitLive();
  }

  // --- Pointer ----------------------------------------------------------------

  let drag: {
    x: number;
    y: number;
    t0: number;
    t1: number;
    range: boolean;
    moved: boolean;
  } | null = null;
  // The pointer over the plot; what is under it is worked out from the
  // last drawing, so it follows a zoom or pan (and new records) at once
  let pointer = $state<{ x: number; y: number } | null>(null);
  const hover = $derived.by(
    (): { x: number; y: number; datum: HitDatum | null; time: number } | null => {
      const g = geom;
      const p = pointer;
      if (!g || !p || !inPlot(p.x, p.y) || p.y < g.plot.y) return null;
      const m = hitTest(g.marks, p.x, p.y);
      return { x: p.x, y: p.y, datum: m?.datum ?? null, time: g.x.invert(p.x) };
    },
  );

  // An event's position on the canvas
  function local(ev: PointerEvent | WheelEvent | MouseEvent): { x: number; y: number } {
    const r = canvas!.getBoundingClientRect();
    return { x: ev.clientX - r.left, y: ev.clientY - r.top };
  }

  // Whether a point is over the lanes or the axis
  function inPlot(x: number, y: number): boolean {
    const p = geom?.plot;
    return !!p && x >= p.x && x <= p.x + p.w && y >= p.y - 22 && y <= p.y + p.h;
  }

  // Wheel: zoom about the pointer, pan sideways; over the labels, scroll the rows
  function onWheel(ev: WheelEvent): void {
    if (!geom || !win) return;
    const { x, y } = local(ev);
    if (!inPlot(x, y)) {
      // Over the labels the wheel scrolls the rows
      scrollY = Math.max(0, Math.min(overflow, scrollY + ev.deltaY));
      ev.preventDefault();
      return;
    }
    ev.preventDefault();
    if (Math.abs(ev.deltaX) > Math.abs(ev.deltaY) || ev.shiftKey) {
      pan((ev.shiftKey ? ev.deltaY : ev.deltaX) / geom.plot.w);
      return;
    }
    zoom(Math.exp(ev.deltaY * 0.002), geom.x.invert(x));
  }

  // Starts a pan, or a range with shift; a group's heading folds.  The
  // press never starts a text selection (a shift-drag would select the
  // panel's text otherwise)
  function onDown(ev: PointerEvent): void {
    if (!geom || !win || ev.button !== 0) return;
    ev.preventDefault();
    window.getSelection()?.removeAllRanges();
    canvas?.focus();
    const { x, y } = local(ev);
    // A group's heading folds its lanes
    if (x < geom.plot.x) {
      const g = geom.rows.find((r) => y >= r.y && y < r.y + r.h && r.y >= geom!.plot.y);
      if (g?.row.kind === 'group') {
        // eslint-disable-next-line svelte/prefer-svelte-reactivity -- replaced whole, not mutated in place
        const next = new Set(collapsed);
        if (next.has(g.row.group)) next.delete(g.row.group);
        else next.add(g.row.group);
        collapsed = next;
      }
      return;
    }
    if (!inPlot(x, y)) return;
    (ev.currentTarget as HTMLElement).setPointerCapture(ev.pointerId);
    drag = { x, y, t0: win.t0, t1: win.t1, range: ev.shiftKey, moved: false };
    if (ev.shiftKey) {
      const t = geom.x.invert(x);
      range = [t, t];
    }
  }

  // Pans, grows the range, or updates the hover
  function onMove(ev: PointerEvent): void {
    if (!geom) return;
    const { x, y } = local(ev);
    if (drag) {
      if (Math.abs(x - drag.x) > 3) drag.moved = true;
      if (drag.range && range) range = [range[0], geom.x.invert(x)];
      else if (drag.moved) {
        const dt = ((x - drag.x) / geom.plot.w) * (drag.t1 - drag.t0);
        setWin(drag.t0 - dt, drag.t1 - dt);
      }
      pointer = null;
      return;
    }
    pointer = { x, y };
  }

  // Ends a drag; a click without moving selects what is under it
  function onUp(ev: PointerEvent): void {
    const d = drag;
    drag = null;
    if (!d || !geom) return;
    if (d.range) {
      if (range && Math.abs(geom.x.map(range[1]) - geom.x.map(range[0])) < 3) range = null;
      return;
    }
    if (d.moved) return;
    const { x, y } = local(ev);
    const m = hitTest(geom.marks, x, y);
    pick(m?.datum ?? null);
  }

  // Selects a mark (linked with the other views), or clears the selection
  function pick(d: HitDatum | null): void {
    if (!d) {
      selectRecord(null);
      return;
    }
    if (d.kind === 'marker') selectRecord(d.marker.seq, d.marker.stream);
    else if (d.kind === 'item') {
      const it = d.item;
      if (it.type === 'density') return;
      // A span with its begin record (an END without its BEGIN: the end's)
      if (it.type === 'bar' && it.span && !it.value) selectSpan(it.span, it.stream, it.seq);
      else selectRecord(it.seq, it.stream, it.span || null);
    }
  }

  // The marks the keyboard steps through, in time: bars, ticks and
  // markers on the rows in sight (density stands for no one record)
  function steppable(): HitDatum[] {
    const g = geom;
    if (!g) return [];
    // eslint-disable-next-line svelte/prefer-svelte-reactivity -- a local, not state
    const seen = new Set<TItem>();
    const out: { t: number; d: HitDatum }[] = [];
    for (const m of g.marks) {
      const d = m.datum;
      if (d.kind === 'item' && d.item.type !== 'density' && !seen.has(d.item)) {
        seen.add(d.item);
        out.push({ t: Math.max(d.item.t0, modelWin.t0), d });
      } else if (d.kind === 'marker') out.push({ t: d.marker.t, d });
    }
    return out.sort((a, b) => a.t - b.t).map((x) => x.d);
  }

  // Whether a mark is the one selected
  function isSelected(d: HitDatum): boolean {
    const sel = logViews.selection;
    if (d.kind === 'marker') return sel.seq === d.marker.seq;
    if (d.kind !== 'item') return false;
    if (sel.seq !== null && d.item.seq === sel.seq) return true;
    return sel.seq === null && !!sel.span && d.item.span === sel.span;
  }

  // Moves the selection to the next (or previous) mark in time
  function step(dir: 1 | -1): void {
    const list = steppable();
    if (!list.length) return;
    const i = list.findIndex(isSelected);
    const next = i < 0 ? (dir > 0 ? 0 : list.length - 1) : i + dir;
    if (next < 0 || next >= list.length) return;
    pick(list[next]);
  }

  // Keys: arrows pan, ↑/↓ select the marks in turn, + and - zoom, Escape
  // clears the range (else the selection)
  function onKey(ev: KeyboardEvent): void {
    switch (ev.key) {
      case 'ArrowDown':
        step(1);
        break;
      case 'ArrowUp':
        step(-1);
        break;
      case 'ArrowLeft':
        pan(-0.1);
        break;
      case 'ArrowRight':
        pan(0.1);
        break;
      case '+':
      case '=':
        zoom(0.5);
        break;
      case '-':
      case '_':
        zoom(2);
        break;
      case 'Escape':
        if (range) range = null;
        else if (logViews.selection.seq !== null || logViews.selection.span !== null)
          selectRecord(null);
        else return;
        break;
      default:
        return;
    }
    ev.preventDefault();
  }

  // --- Tooltip -----------------------------------------------------------------

  // The hover's record (nothing over empty space: the axis shows the time)
  const tip = $derived.by(() => {
    if (!hover || !meta || !plan || !hover.datum) return null;
    const d = hover.datum;
    const lines: string[] = [];
    let title = `${formatTime(hover.time)} s`;
    if (d?.kind === 'item') {
      const it = d.item;
      const site = plan.sites.get(it.stream);
      const st = meta.streams[it.stream];
      const src = meta.sources.find((s) => s.id === st?.source);
      title = `${formatTime(it.t0)} s`;
      if (it.type !== 'tick') title += ` · ${formatGap(it.t1 - it.t0).slice(1)}`;
      lines.push(`${src?.path || site?.cls || ''} · ${site?.event || 'text'}`);
      if (it.type === 'density')
        lines.push(
          it.value !== undefined && it.value !== ''
            ? `${it.value}: ${Math.round((it.frac ?? 0) * 100)}% of the time`
            : `${Math.round(it.count ?? 0)} records`,
        );
      else if (site && it.values) lines.push(renderText(site, it.values));
      if (it.lost) lines.push('no end recorded: a later one has ended since');
      else if (it.open === 'right') lines.push('still open');
      if (it.open === 'left') lines.push('began before the records held');
    } else if (d?.kind === 'marker') {
      title = `${formatTime(d.marker.t)} s`;
      lines.push(d.marker.label || 'marker');
    } else if (d?.kind === 'counter') {
      const p = d.line.points[d.index];
      title = `${formatTime(p.t)} s`;
      lines.push(`${plan.sites.get(d.line.stream)?.event ?? ''} = ${p.v}`);
    }
    const f = logFrames.thumbs.length ? frameAt(hover.time) : null;
    return { title, lines, frame: f?.url ?? null };
  });

  // Thumbnails over the frame lane, one per thumbnail width
  const thumbs = $derived.by(() => {
    const g = geom;
    if (!g || !logFrames.thumbs.length || !model) return [];
    return thumbPlacements(g, modelWin.t0, modelWin.t1, frameAt).map((p) => ({
      left: p.x,
      top: p.y,
      url: p.thumb.url,
      key: `${p.x}`,
    }));
  });

  // --- Assistive technology ------------------------------------------------------

  // What the canvas says: its lanes, its window and the records drawn
  const summary = $derived.by(() => {
    const lanes = rows.filter((r) => r.kind !== 'group').length;
    const w = model ? modelWin : win;
    const span = w ? `, ${(w.t0 / 1e9).toFixed(1)}–${(w.t1 / 1e9).toFixed(1)} s` : '';
    const n = model ? drawnCount : 0;
    return (
      `Timeline: ${lanes} ${lanes === 1 ? 'lane' : 'lanes'}${span}, ` +
      `${formatCount(n)} ${n === 1 ? 'record' : 'records'}. ` +
      'Up and down arrows select the marks in time, left and right pan, plus and minus zoom.'
    );
  });

  // The selected mark, read out as it changes
  const announce = $derived.by(() => {
    const sel = logViews.selection;
    if (!model || !plan || (sel.seq === null && !sel.span)) return '';
    const it = model.items.find(
      (q) =>
        q.type !== 'density' &&
        ((sel.seq !== null && q.seq === sel.seq) || (sel.seq === null && q.span === sel.span)),
    );
    if (it) {
      const site = plan.sites.get(it.stream);
      const text = it.label || (site && it.values ? renderText(site, it.values) : '');
      const lane = rows.find((r) => r.key === it.lane)?.label ?? '';
      return `${lane}: ${text}, ${formatTime(it.t0)} s`;
    }
    const mk = model.markers.find((q) => q.seq === sel.seq);
    return mk ? `Marker ${mk.label}, ${formatTime(mk.t)} s` : '';
  });

  // --- Range totals ------------------------------------------------------------

  const totals = $derived(
    range && model && Math.abs(range[1] - range[0]) > 0
      ? rangeTotals(model, rows, range[0], range[1]).filter(
          (t) => t.count || t.spans || t.states.length,
        )
      : [],
  );

  // --- Export ------------------------------------------------------------------

  let exportDark = $state(false);
  let exportTransparent = $state(false);
  let exportGuides = $state(true);

  // The scene an export draws: every row, no range or selection, and the
  // screen thumbnails the live view lays over the frame lane (decoded
  // first for a PNG)
  function exportScene(bitmaps?: Map<string, HTMLImageElement>): TimelineScene {
    return {
      ...scene(),
      scrollY: 0,
      range: null,
      selection: { span: null, seq: null },
      thumbs: logFrames.thumbs.length ? { at: frameAt, bitmaps } : undefined,
    };
  }

  // The thumbnails an export of the window can show (those thumbPlacements
  // lets through), decoded; one that fails to decode is left out
  async function decodeThumbs(): Promise<Map<string, HTMLImageElement>> {
    const { t0, t1 } = modelWin;
    // eslint-disable-next-line svelte/prefer-svelte-reactivity -- a local, not state
    const urls = new Set<string>();
    for (const f of logFrames.thumbs) if (f.time >= t0 - (t1 - t0) && f.time <= t1) urls.add(f.url);
    // eslint-disable-next-line svelte/prefer-svelte-reactivity -- a local, not state
    const out = new Map<string, HTMLImageElement>();
    await Promise.all(
      [...urls].map(async (url) => {
        const img = new Image();
        img.src = url;
        try {
          await img.decode();
          out.set(url, img);
        } catch {
          // left out
        }
      }),
    );
    return out;
  }

  // An export's title: the profile and the window
  function exportTitle(): string {
    const p = profile ? `${profile.name}: ` : '';
    return `${p}${formatTime(modelWin.t0)} – ${formatTime(modelWin.t1)} s of guest time`;
  }

  // Saves the drawing as SVG or PNG
  async function save(kind: 'svg' | 'png'): Promise<void> {
    if (!model) return;
    const sc = exportScene(kind === 'png' ? await decodeThumbs() : undefined);
    const t = exportDark ? darkTheme : lightTheme;
    const w = Math.max(800, width);
    const title = exportGuides ? exportTitle() : undefined;
    const opts = {
      width: w,
      height: exportHeight(sc, { theme: t, title, legend: exportGuides, width: w }),
      theme: t,
      transparent: exportTransparent,
      title,
      legend: exportGuides,
    };
    const fn = (
      s: Parameters<typeof drawTimeline>[0],
      ctx: { theme: Theme; title?: string; legend: boolean },
    ) =>
      void drawTimeline(s, sc, {
        theme: ctx.theme,
        title: ctx.title,
        legend: ctx.legend,
        full: true,
      });
    const name = `timeline-${Math.round(modelWin.t0 / 1e6)}ms`;
    if (kind === 'svg') downloadBlob(svgBlob(exportSvg(fn, opts)), `${name}.svg`);
    else downloadBlob(await exportPng(fn, opts, 2), `${name}.png`);
  }

  // The image menu's items: the formats (named in full when `full`, in
  // the ⋯ menu) and the export options
  function imageItems(full = false): ContextMenuItem[] {
    return [
      {
        label: full ? 'Save image as SVG' : 'SVG',
        icon: 'download',
        action: () => void save('svg'),
      },
      {
        label: full ? 'Save image as PNG' : 'PNG',
        icon: 'download',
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

  // The ⋯ menu of a narrow or short panel: the idle lanes' toggle and the
  // image menu (short, the legend and the controls' help too)
  function moreMenu(ev: MouseEvent): void {
    const el = ev.currentTarget as HTMLElement;
    const r = el.getBoundingClientRect();
    const idleItems: ContextMenuItem[] = idle.size
      ? [
          { label: 'Show idle lanes', checked: showIdle, action: () => (showIdle = !showIdle) },
          { sep: true },
        ]
      : [];
    const shortItems: ContextMenuItem[] = short
      ? [
          ...(legendCount
            ? [{ label: 'Legend', checked: legendOpen, action: () => (legendChoice = !legendOpen) }]
            : []),
          { label: 'Mouse and keyboard controls…', action: () => (helpOpen = true) },
          { sep: true },
        ]
      : [];
    openContextMenu([...shortItems, ...idleItems, ...imageItems(true)], r.left, r.bottom, {
      returnFocus: el,
    });
  }

  // The help popover, anchored under its button: what the pointer and the keys do
  let helpOpen = $state(false);
  let helpBtn = $state<HTMLElement | null>(null);
  let moreBtn = $state<HTMLButtonElement | null>(null);
  const HELP = [
    { keys: 'Wheel, + / −', does: 'Zoom in or out (the wheel about the pointer)' },
    { keys: 'Drag, ← / →, sideways scroll', does: 'Pan' },
    { keys: 'Shift-drag', does: 'Measure a range: its totals per lane show below' },
    { keys: 'Esc', does: 'Clear the range, else the selection' },
    { keys: 'Click, ↑ / ↓', does: 'Select a mark (in every view); the arrows step in time' },
    { keys: 'Click a group', does: 'Fold or unfold its lanes' },
    { keys: 'Wheel over the labels', does: 'Scroll the lanes' },
    { keys: 'Fit', does: 'Show every record held (live, it keeps following)' },
  ];
</script>

<div class="log-timeline" bind:this={root}>
  <div
    class="tl-bar"
    class:short
    role="toolbar"
    aria-label="Timeline"
    bind:clientWidth={barW}
    bind:clientHeight={barH}
  >
    <Button
      size="sm"
      onclick={() => zoom(0.5)}
      aria-label="Zoom the timeline in"
      title="Zoom the timeline in (+)"
    >
      +
    </Button>
    <Button
      size="sm"
      onclick={() => zoom(2)}
      aria-label="Zoom the timeline out"
      title="Zoom the timeline out (−)"
    >
      −
    </Button>
    <Button size="sm" onclick={fitAll} aria-label="Fit the timeline" title="Show every record held">
      Fit
    </Button>
    {#if !short}
      <span class="grow"></span>
      {#if legendCount}
        <Button
          size="sm"
          variant="ghost"
          onclick={() => (legendChoice = !legendOpen)}
          aria-expanded={legendOpen}
          title={legendOpen ? 'Hide the legend' : `Show the legend (${legendCount} colours)`}
        >
          Legend&nbsp;<span aria-hidden="true">{legendOpen ? '▴' : '▾'}</span>
        </Button>
      {/if}
      {#if !compact}
        <!-- Always there, so its coming and going never moves the toolbar -->
        <Checkbox
          size="sm"
          bind:checked={showIdle}
          disabled={!idle.size}
          label="Show idle lanes"
          title={!idle.size
            ? 'Every lane has records in this window'
            : idle.size === 1
              ? 'Show the lane with no records in this window'
              : `Show the ${idle.size} lanes with no records in this window`}
        />
      {/if}
      <Button
        size="sm"
        bind:ref={helpBtn}
        onclick={() => (helpOpen = !helpOpen)}
        aria-label="Timeline controls"
        aria-haspopup="dialog"
        aria-expanded={helpOpen}
        title="Mouse and keyboard controls"
      >
        ?
      </Button>
    {/if}
    {#if compact || short}
      <IconButton
        size="sm"
        tone="panel"
        icon="ellipsis"
        label="More timeline actions"
        title={short
          ? 'Legend, controls, idle lanes, save the window as an image'
          : 'Show idle lanes, save the window as an image'}
        aria-haspopup="menu"
        bind:ref={moreBtn}
        onclick={moreMenu}
      />
    {:else}
      <Button
        size="sm"
        onclick={exportMenu}
        aria-haspopup="menu"
        title="Save the visible window as an image"
      >
        Image&nbsp;<span aria-hidden="true">▾</span>
      </Button>
    {/if}
  </div>
  {#if model?.capped}
    <div class="tl-note" role="status">
      Showing the first {formatCount(drawnCount)} matching records — narrow the window to see the rest
    </div>
  {/if}
  <Modal
    open={helpOpen}
    variant="popover"
    anchor={short ? moreBtn : helpBtn}
    title="Timeline controls"
    closeButton
    onClose={() => (helpOpen = false)}
  >
    <dl class="tl-keys">
      {#each HELP as h (h.keys)}
        <dt>{h.keys}</dt>
        <dd>{h.does}</dd>
      {/each}
    </dl>
  </Modal>
  <div class="tl-body" bind:this={body}>
    {#if !meta || meta.records === 0 || !win}
      <LogEmpty />
    {:else}
      <!-- role="application": a focusable drawing that takes the arrow keys
           (selecting its marks) itself, named by a summary of what it
           shows; the selection is read out from a live region. -->
      <!-- svelte-ignore a11y_no_interactive_element_to_noninteractive_role -->
      <canvas
        class="plot-surface"
        bind:this={canvas}
        tabindex="0"
        role="application"
        aria-roledescription="timeline"
        aria-label={summary}
        onwheel={onWheel}
        onpointerdown={onDown}
        onpointermove={onMove}
        onpointerup={onUp}
        onpointerleave={() => (pointer = null)}
        onmousedown={(e) => e.preventDefault()}
        onkeydown={onKey}
      ></canvas>
      {#if model && !model.items.length && !model.counters.length && !model.markers.length && !model.frames.length}
        <LogEmpty boxed />
      {/if}
      <div class="gs-visually-hidden" aria-live="polite">{announce}</div>
      {#each thumbs as t (t.key)}
        <img class="tl-thumb" src={t.url} alt="" style="left: {t.left}px; top: {t.top}px" />
      {/each}
      {#if geom && overflow > 0}
        <!-- The rows' scrollbar: the canvas draws the rows scrolled by it -->
        <div
          class="tl-scroll"
          style="top: {geom.plot.y}px; height: {geom.plot.h}px"
          onscroll={(e) => (scrollY = (e.currentTarget as HTMLDivElement).scrollTop)}
          {@attach (el: HTMLDivElement) => {
            if (Math.abs(el.scrollTop - scrollY) > 1) el.scrollTop = scrollY;
          }}
        >
          <div style="height: {geom.contentHeight}px"></div>
        </div>
      {/if}
      {#if hover && geom}
        <div
          class="tl-cursor"
          style="left: {hover.x}px; top: {geom.plot.y}px; height: {geom.plot.h}px"
        ></div>
        <!-- The pointer's time, on the axis -->
        <div
          class="tl-cursor-time"
          style="left: {Math.max(
            geom.plot.x,
            Math.min(hover.x, geom.plot.x + geom.plot.w),
          )}px; top: {geom.plot.y}px"
        >
          {formatTime(hover.time)} s
        </div>
      {/if}
      {#if tip && hover}
        <div
          class="tl-tip"
          role="tooltip"
          style="left: {Math.min(hover.x + 12, width - 260)}px; top: {hover.y + 14}px"
        >
          <div class="tip-time">{tip.title}</div>
          {#each tip.lines as l, i (i)}<div>{l}</div>{/each}
          {#if tip.frame}<img
              class="tip-frame"
              src={tip.frame}
              alt="The screen at this time"
            />{/if}
        </div>
      {/if}
    {/if}
  </div>
  {#if totals.length && range}
    <div class="tl-totals">
      <div class="totals-head">
        <span>
          {formatTime(Math.min(...range))} – {formatTime(Math.max(...range))} s ({formatGap(
            Math.abs(range[1] - range[0]),
          ).slice(1)})
        </span>
        <Button
          size="sm"
          variant="ghost"
          onclick={() => (range = null)}
          title="Clear the range (Esc)"
        >
          Clear
        </Button>
      </div>
      <div class="totals-scroll">
        <table class="totals">
          <thead>
            <tr>
              <th scope="col" class="lane">Lane</th>
              <th scope="col" class="num">Records</th>
              <th scope="col" class="num">Spans</th>
              <th scope="col" class="num">Mean span</th>
              <th scope="col">Time per value</th>
            </tr>
          </thead>
          <tbody>
            {#each totals as t (t.key)}
              <tr>
                <th scope="row" title={t.label}>{t.label}</th>
                <td class="num">{t.count}</td>
                <td class="num">{t.spans || ''}</td>
                <td class="num">{t.spans ? formatGap(t.meanSpan).slice(1) : ''}</td>
                <td
                  class="values"
                  title={t.states
                    .map((s) => `${s.value} ${(s.share * 100).toFixed(1)}%`)
                    .join(' · ')}
                >
                  {t.states
                    .slice(0, 5)
                    .map((s) => `${s.value} ${(s.share * 100).toFixed(1)}%`)
                    .join(' · ')}
                </td>
              </tr>
            {/each}
          </tbody>
        </table>
      </div>
    </div>
  {/if}
</div>

<style>
  .log-timeline {
    position: relative;
    display: flex;
    flex-direction: column;
    height: 100%;
    min-height: 0;
  }
  .tl-bar {
    display: flex;
    flex-wrap: wrap;
    align-items: center;
    gap: var(--gs-space-1-5);
    padding: var(--gs-space-1) var(--gs-space-2);
    border-bottom: var(--gs-border-width) solid var(--gs-border);
    font-size: var(--gs-font-size-xs);
  }
  .tl-keys {
    display: grid;
    grid-template-columns: max-content 1fr;
    gap: var(--gs-space-1) var(--gs-space-3);
    margin: 0;
    font-size: var(--gs-font-size-xs);
  }
  .tl-keys dt {
    font-family: var(--gs-font-mono);
    color: var(--gs-text-muted);
    white-space: nowrap;
  }
  .tl-keys dd {
    margin: 0;
  }
  .grow {
    flex: 1 1 auto;
  }
  .tl-body {
    position: relative;
    flex: 1 1 auto;
    min-height: 0;
    overflow: hidden;
    background: var(--gs-surface-app);
    user-select: none;
  }
  .plot-surface {
    display: block;
    touch-action: none;
    user-select: none;
  }
  .tl-thumb {
    position: absolute;
    width: 56px;
    height: 40px;
    object-fit: contain;
    pointer-events: none;
    border: var(--gs-border-width) solid var(--gs-border-subtle);
  }
  .tl-scroll {
    position: absolute;
    right: 0;
    width: var(--gs-space-3);
    overflow-y: auto;
  }
  .tl-note {
    padding: var(--gs-space-0-5) var(--gs-space-2);
    border-bottom: var(--gs-border-width) solid var(--gs-border-subtle);
    color: var(--gs-text-muted);
    font-size: var(--gs-font-size-xs);
  }
  .tl-cursor-time {
    position: absolute;
    transform: translate(-50%, -100%);
    padding: 0 var(--gs-space-1);
    background: var(--gs-surface-app);
    border: var(--gs-border-width) solid var(--gs-border-subtle);
    border-radius: var(--gs-radius-sm);
    color: var(--gs-text-muted);
    font-family: var(--gs-font-mono);
    font-size: var(--gs-font-size-xs);
    white-space: nowrap;
    pointer-events: none;
  }
  .tl-cursor {
    position: absolute;
    width: var(--gs-border-width);
    background: var(--gs-text-subtle);
    pointer-events: none;
  }
  .tl-tip {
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
  .tip-frame {
    display: block;
    margin-top: var(--gs-space-1);
    width: 192px;
    image-rendering: pixelated;
  }
  /* The range's totals: one font, at most five rows in sight, the rest
     scrolled under a fixed heading */
  .tl-totals {
    flex: 0 0 auto;
    display: flex;
    flex-direction: column;
    max-height: 45%;
    min-height: 0;
    border-top: var(--gs-border-width) solid var(--gs-border);
    font-size: var(--gs-font-size-xs);
    font-variant-numeric: var(--gs-numeric);
    padding: var(--gs-space-0-5) var(--gs-space-2) var(--gs-space-1);
  }
  .totals-head {
    display: flex;
    align-items: center;
    justify-content: space-between;
    color: var(--gs-text-muted);
  }
  .totals-scroll {
    --row-h: 20px;
    min-height: 0;
    max-height: calc(6 * var(--row-h) + 2px);
    overflow: auto;
  }
  .totals {
    border-collapse: collapse;
    width: 100%;
  }
  .totals th,
  .totals td {
    height: var(--row-h);
    box-sizing: border-box;
    padding: 0 var(--gs-space-3) 0 0;
    text-align: left;
    vertical-align: middle;
    white-space: nowrap;
  }
  .totals thead th {
    position: sticky;
    top: 0;
    font-weight: normal;
    color: var(--gs-text-muted);
    background: var(--gs-surface-app);
    border-bottom: var(--gs-border-width) solid var(--gs-border-subtle);
  }
  .totals tbody th {
    font-weight: normal;
    max-width: 16em;
    overflow: hidden;
    text-overflow: ellipsis;
  }
  .totals .num {
    text-align: right;
  }
  .totals td.values {
    width: 100%;
    max-width: 0;
    padding-right: 0;
    overflow: hidden;
    text-overflow: ellipsis;
  }
  /* A short panel: the toolbar floats over the label column's corner */
  .tl-bar.short {
    position: absolute;
    z-index: 1;
    top: 0;
    left: 0;
    flex-wrap: nowrap;
    gap: var(--gs-space-1);
    padding: var(--gs-space-0-5) var(--gs-space-1-5);
    border-bottom: 0;
    background: var(--gs-surface-app);
  }
  .plot-surface:focus-visible {
    outline: 2px solid var(--gs-focus-ring);
    outline-offset: -2px;
  }
</style>
