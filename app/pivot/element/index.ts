// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Entry of the custom-element bundle: importing it defines <pivot-table>,
// and re-exports the core so a non-Svelte host needs one import.

import './PivotTableElement.svelte';

export * from '../src/core/index.js';
