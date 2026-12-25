// Caps Lock — the host key mirrored into the guest latch and the ⇪ indicator.
//
// Caps Lock is a mechanically locking key on the emulated keyboards, and
// booting Copland D11E4 requires it latched when the machine powers on.
// Browser key events cannot express "held": macOS delivers a keydown only
// when the host caps state turns ON and a keyup only when it turns OFF,
// other hosts report momentary presses, and the emscripten C callbacks
// cannot see the host state at all.  What the DOM *can* see, on every
// keyboard event, is the truth: `getModifierState('CapsLock')`.
//
// So the model is: a change of the host's caps state sets the latch.  A
// keyboard event whose caps state differs from the previous event's syncs
// it into machine.capsLock (and the live guest via setCapsLock);
// bus/emulator re-asserts it after every boot/restart so a rebuilt machine
// powers on with the key already down.  The ⇪ status-bar button is the
// manual latch for keyboards without a Caps Lock: their host state never
// changes, so the next key leaves the latch alone (before, every key event
// copied the host's "off" back over it).
//
// The C key path deliberately leaves CapsLock events unconsumed
// (src/platform/wasm/em_main.c), so this listener is the only writer.

import { machine } from '@/state/machine.svelte';
import { setCapsLock } from '@/bus/emulator';

// The latch a keyboard event asks for, or null to leave it as it is: only a
// change of the host's caps state since the previous event moves it.  The
// first event (`lastHost` null) has nothing to compare with: a lit host Caps
// Lock wins, an unlit one keeps whatever the chip latched.
export function capsLockTarget(
  hostOn: boolean,
  lastHost: boolean | null,
  latched: boolean,
): boolean | null {
  const changed = lastHost === null ? hostOn : hostOn !== lastHost;
  return changed && hostOn !== latched ? hostOn : null;
}

// The host caps state the previous keyboard event carried.
let lastHost: boolean | null = null;

function sync(e: KeyboardEvent): void {
  const on = e.getModifierState('CapsLock');
  const target = capsLockTarget(on, lastHost, machine.capsLock);
  lastHost = on;
  if (target !== null) void setCapsLock(target);
}

// Install the window-level listeners. Keydown AND keyup: on macOS the
// off-transition arrives as a lone keyup, and any other key's events also
// carry the current modifier state, which keeps the indicator honest even
// when the caps transition itself happened while the page lacked focus.
export function startCapsLockSync(): void {
  window.addEventListener('keydown', sync);
  window.addEventListener('keyup', sync);
}
