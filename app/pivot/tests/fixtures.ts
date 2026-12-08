// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Small shared datasets for the tests.

import { defaultConfig, type PivotConfig } from '../src/core/config';

// Eight records over task, kind, size and time.
export const rows = [
  { task: 'Finder', kind: 'read', size: 10, t: 5 },
  { task: 'Finder', kind: 'read', size: 20, t: 15 },
  { task: 'Finder', kind: 'write', size: 5, t: 25 },
  { task: 'MacWrite', kind: 'read', size: 40, t: 35 },
  { task: 'MacWrite', kind: 'write', size: 1, t: 45 },
  { task: 'MacWrite', kind: 'write', size: 3, t: 55 },
  { task: 'System', kind: 'fault', size: 7, t: 65 },
  { task: 'Finder', kind: 'fault', size: 2, t: 75 },
];

// A configuration with overrides.
export function cfg(patch: Partial<PivotConfig>): PivotConfig {
  return { ...defaultConfig(), ...patch };
}
