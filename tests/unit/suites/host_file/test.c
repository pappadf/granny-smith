// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// Host-file helpers.  See Makefile.

#include "host_file.h"
#include "test_assert.h"
#include "vbuf.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static char g_root[64];

static void fresh_root(void) {
    strcpy(g_root, "/tmp/host_file_test_XXXXXX");
    ASSERT_TRUE(mkdtemp(g_root) != NULL);
}

static bool is_dir(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool exists(const char *p) {
    struct stat st;
    return lstat(p, &st) == 0;
}

static void write_file(const char *p, const char *text) {
    FILE *f = fopen(p, "wb");
    ASSERT_TRUE(f != NULL);
    fputs(text, f);
    fclose(f);
}

TEST(test_mkdir_p_and_parents) {
    fresh_root();
    char *d = str_printf("%s/a/b/c/", g_root);
    ASSERT_EQ_INT(0, mkdir_p(d));
    ASSERT_EQ_INT(0, mkdir_p(d)); // already there
    ASSERT_TRUE(is_dir(d));
    char *f = str_printf("%s/x/y/file.bin", g_root);
    ASSERT_EQ_INT(0, mkdir_parents(f));
    char *parent = str_printf("%s/x/y", g_root);
    ASSERT_TRUE(is_dir(parent));
    ASSERT_TRUE(!exists(f)); // the file itself is not created
    ASSERT_EQ_INT(0, rm_tree(g_root));
    ASSERT_TRUE(!exists(g_root));
    free(d);
    free(f);
    free(parent);
}

// rm -r removes a whole tree, and a symlink -- at the top or inside the tree
// -- is removed, never followed: files.rm of a link to a directory used to
// open the link and empty the directory it pointed at.
TEST(test_rm_tree_does_not_follow_symlinks) {
    fresh_root();
    char *target = str_printf("%s/target", g_root);
    char *keep = str_printf("%s/target/keep.txt", g_root);
    char *tree = str_printf("%s/tree/sub", g_root);
    char *inner = str_printf("%s/tree/sub/link", g_root);
    char *top = str_printf("%s/toplink", g_root);
    ASSERT_EQ_INT(0, mkdir_p(target));
    write_file(keep, "keep");
    ASSERT_EQ_INT(0, mkdir_p(tree));
    ASSERT_EQ_INT(0, symlink(target, inner));
    ASSERT_EQ_INT(0, symlink(target, top));

    ASSERT_EQ_INT(0, rm_tree(top));
    ASSERT_TRUE(!exists(top));
    ASSERT_TRUE(exists(keep));

    char *tree_root = str_printf("%s/tree", g_root);
    ASSERT_EQ_INT(0, rm_tree(tree_root));
    ASSERT_TRUE(!exists(tree_root));
    ASSERT_TRUE(exists(keep));

    ASSERT_EQ_INT(0, rm_tree("/tmp/host_file_test_no_such_path"));
    ASSERT_EQ_INT(0, rm_tree(g_root));
    free(target);
    free(keep);
    free(tree);
    free(inner);
    free(top);
    free(tree_root);
}

// Every read states its cap, and a larger file is refused before anything
// is allocated for it.  An empty file reads as a non-NULL buffer.
TEST(test_read_file_is_capped) {
    fresh_root();
    char *p = str_printf("%s/f", g_root);
    write_file(p, "0123456789");
    uint8_t *buf = NULL;
    size_t len = 0;
    ASSERT_EQ_INT(-EFBIG, read_file(p, 9, &buf, &len));
    ASSERT_TRUE(buf == NULL);
    ASSERT_EQ_INT(0, read_file(p, 10, &buf, &len));
    ASSERT_EQ_INT(10, (int)len);
    ASSERT_TRUE(memcmp(buf, "0123456789", 10) == 0);
    free(buf);
    write_file(p, "");
    ASSERT_EQ_INT(0, read_file(p, 10, &buf, &len));
    ASSERT_TRUE(buf != NULL && len == 0);
    free(buf);
    ASSERT_EQ_INT(-ENOENT, read_file("/tmp/host_file_test_missing", 10, &buf, &len));
    free(p);
    ASSERT_EQ_INT(0, rm_tree(g_root));
}

// The text form: NUL-terminated, same cap, and a directory is an error
// rather than an empty read.
TEST(test_read_text_file) {
    fresh_root();
    char *p = str_printf("%s/t", g_root);
    write_file(p, "echo 1\n");
    char *text = NULL;
    size_t len = 0;
    ASSERT_EQ_INT(0, read_text_file(p, 7, &text, &len));
    ASSERT_TRUE(len == 7 && strcmp(text, "echo 1\n") == 0);
    free(text);
    ASSERT_EQ_INT(-EFBIG, read_text_file(p, 6, &text, NULL));
    ASSERT_TRUE(text == NULL);
    write_file(p, "");
    ASSERT_EQ_INT(0, read_text_file(p, 6, &text, NULL));
    ASSERT_TRUE(text && text[0] == '\0');
    free(text);
    ASSERT_EQ_INT(-EISDIR, read_text_file(g_root, 6, &text, NULL));
    free(p);
    ASSERT_EQ_INT(0, rm_tree(g_root));
}

// Write `text` `repeat` times into the FIFO `p` from a child process: the
// open blocks until a reader arrives, as a shell's process substitution does.
static pid_t fifo_writer(const char *p, const char *text, size_t repeat) {
    pid_t pid = fork();
    ASSERT_TRUE(pid >= 0);
    if (pid == 0) {
        FILE *f = fopen(p, "wb");
        if (!f)
            _exit(1);
        for (size_t i = 0; i < repeat; i++)
            fputs(text, f);
        _exit(fclose(f) == 0 ? 0 : 1);
    }
    return pid;
}

// Reap the writer; a reader that stopped at the cap may leave it killed by
// SIGPIPE, which is not the writer's failure.
static void fifo_reap(pid_t pid) {
    int status = 0;
    ASSERT_TRUE(waitpid(pid, &status, 0) == pid);
}

// The command-line reader streams a FIFO (config=<(...)), with the same cap
// and NUL terminator as read_text_file -- which still refuses a FIFO, so a
// path someone else names cannot hang its reader.
TEST(test_read_text_stream_reads_fifos) {
    fresh_root();
    char *p = str_printf("%s/fifo", g_root);
    ASSERT_EQ_INT(0, mkfifo(p, 0600));
    char *text = NULL;
    size_t len = 0;
    ASSERT_EQ_INT(-EINVAL, read_text_file(p, 1u << 20, &text, &len));
    ASSERT_TRUE(text == NULL);

    // A short document through the FIFO
    pid_t w = fifo_writer(p, "{\"model\":\"plus\"}\n", 1);
    ASSERT_EQ_INT(0, read_text_stream(p, 1u << 20, &text, &len));
    fifo_reap(w);
    ASSERT_TRUE(len == 17 && strcmp(text, "{\"model\":\"plus\"}\n") == 0);
    free(text);

    // Longer than one read and than the first buffer: exactly at the cap
    w = fifo_writer(p, "0123456789", 1000);
    ASSERT_EQ_INT(0, read_text_stream(p, 10000, &text, &len));
    fifo_reap(w);
    ASSERT_TRUE(len == 10000 && text[9999] == '9' && text[10000] == '\0');
    free(text);

    // One byte over the cap is refused
    w = fifo_writer(p, "0123456789", 1000);
    ASSERT_EQ_INT(-EFBIG, read_text_stream(p, 9999, &text, &len));
    fifo_reap(w);
    ASSERT_TRUE(text == NULL);

    // A writer that writes nothing is an empty document, not a failure
    w = fifo_writer(p, "", 1);
    ASSERT_EQ_INT(0, read_text_stream(p, 10, &text, &len));
    fifo_reap(w);
    ASSERT_TRUE(text && len == 0 && text[0] == '\0');
    free(text);

    // Regular files, directories and missing paths read as read_text_file's
    char *f = str_printf("%s/t", g_root);
    write_file(f, "echo 1\n");
    ASSERT_EQ_INT(0, read_text_stream(f, 7, &text, &len));
    ASSERT_TRUE(len == 7 && strcmp(text, "echo 1\n") == 0);
    free(text);
    ASSERT_EQ_INT(-EFBIG, read_text_stream(f, 6, &text, NULL));
    ASSERT_EQ_INT(-EISDIR, read_text_stream(g_root, 6, &text, NULL));
    ASSERT_EQ_INT(-ENOENT, read_text_stream("/tmp/host_file_test_missing", 6, &text, NULL));
    free(f);
    free(p);
    ASSERT_EQ_INT(0, rm_tree(g_root));
}

// A file replaced whole or not at all: a commit that failed -- or was told
// the writes failed -- leaves the old file and no temporary behind.
TEST(test_atomic_write_replaces_whole_or_not_at_all) {
    fresh_root();
    char *p = str_printf("%s/f", g_root);
    char *tmp = str_printf("%s/f.tmp", g_root);
    char *alt = str_printf("%s/f.part", g_root);
    write_file(p, "old");

    file_replace_t a;
    FILE *f = file_replace_open(&a, p, NULL);
    ASSERT_TRUE(f != NULL && exists(tmp));
    fputs("half", f);
    ASSERT_TRUE(file_replace_commit(&a, false) != 0);
    ASSERT_TRUE(!exists(tmp));
    uint8_t *buf = NULL;
    size_t len = 0;
    ASSERT_EQ_INT(0, read_file(p, 16, &buf, &len));
    ASSERT_TRUE(len == 3 && memcmp(buf, "old", 3) == 0);
    free(buf);

    f = file_replace_open(&a, p, ".part");
    ASSERT_TRUE(f != NULL && exists(alt));
    fputs("new", f);
    ASSERT_EQ_INT(0, file_replace_commit(&a, true));
    ASSERT_TRUE(!exists(alt));
    ASSERT_EQ_INT(0, read_file(p, 16, &buf, &len));
    ASSERT_TRUE(len == 3 && memcmp(buf, "new", 3) == 0);
    free(buf);

    ASSERT_EQ_INT(0, file_write_atomic(p, "whole", 5));
    ASSERT_EQ_INT(0, read_file(p, 16, &buf, &len));
    ASSERT_TRUE(len == 5 && memcmp(buf, "whole", 5) == 0);
    free(buf);
    char *nodir = str_printf("%s/missing/f", g_root);
    ASSERT_TRUE(file_write_atomic(nodir, "x", 1) < 0);
    free(nodir);
    free(p);
    free(tmp);
    free(alt);
    ASSERT_EQ_INT(0, rm_tree(g_root));
}

// One escaper for both former copies' escape sets, and it refuses rather
// than truncates.
TEST(test_json_escape) {
    char out[64];
    ASSERT_EQ_INT(21, json_escape("a\"b\\c\n\t\b\f\x01", out, sizeof(out)));
    ASSERT_TRUE(strcmp(out, "a\\\"b\\\\c\\n\\t\\b\\f\\u0001") == 0);
    ASSERT_EQ_INT(-EINVAL, json_escape("abcd", out, 4)); // no room for the NUL
    ASSERT_EQ_INT(3, json_escape("abc", out, 4));
    ASSERT_EQ_INT(-EINVAL, json_escape("\x01", out, 6)); // \u0001 needs 7 with NUL
    char *dup = json_escape_dup("x\"y");
    ASSERT_TRUE(dup && strcmp(dup, "x\\\"y") == 0);
    free(dup);
    dup = json_escape_dup(NULL);
    ASSERT_TRUE(dup && strcmp(dup, "") == 0);
    free(dup);
    // The rest of the escape set: \r, the other control bytes, DEL and
    // UTF-8 as themselves
    ASSERT_EQ_INT(18, json_escape("\r\x1f\x7f\xc3\xa9/\x0b", out, sizeof(out)));
    ASSERT_TRUE(strcmp(out, "\\r\\u001f\x7f\xc3\xa9/\\u000b") == 0);
    // Bytes that are not UTF-8 (MacRoman guest text) become \u00XX, their
    // Latin-1 reading: "Caf\x8e" (MacRoman e-acute), a truncated sequence,
    // an overlong form and a surrogate
    ASSERT_EQ_INT(9, json_escape("Caf\x8e", out, sizeof(out)));
    ASSERT_TRUE(strcmp(out, "Caf\\u008e") == 0);
    ASSERT_EQ_INT(12, json_escape("\xe2\x80", out, sizeof(out)));
    ASSERT_TRUE(strcmp(out, "\\u00e2\\u0080") == 0);
    ASSERT_EQ_INT(12, json_escape("\xc0\xaf", out, sizeof(out)));
    ASSERT_TRUE(strcmp(out, "\\u00c0\\u00af") == 0);
    ASSERT_EQ_INT(18, json_escape("\xed\xa0\x80", out, sizeof(out)));
    ASSERT_TRUE(strcmp(out, "\\u00ed\\u00a0\\u0080") == 0);
    // Well-formed three- and four-byte sequences stay as they are
    ASSERT_EQ_INT(7, json_escape("\xe2\x80\x94\xf0\x9f\x8d\x8f", out, sizeof(out)));
    ASSERT_TRUE(strcmp(out, "\xe2\x80\x94\xf0\x9f\x8d\x8f") == 0);
}

// Suffix checks (one ignoring case, one exact) and the join: one separator
// however the parts are slashed, and a path that does not fit refused
// rather than cut into the name of some other file.
TEST(test_path_helpers) {
    ASSERT_TRUE(path_has_ext("disk.DMG", ".dmg"));
    ASSERT_TRUE(!path_has_ext("disk.dmgx", ".dmg"));
    ASSERT_TRUE(!path_has_ext("dmg", ".dmg"));
    ASSERT_TRUE(path_has_suffix("a.tmp", ".tmp"));
    ASSERT_TRUE(!path_has_suffix("a.TMP", ".tmp"));
    char out[16];
    ASSERT_TRUE(path_join(out, sizeof out, "/a/b//", "//c"));
    ASSERT_TRUE(strcmp(out, "/a/b/c") == 0);
    ASSERT_TRUE(path_join(out, sizeof out, "/", "c"));
    ASSERT_TRUE(strcmp(out, "/c") == 0);
    ASSERT_TRUE(path_join(out, sizeof out, "", "c"));
    ASSERT_TRUE(strcmp(out, "/c") == 0);
    ASSERT_TRUE(path_join(out, sizeof out, "/dir", "12345678")); // 14 bytes: fits
    ASSERT_TRUE(!path_join(out, sizeof out, "/dir", "state.checkpoint")); // would cut to "/dir/state.chec"
}

// random_bytes fills every byte asked for (more than getentropy's 256 a
// call), and two draws differ.
TEST(test_random_bytes) {
    uint8_t a[300], b[300];
    memset(a, 0, sizeof a);
    memset(b, 0, sizeof b);
    random_bytes(a, sizeof a);
    random_bytes(b, sizeof b);
    ASSERT_TRUE(memcmp(a, b, sizeof a) != 0);
    int zero_tail = 1;
    for (size_t i = 256; i < sizeof a; i++)
        zero_tail &= a[i] == 0;
    ASSERT_TRUE(!zero_tail);
    random_bytes(a, 0); // nothing asked, nothing written
}

// The FILE* form writes the same escapes, quoted.
TEST(test_json_fputs) {
    char buf[64] = {0};
    FILE *f = fmemopen(buf, sizeof(buf) - 1, "w");
    ASSERT_TRUE(f != NULL);
    json_fputs(f, "a\"\r\b\x02");
    json_fputs(f, NULL);
    fclose(f);
    ASSERT_TRUE(strcmp(buf, "\"a\\\"\\r\\b\\u0002\"\"\"") == 0);
}

int main(void) {
    RUN(test_mkdir_p_and_parents);
    RUN(test_rm_tree_does_not_follow_symlinks);
    RUN(test_read_file_is_capped);
    RUN(test_read_text_file);
    RUN(test_read_text_stream_reads_fifos);
    RUN(test_json_escape);
    RUN(test_json_fputs);
    RUN(test_path_helpers);
    RUN(test_random_bytes);
    RUN(test_atomic_write_replaces_whole_or_not_at_all);
    fprintf(stderr, "All host_file tests passed\n");
    return 0;
}
