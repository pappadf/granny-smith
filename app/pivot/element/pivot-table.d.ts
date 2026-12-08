// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Types of the custom-element bundle: importing it defines <pivot-table>;
// it re-exports the core.

import type { PivotConfig } from '../core/config.js';
import type { PivotSource } from '../core/types.js';

export * from '../core/index.js';

// The <pivot-table> element's properties.
export interface PivotTableElement extends HTMLElement {
  source: PivotSource | undefined;
  config: PivotConfig;
  theme: 'light' | 'dark';
  title: string;
  filename: string;
}

declare global {
  interface HTMLElementTagNameMap {
    'pivot-table': PivotTableElement;
  }
}
