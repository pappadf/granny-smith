// A record's class, as the core gives it: the source object's class when
// the event's gate carries it, else the gate's (the event's) class.
import { describe, it, expect } from 'vitest';
import { recordClass, type SiteInfo, type SourceInfo } from '@/logstore/types';
import { WireDecoder, WireWriter } from '@/logstore/wire';

// A site of a gate with these classes
function site(classes: string[]): SiteInfo {
  return {
    id: 1,
    level: 3,
    kind: 0,
    line: 1,
    file: 'f.c',
    cls: classes[0],
    classes,
    event: 'exception',
    tmpl: '',
    value: '',
    duration: '',
    from: '',
    to: '',
    fields: [],
  };
}

const src = (cls: string): SourceInfo => ({ id: 2, path: 'machine.cpu', cls });

describe('recordClass', () => {
  it('is the source’s class when the gate carries it (a 604 on the shared CPU gate)', () => {
    expect(recordClass(site(['ppc601', 'ppc604', 'ppc750']), src('ppc604'))).toBe('ppc604');
  });

  it('is the gate’s class for a source of another class (a SCSI bay)', () => {
    expect(recordClass(site(['scsi_bus']), src('scsi_device'))).toBe('scsi_bus');
  });

  it('is the gate’s class without a source', () => {
    expect(recordClass(site(['via6522']), undefined)).toBe('via6522');
  });

  it('survives the wire: SITE carries the gate’s classes', () => {
    const enc = new WireWriter();
    const dec = new WireDecoder();
    const m = dec.decode(enc.site(site(['ppc601', 'ppc604'])));
    expect(m?.type === 'site' && m.site.classes).toEqual(['ppc601', 'ppc604']);
  });
});
