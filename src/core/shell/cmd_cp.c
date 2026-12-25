// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// cmd_cp.c
// Recursive `cp` command built on the VFS.  Copying between any two
// backends works because both source reads and destination writes go
// through vfs_* — copying out of an auto-mounted image into OPFS or the
// host filesystem is the primary use.  The destination is written with host
// stdio, so it is a host path (in the browser, the Emscripten filesystem:
// /opfs, /tmp, …); a path inside an image is not writable.
//
// Safety rules: a file is never copied onto itself, a directory is never
// copied into itself, a file's bytes go to a temporary name that is renamed
// over the destination only once the copy (and its final flush) succeeded,
// and the directory walk is depth-capped (it runs on the I/O worker, whose
// stack is small).
//
// Fork handling: a file copied OUT of an image that carries a resource fork
// and/or non-trivial Finder Info is materialised as an AppleDouble pair — the
// data fork keeps the plain name, and a sibling "._<name>" header file holds
// the resource fork (entry 2) + Finder Info (entry 9).  This is lossless (an
// NDIF `.img`, whose block map lives in the resource fork, survives a
// round-trip) and interoperates with macOS/Netatalk/tar.  Data-only files stay
// single clean streams.

#include "appledouble.h"
#include "out.h"
#include "shell.h"
#include "storage_util.h"
#include "vfs.h"
#include "io/io_worker.h"

#include <errno.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

// Deepest directory nesting a recursive copy descends into.  Each level costs
// one small frame (paths live on the heap), so this is far inside the I/O
// worker's stack; it also stops a runaway walk through a self-containing tree.
#define CP_MAX_DEPTH 256

// Per-run counters so the final summary is useful at scale.
struct cp_stats {
    uint64_t files_copied;
    uint64_t bytes_copied;
    uint64_t dirs_created;
    uint64_t bytes_total; // the size known up front (one file), for progress; 0 otherwise
    // Precise failure detail (which side failed, path, offset) set on the
    // first error so callers can distinguish a source read from a dest write.
    char detail[320];
};

// Return the basename (last path component) of `path` into `out`.
static void path_basename(const char *path, char *out, size_t cap) {
    const char *slash = strrchr(path, '/');
    snprintf(out, cap, "%s", slash ? slash + 1 : path);
}

// Read an entire VFS file into a freshly malloc'd buffer (caller frees).
// Returns 0 on success, or a negative errno.  A missing/opaque synthetic path
// (e.g. "<hostfile>/rsrc/_raw", which only image-backed sources expose) fails
// cleanly here and the caller treats it as "no fork".  Bounded so a corrupt
// length can't run away.
#define FORK_READ_CAP (64u * 1024u * 1024u)
static int read_vfs_file_all(const char *path, uint8_t **out, size_t *out_len) {
    *out = NULL;
    *out_len = 0;
    vfs_file_t *f = NULL;
    const vfs_backend_t *be = NULL;
    int rc = vfs_open(path, &f, &be);
    if (rc < 0)
        return rc;
    size_t cap = 0, len = 0;
    uint8_t *buf = NULL;
    for (;;) {
        if (len == cap) {
            size_t ncap = cap ? cap * 2 : 4096;
            if (ncap > FORK_READ_CAP)
                ncap = FORK_READ_CAP;
            if (ncap == cap) {
                rc = -EFBIG;
                break;
            }
            uint8_t *nb = realloc(buf, ncap);
            if (!nb) {
                rc = -ENOMEM;
                break;
            }
            buf = nb;
            cap = ncap;
        }
        size_t got = 0;
        rc = be->read(f, len, buf + len, cap - len, &got);
        if (rc < 0)
            break;
        if (got == 0) {
            rc = 0;
            break;
        }
        len += got;
    }
    be->close(f);
    if (rc < 0) {
        free(buf);
        return rc;
    }
    *out = buf;
    *out_len = len;
    return 0;
}

static bool all_zero(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (p[i])
            return false;
    return true;
}

