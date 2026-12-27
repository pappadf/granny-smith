// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// peeler.c
// The buffer API: peel(), peel_path(), peel_detect() and the per-format
// archive and wrapper functions, a thin layer over the structure-first API
// in archive.c (its wrapper loop, its decoders), plus buffer/file-list
// lifecycle helpers.

#include "appledouble.h"
#include "internal.h"

#include <errno.h>

// ============================================================================
// Constants and Macros
// ============================================================================

// Maximum depth of archives nested in archives' members before giving up
// (guards against degenerate or malicious inputs).  The wrapper layers of
// one input are capped by PEEL_MAX_WRAP_DEPTH (peeler.h).
#define MAX_PEEL_DEPTH 32

// ============================================================================
// Static Helpers
// ============================================================================

// Detect the format of a buffer through the bounded probe, as peel_open does.
static const peel_format_desc_t *detect_buffer(const uint8_t *src, size_t len) {
    peel_source_t *s = peel_source_memory(src, len, false);
    if (!s)
        return NULL;
    peel_probe_t p;
    const peel_format_desc_t *d = NULL;
    if (peel_probe_init(&p, s) == 0) {
        d = peel_identify(&p);
        peel_probe_free(&p);
    }
    peel_source_release(s);
    return d;
}

// Wrap a raw buffer as a single-file result with no metadata.
// If `owned_data` is non-NULL, ownership of that allocation is transferred
// into the result.  Otherwise the data at `src` is copied.
static peel_file_list_t wrap_single_file(const uint8_t *src, size_t len, uint8_t *owned_data, peel_err_t **err) {
    peel_file_t *files = calloc(1, sizeof(peel_file_t));
    if (!files) {
        *err = make_err("out of memory allocating single-file result");
        // Caller is responsible for freeing owned_data if we fail
        return (peel_file_list_t){0};
    }

    if (owned_data) {
        // Transfer ownership of the existing allocation
        files[0].data_fork = (peel_buf_t){.data = owned_data, .size = len, .owned = true};
    } else {
        // Copy the borrowed input into a fresh buffer
        files[0].data_fork = peel_buf_copy(src, len, err);
        if (*err) {
            free(files);
            return (peel_file_list_t){0};
        }
    }

    return (peel_file_list_t){.files = files, .count = 1};
}

// A file's name holds an entry's whole path (C99 has no _Static_assert).
typedef char peel_name_holds_path[sizeof(((peel_file_meta_t *)0)->name) >= sizeof(((peel_entry_t *)0)->path) ? 1 : -1];

// Extract every entry of an archive through the structure-first API: open,
// then decode both forks of each file.  An empty file is a file of the
// result, and so is a folder (meta.is_dir, no forks), so an extraction
// writes both.
// *opened (when given) says whether the archive opened at all: a failure
// before that is a misdetection, not a damaged archive.
static peel_file_list_t extract_archive_keyed(const char *format, const uint8_t *src, size_t len, const char *key,
                                              bool *opened, peel_err_t **err) {
    *err = NULL;
    if (opened)
        *opened = false;
    peel_source_t *s = key ? peel_source_memory_keyed(src, len, false, key) : peel_source_memory(src, len, false);
    if (!s) {
        *err = make_err("out of memory");
        return (peel_file_list_t){0};
    }
    peel_archive_t *a = peel_open_as(format, s, NULL, NULL, err);
    peel_source_release(s);
    if (!a)
        return (peel_file_list_t){0};
    if (opened)
        *opened = true;

    int n = peel_count(a);
    peel_file_list_t list = {0};
    if (n == 0) {
        peel_close(a);
        return list;
    }
    list.files = calloc((size_t)n, sizeof(peel_file_t));
    if (!list.files) {
        peel_close(a);
        *err = make_err("%s: out of memory for file list (%d files)", format, n);
        return (peel_file_list_t){0};
    }
    for (int i = 0; i < peel_count(a) && list.count < n; i++) {
        const peel_entry_t *e = peel_entry(a, i);
        peel_file_t *f = &list.files[list.count++];
        // The name holds any entry path whole (peel_name_holds_path).
        memcpy(f->meta.name, e->path, strlen(e->path) + 1);
        f->meta.is_dir = e->is_dir;
        if (e->is_dir)
            continue; // a folder has no forks
        f->meta.mac_type = e->mac_type;
        f->meta.mac_creator = e->mac_creator;
        f->meta.finder_flags = e->finder_flags;
        f->data_fork = peel_read_fork(a, i, PEEL_FORK_DATA, err);
        if (!*err)
            f->resource_fork = peel_read_fork(a, i, PEEL_FORK_RSRC, err);
        if (*err) {
            peel_file_list_free(&list);
            peel_close(a);
            return (peel_file_list_t){0};
        }
    }
    peel_close(a);
    return list;
}

