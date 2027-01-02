// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// The gsEval result contract's predicates, pure so lib/ can use them too
// (bus/emulator.ts re-exports them beside gsEval):
//   - a value     — the method or attribute's result;
//   - null        — ONLY a successful method that returns nothing (VK_NONE);
//   - { error }   — failure.  A C-side VK_ERROR carries the core's message;
//                   a failure of the bridge itself (module not ready, a
//                   thrown request) also sets `transport: true`.
// So `r !== null` is never a success test: `{ error }` satisfies it.  Use
// gsOk() for "did it work", `=== true` for a VK_BOOL method, and
// isGsObject() for a read that answers an object.
export interface GsError {
  error: string;
  transport?: true;
}

// True for any failure shape — the core's VK_ERROR or a transport failure.
export function isGsError(res: unknown): res is GsError {
  return !!res && typeof res === 'object' && 'error' in res;
}

// True for an object answer (a VK_MAP read, a method's record): an object
// that is not a failure.
export function isGsObject(res: unknown): res is object {
  return !!res && typeof res === 'object' && !isGsError(res);
}

// "Did the call work?": not an error, and not a VK_BOOL method's `false`.
// A VK_NONE success (null) counts as success.
export function gsOk(res: unknown): boolean {
  return !isGsError(res) && res !== false;
}

// Human-readable reason from a failed gsEval result. Single home for the
// error-shape knowledge so callers don't each re-implement the check.
export function gsErrorText(res: unknown): string {
  if (isGsError(res)) return String(res.error);
  if (res === false) return 'the operation reported failure';
  if (res === null) return 'no result';
  return String(res);
}

// The reason a leaf printed for a failure ("Error: the checkpoint's image
// x.img is gone" -> "the checkpoint's image x.img is gone"): its last
// "Error:" line, or null when it printed none.  A log line's own head
// ("[checkpoint] 0 Error: ...") is not part of it.
export function printedError(output: string): string | null {
  const lines = output
    .split('\n')
    .map((l) => l.trim().replace(/^\[\w+\] \d+ /, ''))
    .filter((l) => /^Error:/i.test(l))
    // What a refused checkpoint load ends with, after its reason
    .filter((l) => !l.endsWith('cannot be restored; the running machine is untouched'));
  const last = lines[lines.length - 1];
  return last ? last.replace(/^Error:\s*/i, '') : null;
}

// A prefix the core puts first: a subsystem's word, or a method's path under
// one of the object tree's roots.  Any other dotted name is the user's own (an
// Open Firmware variable a link sets) and says what was refused.
const CORE_PREFIX =
  /^(?:[a-z_][\w[\]]*|(?:machine|files|checkpoint|catalog|recorder|appletalk|log|shell)(?:\.[\w[\]]+)+): /;

// A core error in the UI's words: the method and subsystem names the core
// puts first ("machine.boot: nvram: ...") are dropped, and a model the
// core names by id ("model 'iici'") is named as the UI does ("the
// Macintosh IIci", from `names`), as is a card ("card 'mdc_8_24'").  A file
// in the browser's storage is named without its directory, and an Open
// Firmware variable ("nvram.boot-args: ...") keeps its name: a link sets it
// by that.  The core's own text belongs in the Terminal.
export function plainCoreError(text: string, names: Record<string, string> = {}): string {
  let out = text.trim();
  // Leading "<identifier>[.<identifier>...]: " prefixes, one or several.
  for (;;) {
    const m = CORE_PREFIX.exec(out);
    if (!m) break;
    out = out.slice(m[0].length);
  }
  return out
    .replace(/\/opfs\/(?:[^/'"]+\/)*(?=[^/'"\s])/g, '')
    .replace(/\b(?:model|card) '([\w-]+)'/g, (whole, id: string) =>
      names[id] ? `the ${names[id]}` : whole,
    );
}

// A failed gsEval result's reason in the UI's words (gsErrorText through
// plainCoreError): for notices.  The Terminal keeps the core's own text.
export function gsReason(res: unknown, names: Record<string, string> = {}): string {
  return plainCoreError(gsErrorText(res), names);
}