// After a file's data fork has been copied to `dst`, preserve its resource fork
// and Finder Info (if any) as a sibling AppleDouble "._<name>" header file.
// Sources with neither leave `dst` a clean single stream.  Returns 0 on success
// (including the no-fork case) or a negative errno; a fork that exists but
// cannot be preserved is a hard error, since silent loss is the bug being
// fixed.
static int maybe_write_fork_sidecar(const char *src, const char *dst, struct cp_stats *s) {
    char rsrc_path[VFS_PATH_MAX], finf_path[VFS_PATH_MAX];
    snprintf(rsrc_path, sizeof(rsrc_path), "%s/rsrc/_raw", src);
    snprintf(finf_path, sizeof(finf_path), "%s/finf", src);

    uint8_t *rsrc = NULL, *finf = NULL;
    size_t rsrc_len = 0, finf_len = 0;
    // A source with no fork node at all (a host file) answers ENOENT or
    // ENOTDIR; any other failure means a fork that exists but could not be
    // read (over FORK_READ_CAP, out of memory), which must not pass as none.
    int rrc = read_vfs_file_all(rsrc_path, &rsrc, &rsrc_len);
    if (rrc < 0 && rrc != -ENOENT && rrc != -ENOTDIR) {
        snprintf(s->detail, sizeof(s->detail), "cannot read resource fork of '%.200s': %s", src, strerror(-rrc));
        return rrc;
    }
    (void)read_vfs_file_all(finf_path, &finf, &finf_len); // 32 bytes at most; absent => none

    // Only Finder Info of exactly 32 bytes and not all-zero is worth carrying.
    const uint8_t *finder = (finf_len == AD_FINDER_INFO_SIZE && !all_zero(finf, finf_len)) ? finf : NULL;
    if (rsrc_len == 0 && !finder) {
        free(rsrc);
        free(finf);
        return 0; // data-only file: no sidecar
    }

    uint8_t *hdr = NULL;
    size_t hdr_len = 0;
    int rc = ad_build_sidecar(rsrc, rsrc_len, finder, &hdr, &hdr_len);
    free(rsrc);
    free(finf);
    if (rc < 0) {
        snprintf(s->detail, sizeof(s->detail), "cannot build AppleDouble header for '%s': %s", dst, strerror(-rc));
        return rc;
    }

    // Sidecar path: "<dir>/._<basename>".
    char sidecar[VFS_PATH_MAX];
    const char *slash = strrchr(dst, '/');
    if (slash) {
        int dirlen = (int)(slash - dst);
        snprintf(sidecar, sizeof(sidecar), "%.*s/._%s", dirlen, dst, slash + 1);
    } else {
        snprintf(sidecar, sizeof(sidecar), "._%s", dst);
    }

    FILE *out = fopen(sidecar, "wb");
    if (!out) {
        int e = errno;
        free(hdr);
        snprintf(s->detail, sizeof(s->detail), "cannot create AppleDouble header '%.240s': %s", sidecar, strerror(e));
        return e ? -e : -EIO;
    }
    size_t wrote = fwrite(hdr, 1, hdr_len, out);
    int close_rc = fclose(out);
    free(hdr);
    if (wrote != hdr_len || close_rc != 0) {
        snprintf(s->detail, sizeof(s->detail), "write error on AppleDouble header '%.260s'", sidecar);
        remove(sidecar);
        return -EIO;
    }
    s->bytes_copied += hdr_len;
    return 0;
}

// True when `a` and `b` name the same file: equal once normalised, or the
// same host inode (a hard link, a symlink, or two spellings of one path).
static bool same_file(const char *a, const char *b) {
    char na[VFS_PATH_MAX], nb[VFS_PATH_MAX];
    if (vfs_normalise_path(a, na, sizeof na) == 0 && vfs_normalise_path(b, nb, sizeof nb) == 0 && strcmp(na, nb) == 0)
        return true;
    struct stat sa, sb;
    // Both must exist on the host; a path inside an image never aliases one
    return stat(a, &sa) == 0 && stat(b, &sb) == 0 && sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
}

