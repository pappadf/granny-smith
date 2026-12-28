import { describe, it, expect, beforeEach, vi } from 'vitest';
import {
  printer,
  setPrinterStatus,
  showPrintedDocument,
  closePrintedDocument,
  reopenPrintedDocument,
  _resetPrinterForTests,
  forgetPrinter,
} from '@/state/printer.svelte';
import { toasts, _resetForTests as resetToasts } from '@/state/toasts.svelte';

// jsdom has no object URLs.
let urls = 0;
const createObjectURL = vi.fn(() => `blob:doc-${++urls}`);
const revokeObjectURL = vi.fn();

beforeEach(() => {
  (URL as unknown as { createObjectURL: unknown }).createObjectURL = createObjectURL;
  (URL as unknown as { revokeObjectURL: unknown }).revokeObjectURL = revokeObjectURL;
  _resetPrinterForTests();
  resetToasts();
  urls = 0;
  createObjectURL.mockClear();
  revokeObjectURL.mockClear();
});

const doc = (name: string) => ({
  name,
  title: 'MacOS7',
  pages: 1,
  pdf: new Uint8Array([0x25, 0x50, 0x44, 0x46]),
});

describe('printer status', () => {
  it('reads the PAP status strings the core announces', () => {
    setPrinterStatus('status: starting up');
    expect(printer.activity).toBe('starting');

    setPrinterStatus('status: busy; source: AppleTalk; job: MacOS7');
    expect(printer.activity).toBe('busy');
    expect(printer.job).toBe('MacOS7');
    expect(printer.page).toBe(0);

    setPrinterStatus('status: printing; source: AppleTalk; job: MacOS7; page: 2');
    expect(printer.activity).toBe('printing');
    expect(printer.page).toBe(2);

    setPrinterStatus('status: idle');
    expect(printer.activity).toBe('idle');
    expect(printer.job).toBe('');
    expect(printer.status).toBe('status: idle');
  });

  it('a busy status without a job name has no job', () => {
    setPrinterStatus('status: busy; source: AppleTalk');
    expect(printer.activity).toBe('busy');
    expect(printer.job).toBe('');
  });

  it('an idle status carrying an error is a failed job', () => {
    setPrinterStatus('status: idle; error: interpreter refused the job');
    expect(printer.activity).toBe('error');
    expect(printer.error).toBe('interpreter refused the job');
    setPrinterStatus('status: busy; source: AppleTalk');
    expect(printer.error).toBe('');
  });
});

describe('printed documents', () => {
  // The viewer does not open by itself (it would take the pointer lock and
  // the guest's clicks); a notice offers it instead.
  it('a document is announced with a notice; Open shows the viewer', () => {
    showPrintedDocument(doc('00002-MacOS7.pdf'));
    expect(printer.viewerOpen).toBe(false);
    expect(printer.document).toMatchObject({
      name: '00002-MacOS7.pdf',
      title: 'MacOS7',
      pages: 1,
      url: 'blob:doc-1',
    });
    expect(toasts.active).toHaveLength(1);
    const notice = toasts.active[0];
    expect(notice.msg).toBe('Printed: MacOS7');
    expect(notice.actions?.map((a) => a.label)).toEqual(['Open', 'Save']);
    notice.actions![0].action();
    expect(printer.viewerOpen).toBe(true);
    // The viewer took over from the notice.
    expect(toasts.active).toHaveLength(0);
    closePrintedDocument();
    expect(printer.viewerOpen).toBe(false);
    expect(printer.document).not.toBeNull();
    expect(revokeObjectURL).not.toHaveBeenCalled();
    reopenPrintedDocument();
    expect(printer.viewerOpen).toBe(true);
  });

  it("the notice's Save downloads the PDF under the document's name", () => {
    const click = vi.spyOn(HTMLAnchorElement.prototype, 'click').mockImplementation(() => {});
    try {
      showPrintedDocument(doc('00002-MacOS7.pdf'));
      const anchors: HTMLAnchorElement[] = [];
      click.mockImplementation(function (this: HTMLAnchorElement) {
        anchors.push(this);
      });
      toasts.active[0].actions![1].action();
      expect(anchors).toHaveLength(1);
      expect(anchors[0].download).toBe('00002-MacOS7.pdf');
      expect(printer.viewerOpen).toBe(false);
    } finally {
      click.mockRestore();
    }
  });

  it('a document without a title is announced by its file name', () => {
    showPrintedDocument({ ...doc('00003-x.pdf'), title: '' });
    expect(toasts.active[0].msg).toBe('Printed: 00003-x.pdf');
  });

  it('the next document replaces the notice of the last', () => {
    showPrintedDocument(doc('00002-MacOS7.pdf'));
    showPrintedDocument({ ...doc('00004-Other.pdf'), title: 'Other' });
    expect(toasts.active.map((t) => t.msg)).toEqual(['Printed: Other']);
  });

  it('the next document replaces the last and releases its URL', () => {
    showPrintedDocument(doc('00002-MacOS7.pdf'));
    showPrintedDocument(doc('00004-MacOS7.pdf'));
    expect(printer.document?.name).toBe('00004-MacOS7.pdf');
    expect(revokeObjectURL).toHaveBeenCalledWith('blob:doc-1');
  });

  it('keeps the pointer lock when a document arrives; lets go when it is opened', () => {
    const exitPointerLock = vi.fn();
    const canvas = document.createElement('canvas');
    Object.defineProperty(document, 'pointerLockElement', { value: canvas, configurable: true });
    Object.defineProperty(document, 'exitPointerLock', {
      value: exitPointerLock,
      configurable: true,
    });
    try {
      showPrintedDocument(doc('00002-MacOS7.pdf'));
      expect(exitPointerLock).not.toHaveBeenCalled();
      reopenPrintedDocument();
      expect(exitPointerLock).toHaveBeenCalledTimes(1);
      // Not locked: nothing to let go of.
      Object.defineProperty(document, 'pointerLockElement', { value: null, configurable: true });
      closePrintedDocument();
      reopenPrintedDocument();
      expect(exitPointerLock).toHaveBeenCalledTimes(1);
    } finally {
      delete (document as unknown as Record<string, unknown>).pointerLockElement;
      delete (document as unknown as Record<string, unknown>).exitPointerLock;
    }
  });

  it('reopening with nothing printed does nothing', () => {
    reopenPrintedDocument();
    expect(printer.viewerOpen).toBe(false);
  });
});

// The last document does not go on offering itself in the next machine's
// status bar.
describe('forgetPrinter', () => {
  it('drops the document and the status with the machine', () => {
    showPrintedDocument(doc('00004-Macintosh_HD.pdf'));
    setPrinterStatus('status: printing; job: X; page: 1', 'ImageWriter II');
    forgetPrinter();
    expect(printer.document).toBeNull();
    expect(printer.viewerOpen).toBe(false);
    expect(toasts.active).toHaveLength(0);
    expect(printer.activity).toBe('idle');
    expect(printer.name).toBe('LaserWriter');
    expect(revokeObjectURL).toHaveBeenCalledWith('blob:doc-1');
  });
});
