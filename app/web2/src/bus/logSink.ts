// Router between the WASM Module's output and the new-UI consumers (the
// Terminal's console + the Logs view).
//
// Inputs:
//   - Module.print / Module.printErr -- lines the emulator writes to stdout /
//     stderr outside a job's capture.
//   - job records from the event ring -- a job's output pieces and its
//     annotation records (value_begin / value / error), plus the start and
//     end of the console's own job.
//   - log print events -- the text of the records of classes with stdout
//     on, which the core sends on the event ring instead of stdout
//     (log_set_stdout_sink); they feed the console.  The records
//     themselves reach the Logs panel's store (state/logStore) as binary
//     messages, not through here.
//
// The console consumes the first two as ConsoleRecords (lib/consoleModel):
// the app's console model exists from the start (state/console), so they
// go straight into it, whether or not the Terminal has been opened.

import { appConsole } from '@/state/console.svelte';
import type { ConsoleRecord } from '@/lib/consoleModel';

export function routeConsole(r: ConsoleRecord): void {
  appConsole.model.push(r);
}

// Listeners that see every console print line (automation only, through
// testHook: a spec keeps the perf lines the terminal scrolls away)
const printTaps: Array<(line: string) => void> = [];
export function tapPrintLines(fn: (line: string) => void): void {
  printTaps.push(fn);
}

// Module.print: a stdout line outside any job.
export function routePrintLine(line: string, log?: true): void {
  routeConsole({ kind: 'print', line, log });
  for (const tap of printTaps) tap(line);
}

// Module.printErr: a stderr line.
export function routeErrorLine(line: string): void {
  routeConsole({ kind: 'stderr', line });
}

// A log event's stdout copy (log:print): the line Module.print would have
// had, one console line per text line.
export function routeLogPrint(line: string): void {
  const text = line.endsWith('\n') ? line.slice(0, -1) : line;
  for (const l of text.split('\n')) {
    routePrintLine(l, true);
    for (const lines of logCollectors) lines.push(l);
  }
}

// The log lines of each collection under way.
const logCollectors = new Set<string[]>();

// Runs `work` and gives the log lines the core printed meanwhile: the event
// ring keeps them in order with a request's answer.
export async function collectLogLines<T>(
  work: () => Promise<T>,
): Promise<{ result: T; lines: string[] }> {
  const lines: string[] = [];
  logCollectors.add(lines);
  try {
    return { result: await work(), lines };
  } finally {
    logCollectors.delete(lines);
  }
}