// True when `inner` is `outer` or lies below it (lexically, after
// normalisation).  Used to refuse copying a directory into itself.
static bool path_within(const char *inner, const char *outer) {
    char ni[VFS_PATH_MAX], no[VFS_PATH_MAX];
    if (vfs_normalise_path(inner, ni, sizeof ni) < 0 || vfs_normalise_path(outer, no, sizeof no) < 0)
        return false;
    size_t n = strlen(no);
    // The root contains everything; otherwise require a separator after the prefix
    if (n == 1 && no[0] == '/')
        return true;
    return strncmp(ni, no, n) == 0 && (ni[n] == '\0' || ni[n] == '/');
}

// Build the temporary name a file's bytes are written to before the rename
// onto `dst`: ".<basename>.cp-tmp" beside it.  False when it does not fit.
static bool temp_name(const char *dst, char *out, size_t cap) {
    const char *slash = strrchr(dst, '/');
    int n = slash ? snprintf(out, cap, "%.*s/.%s.cp-tmp", (int)(slash - dst), dst, slash + 1)
                  : snprintf(out, cap, ".%s.cp-tmp", dst);
    return n >= 0 && (size_t)n < cap;
}

// Create `path` for writing.  On WasmFS a dangling cached inode from an
// out-of-band OPFS removal makes "wb" fail with EIO even though the path is
// recreatable — drop the stale entry and retry once.  Gated on EIO and never
// applied to directories, so genuine failures (EISDIR, EACCES, quota) report
// cleanly with the existing file intact.
static FILE *create_for_write(const char *path) {
    FILE *out = fopen(path, "wb");
    if (!out && errno == EIO) {
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode)) {
            remove(path);
            out = fopen(path, "wb");
        }
    }
    return out;
}

