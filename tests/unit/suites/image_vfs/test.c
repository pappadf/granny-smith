// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// The image VFS backend over in-memory HFS+ volumes.  See Makefile.

#include "codec.h"
#include "format_registry.h"
#include "hfsplus_builder.h"
#include "image.h"
#include "image_vfs.h"
#include "image_volume.h"
#include "namespace.h"
#include "source.h"
#include "test_assert.h"
#include "vfs.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// ---- realpath(), failing on demand (native builds; see Makefile) ----------

#ifdef TEST_WRAP_REALPATH
// 0, or the errno every realpath() call fails with.
static int g_realpath_errno;
char *__real_realpath(const char *path, char *resolved);
char *__wrap_realpath(const char *path, char *resolved) {
    if (g_realpath_errno) {
        errno = g_realpath_errno;
        return NULL;
    }
    return __real_realpath(path, resolved);
}
#endif

// ---- The volume on disk, and the image.c entry point image_vfs uses ------

#define IMG_CAP (64u * HFSB_BLOCK)
static uint8_t g_img[IMG_CAP];
static size_t g_img_size;

// The source key image.c reports open writable, or "" for none.
static char g_writable[PATH_MAX + 64];

// With image.c's own rule: the key itself, or anything inside it.
bool image_key_is_open_writable(const char *key) {
    return g_writable[0] && source_key_within(key, g_writable);
}

// The VFS lock, as vfs.c makes it (vfs.c is not linked here): recursive.
static pthread_mutex_t g_vfs_mu;
static pthread_once_t g_vfs_mu_once = PTHREAD_ONCE_INIT;
static void vfs_mu_init(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_vfs_mu, &a);
    pthread_mutexattr_destroy(&a);
}
void vfs_lock(void) {
    pthread_once(&g_vfs_mu_once, vfs_mu_init);
    pthread_mutex_lock(&g_vfs_mu);
}
void vfs_unlock(void) {
    pthread_mutex_unlock(&g_vfs_mu);
}

// The attached disk's live view, as image.c gives it: the bytes the guest
// has (g_live, a volume of its own, so a test tells it from the file), under
// a key of its own per view.  g_live_views counts the views taken.
static uint8_t g_live[IMG_CAP];
static size_t g_live_size;
static int g_live_views;

source_t *image_live_source(const char *key, int *err) {
    if (!g_writable[0] || strcmp(key, g_writable) != 0 || !g_live_size) {
        if (err)
            *err = -ENOENT;
        return NULL;
    }
    char vkey[PATH_MAX + 96];
    snprintf(vkey, sizeof(vkey), "live:%d:%s", ++g_live_views, key);
    return source_memory(g_live, g_live_size, false, vkey);
}

// The thread image_vfs takes a live view on; a test plays the I/O worker.
static bool g_on_emulator_thread = true;
bool job_on_emulator_thread(void) {
    return g_on_emulator_thread;
}

// The volume lives in a real host file, mounted like any other.
static char g_host[64];
static char g_host_canon[PATH_MAX]; // the path image_vfs mounts it under
static char g_host_key[PATH_MAX + 64]; // its source's key: what "attached writable" names

// Write `len` bytes of `img` to a fresh temp file named into g_host.
static void write_volume_file(const uint8_t *img, size_t len) {
    strcpy(g_host, "/tmp/image_vfs_test_XXXXXX");
    int fd = mkstemp(g_host);
    ASSERT_TRUE(fd >= 0);
    ASSERT_TRUE(write(fd, img, len) == (ssize_t)len);
    close(fd);
    ASSERT_TRUE(realpath(g_host, g_host_canon) != NULL);
    source_t *s = source_host(g_host, NULL);
    ASSERT_TRUE(s != NULL);
    snprintf(g_host_key, sizeof(g_host_key), "%s", source_key(s));
    source_release(s);
}

// Build the volume and its file, without mounting it.
static void make_volume(const hfsb_file_t *files, int n) {
    g_writable[0] = 0;
    ns_register_formats();
    g_img_size = hfsb_build(g_img, sizeof(g_img), "Vol", files, n);
    ASSERT_TRUE(g_img_size > 0);
    write_volume_file(g_img, g_img_size);
}

static image_mount_t *mount_volume(const hfsb_file_t *files, int n) {
    make_volume(files, n);
    image_mount_t *m = NULL;
    int rc = image_vfs_acquire_mount(g_host, &m);
    if (rc != 0)
        fprintf(stderr, "  acquire_mount: %d\n", rc);
    ASSERT_EQ_INT(0, rc);
    return m;
}

// Every test closes its handles first, so the unmount is immediate.
static void unmount_volume(void) {
    g_writable[0] = 0;
    ASSERT_EQ_INT(0, image_vfs_unmount(g_host_canon));
    unlink(g_host);
}

// A resource fork holding one 'TEXT' 128 resource with `text`.
static size_t text_rsrc(uint8_t *out, size_t cap, const char *text) {
    size_t n = rforkb_build(out, cap, 0x54455854 /* 'TEXT' */, 128, (const uint8_t *)text, strlen(text));
    ASSERT_TRUE(n > 0);
    return n;
}

static int read_all(const vfs_backend_t *be, image_mount_t *m, const char *path, char *buf, size_t cap, size_t *got) {
    vfs_file_t *f = NULL;
    int rc = be->open(m, path, &f);
    if (rc != 0)
        return rc;
    rc = be->read(f, 0, buf, cap, got);
    be->close(f);
    return rc;
}

// ---- Tests -----------------------------------------------------------------

// The fixture and the harness are right: a file's data fork and one of its
// resources read back through the backend.
TEST(test_reads_a_data_fork_and_a_resource) {
    static uint8_t rsrc[1024];
    size_t rlen = text_rsrc(rsrc, sizeof(rsrc), "resource!");
    hfsb_file_t files[] = {
        {.name = "A", .data = (const uint8_t *)"data", .data_len = 4, .rsrc = rsrc, .rsrc_len = rlen}
    };
    image_mount_t *m = mount_volume(files, 1);
    const vfs_backend_t *be = vfs_image_backend();

    char buf[64] = {0};
    size_t got = 0;
    ASSERT_EQ_INT(0, read_all(be, m, "/partition1/A", buf, sizeof(buf), &got));
    ASSERT_EQ_INT(4, (int)got);
    ASSERT_TRUE(memcmp(buf, "data", 4) == 0);

    memset(buf, 0, sizeof(buf));
    ASSERT_EQ_INT(0, read_all(be, m, "/partition1/A/rsrc/TEXT/128", buf, sizeof(buf), &got));
    ASSERT_EQ_INT(9, (int)got);
    ASSERT_TRUE(memcmp(buf, "resource!", 9) == 0);
    unmount_volume();
}
#if !defined(__EMSCRIPTEN__) // the wasm32 unit build has no threads