// The same, for a buffer with no name of its own.
static peel_file_list_t extract_archive(const char *format, const uint8_t *src, size_t len, peel_err_t **err) {
    return extract_archive_keyed(format, src, len, NULL, NULL, err);
}

// ============================================================================
// Operations (Public API) — Format Detection
// ============================================================================

// Identify the outermost format without peeling.
const char *peel_detect(const uint8_t *src, size_t len) {
    const peel_format_desc_t *d = detect_buffer(src, len);
    return d ? d->name : NULL;
}

// ============================================================================
// Operations (Public API) — Per-Format Archive Sugar
// ============================================================================

peel_file_list_t peel_sit(const uint8_t *src, size_t len, peel_err_t **err) {
    return extract_archive("sit", src, len, err);
}

peel_file_list_t peel_cpt(const uint8_t *src, size_t len, peel_err_t **err) {
    return extract_archive("cpt", src, len, err);
}

peel_file_list_t peel_zip(const uint8_t *src, size_t len, peel_err_t **err) {
    return extract_archive("zip", src, len, err);
}

peel_file_list_t peel_tar(const uint8_t *src, size_t len, peel_err_t **err) {
    return extract_archive("tar", src, len, err);
}

// A one-file wrapper of `format` decoded whole: the one file, named, with
// both forks and its Finder info -- through the structure API, as the
// emulator opens it.
static peel_file_t wrapper_file(const char *format, const uint8_t *src, size_t len, peel_err_t **err) {
    peel_file_list_t one = extract_archive_keyed(format, src, len, NULL, NULL, err);
    peel_file_t f = {0};
    if (!*err && one.count == 1 && !one.files[0].meta.is_dir) {
        f = one.files[0];
        memset(&one.files[0], 0, sizeof one.files[0]); // moved out
    } else if (!*err) {
        *err = make_err("%s: not a one-file wrapper", format);
    }
    peel_file_list_free(&one);
    return f;
}

// A wrapper's data fork alone.
static peel_buf_t wrapper_data(const char *format, const uint8_t *src, size_t len, peel_err_t **err) {
    peel_file_t f = wrapper_file(format, src, len, err);
    peel_free(&f.resource_fork);
    return f.data_fork;
}

peel_file_t peel_hqx_file(const uint8_t *src, size_t len, peel_err_t **err) {
    return wrapper_file("hqx", src, len, err);
}

peel_buf_t peel_hqx(const uint8_t *src, size_t len, peel_err_t **err) {
    return wrapper_data("hqx", src, len, err);
}

peel_file_t peel_bin_file(const uint8_t *src, size_t len, peel_err_t **err) {
    return wrapper_file("bin", src, len, err);
}

peel_buf_t peel_bin(const uint8_t *src, size_t len, peel_err_t **err) {
    return wrapper_data("bin", src, len, err);
}

peel_buf_t peel_gz(const uint8_t *src, size_t len, peel_err_t **err) {
    return wrapper_data("gz", src, len, err);
}

// ============================================================================
// Operations (Public API) — Main Entry Points
// ============================================================================

// Forward declaration for recursive peeling.
static peel_file_list_t peel_depth(const uint8_t *src, size_t len, const char *key, int depth, peel_err_t **err);

