// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Emscripten's step that opens the origin's storage for the OPFS backend,
// with a refusal reported.  Its own (src/lib/libwasmfs_opfs.js) awaits
// getDirectory() without a catch: a refusal is an uncaught error in the
// backend's worker, and main() waits for it forever.
addToLibrary({
  _wasmfs_opfs_init_root_directory__deps: [
    '$wasmfsOPFSDirectoryHandles',
    '$wasmfsOPFSProxyFinish',
    'gs_opfs_root_refused',
  ],
  _wasmfs_opfs_init_root_directory: async (ctx) => {
    // allocated.length starts at 1: 0 is a reserved handle
    if (wasmfsOPFSDirectoryHandles.allocated.length == 1) {
      try {
        wasmfsOPFSDirectoryHandles.allocated.push(await navigator.storage.getDirectory());
      } catch (e) {
        err(`browser storage refused: ${e}`);
        _gs_opfs_root_refused();
      }
    }
    wasmfsOPFSProxyFinish(ctx);
  },
});