// Copy bytes from a single source file to a single destination path.
// Returns 0 on success, a negative errno on failure.  Writes counters.
// The bytes go to a temporary file renamed over `dst` on success, so a
// failed copy leaves neither a partial file nor a damaged earlier `dst`.
static int copy_file(const char *src, const char *dst, struct cp_stats *s) {
    // Opening `dst` for writing would truncate the source before a byte is read
    if (same_file(src, dst)) {
        snprintf(s->detail, sizeof(s->detail), "'%.140s' and '%.140s' are the same file", src, dst);
        return -EINVAL;
    }
    char tmp[VFS_PATH_MAX];
    if (!temp_name(dst, tmp, sizeof tmp)) {
        snprintf(s->detail, sizeof(s->detail), "destination path too long: '%.250s'", dst);
        return -ENAMETOOLONG;
    }

    vfs_file_t *in = NULL;
    const vfs_backend_t *in_be = NULL;
    int rc = vfs_open(src, &in, &in_be);
    if (rc < 0) {
        snprintf(s->detail, sizeof(s->detail), "cannot open source '%s': %s", src, strerror(-rc));
        return rc;
    }

    FILE *out = create_for_write(tmp);
    if (!out) {
        int e = errno;
        snprintf(s->detail, sizeof(s->detail), "cannot create '%s': %s", dst, strerror(e));
        in_be->close(in);
        return e ? -e : -EIO;
    }

    // One chunk per read and write call (GS_IO_CHUNK_KB: one proxied
    // filesystem operation each on WasmFS), progress reported and the
    // cancel flag checked between chunks.  A small stack buffer when the
    // chunk cannot be allocated (kept small: this is the low-memory path).
    size_t chunk = (size_t)GS_IO_CHUNK_KB * 1024u;
    uint8_t *buf = (uint8_t *)malloc(chunk);
    uint8_t small[4 * 1024];
    if (!buf) {
        buf = small;
        chunk = sizeof small;
    }
    vfs_stat_t st = {0};
    uint64_t total = vfs_stat(src, &st) == 0 ? st.size : 0;
    uint64_t off = 0;
    rc = 0;
    for (;;) {
        if (io_check_cancelled()) {
            snprintf(s->detail, sizeof(s->detail), "cancelled");
            rc = -ECANCELED;
            break;
        }
        size_t got = 0;
        rc = in_be->read(in, off, buf, chunk, &got);
        if (rc < 0) {
            // Distinguish a source-read failure from a destination-write one so
            // browser/OPFS issues can be told apart from image-read issues.
            snprintf(s->detail, sizeof(s->detail), "read error on '%s' at offset %llu: %s", src,
                     (unsigned long long)off, strerror(-rc));
            break;
        }
        // End of file is a read that returns nothing (a short read is not)
        if (got == 0)
            break;
        // fwrite need not set errno on a short write, so clear it first: a
        // stale value from an earlier call must not be reported as the cause.
        errno = 0;
        if (fwrite(buf, 1, got, out) != got) {
            int e = errno ? errno : EIO;
            snprintf(s->detail, sizeof(s->detail), "write error on '%s' at offset %llu: %s", dst,
                     (unsigned long long)off, strerror(e));
            rc = -e;
            break;
        }
        off += got;
        io_report_progress(s->bytes_copied + off, s->files_copied == 0 ? total : 0);
        // Let the filesystem's proxy serve the guest between chunks.
        sched_yield();
    }
    if (buf != small)
        free(buf);
    in_be->close(in);
    // The final flush is where a full disk (or OPFS quota) shows up
    errno = 0;
    if (fclose(out) != 0 && rc == 0) {
        int e = errno ? errno : EIO;
        snprintf(s->detail, sizeof(s->detail), "write error on '%s' at close: %s", dst, strerror(e));
        rc = -e;
    }
    if (rc == 0 && rename(tmp, dst) != 0) {
        int e = errno ? errno : EIO;
        // A stale WasmFS entry at `dst` can refuse the rename; clear it once
        struct stat dst_st;
        if (e == EIO && (stat(dst, &dst_st) != 0 || !S_ISDIR(dst_st.st_mode)) && remove(dst) == 0 &&
            rename(tmp, dst) == 0)
            e = 0;
        if (e) {
            snprintf(s->detail, sizeof(s->detail), "cannot create '%s': %s", dst, strerror(e));
            rc = -e;
        }
    }
    if (rc < 0) {
        // No partial destination is left behind, whatever stopped the copy
        remove(tmp);
        return rc;
    }
    s->files_copied++;
    s->bytes_copied += off;

    // Preserve the resource fork / Finder Info as an AppleDouble sidecar when
    // the source carries them (a no-op for data-only files).
    return maybe_write_fork_sidecar(src, dst, s);
}

// Append a copy of `name` to the growable list *names (n entries, cap
// slots); false on OOM.  Each entry is its own allocation, sized to the name.
static bool name_list_push(char ***names, size_t *n, size_t *cap, const char *name) {
    if (*n == *cap) {
        size_t ncap = *cap ? *cap * 2 : 32;
        char **nb = (char **)realloc(*names, ncap * sizeof(*nb));
        if (!nb)
            return false;
        *names = nb;
        *cap = ncap;
    }
    char *copy = strdup(name);
    if (!copy)
        return false;
    (*names)[(*n)++] = copy;
    return true;
}

// Free a list built by name_list_push
static void name_list_free(char **names, size_t n) {
    for (size_t i = 0; i < n; i++)
        free(names[i]);
    free(names);
}

