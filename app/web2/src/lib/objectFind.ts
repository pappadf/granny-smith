// The running machine's objects by what they are for, wherever its model puts
// them: the root's `find` (C34) over the role tags classes carry, and over
// class names.  The caller passes its gsEval (as identifyFile takes it).
import { isTaggedObject } from './taggedValue';

type Eval = (path: string, args?: unknown[] | Record<string, unknown>) => Promise<unknown>;

// The canonical paths of what `find` answers for `query`, in tree order.
async function paths(gsEval: Eval, query: Record<string, string>): Promise<string[]> {
  const r = await gsEval('find', query);
  if (!Array.isArray(r)) return [];
  return r
    .filter(isTaggedObject)
    .map((o) => o.path)
    .filter((p): p is string => !!p);
}

// The objects whose class carries `role` (floppy_drive, scsi_bus, ...); []
// with no machine or none of them.
export function findRole(gsEval: Eval, role: string): Promise<string[]> {
  return paths(gsEval, { role });
}

// The first object of class `cls` (av_digitizer, ...), or null.
export async function findClass(gsEval: Eval, cls: string): Promise<string | null> {
  return (await paths(gsEval, { class: cls }))[0] ?? null;
}