// The mount table is used from two threads at once (the shell's and the I/O
// worker's): one opens and releases sources and resource views while the
// other lists and stats, both through the mount.  Under the VFS lock the
// refcounts and the resource cache stay consistent (ASan, and a final
// refcount of zero, would show otherwise).
static void *vfs_thread_worker(void *arg) {
    image_mount_t *m = arg;
    const vfs_backend_t *be = vfs_image_backend();
    for (int i = 0; i < 300; i++) {
        int err = 0;
        source_t *s = image_vfs_open_source(m, "/partition1/A", GS_FORK_DATA, &err);
        if (s)
            source_release(s);
        char buf[16];
        size_t got = 0;
        read_all(be, m, "/partition1/A/rsrc/TEXT/128", buf, sizeof(buf), &got);
    }
    return NULL;
}

TEST(test_two_threads_share_a_mount) {
    static uint8_t rsrc[1024];
    size_t rlen = text_rsrc(rsrc, sizeof(rsrc), "resource!");
    hfsb_file_t files[] = {
        {.name = "A", .data = (const uint8_t *)"data", .data_len = 4, .rsrc = rsrc, .rsrc_len = rlen}
    };
    image_mount_t *m = mount_volume(files, 1);
    const vfs_backend_t *be = vfs_image_backend();
    pthread_t t;
    ASSERT_EQ_INT(0, pthread_create(&t, NULL, vfs_thread_worker, m));
    for (int i = 0; i < 300; i++) {
        vfs_dir_t *d = NULL;
        if (be->opendir(m, "/partition1", &d) == 0) {
            vfs_dirent_t e;
            while (be->readdir(d, &e) > 0)
                ;
            be->closedir(d);
        }
        vfs_stat_t st;
        be->stat(m, "/partition1/A/rsrc", &st);
    }
    pthread_join(t, NULL);
    image_vfs_mount_info_t info;
    ASSERT_TRUE(image_vfs_mount_info(image_vfs_serial_for_path(g_host_canon), &info));
    ASSERT_EQ_INT(0, (int)info.refcount);
    unmount_volume();
}
#endif // !__EMSCRIPTEN__

// An open resource file borrows bytes from the resource-fork cache, and the
// cache (8 entries) evicted without asking.  Open file 0's resource, touch
// eight other files' forks so the ninth acquire evicts file 0's entry, then
// read the handle: the unfixed backend reads freed memory (ASan:
// heap-use-after-free).  A borrowed entry must stay alive while borrowed.
TEST(test_open_resource_survives_cache_pressure) {
    static uint8_t rsrc[9][1024];
    static char names[9][4];
    hfsb_file_t files[9];
    for (int i = 0; i < 9; i++) {
        char text[16];
        snprintf(text, sizeof(text), "res-%d", i);
        snprintf(names[i], sizeof(names[i]), "F%d", i);
        files[i] = (hfsb_file_t){.name = names[i],
                                 .data = (const uint8_t *)"d",
                                 .data_len = 1,
                                 .rsrc = rsrc[i],
                                 .rsrc_len = text_rsrc(rsrc[i], sizeof(rsrc[i]), text)};
    }
    image_mount_t *m = mount_volume(files, 9);
    const vfs_backend_t *be = vfs_image_backend();

    vfs_file_t *h0 = NULL;
    ASSERT_EQ_INT(0, be->open(m, "/partition1/F0/rsrc/TEXT/128", &h0));
    for (int i = 1; i < 9; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/partition1/F%d/rsrc/TEXT/128", i);
        vfs_stat_t st;
        ASSERT_EQ_INT(0, be->stat(m, path, &st));
    }
    char buf[16] = {0};
    size_t got = 0;
    ASSERT_EQ_INT(0, be->read(h0, 0, buf, sizeof(buf), &got));
    ASSERT_EQ_INT(5, (int)got);
    ASSERT_TRUE(memcmp(buf, "res-0", 5) == 0);
    be->close(h0);
    unmount_volume();
}

// Nine files with one 'TEXT' 128 resource each ("res-0".."res-8"), mounted.
static image_mount_t *mount_nine(void) {
    static uint8_t rsrc[9][1024];
    static char names[9][4];
    static hfsb_file_t files[9];
    for (int i = 0; i < 9; i++) {
        char text[16];
        snprintf(text, sizeof(text), "res-%d", i);
        snprintf(names[i], sizeof(names[i]), "F%d", i);
        files[i] = (hfsb_file_t){.name = names[i],
                                 .data = (const uint8_t *)"d",
                                 .data_len = 1,
                                 .rsrc = rsrc[i],
                                 .rsrc_len = text_rsrc(rsrc[i], sizeof(rsrc[i]), text)};
    }
    return mount_volume(files, 9);
}

// The same, for the other borrower: a resource directory walks the cached
// fork's parsed map.  Open F0's /rsrc as a directory, put eight other forks
// through the cache, then read the directory.
TEST(test_open_resource_directory_survives_cache_pressure) {
    image_mount_t *m = mount_nine();
    const vfs_backend_t *be = vfs_image_backend();
    vfs_dir_t *d = NULL;
    ASSERT_EQ_INT(0, be->opendir(m, "/partition1/F0/rsrc", &d));
    for (int i = 1; i < 9; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/partition1/F%d/rsrc/TEXT/128", i);
        vfs_stat_t st;
        ASSERT_EQ_INT(0, be->stat(m, path, &st));
    }
    vfs_dirent_t ent;
    ASSERT_EQ_INT(1, be->readdir(d, &ent));
    ASSERT_TRUE(strcmp(ent.name, "TEXT") == 0);
    be->closedir(d);
    unmount_volume();
}