// List the names in directory `src` (without "." and "..") into a fresh
// list.  Collecting first and recursing after matters: some backends can't
// tolerate interleaved readdir across nested opens.  A name holding a
// separator is refused — an image or archive may hold anything, and such a
// name would write outside the destination.  Kept out of line so the
// recursion's frame does not carry a vfs_dirent_t.
static __attribute__((noinline)) int list_dir_names(const char *src, char ***names, size_t *n, struct cp_stats *s) {
    *names = NULL;
    *n = 0;
    size_t cap = 0;
    vfs_dir_t *d = NULL;
    const vfs_backend_t *be = NULL;
    int rc = vfs_opendir(src, &d, &be);
    if (rc < 0) {
        snprintf(s->detail, sizeof(s->detail), "cannot open '%.250s': %s", src, strerror(-rc));
        return rc;
    }
    vfs_dirent_t e;
    int r;
    while ((r = be->readdir(d, &e)) > 0) {
        if (strcmp(e.name, ".") == 0 || strcmp(e.name, "..") == 0)
            continue;
        if (strchr(e.name, '/')) {
            snprintf(s->detail, sizeof(s->detail), "refusing entry '%s' in '%s': not a single name", e.name, src);
            r = -EINVAL;
            break;
        }
        if (!name_list_push(names, n, &cap, e.name)) {
            r = -ENOMEM;
            break;
        }
    }
    be->closedir(d);
    if (r < 0) {
        name_list_free(*names, *n);
        *names = NULL;
        *n = 0;
        return r;
    }
    return 0;
}

static int copy_recursive(const char *src, const char *dst, struct cp_stats *s, int depth);

// Copy every entry of the listed directory `src` into the directory `dst`.
// Child paths are built in one heap buffer pair, so a level of the walk
// costs a few dozen bytes of stack.
static int copy_entries(const char *src, const char *dst, char **names, size_t n, struct cp_stats *s, int depth) {
    char *sub_src = (char *)malloc(2 * VFS_PATH_MAX);
    if (!sub_src)
        return -ENOMEM;
    char *sub_dst = sub_src + VFS_PATH_MAX;
    int rc = 0;
    for (size_t i = 0; i < n && rc == 0; i++) {
        if (!path_join(sub_src, VFS_PATH_MAX, src, names[i]) || !path_join(sub_dst, VFS_PATH_MAX, dst, names[i])) {
            snprintf(s->detail, sizeof(s->detail), "path too long below '%.250s'", src);
            rc = -ENAMETOOLONG;
            break;
        }
        rc = copy_recursive(sub_src, sub_dst, s, depth + 1);
    }
    free(sub_src);
    return rc;
}

// Recursive copy.  src may be a file or a directory.  dst is the final
// path to write (not a container).  `depth` counts the directory levels
// already entered; past CP_MAX_DEPTH the walk stops with an error.
static int copy_recursive(const char *src, const char *dst, struct cp_stats *s, int depth) {
    vfs_stat_t st = {0};
    int rc = vfs_stat(src, &st);
    if (rc < 0)
        return rc;

    if (!(st.mode & VFS_MODE_DIR))
        return copy_file(src, dst, s);

    if (depth >= CP_MAX_DEPTH) {
        snprintf(s->detail, sizeof(s->detail), "'%.250s': directories nested more than %d levels deep", src,
                 CP_MAX_DEPTH);
        return -ELOOP;
    }

    // List before creating dst, so a destination that is (unexpectedly)
    // inside the source cannot appear in its own listing.
    char **names = NULL;
    size_t n = 0;
    rc = list_dir_names(src, &names, &n, s);
    if (rc < 0)
        return rc;

    // Create dst as a directory (ignore "already exists").
    rc = vfs_mkdir(dst);
    if (rc == 0)
        s->dirs_created++;
    if (rc == -EEXIST)
        rc = 0;
    if (rc == 0)
        rc = copy_entries(src, dst, names, n, s, depth);
    name_list_free(names, n);
    return rc;
}

// Refuse a directory copy whose destination lies inside its source: the walk
// would copy its own output.  Fills the error buffer; true when refused.
static bool refuse_into_itself(const char *src, const char *dst, char *err_buf, size_t err_cap) {
    if (!path_within(dst, src))
        return false;
    if (err_buf && err_cap)
        snprintf(err_buf, err_cap, "cp: cannot copy '%.200s' into itself ('%.200s')", src, dst);
    return true;
}