// Recursively peel extracted files whose data forks contain recognized
// formats.  This handles archives-inside-archives (e.g. .sit containing
// a .sit.hqx file).
static peel_file_list_t recursive_peel_files(peel_file_list_t list, int depth, peel_err_t **err) {
    if (list.count == 0) {
        return list;
    }

    // Collect results in a new list.  Most files will pass through unchanged,
    // but some may expand into multiple files.
    int result_cap = list.count;
    int result_count = 0;
    peel_file_t *result = calloc((size_t)result_cap, sizeof(peel_file_t));
    if (!result) {
        *err = make_err("out of memory in recursive peel");
        peel_file_list_free(&list);
        return (peel_file_list_t){0};
    }

    for (int i = 0; i < list.count; i++) {
        peel_file_t *f = &list.files[i];

        // Check if this file's data fork is itself a recognized wrapper or
        // archive format.  Only peel further through WRAPPER formats to
        // avoid false positives on large binary files (e.g. disk images)
        // that may incidentally contain archive signatures.
        const peel_format_desc_t *fmt = NULL;
        if (f->data_fork.data && f->data_fork.size > 0) {
            fmt = detect_buffer(f->data_fork.data, f->data_fork.size);
            if (fmt && !fmt->is_wrapper) {
                fmt = NULL; // Only recurse through wrappers
            }
        }
        if (!fmt) {
            // Not a recognized format — keep as-is
            // Grow result if needed
            if (result_count >= result_cap) {
                result_cap = result_cap * 2;
                peel_file_t *tmp = realloc(result, (size_t)result_cap * sizeof(peel_file_t));
                if (!tmp) {
                    *err = make_err("out of memory growing recursive peel list");
                    goto fail;
                }
                result = tmp;
            }
            result[result_count++] = *f;
            // Clear the source so peel_file_list_free won't double-free
            memset(f, 0, sizeof(*f));
            continue;
        }

        // Recursively peel this file's data fork
        peel_err_t *sub_err = NULL;
        peel_file_list_t sub = peel_depth(f->data_fork.data, f->data_fork.size, NULL, depth + 1, &sub_err);
        if (sub_err) {
            // Recursive peel failed — keep the original file as-is
            peel_err_free(sub_err);
            if (result_count >= result_cap) {
                result_cap = result_cap * 2;
                peel_file_t *tmp = realloc(result, (size_t)result_cap * sizeof(peel_file_t));
                if (!tmp) {
                    *err = make_err("out of memory growing recursive peel list");
                    goto fail;
                }
                result = tmp;
            }
            result[result_count++] = *f;
            memset(f, 0, sizeof(*f));
            continue;
        }

        // Replace this file with the sub-results
        int need = result_count + sub.count;
        if (need > result_cap) {
            result_cap = need * 2;
            peel_file_t *tmp = realloc(result, (size_t)result_cap * sizeof(peel_file_t));
            if (!tmp) {
                *err = make_err("out of memory growing recursive peel list");
                peel_file_list_free(&sub);
                goto fail;
            }
            result = tmp;
        }
        for (int j = 0; j < sub.count; j++) {
            result[result_count++] = sub.files[j];
        }
        // Free the sub-list array (but not the individual file buffers,
        // which have been moved into result)
        free(sub.files);

        // Free the original file's buffers (replaced by sub-results)
        peel_free(&f->data_fork);
        peel_free(&f->resource_fork);
    }

    // Free the original list's file array (individual entries already freed/moved)
    free(list.files);
    return (peel_file_list_t){.files = result, .count = result_count};

fail:
    // Clean up partial results and original list
    for (int j = 0; j < result_count; j++) {
        peel_free(&result[j].data_fork);
        peel_free(&result[j].resource_fork);
    }
    free(result);
    peel_file_list_free(&list);
    return (peel_file_list_t){0};
}

// Detect all layers, peel wrappers, then extract the archive.
// architecture.md § 1 "The buffer API"
peel_file_list_t peel(const uint8_t *src, size_t len, peel_err_t **err) {
    return peel_depth(src, len, NULL, 0, err);
}

