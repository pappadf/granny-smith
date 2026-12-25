# @granny-smith/draw

A small drawing surface with two backends -- **Canvas 2D** for the live view
and **SVG** for vector export -- and the chart helpers drawn through it:
scales, axes, legend, title, bar / line / heatmap charts and time lanes.

Framework-free TypeScript, no runtime dependencies. MIT licensed.

```sh
npm install
npm test           # vitest
npm run lint       # eslint + prettier --check
npm run check      # tsc --noEmit
npm run build      # dist/*.js + dist/*.d.ts
```

A consumer that resolves the package through `node_modules` (e.g.
`"@granny-smith/draw": "file:../draw"`) reads `dist/`, so run `npm run build`
here first; `app/pivot` instead reads `src/` directly while developing.

## The surface

Every chart draws through one interface:

```ts
interface Surface {
  readonly width: number; // CSS pixels
  readonly height: number;
  clear(background?: string): void;
  rect(x, y, w, h, style: ShapeStyle): void; // { fill, stroke, lineWidth, dash, opacity }
  line(x1, y1, x2, y2, style: LineStyle): void; // { stroke, lineWidth, dash, opacity, cap }
  path(input: Point[] | PathCommand[], style: ShapeStyle): void; // ['M',x,y] ['L',x,y] ['Q',..] ['C',..] ['Z']
  text(x, y, str, style: TextStyle): void; // { size, family, weight, color, align, baseline, rotate, opacity }
  image(x, y, w, h, img: SurfaceImage): void; // { url, bitmap? }, fitted inside, centred
  measureText(str, style: TextStyle): number;
  pushClip(x, y, w, h): void;
  popClip(): void;
  save(): void; // translation + clip state (a group)
  restore(): void;
  translate(dx, dy): void;
}
```

Backends:

- `new CanvasSurface(ctx, { width, height, pixelRatio })` over any
  `CanvasRenderingContext2D`-like context (on-screen, `OffscreenCanvas`, or a
  test double). `surfaceForCanvas(canvas, width, height, dpr?)` sizes a
  `<canvas>` for the device pixel ratio and wraps it.
- `new SvgSurface({ width, height, title?, measure? })`; `toString()` returns a
  standalone SVG document. All text and attribute values are escaped. Text is
  measured with a character-width heuristic (`approxTextWidth`) unless a
  `measure` function is given.

An image is drawn from its `url` in SVG (give a `data:` URL so the file stands
alone) and from its decoded `bitmap` on a canvas (nothing is drawn without one).

## Themes

`lightTheme`, `darkTheme`, `resolveTheme('light' | 'dark' | Theme)`,
`withTransparentBackground(theme)`. `CATEGORICAL` is a ten-colour categorical
palette; `seriesColor(theme, i)`, `heatColor(theme, t)`, `mixColor`,
`contrastText`.

## Scales

- `linearScale(domain, range, { nice?, format? })`
- `timeScale(domain, range, { unit?, mode?: 'elapsed' | 'clock', format? })` --
  `unit` is seconds per domain unit (e.g. `1e-6` for microseconds); ticks fall
  on clock-friendly steps (1-2-5 below a second, then 1, 2, 5, 10, 15, 30 s,
  minutes, hours, days). `'elapsed'` labels durations (`4 ms`, `1:30`),
  `'clock'` labels UTC wall-clock time.
- `bandScale(count, range, { paddingInner?, paddingOuter? })` for categories.
- `niceStep`, `niceDomain`, `formatNumber` (SI suffixes), `formatDuration`,
  `formatClock`, `timeStep`.

A continuous `Scale` has `map`, `invert`, `ticks(count)` and `format(v, count)`.

## Guides

`drawAxis(s, { orient, x, y, length, ticks, theme, label?, grid?, tickSize? })`
with `scaleTicks(scale, n)` or `bandTicks(band, labels)`; crowded horizontal
labels are rotated and thinned. `drawLegend(s, items, x, y, maxWidth, theme)`
wraps entries and returns their rectangles; `measureLegend`. `drawTitle`.
`drawFrame(s, opts)` draws background, title and legend and returns the area
left for the plot.

## Charts

Each renderer draws through a surface and returns a `ChartLayout<T>`:
`{ plot, marks: Mark<T>[], legend, xScale?, yScale? }`, where a `Mark<T>` is a
rectangle plus the datum it stands for. A host computes hover and selection
from the same layout with `hitTest(marks, x, y)` or `marksInRect(marks, rect)`.

Common options (`ChartOptions`): `theme`, `rect`, `title`, `subtitle`,
`legend`, `xLabel`, `yLabel`, `background`, `valueFormat`.

- `drawBarChart(s, { categories, series }, { mode: 'stacked' | 'grouped' })` --
  `Mark<BarDatum>` with `{ category, series, value, base }`; negative values
  stack downward.
- `drawLineChart(s, { x, series }, { xType: 'linear' | 'time' | 'category', timeUnit, timeMode, pointRadius, lineWidth })`
  -- NaN breaks a line; `Mark<LineDatum>` per point.
- `drawHeatmap(s, { rows, cols, values }, { showValues, domain })` -- cells
  coloured along the theme's ramp, with a ramp legend; `Mark<HeatDatum>`.
- `drawLanes(s, { lanes, items, markers, legendItems }, { domain, timeUnit, timeMode, laneHeight, laneGap, minItemWidth, labelWidth, itemLabels })`
  -- horizontal bars on labelled lanes over a time axis, markers as dashed
  vertical lines; returns `LanesLayout` (marks of kind `item` / `marker`,
  each lane's rectangle and the time scale). Items narrower than
  `minItemWidth` pixels are widened so they stay visible.

## Export

```ts
type DrawFn = (s: Surface, ctx: { theme; width; height; title?; legend: boolean }) => void;

exportSvg(draw, { width, height, theme?, transparent?, title?, legend? }): string;
exportPng(draw, opts, scale = 2): Promise<Blob>; // OffscreenCanvas or <canvas>; browser only
svgBlob(svg): Blob;
downloadBlob(blob, filename): void; // browser only
```

The same draw function serves the live canvas, SVG export and PNG export:

```ts
const draw: DrawFn = (s, { theme, title, legend }) =>
  drawBarChart(s, data, { theme, title, legend, mode: 'stacked' });

const svg = exportSvg(draw, { width: 800, height: 400, theme: 'dark', title: 'Page faults' });
downloadBlob(await exportPng(draw, { width: 800, height: 400 }, 2), 'faults.png');
```