// Eight open handles pin all eight entries: a ninth fork cannot be cached,
// and must be refused -- never made room for by freeing a borrowed one.  Once
// a handle closes, the ninth fork opens.
TEST(test_all_entries_pinned_refuses_a_ninth_fork) {
    image_mount_t *m = mount_nine();
    const vfs_backend_t *be = vfs_image_backend();
    vfs_file_t *h[8];
    for (int i = 0; i < 8; i++) {
        char path[64];
        snprintf(path, sizeof(path), "/partition1/F%d/rsrc/TEXT/128", i);
        ASSERT_EQ_INT(0, be->open(m, path, &h[i]));
    }
    vfs_file_t *h8 = NULL;
    ASSERT_TRUE(be->open(m, "/partition1/F8/rsrc/TEXT/128", &h8) != 0);
    be->close(h[0]);
    ASSERT_EQ_INT(0, be->open(m, "/partition1/F8/rsrc/TEXT/128", &h8));
    char buf[8] = {0};
    size_t got = 0;
    ASSERT_EQ_INT(0, be->read(h8, 0, buf, sizeof(buf), &got));
    ASSERT_TRUE(memcmp(buf, "res-8", 5) == 0);
    for (int i = 1; i < 8; i++) {
        ASSERT_EQ_INT(0, be->read(h[i], 0, buf, sizeof(buf), &got)); // still intact
        ASSERT_TRUE(buf[4] == '0' + i);
        be->close(h[i]);
    }
    be->close(h8);
    unmount_volume();
}

// The resource fork's size comes from the catalog and was malloc'd as given.  A
// catalog claiming 3 GiB (the volume holds a few hundred bytes of fork) must be
// refused before anything that size is allocated; under this suite's 256 MB
// ASan ceiling the unfixed backend's malloc aborts the run.
TEST(test_huge_resource_fork_is_refused_before_allocating) {
    static uint8_t rsrc[1024];
    size_t rlen = text_rsrc(rsrc, sizeof(rsrc), "x");
    hfsb_file_t files[] = {
        {.name = "Big",
         .data = (const uint8_t *)"d",
         .data_len = 1,
         .rsrc = rsrc,
         .rsrc_len = rlen,
         .rsrc_logical_override = 3ull << 30}
    };
    image_mount_t *m = mount_volume(files, 1);
    const vfs_backend_t *be = vfs_image_backend();
    vfs_stat_t st;
    ASSERT_TRUE(be->stat(m, "/partition1/Big/rsrc/TEXT/128", &st) != 0);
    unmount_volume();
}

// ---- The emulator holding the file writable --------------------------------

static const hfsb_file_t one_file[] = {
    {.name = "A", .data = (const uint8_t *)"data", .data_len = 4}
};

// While image.c reports the file open writable -- an attached disk, whose
// writes land in a delta a mount of the file cannot see -- the mount of the
// file refuses with -EBUSY, a handle opened earlier included, and a new
// acquire mounts the disk's live view instead: what the guest has, read-only.
// Off the emulator thread the live mount made there serves; once the file is
// no longer open, a mount of the file serves again.  (The flag this replaced
// was set on attach and never cleared: the detach notification had no
// caller.)
static const hfsb_file_t guest_wrote[] = {
    {.name = "A", .data = (const uint8_t *)"guest!", .data_len = 6},
    {.name = "B", .data = (const uint8_t *)"new",    .data_len = 3},
};

// The live view holds `files`: what the guest has written to the disk.
static void set_live(const hfsb_file_t *files, int n) {
    g_live_size = hfsb_build(g_live, sizeof(g_live), "Vol", files, n);
    ASSERT_TRUE(g_live_size > 0);
}

TEST(test_attached_disk_is_browsed_through_its_live_view) {
    image_mount_t *m = mount_volume(one_file, 1);
    const vfs_backend_t *be = vfs_image_backend();
    vfs_file_t *f = NULL;
    ASSERT_EQ_INT(0, be->open(m, "/partition1/A", &f));

    set_live(guest_wrote, 2);
    g_live_views = 0;
    strcpy(g_writable, g_host_key);
    vfs_stat_t st;
    char buf[8];
    size_t got = 0;
    vfs_dir_t *d = NULL;
    ASSERT_EQ_INT(-EBUSY, be->stat(m, "/partition1/A", &st));
    ASSERT_EQ_INT(-EBUSY, be->opendir(m, "/partition1", &d));
    ASSERT_EQ_INT(-EBUSY, be->read(f, 0, buf, sizeof(buf), &got));

    // The I/O worker cannot take a view, and none was taken yet.
    image_mount_t *live = NULL;
    g_on_emulator_thread = false;
    ASSERT_EQ_INT(-EBUSY, image_vfs_acquire_mount(g_host, &live));
    g_on_emulator_thread = true;

    ASSERT_EQ_INT(0, image_vfs_acquire_mount(g_host, &live));
    ASSERT_TRUE(live != m);
    ASSERT_EQ_INT(1, g_live_views);
    ASSERT_EQ_INT(0, be->stat(live, "/partition1/B", &st)); // what the guest wrote
    char text[16] = {0};
    ASSERT_EQ_INT(0, read_all(be, live, "/partition1/A", text, sizeof(text), &got));
    ASSERT_EQ_INT(6, (int)got);
    ASSERT_TRUE(memcmp(text, "guest!", 6) == 0);
    ASSERT_TRUE(be->mkdir == NULL && be->unlink == NULL && be->rename == NULL);

    // The worker finds the mount the emulator thread made.
    image_mount_t *again = NULL;
    g_on_emulator_thread = false;
    ASSERT_EQ_INT(0, image_vfs_acquire_mount(g_host, &again));
    ASSERT_TRUE(again == live);
    g_on_emulator_thread = true;

    // Detached: the file is served again, the base as it always was.
    g_writable[0] = 0;
    ASSERT_EQ_INT(0, be->stat(m, "/partition1/A", &st));
    ASSERT_EQ_INT(0, be->read(f, 0, buf, sizeof(buf), &got));
    ASSERT_EQ_INT(4, (int)got);
    be->close(f);
    ASSERT_EQ_INT(0, image_vfs_acquire_mount(g_host, &again));
    ASSERT_EQ_INT(-ENOENT, be->stat(again, "/partition1/B", &st));
    g_live_size = 0;
    unmount_volume();
}

