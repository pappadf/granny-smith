// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// host_file.h
// The host-file helpers every part of the emulator shares: directories,
// atomic replacement, the one regular-file opener and the capped readers,
// path suffixes and joins, and random bytes.  src/peeler keeps its own
// copies so it stays buildable on its own.

#ifndef GS_HOST_FILE_H
#define GS_HOST_FILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

// mkdir -p: create `dir` and any missing parents.  0 on success or when it
// already exists; a negative errno otherwise.
int mkdir_p(const char *dir);

// Create the directories leading to the file `path` (not the file).  0 or a
// negative errno.
int mkdir_parents(const char *path);

// Remove `path`: a file, a symlink, or a directory tree.  A symlink -- at the
// top or anywhere below -- is removed, never followed.  0 when the path is
// gone afterwards (including when it never existed), else a negative errno.
int rm_tree(const char *path);

// A file replaced whole or not at all.  file_replace_open writes to a sibling,
// `path` plus `tmp_suffix` (".tmp" when NULL); file_replace_commit closes it and,
// when `ok` and every write and the close succeeded, renames it over `path` --
// otherwise it removes it.  A crash, a short write or a full disk leaves the
// old file, never part of the new one.  The suffix is the caller's to choose
// where "<path>.tmp" could be another file's name.
typedef struct {
    FILE *f;
    char *path;
    char *tmp;
} file_replace_t;

FILE *file_replace_open(file_replace_t *a, const char *path, const char *tmp_suffix); // NULL on failure, errno set
int file_replace_commit(file_replace_t *a, bool ok); // 0 or a negative errno

// The whole of `data` to `path`, replaced atomically.  0 or a negative errno.
int file_write_atomic(const char *path, const void *data, size_t len);

// Everything written to the open file `fd` is on the disk after this, not only
// with the host's file cache: what a power cut leaves.  0, also where the
// file system has no sync to offer, or a negative errno.  In the browser this
// is the OPFS access handle's flush(), run on WasmFS's file thread while the
// caller waits.
int host_file_sync(int fd);

// The same for the directory entry of `path`: a file created, renamed or
// removed there stays so.  In the browser there is no such call, and this
// does nothing: OPFS makes no promise about when a move reaches the disk.
int host_file_sync_parent(const char *path);

// The one host-file opener for reading, under source_host, the host VFS
// backend and read_file: a read-only, close-on-exec descriptor on a regular
// file, or a negative errno (-EISDIR for a directory, -EINVAL for a FIFO,
// socket or device).  The open is non-blocking, so a FIFO with no writer is
// refused instead of hanging the caller; the descriptor it returns blocks as
// usual.  `size` and `mtime` (either may be NULL) receive the file's length
// and modification time.
int open_regular_file(const char *path, uint64_t *size, int64_t *mtime);

// Read all of `path` into a malloc'd buffer (*out; a non-NULL buffer even for
// an empty file) of *out_len bytes.  A file larger than `cap` is refused
// with -EFBIG before anything is allocated: every caller states what it will
// accept.  0 or a negative errno.
int read_file(const char *path, size_t cap, uint8_t **out, size_t *out_len);

// The same for text: *out is NUL-terminated (the terminator not counted in
// *out_len, which may be NULL).  Same cap and errors.
int read_text_file(const char *path, size_t cap, char **out, size_t *out_len);

// read_text_file for a path the user named on the command line, which may be
// a FIFO, pipe or character device as well as a regular file (config=<(...)
// in a shell): the descriptor is opened blocking -- a FIFO waits for its
// writer -- and read to EOF.  Only for a reader that runs once, before
// anything else, on a path its own user typed; everything else keeps
// read_text_file, which refuses such files so they cannot hang it.  A
// directory is -EISDIR; more than `cap` bytes is -EFBIG.  0 or a negative
// errno.
int read_text_stream(const char *path, size_t cap, char **out, size_t *out_len);

// Fill `out` with `n` unpredictable bytes: getentropy, else /dev/urandom,
// else a pid/time/counter mix that is at least unique within the process
// (ids and UUIDs that must not collide, not keys).  Never fails.
void random_bytes(void *out, size_t n);

// True when `path` ends in `ext` (".dmg"), ignoring case: the rule for
// media and output file names a user types.
bool path_has_ext(const char *path, const char *ext);

// True when `s` ends in exactly `suffix`: the rule for internal file names
// the emulator itself writes (".tmp", ".delta", ".rsrc").
bool path_has_suffix(const char *s, const char *suffix);

// `dir` and `leaf` joined with exactly one '/', however many trailing
// slashes `dir` and leading slashes `leaf` have (a lone "/" stays the root),
// into `out`.  False when it does not fit `cap` -- a truncated path names a
// different file, so a caller must not use it.
bool path_join(char *out, size_t cap, const char *dir, const char *leaf);

#endif // GS_HOST_FILE_H
