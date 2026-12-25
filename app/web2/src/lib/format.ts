// Byte counts as short display strings: the one formatter every size the UI
// shows goes through (file lists, checkpoints, import and download progress,
// storage messages).

const UNITS = ['KB', 'MB', 'GB', 'TB'];

// "512 B", "4.4 KB", "800 KB", "1.4 MB": binary units, one decimal below 10;
// "0 B" for nothing, a negative or a non-number.
// A file's Size cell: both forks of a Mac file counted (one that is all
// resource fork is not "0 B"), with the two apart for its hover text.
export function fileSizeCell(size: number, rsrcSize = 0): { text: string; title?: string } {
  if (!(rsrcSize > 0)) return { text: formatSize(size) };
  return {
    text: formatSize(size + rsrcSize),
    title: `data fork ${formatSize(size)}, resource fork ${formatSize(rsrcSize)}`,
  };
}

export function formatSize(bytes: number): string {
  if (!(bytes > 0)) return '0 B';
  if (bytes < 1024) return `${Math.round(bytes)} B`;
  let v = bytes / 1024;
  let u = 0;
  while (v >= 1024 && u < UNITS.length - 1) {
    v /= 1024;
    u++;
  }
  // 9.96 would print as "10.0": from there on, whole units.
  const text = v < 9.95 ? v.toFixed(1) : String(Math.round(v));
  return `${text} ${UNITS[u]}`;
}

// "A", "A or B", "A, B or C": choices in a sentence.
export function orList(items: readonly string[]): string {
  if (items.length <= 1) return items[0] ?? '';
  return `${items.slice(0, -1).join(', ')} or ${items[items.length - 1]}`;
}