// A file attached before the VFS ever mounted it is mounted over its live
// view on the first acquire.  (A notification sent at attach time found no
// mount to mark, so the first mount after it was made -- and served -- as if
// nothing were open.)
TEST(test_open_writable_before_first_mount_reads_the_live_view) {
    make_volume(one_file, 1);
    set_live(guest_wrote, 2);
    strcpy(g_writable, g_host_key);
    image_mount_t *m = NULL;
    ASSERT_EQ_INT(0, image_vfs_acquire_mount(g_host, &m));
    vfs_stat_t st;
    ASSERT_EQ_INT(0, vfs_image_backend()->stat(m, "/partition1/B", &st));
    g_writable[0] = 0;
    g_live_size = 0;
    ASSERT_EQ_INT(0, image_vfs_acquire_mount(g_host, &m));
    ASSERT_EQ_INT(-ENOENT, vfs_image_backend()->stat(m, "/partition1/B", &st));
    unmount_volume();
}

// An unmount asked for while a handle is open refuses new calls, and the
// last handle's close completes it.  It used to leave the mount in the table,
// refusing everything, for the rest of the process.
TEST(test_pending_unmount_completes_on_last_close) {
    image_mount_t *m = mount_volume(one_file, 1);
    const vfs_backend_t *be = vfs_image_backend();
    vfs_file_t *f = NULL;
    ASSERT_EQ_INT(0, be->open(m, "/partition1/A", &f));
    ASSERT_EQ_INT(-EBUSY, image_vfs_unmount(g_host_canon));
    image_mount_t *again = NULL;
    ASSERT_EQ_INT(-EBUSY, image_vfs_acquire_mount(g_host, &again));
    be->close(f);
    int rc = image_vfs_unmount(g_host_canon);
    ASSERT_EQ_INT(-ENOENT, rc); // already gone
    ASSERT_EQ_INT(0, image_vfs_acquire_mount(g_host, &again));
    unmount_volume();
}

// ---- Path length ------------------------------------------------------------

// An in-image path longer than the resolver's buffer was truncated and
// resolved anyway.  "/partition1/A", then slashes to past the buffer, then
// "B" asks for B under A -- which, A being a file, does not exist -- but
// truncated to its first 1023 bytes it is "A" and a run of trailing slashes,
// which trim to A: the stat succeeded, for a file nobody asked for.
TEST(test_overlong_path_is_refused_not_truncated) {
    image_mount_t *m = mount_volume(one_file, 1);
    const vfs_backend_t *be = vfs_image_backend();
    static char path[1200];
    strcpy(path, "/partition1/A");
    size_t len = strlen(path);
    memset(path + len, '/', sizeof(path) - len - 2);
    strcpy(path + sizeof(path) - 2, "B");
    vfs_stat_t st;
    ASSERT_EQ_INT(-ENAMETOOLONG, be->stat(m, path, &st));
    unmount_volume();
}

// ---- Not an image -----------------------------------------------------------

// A file that is no disk and no archive is refused as not an image.
TEST(test_non_image_is_refused_cleanly) {
    ns_register_formats();
    static uint8_t junk[4096];
    memset(junk, 0x5A, sizeof(junk));
    write_volume_file(junk, sizeof(junk));
    image_mount_t *m = NULL;
    ASSERT_EQ_INT(-ENOTDIR, image_vfs_acquire_mount(g_host, &m));
    unlink(g_host);
}

#ifdef TEST_WRAP_REALPATH
// A realpath() that fails for a reason other than a missing file (a backend,
// such as one under WasmFS, that cannot answer it) does not stop the mount:
// the path is used as given, as image.c and source.c use it, and the mount
// is found under that spelling.  A missing file is still refused.
TEST(test_realpath_failure_falls_back_to_the_raw_path) {
    make_volume(one_file, 1);
    image_mount_t *m = NULL;
    g_realpath_errno = EINVAL;
    int rc = image_vfs_acquire_mount(g_host, &m);
    ASSERT_EQ_INT(0, rc);
    ASSERT_TRUE(m != NULL);
    vfs_stat_t st;
    rc = vfs_image_backend()->stat(m, "/partition1/A", &st);
    ASSERT_EQ_INT(0, rc);
    rc = image_vfs_unmount(g_host);
    ASSERT_EQ_INT(0, rc);

    g_realpath_errno = ENOENT;
    m = NULL;
    rc = image_vfs_acquire_mount(g_host, &m);
    ASSERT_EQ_INT(-ENOENT, rc);
    g_realpath_errno = 0;
    unlink(g_host);
}
#endif

// ---- Nesting ------------------------------------------------------------------

// A volume inside a file of another volume mounts straight from the outer
// file's source: nothing is copied out, and the inner mount's key names the
// file inside the outer one.  Attaching the outer volume writable makes the
// inner mount busy too.
TEST(test_nested_volume_mounts_from_its_source) {
    static uint8_t inner[IMG_CAP / 2];
    hfsb_file_t inner_files[] = {
        {.name = "Deep", .data = (const uint8_t *)"inner!", .data_len = 6}
    };
    size_t inner_len = hfsb_build(inner, sizeof(inner), "Inner", inner_files, 1);
    ASSERT_TRUE(inner_len > 0);
    hfsb_file_t outer_files[] = {
        {.name = "Inner.img", .data = inner, .data_len = inner_len}
    };
    image_mount_t *m = mount_volume(outer_files, 1);

    int err = 0;
    source_t *data = image_vfs_open_source(m, "/partition1/Inner.img", GS_FORK_DATA, &err);
    ASSERT_TRUE(data != NULL);
    ASSERT_EQ_INT((int)inner_len, (int)source_size(data));
    char want_key[PATH_MAX + 128];
    snprintf(want_key, sizeof(want_key), "%s/partition1/Inner.img", g_host_key);
    ASSERT_TRUE(strcmp(source_key(data), want_key) == 0);
    // Another spelling of the same file has the same key: the names the
    // disk uses, not the ones typed
    source_t *again = image_vfs_open_source(m, "/PARTITION1/inner.IMG", GS_FORK_DATA, &err);
    ASSERT_TRUE(again != NULL && strcmp(source_key(again), want_key) == 0);
    source_release(again);
    ASSERT_TRUE(image_vfs_open_source(m, "/partition01/Inner.img", GS_FORK_DATA, &err) == NULL);

    image_mount_t *nm = NULL;
    ASSERT_EQ_INT(0, image_vfs_acquire_mount_source("/x/Inner.img", data, NULL, &nm));
    source_release(data);
    char buf[16] = {0};
    size_t got = 0;
    ASSERT_EQ_INT(0, read_all(vfs_image_backend(), nm, "/partition1/Deep", buf, sizeof(buf), &got));
    ASSERT_EQ_INT(6, (int)got);
    ASSERT_TRUE(memcmp(buf, "inner!", 6) == 0);

    // The outer volume attached writable: the inner mount refuses too.
    strcpy(g_writable, g_host_key);
    vfs_stat_t st;
    ASSERT_EQ_INT(-EBUSY, vfs_image_backend()->stat(nm, "/partition1/Deep", &st));
    g_writable[0] = 0;

    ASSERT_EQ_INT(0, image_vfs_unmount("/x/Inner.img"));
    unmount_volume();
}