// Internal implementation with depth tracking for recursion limiting.
// `key` names the input (a file path) when it has one: a wrapper with no
// stored name names its payload after it.  The wrapper loop is the
// structure API's (peel_innermost_source), so peel() unwraps exactly as
// the emulator's archive namespace does.
static peel_file_list_t peel_depth(const uint8_t *src, size_t len, const char *key, int depth, peel_err_t **err) {
    *err = NULL;

    if (depth >= MAX_PEEL_DEPTH) {
        // Recursion limit reached — return data as a single unnamed file
        return wrap_single_file(src, len, NULL, err);
    }
    // Nothing recognised: the input is one unnamed file
    const peel_format_desc_t *outer = detect_buffer(src, len);
    if (!outer)
        return wrap_single_file(src, len, NULL, err);

    peel_source_t *s = key ? peel_source_memory_keyed(src, len, false, key) : peel_source_memory(src, len, false);
    if (!s) {
        *err = make_err("out of memory");
        return (peel_file_list_t){0};
    }
    // Through every wrapper layer whose payload is an archive (the data
    // fork, else the resource fork: a .sea.bin)
    peel_source_t *inner = peel_innermost_source(s, PEEL_UNWRAP_RSRC, err);
    peel_source_release(s);
    if (!inner) {
        // Compact Pro's signature is two bytes: when its directory was too
        // far in for detection to check and the archive does not even open,
        // that was a misdetection, and the input is one unnamed file like
        // unrecognised data.  The other formats' signatures are strong, so
        // their open errors are reported.
        if (strcmp(outer->name, "cpt") == 0) {
            peel_err_free(*err);
            *err = NULL;
            return wrap_single_file(src, len, NULL, err);
        }
        return (peel_file_list_t){0};
    }
    // Its entries: an archive's every file and folder, or -- a wrapper whose
    // payload is no archive -- that wrapper's one file, named, with both
    // forks and its Finder info.  The source is over `src`, so the result
    // is decoded before the caller's buffer can go.
    peel_buf_t whole = peel_source_slurp(inner, err);
    peel_archive_t *a = NULL;
    const char *format = NULL;
    if (!*err) {
        peel_err_t *e = NULL;
        a = peel_open(inner, NULL, NULL, &e);
        peel_err_free(e);
        format = a ? peel_format(a) : NULL;
    }
    bool wrapper = a && peel_is_wrapper(a);
    peel_close(a);
    char inner_key[512];
    snprintf(inner_key, sizeof inner_key, "%s", peel_source_key(inner) ? peel_source_key(inner) : "");
    peel_source_release(inner);
    if (*err || !format) {
        peel_free(&whole);
        if (!*err)
            *err = make_err("cannot read the innermost archive");
        return (peel_file_list_t){0};
    }
    peel_file_list_t result =
        extract_archive_keyed(format, whole.data, whole.size, inner_key[0] ? inner_key : NULL, NULL, err);
    peel_free(&whole);
    if (*err)
        return (peel_file_list_t){0};
    // A wrapper's one file is the result; an archive's members that are
    // themselves wrapped archives are peeled in turn
    return wrapper ? result : recursive_peel_files(result, depth, err);
}

// Read a file from disk, then peel() its contents.
peel_file_list_t peel_path(const char *path, peel_err_t **err) {
    *err = NULL;

    // Slurp the entire file into memory
    peel_buf_t file_buf = peel_read_file(path, err);
    if (*err) {
        return (peel_file_list_t){0};
    }

    // Run the main peeling loop
    peel_file_list_t result = peel_depth(file_buf.data, file_buf.size, path, 0, err);

    // Release the input buffer regardless of success
    peel_free(&file_buf);
    return result;
}

// ============================================================================
// Operations (Public API) — Buffer Lifecycle
// ============================================================================

// Free the data inside a buffer (if owned) and zero the struct.
void peel_free(peel_buf_t *buf) {
    if (!buf) {
        return;
    }
    if (buf->owned) {
        free(buf->data);
    }
    memset(buf, 0, sizeof(*buf));
}

