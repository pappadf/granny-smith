# @granny-smith/pivot

A pivot table over columnar data, in three layers that each stand alone:

1. **Core** -- framework-free TypeScript: a column-source interface, the
   grouping engine, aggregators, derived attributes, a versioned JSON
   configuration and CSV export. Pure functions over typed arrays, so a host
   can run them in a worker.
2. **Renderers** -- a virtualised DOM table (sticky headers, totals, heatmap
   shading) and four charts (stacked bars, grouped bars, line, heatmap) drawn
   through [`@granny-smith/draw`](../draw), so every chart exports as SVG or PNG.
3. **Component** -- a Svelte 5 component with the configuration UI, also
   compiled to a `<pivot-table>` custom element for hosts that do not use Svelte.

Runtime dependencies: `@granny-smith/draw`, and Svelte 5 as an (optional)
peer dependency for the component. MIT licensed.

```sh
npm install
npm test           # vitest (jsdom)
npm run lint       # eslint + prettier --check
npm run check      # svelte-check (types)
npm run build      # dist/: core, renderers, component, element bundle
npm run demo       # the demo page (vite dev server)
```

The package reads `@granny-smith/draw` from `../draw/src` while developing
(tsconfig `paths` and a Vite alias), so it checks, tests and builds without
`../draw` being built first; the published files import `@granny-smith/draw`.

## Entry points

| Import                        | Contents                                                        |
| ----------------------------- | --------------------------------------------------------------- |
| `@granny-smith/pivot`         | core + renderers (no Svelte)                                    |
| `@granny-smith/pivot/svelte`  | `PivotTable`, `FilterPopup` (Svelte 5 components)               |
| `@granny-smith/pivot/element` | defines `<pivot-table>`; self-contained bundle, re-exports core |

## Data in: a column source

```ts
type AttributeType = 'category' | 'number' | 'time';

interface PivotAttribute {
  name: string;
  type: AttributeType;
  label?: string;
  ordered?: boolean; // category: dictionary order is the sort order
}

interface PivotSource {
  length: number;
  attributes: PivotAttribute[];
  codes(attr: string): Uint32Array; // category: index into dictionary
  dictionary(attr: string): string[];
  values(attr: string): Float64Array; // number and time (NaN = missing)
  binned?(attr: string, width: number): BinnedColumn | undefined; // pre-binned, optional
}
```

Most users start from plain objects:

```ts
import { fromObjects } from '@granny-smith/pivot';

const source = fromObjects(records); // numbers -> number, Dates -> time, else category
const source2 = fromObjects(records, { types: { t: 'time' }, attributes: ['t', 'task'] });
```

`new ColumnSource(length, { name: Column, ... })` wraps ready columns, where
`Column` is `{ type: 'category', codes, dictionary, ordered? }` or
`{ type: 'number' | 'time', values }`.

### Pre-binned data

A host with rollups answers time-binned pivots without raw rows:

```ts
interface BinnedColumn {
  start: number; // lower edge of bin 0; a multiple of width
  width: number;
  counts: Float64Array; // records per bin (length = number of bins)
  sums?: Record<string, Float64Array>; // per number attribute, sum per bin
  by?: Record<string, BinnedBreakdown>; // per category attribute
}
interface BinnedBreakdown {
  counts: Float64Array; // bins x dictionary(attr).length, bin-major
  sums?: Record<string, Float64Array>; // same layout
}
```

The engine calls `binned(attr, width)` when the configuration has exactly
one `timeBin` derived attribute on a `time` attribute on its axes, at most one
plain category attribute beside it (on an axis or as the only filtered
attribute, with include/exclude filters), and an aggregator that can read
pre-aggregated rows (`count`, `sum`, `average` and their share variants). If
`binned` returns `undefined`, or the configuration does not qualify, the raw
columns are read. `result.binned` tells which path answered.

## Configuration

A plain JSON object, versioned with `v`:

```ts
interface PivotConfig {
  v: 1;
  rows: string[]; // attribute names, outermost first
  cols: string[];
  aggregator: { name: string; attr?: string };
  derived: DerivedSpec[]; // { name, fn, attr, ...params }
  filters: Record<string, ValueFilter>; // { include?, exclude?, min?, max? }
  sort: { rows: SortOrder; cols: SortOrder }; // 'key-asc' | 'key-desc' | 'value-asc' | 'value-desc'
  renderer: 'table' | 'table-heatmap' | 'bars-stacked' | 'bars-grouped' | 'line' | 'heatmap';
}
```

```json
{
  "v": 1,
  "rows": ["second"],
  "cols": ["task"],
  "aggregator": { "name": "count" },
  "derived": [{ "name": "second", "fn": "timeBin", "attr": "t", "width": 1000 }],
  "filters": { "kind": { "exclude": ["trap"] } },
  "sort": { "rows": "key-asc", "cols": "value-desc" },
  "renderer": "bars-stacked"
}
```

`defaultConfig()` returns an empty configuration (count of all records).
`validateConfig(json, source?)` checks the shape, fills missing optional
fields, and -- given a source -- checks every attribute, aggregator and
derived function it names; it returns `{ ok: true, config }` or
`{ ok: false, errors }`.

