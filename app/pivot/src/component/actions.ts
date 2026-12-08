// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// What the pivot view hands its toolbar snippets, so a host can present
// exports its own way (a menu) and hide the built-in buttons.
export interface PivotActions {
  // Whether there is a result to export.
  canExport: boolean;
  // Download the result as CSV.
  exportCsv: () => void;
  // Download the chart (a heatmap for tables) as SVG.
  exportSvg: () => void;
  // Download the chart (a heatmap for tables) as PNG at twice the size.
  exportPng: () => Promise<void>;
}

// A toolbar snippet, `Snippet<[PivotActions]>` (or a snippet without
// parameters).  Typed structurally so that a host compiling these sources
// with its own copy of Svelte's types can pass its snippets.
export type PivotToolbarSnippet = (actions: PivotActions) => unknown;

// A host's classes and attributes for the view's controls, each a map of
// attribute names to values (`class` added to the view's own), so a host
// skin can style them as its own controls: `button` for the text buttons,
// `select` and `selectWrap` for each select and the span around it (with
// its chevron, `chevron`), `input` for the text fields.
export interface PivotParts {
  button?: Record<string, string>;
  select?: Record<string, string>;
  selectWrap?: Record<string, string>;
  chevron?: Record<string, string>;
  input?: Record<string, string>;
}
