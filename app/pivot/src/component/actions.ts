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
