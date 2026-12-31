import { render, waitFor, fireEvent } from '@testing-library/svelte';
import { describe, it, expect, vi, beforeEach } from 'vitest';

const { gsEvalMock } = vi.hoisted(() => ({ gsEvalMock: vi.fn() }));
vi.mock('@/bus/emulator', async (importOriginal) => {
  const actual = await importOriginal<typeof import('@/bus/emulator')>();
  return { ...actual, gsEval: (p: string, a?: unknown[]) => gsEvalMock(p, a) };
});

import CreateImageDialog from '@/components/display/CreateImageDialog.svelte';

beforeEach(() => {
  gsEvalMock.mockReset();
});

function callTo(name: string) {
  return gsEvalMock.mock.calls.find((c) => c[0] === name);
}

describe('CreateImageDialog', () => {
  it('creates a blank floppy (800 KB default) via files.create', async () => {
    gsEvalMock.mockImplementation(async (p: string) => (p === 'files.create' ? true : null));
    const onCreated = vi.fn();
    const { getByText } = render(CreateImageDialog, {
      open: true,
      kind: 'fd',
      onClose: () => {},
      onCreated,
    });
    await fireEvent.click(getByText('Create'));
    await waitFor(() => expect(onCreated).toHaveBeenCalled());
    const cp = callTo('files.create')!;
    expect(cp[1][0]).toBe('/opfs/images/fd/Untitled 800 KB.dsk');
    expect(cp[1].slice(1)).toEqual(['floppy', '800K']);
    expect(onCreated).toHaveBeenCalledWith('Untitled 800 KB.dsk');
  });

  it('creates a 1.4 MB floppy when high density is selected', async () => {
    gsEvalMock.mockImplementation(async (p: string) => (p === 'files.create' ? true : null));
    const onCreated = vi.fn();
    const { getByText, container } = render(CreateImageDialog, {
      open: true,
      kind: 'fd',
      onClose: () => {},
      onCreated,
    });
    await fireEvent.click(container.querySelector('input[value="1440K"]') as HTMLElement);
    await fireEvent.click(getByText('Create'));
    await waitFor(() => expect(onCreated).toHaveBeenCalled());
    const cp = callTo('files.create')!;
    expect(cp[1][0]).toBe('/opfs/images/fd/Untitled 1.4 MB.dsk');
    expect(cp[1].slice(1)).toEqual(['floppy', '1440K']);
  });

  // An 800K drive is not offered a 1.4 MB blank (it would start empty).
  it('offers no 1.4 MB floppy for a drive that reads none', () => {
    const { container } = render(CreateImageDialog, {
      open: true,
      kind: 'fd',
      drive: '800k',
      onClose: () => {},
      onCreated: () => {},
    });
    expect(container.querySelector('input[value="800K"]')).not.toBeNull();
    expect(container.querySelector('input[value="1440K"]')).toBeNull();
  });

  it('a 400K drive gets a 400 KB floppy, the only size it reads', async () => {
    gsEvalMock.mockImplementation(async (p: string) => (p === 'files.create' ? true : null));
    const onCreated = vi.fn();
    const { getByText, container } = render(CreateImageDialog, {
      open: true,
      kind: 'fd',
      drive: '400k',
      onClose: () => {},
      onCreated,
    });
    expect(container.querySelectorAll('input[type="radio"]').length).toBe(1);
    await fireEvent.click(getByText('Create'));
    await waitFor(() => expect(onCreated).toHaveBeenCalledWith('Untitled 400 KB.dsk'));
    expect(callTo('files.create')![1].slice(1)).toEqual(['floppy', '400K']);
  });

  const scsiDisks = [
    {
      label: '20 MB (HD20SC)',
      kind: 'hd',
      size: 21411840,
      name: 'blank_20MB',
      ext: '.dmg',
    },
    {
      label: '38 MB (HD40SC)',
      kind: 'hd',
      size: 40061952,
      name: 'blank_38MB',
      ext: '.dmg',
    },
  ];

  it("lists the bus's blank disks and creates the chosen one with its kind and size", async () => {
    gsEvalMock.mockImplementation(async (p: string) => (p === 'files.create' ? true : null));
    const onCreated = vi.fn();
    const { getByText, container } = render(CreateImageDialog, {
      open: true,
      kind: 'hd',
      disks: scsiDisks,
      onClose: () => {},
      onCreated,
    });
    expect(container.textContent).toContain('38 MB (HD40SC)');
    await fireEvent.click(container.querySelector('input[value="1"]') as HTMLElement);
    await fireEvent.click(getByText('Create'));
    await waitFor(() => expect(onCreated).toHaveBeenCalled());
    const cp = callTo('files.create')!;
    expect(cp[1][0]).toBe('/opfs/images/hd/Untitled 38 MB.dmg');
    expect(cp[1].slice(1)).toEqual(['hd', 40061952]);
  });

  it('creates a ProFile image when that is what the bus takes', async () => {
    gsEvalMock.mockImplementation(async (p: string) => (p === 'files.create' ? true : null));
    const onCreated = vi.fn();
    const { getByText } = render(CreateImageDialog, {
      open: true,
      kind: 'hd',
      disks: [
        {
          label: '5 MB ProFile (9728 blocks)',
          kind: 'profile',
          size: 4980736,
          name: 'blank_profile_5MB',
          ext: '.image',
        },
      ],
      onClose: () => {},
      onCreated,
    });
    await fireEvent.click(getByText('Create'));
    await waitFor(() => expect(onCreated).toHaveBeenCalled());
    const cp = callTo('files.create')!;
    expect(cp[1][0]).toBe('/opfs/images/hd/Untitled 5 MB.image');
    expect(cp[1].slice(1)).toEqual(['profile', 4980736]);
  });

  it('says so for a device that takes no hard disk', () => {
    const { container, getByText } = render(CreateImageDialog, {
      open: true,
      kind: 'hd',
      onClose: () => {},
      onCreated: () => {},
    });
    expect(container.textContent).toContain('This device takes no hard disk');
    expect((getByText('Create').closest('button') as HTMLButtonElement).disabled).toBe(true);
  });

  it('shows an error and does not fire onCreated when creation fails', async () => {
    gsEvalMock.mockImplementation(async (p: string) => (p === 'files.create' ? false : null));
    const onCreated = vi.fn();
    const { getByText, container } = render(CreateImageDialog, {
      open: true,
      kind: 'fd',
      onClose: () => {},
      onCreated,
    });
    await fireEvent.click(getByText('Create'));
    await waitFor(() => expect(container.textContent).toContain('Failed to create'));
    expect(onCreated).not.toHaveBeenCalled();
  });

  it("shows the core's reason for a failed create", async () => {
    gsEvalMock.mockImplementation(async (p: string) =>
      p === 'files.create' ? { error: 'quota exceeded' } : null,
    );
    const { getByText, container } = render(CreateImageDialog, {
      open: true,
      kind: 'fd',
      onClose: () => {},
      onCreated: () => {},
    });
    await fireEvent.click(getByText('Create'));
    await waitFor(() => expect(container.textContent).toContain('quota exceeded'));
  });

  // Decision 28: the dialog asks for a name, prefilled with a readable
  // default that follows the size until the user types one; the stored file
  // takes it, unique in its folder.
  it('names the disk with an editable default that follows the size', async () => {
    gsEvalMock.mockImplementation(async (p: string) => (p === 'files.create' ? true : null));
    const onCreated = vi.fn();
    const { getByText, getByLabelText, container } = render(CreateImageDialog, {
      open: true,
      kind: 'hd',
      disks: scsiDisks,
      onClose: () => {},
      onCreated,
    });
    const name = getByLabelText('Name') as HTMLInputElement;
    expect(name.value).toBe('Untitled 20 MB');
    await fireEvent.click(container.querySelector('input[value="1"]') as HTMLElement);
    expect(name.value).toBe('Untitled 38 MB');
    // A typed name stays when the size changes; a typed extension is not doubled.
    await fireEvent.input(name, { target: { value: 'Work Disk.dmg' } });
    await fireEvent.click(container.querySelector('input[value="0"]') as HTMLElement);
    expect(name.value).toBe('Work Disk.dmg');
    await fireEvent.click(getByText('Create'));
    await waitFor(() => expect(onCreated).toHaveBeenCalledWith('Work Disk.dmg'));
    expect(callTo('files.create')![1]).toEqual(['/opfs/images/hd/Work Disk.dmg', 'hd', 21411840]);
  });

  it('makes the name unique in its folder, the Finder way', async () => {
    gsEvalMock.mockImplementation(async (p: string, a?: unknown[]) => {
      if (p === 'files.create') return true;
      // "Untitled 800 KB.dsk" is taken already
      if (p === 'files.path_exists') return a?.[0] === '/opfs/images/fd/Untitled 800 KB.dsk';
      return null;
    });
    const onCreated = vi.fn();
    const { getByText } = render(CreateImageDialog, {
      open: true,
      kind: 'fd',
      onClose: () => {},
      onCreated,
    });
    await fireEvent.click(getByText('Create'));
    await waitFor(() => expect(onCreated).toHaveBeenCalledWith('Untitled 800 KB 2.dsk'));
    expect(callTo('files.create')![1][0]).toBe('/opfs/images/fd/Untitled 800 KB 2.dsk');
  });

  it('refuses a name with a slash', async () => {
    const { getByText, getByLabelText, container } = render(CreateImageDialog, {
      open: true,
      kind: 'fd',
      onClose: () => {},
      onCreated: () => {},
    });
    await fireEvent.input(getByLabelText('Name'), { target: { value: 'a/b' } });
    expect(container.textContent).toContain('cannot contain slashes');
    expect((getByText('Create').closest('button') as HTMLButtonElement).disabled).toBe(true);
  });
});
