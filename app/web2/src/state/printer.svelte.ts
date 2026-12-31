// The emulated printers, as the page shows them: what the printer is doing
// (the status bar) and the last document it printed (the viewer).  Two
// printers report here: the LaserWriter on the AppleTalk network and the
// machine's ImageWriter; each status and document names its printer.
//
// A finished document does not open the viewer by itself: it would take
// the pointer lock and the clicks of whatever the user is doing in the
// guest.  It is announced with a notice, "Printed: <document>",
// whose Open shows the viewer and whose Save downloads the PDF.
//
// The activity comes from the core: the PAP layer announces its status
// string on every change (a `printer_status` event, appletalk_printer.c), in
// the form a workstation reads it -- "status: idle", "status: starting up",
// "status: busy; source: AppleTalk; job: <name>", "status: printing; ...;
// page: <n>", or idle with "; error: <why>" after a failed job.  The document
// comes from the interpreter worker (printer/platen.ts), which posts each
// finished PDF to the page; an ImageWriter document comes from the core
// itself, as a download marked `kind: "document"` (bus/download.ts).

import { showNotification, dismissToast } from '@/state/toasts.svelte';
import { saveBlob } from '@/lib/saveBlob';

export type PrinterActivity = 'idle' | 'starting' | 'busy' | 'printing' | 'error';

export interface PrintedDocument {
  printer: string; // which printer: "LaserWriter", "ImageWriter II", ...
  name: string; // <job id, 5 digits>-<title>.pdf
  title: string; // the driver's job name, "" when it gave none
  pages: number;
  url: string; // an object URL for the PDF
}

export interface PrinterState {
  name: string; // the printer the status is from
  activity: PrinterActivity;
  job: string; // the running job's name, "" when none or unknown
  page: number; // pages shown so far by the running job
  error: string; // why the last job failed, "" when it did not
  status: string; // the raw PAP status string
  // The last finished document, kept so the viewer can show it again; its
  // URL is released when the next one replaces it.
  document: PrintedDocument | null;
  viewerOpen: boolean;
}

export const printer: PrinterState = $state({
  name: 'LaserWriter',
  activity: 'idle',
  job: '',
  page: 0,
  error: '',
  status: 'status: idle',
  document: null,
  viewerOpen: false,
});

// The value of `key` in a PAP status string ("status: busy; job: X" ->
// "busy" for "status"), or "" when absent.
function field(status: string, key: string): string {
  for (const part of status.split(';')) {
    const at = part.indexOf(':');
    if (at >= 0 && part.slice(0, at).trim() === key) return part.slice(at + 1).trim();
  }
  return '';
}

// Takes the core's status string (the printer_status event) and the printer
// it is from.
export function setPrinterStatus(status: string, name = 'LaserWriter'): void {
  printer.name = name;
  printer.status = status;
  const state = field(status, 'status');
  const error = field(status, 'error');
  printer.job = field(status, 'job');
  const page = Number.parseInt(field(status, 'page'), 10);
  printer.page = Number.isFinite(page) ? page : 0;
  if (state === 'starting up') {
    printer.activity = 'starting';
    printer.error = '';
  } else if (state === 'busy') {
    printer.activity = 'busy';
    printer.error = '';
  } else if (state === 'printing') {
    printer.activity = 'printing';
    printer.error = '';
  } else if (error) {
    printer.activity = 'error';
    printer.error = error;
  } else {
    printer.activity = 'idle';
  }
}

// Opens the viewer (asked for: the notice's Open, the status bar).  The
// pointer may still be locked to the screen (em_main.c locks it on a
// click), which would leave no cursor to use the viewer with.  So the lock
// is let go first; the core's pointerlockchange handler
// then releases the guest's button and keys, as for Esc.
function openViewer(): void {
  if (typeof document !== 'undefined' && document.pointerLockElement) document.exitPointerLock();
  printer.viewerOpen = true;
}

// The "Printed: ..." notice still on screen, 0 when none.
let noticeId = 0;

// A finished document from the interpreter worker or the core: kept, and
// announced with a notice offering Open and Save.  The viewer does not
// open by itself, so the pointer lock and the guest's clicks stay.  The
// previous document's URL is released.
export function showPrintedDocument(doc: {
  printer?: string;
  name: string;
  title: string;
  pages: number;
  pdf: Uint8Array;
  error?: string; // why the job ended before the document did
}): void {
  const blob = new Blob([doc.pdf as BlobPart], { type: 'application/pdf' });
  const url = URL.createObjectURL(blob);
  if (printer.document) URL.revokeObjectURL(printer.document.url);
  printer.document = {
    printer: doc.printer ?? 'LaserWriter',
    name: doc.name,
    title: doc.title,
    pages: doc.pages,
    url,
  };
  if (noticeId) dismissToast(noticeId);
  const name = doc.name;
  const text = doc.error
    ? `Printed only in part: ${doc.title || name} — ${doc.error}`
    : `Printed: ${doc.title || name}`;
  noticeId = showNotification(text, doc.error ? 'error' : 'info', [
    { label: 'Open', action: reopenPrintedDocument },
    {
      label: 'Save',
      action: () => {
        if (!saveBlob(blob, name)) showNotification(`Could not save ${name}`, 'error');
      },
    },
  ]);
}

// Shows the last document (the notice's Open, the status bar's button).
// The notice has done its job once the viewer is open.
export function reopenPrintedDocument(): void {
  if (!printer.document) return;
  if (noticeId) dismissToast(noticeId);
  noticeId = 0;
  openViewer();
}

// Closes the viewer.  The document stays, so the status bar can reopen it;
// a tab it was opened in keeps working.
export function closePrintedDocument(): void {
  printer.viewerOpen = false;
}

// The machine went (shut down, or replaced by another): its printers and
// their last document go with it, so the next machine's status bar does not
// offer the old one's document.
export function forgetPrinter(): void {
  if (printer.document) URL.revokeObjectURL(printer.document.url);
  if (noticeId) dismissToast(noticeId);
  noticeId = 0;
  printer.name = 'LaserWriter';
  printer.activity = 'idle';
  printer.job = '';
  printer.page = 0;
  printer.error = '';
  printer.status = 'status: idle';
  printer.document = null;
  printer.viewerOpen = false;
}

// For tests: back to a printer that has done nothing.
export function _resetPrinterForTests(): void {
  forgetPrinter();
}
