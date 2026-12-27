// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// io_leaf.h -- a leaf whose work is proportional to a file: an I/O job.
//
// A copy, an export, a blank image, an archive's extraction cost the size
// of a file, not of the machine, so they run on the I/O worker
// (io/io_worker.h) and the leaf answers later (mailbox_result_defer /
// mailbox_result_complete, mailbox.h): the page's promise or the script's call
// settles when the work ends, progress reaches the client as EVT_PROGRESS
// while it runs, and a REQ_CANCEL of the request (or of the script) stops
// the work at its next chunk.  Without a worker, or when nothing is being
// served that can wait, the same work runs here and now with the same
// hooks bound.  meta.method_info reports such a method with `io: true`
// (MM_IO, object.h, which also marks the few that may take long and run
// here and now).

#ifndef GS_IO_LEAF_H
#define GS_IO_LEAF_H

#include "common.h"
#include "object/value.h"

#include <stdbool.h>
#include <stdint.h>

typedef struct io_leaf io_leaf_t;
struct io_leaf {
    uint32_t token; // the deferral (0: answering now)
    uint32_t io_id; // the worker job (0: inline)
    char *a, *b; // paths
    bool flag;
    uint64_t size; // files.create: data bytes
    int kind; // files.create: image_kind_t
    char err[256];
    void *ud; // the leaf's own
    int (*work)(io_leaf_t *j); // the work, on either thread: 0 or -errno, err filled
    value_t (*answer)(io_leaf_t *j); // the success value (NULL: true)
    void (*cleanup)(io_leaf_t *j); // optional: frees `ud`
};

// A job with the two paths copied (either may be NULL); NULL when out of
// memory.
io_leaf_t *io_leaf_new(const char *a, const char *b);

// A long stream's progress hook (progress_fn, source.h) for work run
// as an I/O job: reports `done` of `total` to the client and answers nonzero
// once the job was cancelled.  `ctx` is unused.
int io_leaf_report_progress(void *ctx, uint64_t done, uint64_t total);

// The optional string argument argv[at] as a copy: NULL when it is absent,
// not a string, or empty (and when out of memory).
char *io_leaf_opt_str(int argc, const value_t *argv, int at);

// Free a job that was never dispatched: its cleanup (if set), the paths and
// the job.  NULL is ignored.
void io_leaf_free(io_leaf_t *j);

// Runs the leaf's work as an I/O job when it can answer later, else now.
// Consumes `j`.  A failure is the work's reason (j->err) as is, whichever
// way it ran.
value_t io_leaf_dispatch(io_leaf_t *j);

#endif // GS_IO_LEAF_H