// ---- The image.c entry points image_part.c links against -----------------
// (its image-backed helpers are not used here: every mount reads a source)

uint64_t disk_size(image_t *img) {
    (void)img;
    return 0;
}
uint32_t disk_block_size(image_t *img) {
    (void)img;
    return 512;
}
size_t disk_read_data(image_t *img, uint64_t offset, uint8_t *buf, size_t size) {
    (void)img;
    (void)offset;
    (void)buf;
    (void)size;
    return 0;
}

// ---- Names the VFS also synthesises ------------------------------------------

// A file literally named "rsrc" or "finf" resolves as itself: those names
// anchor a fork only after the name of an existing file.  At the volume root
// the anchor's prefix is the partition, a directory, and the lookup used to
// stop there with -ENOENT.  The partition name needs its digits: "partition 1"
// is no partition.
static const hfsb_file_t named_like_forks[] = {
    {.name = "rsrc", .data = (const uint8_t *)"literal", .data_len = 7},
    {.name = "finf", .data = (const uint8_t *)"also",    .data_len = 4},
};

TEST(test_fork_names_resolve_literally_where_no_file_precedes) {
    image_mount_t *m = mount_volume(named_like_forks, 2);
    const vfs_backend_t *be = vfs_image_backend();
    char buf[16];
    size_t got = 0;
    ASSERT_EQ_INT(0, read_all(be, m, "/partition1/rsrc", buf, sizeof(buf), &got));
    ASSERT_EQ_INT(7, (int)got);
    ASSERT_TRUE(memcmp(buf, "literal", 7) == 0);
    vfs_stat_t st;
    ASSERT_EQ_INT(0, be->stat(m, "/partition1/finf", &st));
    ASSERT_EQ_INT(VFS_MODE_FILE, (int)st.mode);
    ASSERT_EQ_INT(4, (int)st.size);
    ASSERT_EQ_INT(-ENOENT, be->stat(m, "/partition 1", &st));
    // Read-only by flag: the writers are vfs.c's to refuse.
    ASSERT_TRUE((be->flags & VFS_BE_RDONLY) != 0);
    ASSERT_TRUE(be->mkdir == NULL && be->unlink == NULL && be->rename == NULL);
    unmount_volume();
}

// ---- A file that changes under its mount ----------------------------------

static int g_listed, g_listed_stale;

static void count_mounts(const char *path, const char *format, uint32_t n_partitions, uint32_t refcount, bool busy,
                         bool stale, void *user) {
    (void)path;
    (void)format;
    (void)n_partitions;
    (void)refcount;
    (void)busy;
    (void)user;
    g_listed++;
    g_listed_stale += stale;
}

// The image file changes while a handle is open on its mount: the next
// descent gets a new mount, the old one is marked stale and keeps serving
// that handle, and the handle's close drops it.  It used to stay in the
// table, unmarked, until evicted.
TEST(test_changed_file_supersedes_a_held_mount) {
    image_mount_t *m = mount_volume(one_file, 1);
    const vfs_backend_t *be = vfs_image_backend();
    vfs_file_t *f = NULL;
    ASSERT_EQ_INT(0, be->open(m, "/partition1/A", &f));
    g_listed = g_listed_stale = 0;
    image_vfs_list(count_mounts, NULL); // whatever earlier tests left, plus m
    int before = g_listed, before_stale = g_listed_stale;

    // Grow the file: its source key (size, mtime) changes.
    FILE *fp = fopen(g_host, "ab");
    ASSERT_TRUE(fp != NULL);
    ASSERT_TRUE(fwrite("x", 1, 1, fp) == 1);
    fclose(fp);
    image_mount_t *fresh = NULL;
    ASSERT_EQ_INT(0, image_vfs_acquire_mount(g_host, &fresh));
    ASSERT_TRUE(fresh != m);

    g_listed = g_listed_stale = 0;
    image_vfs_list(count_mounts, NULL);
    ASSERT_EQ_INT(before + 1, g_listed);
    ASSERT_EQ_INT(before_stale + 1, g_listed_stale);
    char buf[8];
    size_t got = 0;
    ASSERT_EQ_INT(0, be->read(f, 0, buf, sizeof(buf), &got)); // the old mount still serves its handle
    ASSERT_EQ_INT(4, (int)got);
    be->close(f);

    g_listed = g_listed_stale = 0;
    image_vfs_list(count_mounts, NULL);
    ASSERT_EQ_INT(before, g_listed);
    ASSERT_EQ_INT(before_stale, g_listed_stale);
    unmount_volume();
}

// ---- Disk classification ------------------------------------------------------

#define CLASS_DISK_SIZE (40u * 1024u) // past the ISO 9660 descriptor sector

// The disk heads the classification tests build.
enum shape {
    SHAPE_JUNK,
    SHAPE_APM,
    SHAPE_HFS,
    SHAPE_HFSPLUS,
    SHAPE_HFSX,
    SHAPE_MFS,
    SHAPE_UFS_BE,
    SHAPE_UFS_LE,
    SHAPE_ISO,
    SHAPE_HFS_ISO
};

