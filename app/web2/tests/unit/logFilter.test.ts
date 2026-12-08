// The Logs table's filters: the class is the event's (the site's), the
// pickers offer what the store holds, and a new class drops a source or
// event it does not offer.

import { beforeEach, describe, expect, it } from 'vitest';
import {
  filterChoices,
  filteredStreams,
  logFilter,
  pruneLogFilter,
  resetLogFilter,
} from '@/components/panel-views/logs/logFilter.svelte';
import { DEFAULT_SETTINGS, KIND_INSTANT, type SiteInfo, type StoreMeta } from '@/logstore/types';

const site = (id: number, cls: string, event: string): SiteInfo => ({
  id,
  level: 3,
  kind: KIND_INSTANT,
  line: id,
  file: 'x.c',
  cls,
  event,
  tmpl: '',
  value: '',
  duration: '',
  from: '',
  to: '',
  fields: [],
});

// Streams: the bus's select emitted on a device (class scsi_device), a
// via2 ifr and a via1 ifr
function meta(): StoreMeta {
  const stream = (id: number, s: number, source: number) => ({
    id,
    source,
    site: s,
    emitted: 1,
    stored: 1,
    dropped: 0,
    counted: 0,
    tmin: 0,
    tmax: 0,
    rawFrom: 0,
    bytes: 0,
    countOnly: false,
  });
  return {
    epoch: 1,
    generation: 1,
    sites: [site(1, 'scsi_bus', 'select'), site(2, 'via6522', 'ifr'), site(3, 'unused', 'x')],
    sources: [
      { id: 1, path: 'machine.scsi.bus.device[0]', cls: 'scsi_device' },
      { id: 2, path: 'machine.via2', cls: 'via6522' },
      { id: 3, path: 'machine.via1', cls: 'via6522' },
    ],
    streams: [stream(0, 1, 1), stream(1, 2, 2), stream(2, 2, 3)],
    records: 3,
    rawBytes: 0,
    rollupBytes: 0,
    tmin: 0,
    tmax: 0,
    settings: DEFAULT_SETTINGS,
    rollupFrom: [],
    lost: 0,
  };
}

describe('log filter', () => {
  beforeEach(() => resetLogFilter());

  it('the class is the site’s, not the source’s', () => {
    const m = meta();
    expect(filterChoices(m).classes).toEqual(['scsi_bus', 'via6522']);
    logFilter.cls = 'scsi_bus';
    expect(filteredStreams(m)).toEqual([0]);
    expect(filterChoices(m).sources).toEqual(['machine.scsi.bus.device[0]']);
    logFilter.cls = 'scsi_device';
    expect(filteredStreams(m)).toEqual([]);
  });

  it('a new class drops a source and an event it does not offer', () => {
    const m = meta();
    logFilter.source = 'machine.via2';
    logFilter.event = 'ifr';
    logFilter.cls = 'scsi_bus';
    pruneLogFilter(m);
    expect([logFilter.source, logFilter.event]).toEqual(['', '']);
    expect(filteredStreams(m)).toEqual([0]);
  });

  it('keeps a source and event the new class offers', () => {
    const m = meta();
    logFilter.source = 'machine.via2';
    logFilter.event = 'ifr';
    logFilter.cls = 'via6522';
    pruneLogFilter(m);
    expect([logFilter.source, logFilter.event]).toEqual(['machine.via2', 'ifr']);
    expect(filteredStreams(m)).toEqual([1]);
  });
});
