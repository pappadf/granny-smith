// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// vfs_class.h
// The `files` node (vfs_class.c): files_init, and the directory methods
// implemented over the VFS.

#ifndef GS_VFS_CLASS_H
#define GS_VFS_CLASS_H

#include "object.h"

// The `files` process singleton, created at shell init (with files.mounts,
// files.archive and files.cache under it).
void files_init(void);

value_t files_method_ls(struct object *self, const member_t *m, int argc, const value_t *argv);
value_t files_method_list(struct object *self, const member_t *m, int argc, const value_t *argv);

// `files.expandable(path)`: whether the file opens as a tree (an image or an
// archive), decoding it as far as it takes -- what files.list leaves unknown
// for a compressed archive member.
value_t files_method_expandable(struct object *self, const member_t *m, int argc, const value_t *argv);
value_t files_method_mkdir(struct object *self, const member_t *m, int argc, const value_t *argv);
value_t files_method_cat(struct object *self, const member_t *m, int argc, const value_t *argv);
value_t files_method_cd(struct object *self, const member_t *m, int argc, const value_t *argv);
value_t files_method_pwd(struct object *self, const member_t *m, int argc, const value_t *argv);

#endif // GS_VFS_CLASS_H