// Fill `d` (CLASS_DISK_SIZE bytes) with a head of the given shape: only the
// signature bytes the classifier and the openers' probes look at.
static void make_shape(uint8_t *d, enum shape s) {
    memset(d, 0, CLASS_DISK_SIZE);
    uint8_t *vh = d + 1024, *magic = d + 8192 + 1372, *vd = d + 16 * 2048;
    switch (s) {
    case SHAPE_APM:
        d[512] = 'P', d[513] = 'M', d[512 + 7] = 1; // one map block
        memcpy(d + 512 + 0x30, "Apple_partition_map", 19);
        break;
    case SHAPE_HFS:
    case SHAPE_HFS_ISO:
        vh[0] = 'B', vh[1] = 'D';
        break;
    case SHAPE_HFSPLUS:
        vh[0] = 'H', vh[1] = '+';
        break;
    case SHAPE_HFSX:
        vh[0] = 'H', vh[1] = 'X';
        break;
    case SHAPE_MFS:
        vh[0] = 0xD2, vh[1] = 0xD7;
        break;
    case SHAPE_UFS_BE:
        magic[1] = 0x01, magic[2] = 0x19, magic[3] = 0x54; // 0x00011954
        break;
    case SHAPE_UFS_LE:
        magic[0] = 0x54, magic[1] = 0x19, magic[2] = 0x01; // the same, little-endian
        break;
    default:
        break;
    }
    if (s == SHAPE_ISO || s == SHAPE_HFS_ISO) {
        vd[0] = 1, vd[6] = 1;
        memcpy(vd + 1, "CD001", 5);
    }
    if (s == SHAPE_JUNK)
        memset(d, 0x5A, CLASS_DISK_SIZE);
}

// The classifier names each kind of disk, ranks a map over a volume and a
// volume over an ISO side, and reports that side; a little-endian UFS magic,
// which ufs_open does not read, is no UFS volume.
TEST(test_volume_sniff_names_each_kind) {
    static uint8_t d[CLASS_DISK_SIZE];
    static const struct {
        enum shape s;
        volume_kind_t kind;
        bool iso;
        const char *label;
    } cases[] = {
        {SHAPE_JUNK,    VOL_NONE,    false, NULL      },
        {SHAPE_APM,     VOL_APM,     false, "APM"     },
        {SHAPE_HFS,     VOL_HFS,     false, "HFS"     },
        {SHAPE_HFSPLUS, VOL_HFSPLUS, false, "HFS+"    },
        {SHAPE_HFSX,    VOL_HFSX,    false, "HFSX"    },
        {SHAPE_MFS,     VOL_MFS,     false, "MFS"     },
        {SHAPE_UFS_BE,  VOL_UFS,     false, "UFS"     },
        {SHAPE_UFS_LE,  VOL_NONE,    false, NULL      },
        {SHAPE_ISO,     VOL_ISO,     true,  "ISO 9660"},
        {SHAPE_HFS_ISO, VOL_HFS,     true,  "HFS"     },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        make_shape(d, cases[i].s);
        volume_sniff_t v = volume_sniff(d, sizeof(d), sizeof(d));
        ASSERT_EQ_INT(cases[i].kind, v.kind);
        ASSERT_EQ_INT(cases[i].iso, v.iso);
        const char *label = volume_kind_label(v.kind);
        ASSERT_TRUE(cases[i].label ? label && strcmp(label, cases[i].label) == 0 : label == NULL);
        // The source form answers the same.
        source_t *src = source_memory(d, sizeof(d), false, "sniff");
        volume_sniff_t vs = volume_sniff_source(src, 0, sizeof(d));
        source_release(src);
        ASSERT_EQ_INT(v.kind, vs.kind);
        ASSERT_EQ_INT(v.iso, vs.iso);
    }
    // A volume too small for the block its header starts is no volume; one
    // too small for ufs_open's superblock read is no UFS.
    make_shape(d, SHAPE_HFS);
    ASSERT_EQ_INT(VOL_NONE, volume_sniff(d, sizeof(d), 1024 + 511).kind);
    ASSERT_EQ_INT(VOL_HFS, volume_sniff(d, 1026, 1024 + 512).kind);
    make_shape(d, SHAPE_UFS_BE);
    ASSERT_EQ_INT(VOL_NONE, volume_sniff(d, sizeof(d), 8192 + 2047).kind);
}

// The registry's disk detector claims exactly the disks ns_open_disk opens:
// a disk it claims and the namespace then refuses would be neither listed as
// a plain file nor browsable.  A little-endian UFS magic was such a disk.
TEST(test_disk_detection_agrees_with_open) {
    ns_register_formats();
    static uint8_t d[CLASS_DISK_SIZE];
    for (int s = SHAPE_JUNK; s <= SHAPE_HFS_ISO; s++) {
        make_shape(d, (enum shape)s);
        source_t *src = source_memory(d, sizeof(d), false, "detect");
        format_probe_t p;
        ASSERT_EQ_INT(0, format_probe_init(&p, src, NULL));
        const format_t *f = format_detect(&p, GS_FMT_NAMESPACE);
        bool claimed = f && strcmp(f->name, "disk") == 0;
        format_probe_free(&p);
        ns_t *ns = ns_open_disk(src);
        if (claimed != (ns != NULL))
            fprintf(stderr, "  shape %d: detected %d, opened %d\n", s, claimed, ns != NULL);
        ASSERT_EQ_INT(claimed, ns != NULL);
        ASSERT_EQ_INT(s != SHAPE_JUNK && s != SHAPE_UFS_LE, claimed);
        if (ns)
            ns_close(ns);
        source_release(src);
    }
}

// ---- Archive member names ----------------------------------------------------

static void be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}
static void be32(uint8_t *p, uint32_t v) {
    be16(p, (uint16_t)(v >> 16));
    be16(p + 2, (uint16_t)v);
}
static void le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}
static void le32(uint8_t *p, uint32_t v) {
    le16(p, (uint16_t)v);
    le16(p + 2, (uint16_t)(v >> 16));
}

