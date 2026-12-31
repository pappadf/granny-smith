// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

import { render, fireEvent } from '@testing-library/svelte';
import { tick } from 'svelte';
import { it, expect, vi, afterEach } from 'vitest';
import PreviewNoticeDialog from '@/components/dialogs/PreviewNoticeDialog.svelte';
import { machine } from '@/state/machine.svelte';

afterEach(() => {
  vi.unstubAllGlobals();
  machine.status = 'no-machine';
});

it('stays closed after Continue where localStorage is blocked', async () => {
  const blocked = () => {
    throw new Error('blocked');
  };
  vi.stubGlobal('localStorage', { getItem: blocked, setItem: blocked });
  const { findByText, queryByText } = render(PreviewNoticeDialog);
  await fireEvent.click(await findByText('Continue'));
  for (const s of ['running', 'paused', 'running'] as const) {
    machine.status = s;
    await tick();
    expect(queryByText('Continue')).toBeNull();
  }
});
