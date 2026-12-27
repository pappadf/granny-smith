// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// The Voodoo2 pixel pipe's per-stage vectors (B17, V2G-029): the C stages
// of voodoo2_raster.c run over deterministic inputs and must reproduce
// vectors.txt, the table app/web2's WGSL stages are run against too
// (wgsl_check.mjs, `make -C tests/unit/suites/voodoo2_stages wgsl`).  The
// two implementations of each stage are then held to one table.
//
// vectors.txt, one vector a line: `<stage> <inputs...> = <outputs...>`,
// integers in decimal.  REGEN=1 rewrites it from the C (only when a stage's
// behaviour changes on purpose; both implementations must then follow).

#include "../../../../src/core/peripherals/pci/cards/voodoo2_raster.c"

#include "test_assert.h"

#include <stdarg.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The platform seams voodoo2_gpu.c reaches (no GPU here).
bool platform_gpu_available(void) {
    return false;
}
bool platform_gpu_attach(void *ctrl, uint32_t bytes) {
    (void)ctrl;
    (void)bytes;
    return false;
}
void platform_gpu_detach(void *ctrl) {
    (void)ctrl;
}
void platform_wake(volatile uint32_t *addr) {
    (void)addr;
}
int platform_wait(volatile uint32_t *addr, uint32_t expected, uint32_t timeout_ms) {
    (void)addr;
    (void)expected;
    (void)timeout_ms;
    return 0;
}
void platform_gpu_keepalive(void) {}

#define N 192 // vectors per stage

static uint32_t s_seed = 0x2545F491u;
static uint32_t rnd(void) {
    s_seed = s_seed * 1664525u + 1013904223u;
    return s_seed >> 8; // 24 bits
}

// A raw iterator whose value as a real (raw / 2^frac) is exact in an f32:
// at most 24 significant bits, sign included, around the interesting edges.
static int64_t iter_raw(int shift) {
    int64_t v = (int64_t)(rnd() & 0xFFFFFFu) - 0x800000;
    return v * ((int64_t)1 << (rnd() % (unsigned)(shift + 1)));
}

static char *s_buf;
static size_t s_len, s_cap;
static void emit(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void emit(const char *fmt, ...) {
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (s_len + (size_t)n + 1 > s_cap) {
        s_cap = (s_cap + (size_t)n + 1) * 2;
        s_buf = realloc(s_buf, s_cap);
    }
    memcpy(s_buf + s_len, line, (size_t)n + 1);
    s_len += (size_t)n;
}

static void build_table(void) {
    v2_dither_tables_init();
    for (int i = 0; i < N; i++) { // v2_combine: other, local, m, ctl, add
        uint32_t o = rnd() & 0xFF, l = rnd() & 0xFF, m = rnd() & 0xFF, c = rnd() & 0xF, a = rnd() & 0x1FF;
        emit("combine %u %u %u %u %u = %u\n", o, l, m, c, a, v2_combine(o, l, m, c, a));
    }
    for (int i = 0; i < N; i++) { // v2_pack565, expanded back as the scanout does: fbz, x, y, r, g, b
        static const uint32_t fbz[4] = {0, 0x100u, 0x900u, 0x800u};
        v2_draw_state_t st = {0};
        st.fbz = fbz[i & 3];
        int32_t x = (int32_t)(rnd() & 0x3FF), y = (int32_t)(rnd() & 0x3FF);
        uint32_t r = rnd() & 0xFF, g = rnd() & 0xFF, b = rnd() & 0xFF;
        uint16_t px = v2_pack565(&st, x, y, r, g, b);
        emit("pack565 %u %d %d %u %u %u = %u %u %u\n", st.fbz, x, y, r, g, b, display_expand5((uint8_t)(px >> 11)),
             display_expand6((uint8_t)((px >> 5) & 0x3F)), display_expand5((uint8_t)(px & 0x1F)));
    }
    for (int i = 0; i < N; i++) { // v2_iter_rgba (12.12): raw, clamp
        int64_t raw = iter_raw(0);
        bool cl = i & 1;
        emit("iter_rgba %lld %d = %u\n", (long long)raw, cl, v2_iter_rgba(raw, cl));
    }
    for (int i = 0; i < N; i++) { // v2_iter_z (20.12): raw, clamp
        int64_t raw = iter_raw(8);
        bool cl = i & 1;
        emit("iter_z %lld %d = %u\n", (long long)raw, cl, v2_iter_z(raw, cl));
    }
    for (int i = 0; i < N; i++) { // v2_iter_w8 (2.30 as the walker holds it): raw, clamp
        int64_t raw = iter_raw(16) << 6;
        bool cl = i & 1;
        emit("iter_w8 %lld %d = %u\n", (long long)raw, cl, v2_iter_w8(raw, cl));
    }
    for (int i = 0; i < N; i++) { // v2_wfloat: bits 47:32 and 31:16 of the 16.32 value
        uint32_t hi = (i % 8 == 0) ? (rnd() & 0xFFFF) : 0, f = (i % 16 == 1) ? 0 : (rnd() & 0xFFFF) >> (rnd() % 16);
        uint64_t v48 = ((uint64_t)hi << 32) | ((uint64_t)f << 16) | (rnd() & 0xFFFF);
        emit("wfloat %u %u = %d\n", hi, f, v2_wfloat(v48));
    }
    for (int i = 0; i < N; i++) { // v2_blend_mul: colour, factor
        uint32_t c = rnd() & 0xFF, f = rnd() & 0xFF;
        emit("blend_mul %u %u = %u\n", c, f, v2_blend_mul(c, f));
    }
    for (int i = 0; i < N; i++) { // v2_tex_coord: coordinate, dimension, clamp
        int32_t c = (int32_t)(rnd() & 0x7FF) - 0x400;
        uint32_t dim = 1u << (rnd() % 9);
        bool cl = i & 1;
        emit("tex_coord %d %u %d = %u\n", c, dim, cl, v2_tex_coord(c, dim, cl));
    }
}

#ifndef VECTORS_PATH
#define VECTORS_PATH "suites/voodoo2_stages/vectors.txt"
#endif

TEST(the_c_stages_reproduce_the_shared_vector_table) {
    build_table();
    const char *regen = getenv("REGEN");
    if (regen && *regen == '1') {
        FILE *f = fopen(VECTORS_PATH, "w");
        ASSERT_TRUE(f != NULL);
        fwrite(s_buf, 1, s_len, f);
        fclose(f);
        printf("voodoo2_stages: wrote %s\n", VECTORS_PATH);
        return;
    }
    FILE *f = fopen(VECTORS_PATH, "r");
    ASSERT_TRUE(f != NULL);
    char *want = calloc(1, s_len + 2);
    size_t n = fread(want, 1, s_len + 1, f);
    fclose(f);
    if (n != s_len || memcmp(want, s_buf, s_len) != 0) {
        size_t at = 0;
        while (at < s_len && at < n && want[at] == s_buf[at])
            at++;
        size_t ls = at;
        while (ls > 0 && s_buf[ls - 1] != '\n')
            ls--;
        printf("first difference in the line: %.*s", (int)(strchr(s_buf + ls, '\n') - (s_buf + ls) + 1), s_buf + ls);
    }
    ASSERT_TRUE(n == s_len && memcmp(want, s_buf, s_len) == 0);
    free(want);
}

int main(void) {
    RUN(the_c_stages_reproduce_the_shared_vector_table);
    return 0;
}