// A StuffIt 5 archive of one stored file named `name` (raw bytes), into
// `a`; its length.  The layout tests/unit/suites/peeler builds (build_sit5).
static size_t sit5_one(uint8_t *a, size_t cap, const char *name, const char *data) {
    size_t nl = strlen(name), dl = strlen(data), h1 = 48 + nl;
    size_t total = 100 + h1 + 36 + dl;
    ASSERT_TRUE(total <= cap);
    memset(a, 0, total);
    memcpy(a, "StuffIt (c)1997-2001", 20);
    memcpy(a + 20, " Aladdin Systems, Inc., http://www.aladdinsys.com/StuffIt/", 58);
    a[78] = '\r';
    a[79] = '\n';
    be16(a + 92, 1); // one entry
    be32(a + 94, 100); // at 100
    uint8_t *h = a + 100;
    be32(h, 0xA5A5A5A5u);
    h[4] = 1; // version
    be16(h + 6, (uint16_t)h1);
    be16(h + 30, (uint16_t)nl);
    be32(h + 34, (uint32_t)dl);
    be32(h + 38, (uint32_t)dl);
    be16(h + 42, codec_crc16_arc(0, data, dl));
    memcpy(h + 48, name, nl);
    be16(h + 32, codec_crc16_arc(0, h, h1)); // over header 1, its own CRC zero
    memcpy(h + h1 + 4, "TEXTttxt", 8);
    memcpy(h + h1 + 36, data, dl);
    return total;
}

// A MacBinary II file named `name` (raw bytes) holding data fork `data`.
static size_t macbinary_one(uint8_t *a, size_t cap, const char *name, const char *data) {
    size_t nl = strlen(name), dl = strlen(data);
    size_t total = 128 + ((dl + 127) & ~(size_t)127);
    ASSERT_TRUE(total <= cap && nl <= 63);
    memset(a, 0, total);
    a[1] = (uint8_t)nl;
    memcpy(a + 2, name, nl);
    memcpy(a + 65, "TEXTttxt", 8);
    be32(a + 83, (uint32_t)dl);
    a[122] = 129; // written by MacBinary II
    a[123] = 129;
    be16(a + 124, codec_crc16_xmodem(0, a, 124));
    memcpy(a + 128, data, dl);
    return total;
}

// A zip of one stored file named `name` (raw bytes; general-purpose flags
// `flags`, bit 11 being "the name is UTF-8").
static size_t zip_one(uint8_t *a, size_t cap, const char *name, const char *data, uint16_t flags) {
    size_t nl = strlen(name), dl = strlen(data);
    size_t total = 30 + nl + dl + 46 + nl + 22;
    ASSERT_TRUE(total <= cap);
    memset(a, 0, total);
    uint32_t crc = codec_crc32(0, data, dl);
    uint8_t *l = a; // local header
    le32(l, 0x04034b50u);
    le16(l + 4, 20);
    le16(l + 6, flags);
    le32(l + 14, crc);
    le32(l + 18, (uint32_t)dl);
    le32(l + 22, (uint32_t)dl);
    le16(l + 26, (uint16_t)nl);
    memcpy(l + 30, name, nl);
    memcpy(l + 30 + nl, data, dl);
    uint8_t *c = l + 30 + nl + dl; // central directory
    le32(c, 0x02014b50u);
    le16(c + 4, 20);
    le16(c + 6, 20);
    le16(c + 8, flags);
    le32(c + 16, crc);
    le32(c + 20, (uint32_t)dl);
    le32(c + 24, (uint32_t)dl);
    le16(c + 28, (uint16_t)nl);
    memcpy(c + 46, name, nl);
    uint8_t *e = c + 46 + nl; // end of central directory
    le32(e, 0x06054b50u);
    le16(e + 8, 1);
    le16(e + 10, 1);
    le32(e + 12, (uint32_t)(46 + nl));
    le32(e + 16, (uint32_t)(c - a));
    return total;
}

// The one member's listed name, in `out`.
static void only_name(ns_t *ns, char *out, size_t cap) {
    ns_dirent_t *d = NULL;
    int n = 0;
    ASSERT_EQ_INT(0, ns_list(ns, "", &d, &n));
    ASSERT_EQ_INT(1, n);
    snprintf(out, cap, "%s", d[0].name);
    free(d);
}

// Whether `path` opens, and its data fork reads back as `data`.
static bool reads_as(ns_t *ns, const char *path, const char *data) {
    int err = 0;
    source_t *s = ns_open(ns, path, GS_FORK_DATA, &err);
    if (!s)
        return false;
    char buf[64] = {0};
    size_t dl = strlen(data);
    bool ok = source_size(s) == dl && source_read_exact(s, 0, buf, dl) == 0 && memcmp(buf, data, dl) == 0;
    source_release(s);
    return ok;
}

// A Mac archive's MacRoman names list as UTF-8 (0x8E is "é"), a '/' inside
// one as ':', and are found by that name as the Finder would find it --
// in either case, never by the raw byte.
TEST(test_mac_archive_names_are_utf8) {
    static uint8_t a[1024];
    size_t len = sit5_one(a, sizeof(a), "Caf\x8E", "payload");
    source_t *src = source_memory(a, len, false, "names.sit");
    ns_t *ns = ns_open_archive(src, "sit");
    ASSERT_TRUE(ns != NULL);
    char name[256];
    only_name(ns, name, sizeof(name));
    ASSERT_TRUE(strcmp(name, "Caf\xC3\xA9") == 0);
    ASSERT_TRUE(reads_as(ns, "Caf\xC3\xA9", "payload"));
    ASSERT_TRUE(reads_as(ns, "CAF\xC3\x89", "payload")); // "CAFÉ"
    ASSERT_TRUE(!reads_as(ns, "Caf\x8E", "payload")); // the raw byte names nothing
    ASSERT_TRUE(!reads_as(ns, "Cafe", "payload")); // diacriticals are significant
    ns_dirent_t st;
    ASSERT_EQ_INT(0, ns_stat(ns, "/caf\xC3\xA9/", &st));
    ASSERT_TRUE(strcmp(st.name, "Caf\xC3\xA9") == 0); // named as the archive names it
    ns_close(ns);
    source_release(src);

    len = sit5_one(a, sizeof(a), "A/\x8E", "slash");
    src = source_memory(a, len, false, "slash.sit");
    ns = ns_open_archive(src, "sit");
    ASSERT_TRUE(ns != NULL);
    only_name(ns, name, sizeof(name));
    ASSERT_TRUE(strcmp(name, "A:\xC3\xA9") == 0);
    ASSERT_TRUE(reads_as(ns, "a:\xC3\x89", "slash"));
    ns_close(ns);
    source_release(src);

    len = macbinary_one(a, sizeof(a), "R\x8Esum\x8E", "cv");
    src = source_memory(a, len, false, "resume.bin");
    ns = ns_open_archive(src, "bin");
    ASSERT_TRUE(ns != NULL);
    only_name(ns, name, sizeof(name));
    ASSERT_TRUE(strcmp(name, "R\xC3\xA9sum\xC3\xA9") == 0);
    ASSERT_TRUE(reads_as(ns, "r\xC3\x89SUM\xC3\x89", "cv"));
    ns_close(ns);
    source_release(src);
}

