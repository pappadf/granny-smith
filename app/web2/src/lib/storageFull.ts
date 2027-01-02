// What a failed write to the browser's storage means to the user.  A browser
// refuses a write past the origin's quota, and its emulated filesystem reports
// the refusal as a plain I/O error; its own estimate can still show room then
// (a private window's cap is not in it), so the write itself is the evidence.

export const STORAGE_FULL_TEXT =
  "the browser's storage is full: delete images or checkpoints you do not need " +
  '(a private window has much less room than a normal one)';

// Whether `reason`, the core's text for a failure, is a write refused for room.
export function isStorageFull(reason: string): boolean {
  return (
    /not enough storage|no space left|quota exceeded/i.test(reason) ||
    /\b(write|finish)\b.* failed(: (I\/O|input\/output) error)?$/i.test(reason) ||
    // The checkpoint writer's own words
    /write failed at \d+ of \d+: (I\/O|input\/output) error/i.test(reason) ||
    /Failed to write \d+ bytes to checkpoint|cannot sync \S+\.tmp$/.test(reason)
  );
}

// `reason`, or what it means when the storage is full.
export function storageReason(reason: string): string {
  return isStorageFull(reason) ? STORAGE_FULL_TEXT : reason;
}