int shell_cp_contents(const char *src, const char *dst, uint64_t *files, uint64_t *bytes, char *err_buf,
                      size_t err_cap) {
    if (err_buf && err_cap)
        err_buf[0] = '\0';
    if (refuse_into_itself(src, dst, err_buf, err_cap))
        return -EINVAL;
    // The writes are plain host calls: a relative destination is made
    // absolute against the current directory, as the source's reads are.
    char dst_abs[VFS_PATH_MAX];
    if (dst && *dst && vfs_normalise_path(dst, dst_abs, sizeof(dst_abs)) == 0)
        dst = dst_abs;
    struct cp_stats s = {0};
    // Descend: `src` may be an image or archive file, whose root is listed.
    char **names = NULL;
    size_t n = 0;
    int rc = list_dir_names(src, &names, &n, &s);
    if (rc == 0) {
        rc = vfs_mkdir(dst);
        if (rc == -EEXIST)
            rc = 0;
    }
    if (rc == 0)
        rc = copy_entries(src, dst, names, n, &s, 0);
    name_list_free(names, n);
    if (files)
        *files = s.files_copied;
    if (bytes)
        *bytes = s.bytes_copied;
    if (rc < 0 && err_buf && err_cap)
        snprintf(err_buf, err_cap, "%s", s.detail[0] ? s.detail : strerror(-rc));
    return rc;
}

// Public entry point: copy `src` (any VFS path) to the host path `dst`.
// Returns 0 on success, negative errno on failure, with a message in
// err_buf (e.g. "omitting directory 'X' (use recursive=true)").
int shell_cp_to_host(const char *src, const char *dst, bool recursive, char *err_buf, size_t err_cap) {
    if (err_buf && err_cap)
        err_buf[0] = '\0';
    if (!src || !dst) {
        if (err_buf && err_cap)
            snprintf(err_buf, err_cap, "usage: files.cp <src> <dst> [recursive]");
        return -EINVAL;
    }
    // The writes are plain host calls (fopen): a relative destination is made
    // absolute against the current directory, as the source's reads are.
    char dst_abs[VFS_PATH_MAX];
    if (*dst && vfs_normalise_path(dst, dst_abs, sizeof(dst_abs)) == 0)
        dst = dst_abs;

    vfs_stat_t src_st = {0};
    int rc = vfs_stat(src, &src_st);
    if (rc < 0) {
        if (err_buf && err_cap)
            snprintf(err_buf, err_cap, "cp: cannot stat '%s': %s", src, strerror(-rc));
        return rc;
    }
    if ((src_st.mode & VFS_MODE_DIR) && !recursive) {
        if (err_buf && err_cap)
            snprintf(err_buf, err_cap, "cp: omitting directory '%s' (use recursive=true)", src);
        return -EISDIR;
    }

    char final_dst[VFS_PATH_MAX];
    snprintf(final_dst, sizeof(final_dst), "%s", dst);
    vfs_stat_t dst_st = {0};
    if (vfs_stat(dst, &dst_st) == 0 && (dst_st.mode & VFS_MODE_DIR)) {
        char base[256];
        path_basename(src, base, sizeof(base));
        if (base[0] && !path_join(final_dst, sizeof(final_dst), dst, base)) {
            if (err_buf && err_cap)
                snprintf(err_buf, err_cap, "cp: destination path too long");
            return -ENAMETOOLONG;
        }
    }
    if ((src_st.mode & VFS_MODE_DIR) && refuse_into_itself(src, final_dst, err_buf, err_cap))
        return -EINVAL;

    struct cp_stats s = {0};
    rc = copy_recursive(src, final_dst, &s, 0);
    if (rc < 0) {
        if (err_buf && err_cap) {
            if (s.detail[0])
                snprintf(err_buf, err_cap, "cp: %s", s.detail);
            else
                snprintf(err_buf, err_cap, "cp: copy failed: %s", strerror(-rc));
        }
        return rc;
    }
    if (s.dirs_created > 0)
        out_printf("copied %llu file(s), %llu byte(s), %llu dir(s) created\n", (unsigned long long)s.files_copied,
                   (unsigned long long)s.bytes_copied, (unsigned long long)s.dirs_created);
    else
        out_printf("copied %llu file(s), %llu byte(s)\n", (unsigned long long)s.files_copied,
                   (unsigned long long)s.bytes_copied);
    return 0;
}