// A Compact Pro archive of two folders, "Foo" holding the empty file "a"
// and "foo" holding the empty file "b" (cpt.md: the 8-byte header, then the
// directory, its CRC-32 without the final XOR).
static size_t cpt_two_folders(uint8_t *a, size_t cap) {
    size_t total = 8 + 7 + 2 * (6 + 2 + 45);
    ASSERT_TRUE(total <= cap);
    memset(a, 0, total);
    a[0] = a[1] = 1;
    be32(a + 4, 8);
    be16(a + 8 + 4, 4); // four entries
    uint8_t *e = a + 8 + 7;
    const char *dirs[2] = {"Foo", "foo"}, *files[2] = {"a", "b"};
    for (int i = 0; i < 2; i++) {
        e[0] = 0x80 | 3; // a folder, 3-byte name
        memcpy(e + 1, dirs[i], 3);
        be16(e + 4, 1); // holding one entry
        e += 6;
        e[0] = 1; // a file, 1-byte name
        e[1] = (uint8_t)files[i][0];
        e += 2 + 45;
    }
    be32(a + 8, ~codec_crc32(0, a + 8 + 4, total - (8 + 4)));
    return total;
}

// Mac archive folders are matched as names are: "Foo" and "foo" are one
// folder, listed once and holding both files.
TEST(test_mac_archive_folders_fold_like_names) {
    static uint8_t a[512];
    size_t len = cpt_two_folders(a, sizeof(a));
    source_t *src = source_memory(a, len, false, "folders.cpt");
    ns_t *ns = ns_open_archive(src, "cpt");
    ASSERT_TRUE(ns != NULL);
    ns_dirent_t *d = NULL;
    int n = 0;
    ASSERT_EQ_INT(0, ns_list(ns, "", &d, &n));
    ASSERT_EQ_INT(1, n);
    ASSERT_TRUE(strcmp(d[0].name, "Foo") == 0 && d[0].is_dir);
    free(d);
    ASSERT_EQ_INT(0, ns_list(ns, "FOO", &d, &n));
    ASSERT_EQ_INT(2, n);
    ASSERT_TRUE(strcmp(d[0].name, "a") == 0 && strcmp(d[1].name, "b") == 0);
    free(d);
    ns_dirent_t st;
    ASSERT_EQ_INT(0, ns_stat(ns, "foo/B", &st));
    ASSERT_TRUE(strcmp(st.name, "b") == 0 && !st.is_dir);
    ASSERT_EQ_INT(-ENOTDIR, ns_list(ns, "foo/a", &d, &n));
    ASSERT_EQ_INT(-ENOENT, ns_stat(ns, "bar", &st));
    ns_close(ns);
    source_release(src);
}

// Zip names are not MacRoman: a UTF-8 one lists as stored, a byte of
// another encoding stays that byte, and both match exactly.
TEST(test_zip_names_are_not_converted) {
    static uint8_t a[1024];
    size_t len = zip_one(a, sizeof(a), "Caf\xC3\xA9", "utf8", 0x0800);
    source_t *src = source_memory(a, len, false, "utf8.zip");
    ns_t *ns = ns_open_archive(src, "zip");
    ASSERT_TRUE(ns != NULL);
    char name[256];
    only_name(ns, name, sizeof(name));
    ASSERT_TRUE(strcmp(name, "Caf\xC3\xA9") == 0);
    ASSERT_TRUE(reads_as(ns, "Caf\xC3\xA9", "utf8"));
    ASSERT_TRUE(!reads_as(ns, "caf\xC3\xA9", "utf8"));
    ns_close(ns);
    source_release(src);

    len = zip_one(a, sizeof(a), "Caf\x82", "cp437", 0); // CP437 0x82 is "é"
    src = source_memory(a, len, false, "cp437.zip");
    ns = ns_open_archive(src, "zip");
    ASSERT_TRUE(ns != NULL);
    only_name(ns, name, sizeof(name));
    ASSERT_TRUE(strcmp(name, "Caf\x82") == 0);
    ASSERT_TRUE(reads_as(ns, "Caf\x82", "cp437"));
    ns_close(ns);
    source_release(src);
}

int main(void) {
    RUN(test_mac_archive_names_are_utf8);
    RUN(test_zip_names_are_not_converted);
    RUN(test_mac_archive_folders_fold_like_names);
    RUN(test_volume_sniff_names_each_kind);
    RUN(test_disk_detection_agrees_with_open);
    RUN(test_reads_a_data_fork_and_a_resource);
#if !defined(__EMSCRIPTEN__)
    RUN(test_two_threads_share_a_mount);
#endif
    RUN(test_open_resource_survives_cache_pressure);
    RUN(test_open_resource_directory_survives_cache_pressure);
    RUN(test_all_entries_pinned_refuses_a_ninth_fork);
    RUN(test_huge_resource_fork_is_refused_before_allocating);
    RUN(test_attached_disk_is_browsed_through_its_live_view);
    RUN(test_open_writable_before_first_mount_reads_the_live_view);
    RUN(test_pending_unmount_completes_on_last_close);
    RUN(test_overlong_path_is_refused_not_truncated);
    RUN(test_non_image_is_refused_cleanly);
#ifdef TEST_WRAP_REALPATH
    RUN(test_realpath_failure_falls_back_to_the_raw_path);
#endif
    RUN(test_nested_volume_mounts_from_its_source);
    RUN(test_fork_names_resolve_literally_where_no_file_precedes);
    RUN(test_changed_file_supersedes_a_held_mount);
    fprintf(stderr, "All image_vfs tests passed\n");
    return 0;
}
