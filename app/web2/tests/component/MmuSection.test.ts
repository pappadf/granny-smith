import { render, fireEvent, waitFor } from '@testing-library/svelte';
import { describe, it, expect, beforeEach } from 'vitest';
import MmuSection from '@/components/panel-views/debug/MmuSection.svelte';
import { machine } from '@/state/machine.svelte';
import { debug } from '@/state/debug.svelte';

beforeEach(() => {
  machine.mmuEnabled = true;
  machine.mmuKind = '68030_pmmu'; // MmuSection gates on the typed capability kind
  debug.sections.mmu = true;
  debug.mmuSubtab = 'state';
  debug.mmuSupervisor = false;
});

describe('MmuSection', () => {
  it('is hidden when the machine has no MMU', () => {
    machine.mmuEnabled = false;
    machine.mmuKind = 'none';
    const { container } = render(MmuSection);
    // The CollapsibleSection isn't rendered at all when MMU is off.
    expect(container.querySelector('.section')).toBeNull();
  });

  it('renders the State, Translate, Map and Descriptors tabs + the S/U toggle', async () => {
    const { container } = render(MmuSection);
    await waitFor(() => {
      const tabs = Array.from(container.querySelectorAll('.tab')).map((e) => e.textContent?.trim());
      expect(tabs).toEqual(['State', 'Translate', 'Map', 'Descriptors']);
    });
    const suBtns = container.querySelectorAll('.su-btn');
    expect(suBtns.length).toBe(2);
  });

  // It shows on every MMU kind, not only a 68030.
  it.each(['68040', 'ppc_601', 'ppc_604', 'lisa_segment'] as const)(
    'shows for a %s MMU',
    (kind) => {
      machine.mmuKind = kind;
      const { container } = render(MmuSection);
      expect(container.querySelector('.section')).not.toBeNull();
    },
  );

  it('clicking a tab switches the active subtab', async () => {
    const { container } = render(MmuSection);
    const translateTab = Array.from(container.querySelectorAll('.tab')).find(
      (e) => e.textContent?.trim() === 'Translate',
    ) as HTMLElement;
    await fireEvent.click(translateTab);
    await waitFor(() => {
      expect(debug.mmuSubtab).toBe('translate');
    });
  });

  it('S/U toggle updates debug.mmuSupervisor', async () => {
    const { container } = render(MmuSection);
    const sBtn = Array.from(container.querySelectorAll('.su-btn')).find(
      (e) => e.textContent?.trim() === 'S',
    ) as HTMLElement;
    await fireEvent.click(sBtn);
    expect(debug.mmuSupervisor).toBe(true);
  });
});

// At each stop the S/U toggle follows the privilege the CPU stopped at.
describe('MmuSection S/U at a stop', () => {
  it('follows SR.S of each new debug frame', async () => {
    const { debugFrame } = await import('@/state/debugFrame.svelte');
    debug.mmuSupervisor = false;
    render(MmuSection);
    debugFrame.current = {
      arch: 'm68k',
      pc: 0,
      rawRegs: { sr: 0x2704 },
      regs: null,
      rows: [],
    } as never;
    await waitFor(() => expect(debug.mmuSupervisor).toBe(true));
    debugFrame.current = {
      arch: 'm68k',
      pc: 0,
      rawRegs: { sr: 0x0004 },
      regs: null,
      rows: [],
    } as never;
    await waitFor(() => expect(debug.mmuSupervisor).toBe(false));
    debugFrame.current = null;
  });
});
