// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
//
// audio_wav_read takes user-supplied paths (sound.match, audioin.load, the
// recorder), so a malformed file must be an error, never a hang or a huge
// allocation: a chunk size past the end of the file is refused, and every
// chunk's pad byte is skipped so the walk stays aligned.  The capture sink
// keeps what it recorded when it cannot grow.

#include "audio_out.h"
#include "object.h"
#include "out.h"
#include "platform.h"
#include "test_assert.h"
#include "value.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// ============================================================
// Stubs
// ============================================================

void platform_audio_open(uint32_t rate, int channels) {
    (void)rate, (void)channels;
}
void platform_audio_set_rate(uint32_t rate) {
    (void)rate;
}
void platform_audio_push(const int16_t *frames, int nframes, int vol) {
    (void)frames, (void)nframes, (void)vol;
}
struct object *object_new(const class_desc_t *cls, void *data, const char *name) {
    (void)cls, (void)data, (void)name;
    return NULL;
}
void object_attach(struct object *parent, struct object *child) {
    (void)parent, (void)child;
}
void *object_data(struct object *o) {
    (void)o;
    return NULL;
}
void object_set_label(struct object *o, const char *label) {
    (void)o, (void)label;
}
bool path_has_ext(const char *path, const char *ext) {
    (void)path, (void)ext;
    return false;
}
value_t val_bool(bool b) {
    (void)b;
    value_t v = {0};
    return v;
}
value_t val_none(void) {
    value_t v = {0};
    return v;
}
value_t val_uint(uint8_t width, uint64_t u) {
    (void)width, (void)u;
    value_t v = {0};
    return v;
}
value_t val_err(const char *fmt, ...) {
    (void)fmt;
    value_t v = {0};
    return v;
}

// ============================================================
// Helpers
// ============================================================

static char g_path[64];

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8), p[2] = (uint8_t)(v >> 16), p[3] = (uint8_t)(v >> 24);
}

// Writes `n` bytes as the scratch file
static void write_file(const uint8_t *bytes, size_t n) {
    snprintf(g_path, sizeof g_path, "/tmp/audio_wav_%d.wav", (int)getpid());
    FILE *f = fopen(g_path, "wb");
    ASSERT_TRUE(f != NULL);
    ASSERT_EQ_INT((int)fwrite(bytes, 1, n, f), (int)n);
    fclose(f);
}

// A 16-byte PCM int16 mono 22,050 Hz fmt chunk body
static size_t put_fmt(uint8_t *p) {
    memcpy(p, "fmt ", 4);
    put32(p + 4, 16);
    memset(p + 8, 0, 16);
    p[8] = 1; // PCM
    p[10] = 1; // mono
    put32(p + 12, 22050);
    put32(p + 16, 44100);
    p[20] = 2;
    p[22] = 16;
    return 24;
}

// ============================================================
// Tests
// ============================================================

// What audio_wav_write writes, audio_wav_read reads back
TEST(test_round_trip) {
    int16_t pcm[4] = {1, -2, 300, -32768};
    snprintf(g_path, sizeof g_path, "/tmp/audio_wav_%d.wav", (int)getpid());
    ASSERT_EQ_INT(audio_wav_write(g_path, pcm, 4, 22050, 2), 0);
    int16_t *got = NULL;
    size_t n = 0;
    uint32_t rate = 0;
    int ch = 0;
    char err[128];
    ASSERT_EQ_INT(audio_wav_read(g_path, &got, &n, &rate, &ch, err, sizeof err), 0);
    ASSERT_EQ_INT((int)n, 4);
    ASSERT_EQ_INT((int)rate, 22050);
    ASSERT_EQ_INT(ch, 2);
    ASSERT_TRUE(memcmp(got, pcm, sizeof pcm) == 0);
    free(got);
    unlink(g_path);
}

// A chunk whose size runs past the end of the file is refused -- before,
// $FFFFFFF8 sought back over its own header on a 32-bit long and the walk
// read the same chunk for ever, and a huge data size was malloc'd as given
TEST(test_oversized_chunk_refused) {
    uint8_t b[64];
    memcpy(b, "RIFF", 4);
    put32(b + 4, 0);
    memcpy(b + 8, "WAVE", 4);
    size_t n = 12 + put_fmt(b + 12);
    memcpy(b + n, "junk", 4);
    put32(b + n + 4, 0xFFFFFFF8u);
    n += 8;
    write_file(b, n);
    int16_t *got = NULL;
    size_t ns = 0;
    uint32_t rate = 0;
    int ch = 0;
    char err[128];
    ASSERT_EQ_INT(audio_wav_read(g_path, &got, &ns, &rate, &ch, err, sizeof err), -1);
    unlink(g_path);
}

// An odd-sized chunk ahead of fmt is followed by its pad byte, and the walk
// steps over it to find fmt and data
TEST(test_odd_chunk_pad_skipped) {
    uint8_t b[96];
    memcpy(b, "RIFF", 4);
    put32(b + 4, 0);
    memcpy(b + 8, "WAVE", 4);
    size_t n = 12;
    memcpy(b + n, "LIST", 4);
    put32(b + n + 4, 3);
    b[n + 8] = b[n + 9] = b[n + 10] = 'x';
    b[n + 11] = 0; // pad
    n += 12;
    n += put_fmt(b + n);
    memcpy(b + n, "data", 4);
    put32(b + n + 4, 4);
    b[n + 8] = 0x34, b[n + 9] = 0x12, b[n + 10] = 0xFF, b[n + 11] = 0xFF;
    n += 12;
    write_file(b, n);
    int16_t *got = NULL;
    size_t ns = 0;
    uint32_t rate = 0;
    int ch = 0;
    char err[128];
    ASSERT_EQ_INT(audio_wav_read(g_path, &got, &ns, &rate, &ch, err, sizeof err), 0);
    ASSERT_EQ_INT((int)ns, 2);
    ASSERT_EQ_INT(got[0], 0x1234);
    ASSERT_EQ_INT(got[1], -1);
    free(got);
    unlink(g_path);
}

int main(void) {
    RUN(test_round_trip);
    RUN(test_oversized_chunk_refused);
    RUN(test_odd_chunk_pad_skipped);
    printf("[PASS] All audio_wav tests passed\n");
    return 0;
}
