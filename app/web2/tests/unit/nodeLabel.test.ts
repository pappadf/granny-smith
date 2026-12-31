import { describe, it, expect } from 'vitest';
import { nodeLabel } from '@/lib/objectPath';

describe('nodeLabel', () => {
  it.each([
    ['machine', 'machine'],
    ['machine.cpu', 'cpu'],
    ['appletalk.afp.volumes[1]', 'volumes[1]'],
    ['machine.scsi[0].bus.device[3]', 'device[3]'],
    ['appletalk.afp.volumes["My.Disk"]', 'volumes["My.Disk"]'],
  ])('%s is %s', (path, label) => {
    expect(nodeLabel(path)).toBe(label);
  });
});
