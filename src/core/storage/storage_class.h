// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// storage_class.h
// The storage layer's methods under the `files` node (storage_class.c),
// for the node's member table in vfs/vfs_class.c, which lists every
// `files` member in one place.

#ifndef GS_STORAGE_CLASS_H
#define GS_STORAGE_CLASS_H

#include "object.h"

#include <stdint.h>

// The file-transfer window: the buffer the page fills or empties between
// requests (files.xfer_buffer, files.xfer_size), and files.udif_append
// reads.  One chunk in flight at a time.
#define STORAGE_XFER_BYTES (2u << 20)
uint8_t *files_xfer_window(void);

// files.create, files.partmap
value_t files_method_create(struct object *self, const member_t *m, int argc, const value_t *argv);
value_t files_method_partmap(struct object *self, const member_t *m, int argc, const value_t *argv);
extern const arg_decl_t files_create_args[];

// files.udif_open / udif_append / udif_finish / udif_abort, udif_info,
// udif_max_chunk_kb: the streaming UDIF writer's handles
value_t files_method_udif_open(struct object *self, const member_t *m, int argc, const value_t *argv);
value_t files_method_udif_append(struct object *self, const member_t *m, int argc, const value_t *argv);
value_t files_method_udif_finish(struct object *self, const member_t *m, int argc, const value_t *argv);
value_t files_method_udif_abort(struct object *self, const member_t *m, int argc, const value_t *argv);
value_t files_method_udif_info(struct object *self, const member_t *m, int argc, const value_t *argv);
value_t files_attr_udif_max_chunk_kb(struct object *self, const member_t *m);
value_t files_attr_udif_max_chunk_kb_set(struct object *self, const member_t *m, value_t in);
extern const arg_decl_t files_udif_open_args[];
extern const arg_decl_t files_udif_append_args[];
extern const arg_decl_t files_udif_handle_args[];

// files.convert, files.verify
value_t files_method_convert(struct object *self, const member_t *m, int argc, const value_t *argv);
value_t files_method_verify(struct object *self, const member_t *m, int argc, const value_t *argv);
extern const arg_decl_t files_convert_args[];

// Attach the files.cache child (the image cache's budget and counters) to
// the `files` node.
void files_cache_attach(struct object *files);

#endif // GS_STORAGE_CLASS_H
