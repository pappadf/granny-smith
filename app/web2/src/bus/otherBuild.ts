// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// A saved Mac of another version of the page.  Only the build that saved a
// checkpoint can load it, so this version neither offers that Mac nor may
// write over its autosave: it keeps a machine of its own (lib/machineId.ts,
// "One machine per build").

import { opfs } from './opfs';
import { CHECKPOINT_DIR } from '@/lib/opfsPaths';
import { buildHasMachine, getOrCreateMachine, useBuildMachine } from '@/lib/machineId';
import { describeMachine, manifestMachine } from '@/lib/checkpointMeta';
import { modelName } from './profile';

// What a machine's manifest says of its autosave: the machine, and the build.
export interface OtherBuildsMachine {
  machine: unknown;
  build: string;
}

// Turns this page to a machine of its own when the stored one's autosave is
// another build's than `build`.  Gives that machine when this is the first
// time this build leaves it alone, else null.
export async function leaveOtherBuildsMachine(build: string): Promise<OtherBuildsMachine | null> {
  if (buildHasMachine(build)) {
    useBuildMachine(build);
    return null;
  }
  const { id, created } = getOrCreateMachine();
  const dir = `${CHECKPOINT_DIR}/${id}-${created}`;
  const manifest = await opfs.readJson<{ machine?: unknown; build?: { id?: unknown } }>(
    `${dir}/manifest.json`,
  );
  const savedBy = manifest?.build?.id;
  if (typeof savedBy !== 'string' || savedBy === build) return null;
  const files = await opfs.list(dir).catch(() => []);
  if (!files.some((f) => f.name === 'state.checkpoint')) return null;
  useBuildMachine(build);
  return { machine: manifest?.machine, build: savedBy };
}

// What to tell the user about it, once.
export async function otherBuildText(other: OtherBuildsMachine): Promise<string> {
  const m = manifestMachine(other.machine);
  const name = m ? describeMachine(await modelName(m.model), m.ramBytes) : 'Mac';
  // A build id is its date and time: "Jan  2 2027 01:02:03"
  const day = /^(\w{3}) +(\d+) (\d{4}) /.exec(other.build);
  const from = day ? ` (built ${day[1]} ${day[2]}, ${day[3]})` : '';
  return (
    `The ${name} saved here belongs to another version of Granny Smith${from}, and only that version can resume it. ` +
    'It is kept: open that version to go on with it, or delete it in the Checkpoints tab'
  );
}