Filters: on a category, `include` (wins when present; `[]` means nothing) or
`exclude` by label; on a number or time, `min`/`max` (inclusive). Value
sorting orders rows by their row totals and columns by their column totals.

## Computing

```ts
const result = computePivot(source, config, { maxCells: 4_000_000 });
cellValue(result, row, col);
toCSV(result, { separator: ',', totals: true });
```

`PivotResult` is plain data (arrays and typed arrays), safe to post from a
worker: `rowAttrs`, `colAttrs`, `rowKeys: string[][]`, `colKeys: string[][]`,
`cells: Float64Array` (row-major, `NaN` where no record fell), `rowTotals`,
`colTotals`, `grandTotal`, `aggregator`, `records`, `binned`.

Grouping is two passes over the columns: keys are mixed-radix integers over
dictionary codes, counted into typed arrays; no object is created per row. A
million records group in tens of milliseconds (`tests/perf.test.ts`).
Number and time attributes placed on an axis group by distinct value; bin
them with a derived attribute first.

## Extension points

### Aggregators

Shipped: `count`, `sum`, `average`, `min`, `max`, `distinct`, and
`countShareTotal|Row|Col`, `sumShareTotal|Row|Col`.

```ts
registerAggregator({
  name: 'range',
  label: 'Range',
  input: 'number', // 'none' | 'number' | 'any'
  weighted: false, // true if it can read pre-aggregated rows (binned path)
  create(input, slots) {
    // input.values / input.codes / input.weights
    const lo = new Float64Array(slots).fill(Infinity);
    const hi = new Float64Array(slots).fill(-Infinity);
    return {
      add: (slot, row) => {
        lo[slot] = Math.min(lo[slot], input.values![row]);
        hi[slot] = Math.max(hi[slot], input.values![row]);
      },
      value: (slot) => hi[slot] - lo[slot],
    };
  },
});
```

An accumulator keeps per-slot state in typed arrays; slots are cells, row
totals, column totals and the grand total. Share variants set `share` and
`base`; the engine divides by the matching total.

### Derived attributes

Shipped: `timeBin` (`width`, `format: 'number' | 'iso'`), `numBin`
(`width`, `origin`), `topN` (`n`, `other`), `displayName` (`map`). Each
derived attribute may build on an earlier one.

```ts
registerDerived('parity', (source, spec) => {
  const v = source.values(spec.attr);
  const codes = Uint32Array.from(v, (x) => x % 2);
  return { type: 'category', codes, dictionary: ['even', 'odd'] };
});
// or with metadata for the UI:
registerDerived('parity', { label: 'Parity', accepts: ['number'], params: [], compute });
```

## Renderers

```ts
const table = renderTable(container, result, {
  heatmap: 'none' | 'all' | 'rows' | 'cols',
  heatColor: '#4e79a7',
  totals: true,
  rowHeight: 24,
  overscan: 10,
  format: (v) => string,
  onCellClick: ({ row, col, value }) => {},
});
table.update(nextResult, nextOptions);
table.destroy();
```

The table is themed with CSS custom properties (`--pvt-bg`, `--pvt-fg`,
`--pvt-muted`, `--pvt-border`, `--pvt-head-bg`, `--pvt-font`); its stylesheet
(`TABLE_CSS`) is injected once per document.

```ts
const layout = drawPivotChart(
  surface,
  result,
  'bars-stacked' | 'bars-grouped' | 'line' | 'heatmap',
  chartOptions,
);
hitTest(layout.marks, x, y)?.datum; // { row, col, value }

const svg = exportSvg(pivotDrawFn(result, 'line'), {
  width: 800,
  height: 400,
  theme: 'dark',
  title: 'Faults',
});
const png = await exportPng(pivotDrawFn(result, 'line'), { width: 800, height: 400 }, 2);
```

`pivotChartData(result)` gives the categories (row keys) and series (column
keys) view used by the bar and line charts.

## Component

```svelte
<script>
  import { PivotTable } from '@granny-smith/pivot/svelte';
  let config = $state(defaultConfig());
</script>

<PivotTable {source} bind:config onchange={(c) => save(c)} theme="dark" title="Page faults" />
```

Props: `source: PivotSource`, `config?: PivotConfig` (bindable),
`onchange?: (config) => void`, `theme?: 'light' | 'dark'`, `title?: string`
(chart exports), `filename?: string` (export file base name).

UI: an attribute list; Rows and Columns zones (HTML5 drag and drop between
the list and the zones, or the `+ add` pickers; `×` removes); a value filter
per attribute (`▾`); a sort toggle per axis (A→Z, Z→A, 1→9, 9→1); renderer
and aggregator pickers; a form to add derived attributes; CSV, SVG and PNG
export (tables export their image as a heatmap chart). Charts show a tooltip
computed from the drawn layout.

## Custom element

```html
<script type="module">
  import { fromObjects, defaultConfig } from '@granny-smith/pivot/element';
  const el = document.querySelector('pivot-table');
  el.source = fromObjects(rows);
  el.config = { ...defaultConfig(), rows: ['task'], renderer: 'table-heatmap' };
  el.addEventListener('change', (e) => console.log(e.detail)); // the new config
</script>
<pivot-table theme="dark"></pivot-table>
```

The element renders in light DOM (no shadow root) and bundles the Svelte
runtime, so the host needs nothing else.
