// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Pressing a control hides its tooltip until the pointer leaves it.
//
// The browser hides a `title` tooltip on the press itself -- a press the
// browser's own window sees.  One dispatched into the page (Playwright,
// DevTools: Input.dispatchMouseEvent) is not, so the tooltip opens after the
// click and stays over the Mac's screen, and in a recording of the page,
// until the real pointer moves.  Taking the title away while the pressed
// control has the pointer hides it in both cases.

// Tab stops, which no control's label uses: a change of them lays the
// control out again with the same picture (see hide).
const TAB_SIZES = ['7', '8'];

interface Pressed {
  el: HTMLElement;
  title: string;
  observer: MutationObserver;
}

// An attachment for a group of controls (a toolbar).
export function pressHidesTooltip(root: HTMLElement): () => void {
  let pressed: Pressed | null = null;

  // Chromium reads the title under a resting pointer again only after a
  // layout, so removing the attribute alone would leave the tooltip up.
  function hide(el: HTMLElement): void {
    el.removeAttribute('title');
    el.style.tabSize = el.style.tabSize === TAB_SIZES[0] ? TAB_SIZES[1] : TAB_SIZES[0];
  }

  function restore(): void {
    if (!pressed) return;
    const { el, title, observer } = pressed;
    pressed = null;
    observer.disconnect();
    document.removeEventListener('pointerover', onOver, true);
    el.style.removeProperty('tab-size');
    el.setAttribute('title', title);
  }

  // Watched on the document: a control the press disabled gets no
  // pointerleave of its own.
  function onOver(ev: Event): void {
    if (pressed && !pressed.el.contains(ev.target as Node)) restore();
  }

  function onDown(ev: PointerEvent): void {
    // A finger or a pen shows no tooltip.
    if (ev.pointerType !== 'mouse') return;
    const el = (ev.target as Element).closest<HTMLElement>('[title]');
    if (!el || !root.contains(el)) return;
    restore();
    const p: Pressed = {
      el,
      title: el.title,
      // The press can change the title (Pause becomes Run): the new one is
      // the one to put back.
      observer: new MutationObserver(() => {
        if (!el.title) return;
        p.title = el.title;
        hide(el);
      }),
    };
    pressed = p;
    hide(el);
    p.observer.observe(el, { attributes: true, attributeFilter: ['title'] });
    document.addEventListener('pointerover', onOver, true);
  }

  root.addEventListener('pointerdown', onDown, true);
  return () => {
    root.removeEventListener('pointerdown', onDown, true);
    restore();
  };
}
