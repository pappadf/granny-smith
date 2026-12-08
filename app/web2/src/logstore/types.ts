// The log store's shared types: what the core declares (sites and sources,
// src/core/debug/log_wire.h) and what the store answers with.  Plain data,
// so they cross the worker boundary by structured clone.

// A field's type, as log.h's log_field_type_t numbers them
export const FT_U32 = 0;
export const FT_I32 = 1;
export const FT_U64 = 2;
export const FT_I64 = 3;
export const FT_F64 = 4;
export const FT_BOOL = 5;
export const FT_ENUM = 6;
export const FT_STR = 7;
export const FT_BYTES = 8;

// LOG_FF_HEX: render the value as 0x hex
export const FF_HEX = 1;

// An event's kind, as log.h's log_kind_t numbers them; TEXT is a free-text site
export const KIND_INSTANT = 0;
export const KIND_BEGIN = 1;
export const KIND_END = 2;
export const KIND_STATE = 3;
export const KIND_COUNTER = 4;
export const KIND_TEXT = 255;

export type KindName = 'instant' | 'begin' | 'end' | 'state' | 'counter' | 'text';

// The name of a kind number
export function kindName(kind: number): KindName {
  switch (kind) {
    case KIND_BEGIN:
      return 'begin';
    case KIND_END:
      return 'end';
    case KIND_STATE:
      return 'state';
    case KIND_COUNTER:
      return 'counter';
    case KIND_TEXT:
      return 'text';
    default:
      return 'instant';
  }
}

// One declared field of an event
export interface FieldInfo {
  name: string;
  type: number; // FT_*
  flags: number; // FF_*
  width: number; // bytes the value occupies in the guest (1, 2, 4, 8)
  names: string[]; // FT_ENUM: the value names
}

// True when values of this field are strings in the store (dictionary-coded)
export function isStringField(f: FieldInfo): boolean {
  return f.type === FT_STR || f.type === FT_BYTES;
}

// True when values of this field are categories (grouped, not summed)
export function isCategoryField(f: FieldInfo): boolean {
  return f.type === FT_ENUM || f.type === FT_BOOL || isStringField(f);
}

// A site: one event declaration or one free-text LOG call
export interface SiteInfo {
  id: number;
  level: number;
  kind: number; // KIND_*
  line: number;
  file: string;
  cls: string; // the gate's first class: a record's class without an instance
  classes?: string[]; // every class of the gate (see recordClass)
  event: string; // the event name; '' for free text
  tmpl: string; // the event's text template, or the printf format
  value: string; // STATE / COUNTER: the field holding the value
  duration: string; // a field holding a duration in guest ns
  from: string; // message ends: the fields naming sender and receiver
  to: string;
  fields: FieldInfo[]; // a free-text site has one, 'text' (FT_STR)
}

// A source: the object a record was emitted on
export interface SourceInfo {
  id: number;
  path: string; // '' for a record with no instance
  cls: string;
}

// A record as the decoder hands it to the store
export interface WireRecord {
  site: number;
  source: number;
  span: number;
  parent: number;
  level: number;
  pc: number;
  instr: number;
  time: number; // guest ns
  values: (number | string)[]; // one per field; enum as its index
}

// One stream: a (source, site) pair, and what the store holds of it
export interface StreamInfo {
  id: number;
  source: number;
  site: number;
  emitted: number; // records the core sent
  stored: number; // raw records held now
  dropped: number; // raw records dropped under the budget
  counted: number; // records only counted, not kept (count-only)
  tmin: number; // guest ns of the first record seen (NaN when none)
  tmax: number; // ... of the last
  rawFrom: number; // guest ns from which raw records are held (NaN: none)
  bytes: number; // raw bytes held
  countOnly: boolean;
}

// The store's settings
export interface StoreSettings {
  rawBudget: number; // bytes of raw chunks
  rollupBudget: number; // bytes of rollups
  keep: 'newest' | 'oldest'; // which end of the run raw records keep when full
  chunkRows: number; // records per chunk
}

export const DEFAULT_SETTINGS: StoreSettings = {
  rawBudget: 256 << 20,
  rollupBudget: 32 << 20,
  keep: 'newest',
  chunkRows: 65536,
};

// What the store holds, for the views' pickers and the status line
export interface StoreMeta {
  epoch: number;
  generation: number; // counts changes; a view re-queries when it moves
  sites: SiteInfo[];
  sources: SourceInfo[];
  streams: StreamInfo[];
  records: number; // records received this epoch
  rawBytes: number;
  rollupBytes: number;
  tmin: number;
  tmax: number;
  settings: StoreSettings;
  // Rollup resolutions (guest ns) and from which time each still holds
  // buckets (older ones were merged away under the budget)
  rollupFrom: number[];
  lost: number; // messages the decoder could not read, and records of an undefined site or source
}

// A record as a query answers it
export interface Row {
  seq: number; // arrival order within the epoch
  stream: number;
  time: number;
  instr: number;
  pc: number;
  span: number;
  parent: number;
  level: number;
  values: (number | string | null)[];
}

// Rollup resolutions, in guest ns: 1 ms, 100 ms, 10 s
export const ROLLUP_RES = [1e6, 1e8, 1e10];

// A record's class: its source object's class when the event's gate carries
// it (a ppc604 CPU on the shared ppc601/ppc604/ppc750 gate), else the
// gate's (a SCSI command on a bay is scsi_bus) -- the core's rule
export function recordClass(site: SiteInfo, source: SourceInfo | undefined): string {
  return source?.cls && site.classes?.includes(source.cls) ? source.cls : site.cls;
}