// Free every fork buffer in every file, then the file array itself.
void peel_file_list_free(peel_file_list_t *list) {
    if (!list) {
        return;
    }
    for (int i = 0; i < list->count; i++) {
        peel_free(&list->files[i].data_fork);
        peel_free(&list->files[i].resource_fork);
    }
    free(list->files);
    memset(list, 0, sizeof(*list));
}

// ============================================================================
// Operations (Public API) — Input Helpers
// ============================================================================

// Read an entire file into an owned buffer.
peel_buf_t peel_read_file(const char *path, peel_err_t **err) {
    *err = NULL;

    FILE *fp = fopen(path, "rb");
    if (!fp) {
        *err = make_err("cannot open '%s': %s", path, strerror(errno));
        return (peel_buf_t){0};
    }

    // Determine file size by seeking to the end
    if (fseek(fp, 0, SEEK_END) != 0) {
        *err = make_err("cannot seek in '%s': %s", path, strerror(errno));
        fclose(fp);
        return (peel_buf_t){0};
    }

    long raw_size = ftell(fp);
    if (raw_size < 0) {
        *err = make_err("cannot determine size of '%s': %s", path, strerror(errno));
        fclose(fp);
        return (peel_buf_t){0};
    }
    // Bounded like every size an archive declares: this
    // loads the whole file, and files.archive.identify calls it on every probe.
    if ((uint64_t)raw_size > PEEL_MAX_INPUT) {
        *err = make_err("'%s' is %ld bytes, over the %u MiB limit", path, raw_size, (unsigned)(PEEL_MAX_INPUT >> 20));
        fclose(fp);
        return (peel_buf_t){0};
    }
    size_t size = (size_t)raw_size;

    // Rewind and read the entire file
    rewind(fp);

    uint8_t *data = malloc(size);
    if (!data) {
        *err = make_err("out of memory reading '%s' (%zu bytes)", path, size);
        fclose(fp);
        return (peel_buf_t){0};
    }

    size_t nread = fread(data, 1, size, fp);
    fclose(fp);

    if (nread != size) {
        *err = make_err("short read on '%s': expected %zu bytes, got %zu", path, size, nread);
        free(data);
        return (peel_buf_t){0};
    }

    return (peel_buf_t){.data = data, .size = size, .owned = true};
}

// Copy caller-supplied bytes into a new owned buffer.
peel_buf_t peel_buf_copy(const void *src, size_t len, peel_err_t **err) {
    *err = NULL;

    if (len == 0 || !src) {
        return (peel_buf_t){0};
    }

    uint8_t *data = malloc(len);
    if (!data) {
        *err = make_err("out of memory (%zu bytes)", len);
        return (peel_buf_t){0};
    }
    memcpy(data, src, len);

    return (peel_buf_t){.data = data, .size = len, .owned = true};
}

// Create a non-owning view of caller data.  peel_free() on this buffer
// will not free the data pointer.
peel_buf_t peel_buf_wrap(const void *src, size_t len) {
    return (peel_buf_t){
        .data = (uint8_t *)(uintptr_t)src, // Cast away const — caller guarantees lifetime
        .size = len,
        .owned = false,
    };
}

int peel_build_sidecar(const peel_file_t *f, uint8_t **out, size_t *out_len) {
    if (!f || !out || !out_len)
        return -EINVAL;
    *out = NULL;
    *out_len = 0;
    // Finder info (FInfo + FXInfo): type, creator and flags big-endian at
    // the front, the rest zero.  Included only when something is set.
    uint8_t finder[AD_FINDER_INFO_SIZE] = {0};
    codec_wr_be32(finder, f->meta.mac_type);
    codec_wr_be32(finder + 4, f->meta.mac_creator);
    codec_wr_be16(finder + 8, f->meta.finder_flags);
    bool has_finder = f->meta.mac_type || f->meta.mac_creator || f->meta.finder_flags;
    if (!has_finder && f->resource_fork.size == 0)
        return 0; // a data-only file: nothing to preserve
    return ad_build_sidecar(f->resource_fork.data, f->resource_fork.size, has_finder ? finder : NULL, out, out_len);
}
