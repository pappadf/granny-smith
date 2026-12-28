// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// The Voodoo2 pixel pipe's per-stage vectors: the C stages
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
#include "voodoo2_gpu.h"
#include "voodoo2_gpu_protocol.h"

#include <math.h>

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
    char line[512];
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

// === Textures and draw state: the texel fetch, the chain, the pixel pipe ===
//
// One texture per TMU, as the walker reads it from texture RAM and the
// translator uploads it (v2gpu_level_rgba): 16 x 16 at LOD 4 down to 1 x 1
// at LOD 8, TMU0 ARGB4444, TMU1 RGB565.  Each draw state is random
// register bits run through the producer's decode (v2_tmu_decode,
// v2_state_decode_paths) and the translator's uniform block
// (v2gpu_build_uniform), kept to what the GPU path draws itself: no Y
// flip, no zaColor depth compare, stipple only in pattern mode, no alpha
// blend; the depth test passes always and both buffers are written, so
// the stores are the pipe's output.  Each vector names its state.
#define TEX_RAM   (1u << 21)
#define TEX_LOD0  4 // the first level held
#define N_STATES  24
#define PER_STATE 16 // vectors per state and stage
#define FB_STRIDE (64u * 2u)
#define FB_DEPTH  0x100000u

static v2_target_t s_tgt;
static v2_draw_state_t s_st[N_STATES];
static uint32_t s_stipple[N_STATES];

static void tex_setup(void) {
    static const uint8_t fmt[2] = {12, 10}; // ARGB4444, RGB565
    s_tgt.fb = calloc(1, V2_FB_MASK + 1u);
    for (int tmu = 0; tmu < 2; tmu++) {
        s_tgt.tex[tmu] = calloc(1, TEX_RAM);
        for (uint32_t i = 0; i < TEX_RAM; i++)
            s_tgt.tex[tmu][i] = (uint8_t)rnd();
        for (int k = 0; k < N_STATES; k++) {
            v2_tmu_state_t *tm = &s_st[k].tmu[tmu];
            tm->fmt = fmt[tmu];
            tm->mask = TEX_RAM - 1u;
            uint32_t at = 0x1000u * (uint32_t)(tmu + 1);
            for (int l = 0; l < V2_RASTER_LODS; l++) {
                uint32_t d = l <= 8 ? 256u >> l : 1u;
                tm->lod_w[l] = tm->lod_h[l] = (uint16_t)d;
                tm->lod_base[l] = l >= TEX_LOD0 ? at : 0u;
                if (l >= TEX_LOD0)
                    at += d * d * 2u;
            }
        }
    }
}

// A draw state's random register bits, decoded as the producer does.
static void state_setup(int k) {
    v2_draw_state_t *st = &s_st[k];
    for (int tmu = 0; tmu < 2; tmu++) {
        v2_tmu_state_t *tm = &st->tmu[tmu];
        uint32_t fmt = tm->fmt;
        uint32_t mode = (rnd() << 8) ^ rnd();
        mode = (mode & ~0xF20u & 0x7FFFFFFFu) | (fmt << 8); // the TMU's format, no NCC select
        uint32_t lodmin = 16u + rnd() % 17u, lodmax = lodmin + rnd() % (33u - lodmin);
        uint32_t tlod = lodmin | (lodmax << 6) | ((rnd() & 0x3Fu) << 12) | ((rnd() & 1u) << 23);
        uint32_t trex1 = (rnd() % 8u == 0) ? ((1u << 18) | ((rnd() & 7u) << 23)) : 0u;
        v2_tmu_decode(tm, mode, tlod, trex1); // the texture's place and size stay
    }
    st->fcp = ((rnd() << 8) ^ rnd()) & 0x1FFFFFFFu;
    st->fcp |= 1u << 27; // texture enable
    if (rnd() & 1u)
        st->fcp = (st->fcp & ~3u) | 1u; // c_other = the texture
    // The rejecting tests (chroma key, stipple, the alpha mask, the alpha
    // test) each on in a quarter of the states, so most pixels are stored.
    uint32_t fbz = rnd() & ((1u << 3) | (1u << 4) | (1u << 8) | (1u << 11) | (1u << 16) | (1u << 21));
    fbz |= (rnd() % 4u == 0 ? 2u : 0u) | (rnd() % 4u == 0 ? 4u : 0u) | (rnd() % 4u == 0 ? 0x2000u : 0u);
    if (fbz & 4u)
        fbz |= 0x1000u; // stipple in pattern mode
    fbz |= (7u << 5) | 0x200u | 0x400u; // depth always passes; colour and depth written
    st->fbz = fbz;
    st->amode = rnd() & 0xFF00000Eu; // no blend
    if (rnd() % 4u == 0)
        st->amode |= 1u; // the alpha test
    st->fogmode = rnd() & 0xFFu;
    st->fogcolor = rnd();
    st->color0 = (rnd() << 8) ^ rnd();
    st->color1 = (rnd() << 8) ^ rnd();
    st->zacolor = rnd();
    st->chromakey = rnd();
    st->chromarange = rnd() & 0x1FFFFFFFu;
    for (int i = 0; i < 32; i++)
        st->fogtable[i] = (rnd() << 8) ^ rnd();
    st->buf_base[0] = 0;
    st->buf_base[3] = FB_DEPTH;
    st->stride = FB_STRIDE;
    st->tex_on = true;
    v2_state_decode_paths(st);
    s_stipple[k] = (rnd() << 8) ^ rnd();
}

// Does the translator bind TMU t's texture for state k (v2gpu_triangle)?
static bool tmu_bound(int k, int t) {
    const v2_draw_state_t *st = &s_st[k];
    return st->uses_tex && !(t == 1 && st->skip_tmu1) && !st->tmu[t].send_config;
}

// The translator's flags and uniform block for state k.
static void state_uniform(int k, uint32_t *u) {
    const v2_draw_state_t *st = &s_st[k];
    uint32_t flags = V2GPU_F_TEX_ON;
    if (st->uses_tex)
        flags |= V2GPU_F_USES_TEX;
    if (st->skip_tmu1)
        flags |= V2GPU_F_SKIP_TMU1;
    uint32_t base[2] = {0, 0};
    bool bound[2] = {false, false};
    for (int t = 0; t < 2; t++) {
        if (tmu_bound(k, t)) {
            base[t] = TEX_LOD0; // the texture holds LOD 4 up, as a translator entry made for a lower LODmin does
            bound[t] = true;
        }
    }
    v2gpu_build_uniform(u, st, flags, 0, 64.0f, 64.0f, base, bound);
    u[V2GPU_U_STIPPLE] = s_stipple[k];
}

// A texture coordinate in 1/64 texels, inside a few texture widths.
static int32_t coord64(void) {
    return (int32_t)(rnd() % (1024u * 64u)) - 256 * 64;
}

// A texture step in 1/64 texels per pixel, from a quarter texel to 256.
static int32_t step64(void) {
    int32_t v = (int32_t)(16u + rnd() % 48u) << (rnd() % 11u);
    return (rnd() & 1u) ? -v : v;
}

// One TMU's iterators and their steps for the chain: s, t, 1/W and the X
// and Y steps of each, raw as the walker holds them.  The sample point and
// the LOD's steps are exact in an f32 (1/W a power of two, its steps 0)
// and the LOD estimate is kept off its level boundaries, so both
// implementations see the same values.
typedef struct tmu_it {
    int64_t s, t, w, dsdx, dtdx, dwdx, dsdy, dtdy, dwdy;
} tmu_it_t;

static double lod_estimate(const tmu_it_t *it, bool persp) {
    double w = persp ? (double)it->w / 4096.0 : 262144.0;
    double s = it->s / w, t = it->t / w;
    double s1 = (it->s + it->dsdx) / w, t1 = (it->t + it->dtdx) / w;
    double s2 = (it->s + it->dsdy) / w, t2 = (it->t + it->dtdy) / w;
    double sx = (s1 - s) * (s1 - s) + (t1 - t) * (t1 - t), sy = (s2 - s) * (s2 - s) + (t2 - t) * (t2 - t);
    return sx > sy ? sx : sy;
}

static void tmu_iters(tmu_it_t *it, bool persp) {
    for (;;) {
        int k = 20 + (int)(rnd() % 11u); // 1/W = 2^(k-30)
        int64_t scale = persp ? ((int64_t)1 << k) / 4096 / 64 : 262144 / 64; // raw per 1/64 texel
        it->w = ((int64_t)1 << k) * ((rnd() % 8u == 0) ? -1 : 1);
        it->s = coord64() * scale;
        it->t = coord64() * scale;
        it->dsdx = step64() * scale;
        it->dtdx = step64() * scale;
        it->dsdy = step64() * scale;
        it->dtdy = step64() * scale;
        it->dwdx = it->dwdy = 0;
        double step2 = lod_estimate(it, persp);
        double l2 = 2.0 * log2(step2);
        if (step2 <= 1.0 || fabs(l2 - nearbyint(l2)) > 1e-3)
            return;
    }
}

static void emit_tmu_it(const tmu_it_t *it) {
    emit(" %lld %lld %lld %lld %lld %lld %lld %lld %lld", (long long)it->s, (long long)it->t, (long long)it->w,
         (long long)it->dsdx, (long long)it->dtdx, (long long)it->dwdx, (long long)it->dsdy, (long long)it->dtdy,
         (long long)it->dwdy);
}

static void tri_from(voodoo2_tri_t *T, int64_t *s, int64_t *t, int64_t *w, const tmu_it_t it[2]) {
    memset(T, 0, sizeof *T);
    for (int k = 0; k < 2; k++) {
        s[k] = it[k].s;
        t[k] = it[k].t;
        w[k] = it[k].w;
        T->dsdx[k] = it[k].dsdx;
        T->dtdx[k] = it[k].dtdx;
        T->dtwdx[k] = it[k].dwdx;
        T->dsdy[k] = it[k].dsdy;
        T->dtdy[k] = it[k].dtdy;
        T->dtwdy[k] = it[k].dwdy;
    }
}

static void build_draw_table(void) {
    tex_setup();
    for (int k = 0; k < N_STATES; k++)
        state_setup(k);
    // The textures, level by level, as R G B A bytes packed little-endian
    for (int tmu = 0; tmu < 2; tmu++) {
        for (uint32_t l = TEX_LOD0; l <= 8; l++) {
            const v2_tmu_state_t *tm = &s_st[0].tmu[tmu];
            uint32_t n = (uint32_t)tm->lod_w[l] * tm->lod_h[l];
            uint8_t *px = malloc(n * 4u);
            v2gpu_level_rgba(tm, &s_tgt, tmu, l, px);
            emit("texture %d %u %u %u =", tmu, l, tm->lod_w[l], tm->lod_h[l]);
            for (uint32_t i = 0; i < n; i++)
                emit(" %u", (uint32_t)px[4 * i] | ((uint32_t)px[4 * i + 1] << 8) | ((uint32_t)px[4 * i + 2] << 16) |
                                ((uint32_t)px[4 * i + 3] << 24));
            emit("\n");
            free(px);
        }
    }
    for (int k = 0; k < N_STATES; k++) {
        uint32_t u[V2GPU_U_WORDS];
        state_uniform(k, u);
        emit("state %d =", k);
        for (int i = 0; i < V2GPU_U_WORDS; i++)
            emit(" %u", u[i]);
        emit("\n");
    }
    // v2_tmu_sample: state, TMU, s and t in 1/64 texels, level, magnify
    // (a TMU the state binds a texture to)
    for (int k = 0; k < N_STATES; k++) {
        if (!tmu_bound(k, 0) && !tmu_bound(k, 1))
            continue;
        for (int i = 0; i < PER_STATE; i++) {
            int tmu = tmu_bound(k, i & 1) ? i & 1 : !(i & 1);
            int32_t s64 = coord64(), t64 = coord64();
            uint32_t lod = TEX_LOD0 + rnd() % 5u;
            bool mag = (i >> 1) & 1;
            uint32_t argb = v2_tmu_sample_plain(&s_st[k].tmu[tmu], &s_tgt, tmu, s64 / 64.0, t64 / 64.0, (int)lod, mag);
            emit("texel %d %d %d %d %u %d = %u\n", k, tmu, s64, t64, lod, mag, argb);
        }
    }
    // v2_texture_chain_full: state, pixel, both TMUs' iterators
    for (int k = 0; k < N_STATES; k++) {
        const v2_draw_state_t *st = &s_st[k];
        if (!st->uses_tex)
            continue;
        for (int i = 0; i < PER_STATE; i++) {
            tmu_it_t it[2];
            tmu_iters(&it[0], st->tmu[0].persp);
            tmu_iters(&it[1], st->tmu[1].persp);
            int32_t px = (int32_t)(rnd() & 63u), py = (int32_t)(rnd() & 63u);
            voodoo2_tri_t T;
            int64_t s[2], t[2], w[2];
            tri_from(&T, s, t, w, it);
            uint32_t argb = v2_texture_chain_full_plain(st, &s_tgt, &T, s, t, w, st->skip_tmu1, px, py);
            emit("chain %d %d %d", k, px, py);
            emit_tmu_it(&it[0]);
            emit_tmu_it(&it[1]);
            emit(" = %u\n", argb);
        }
    }
    // The whole pixel pipe, from the walker's iterators: state, pixel,
    // r g b a (12.12), z (20.12), 1/W (2.30), both TMUs' iterators; the
    // pixel's fate (1 stored), the stored colour expanded to 8 bits and the
    // stored depth.
    for (int k = 0; k < N_STATES; k++) {
        const v2_draw_state_t *st = &s_st[k];
        bool clamp = (st->fcp >> 28) & 1u;
        for (int i = 0; i < PER_STATE; i++) {
            tmu_it_t it[2];
            tmu_iters(&it[0], st->tmu[0].persp);
            tmu_iters(&it[1], st->tmu[1].persp);
            int32_t px = (int32_t)(rnd() & 63u), py = (int32_t)(rnd() & 63u);
            int64_t rgba[4];
            for (int c = 0; c < 4; c++)
                rgba[c] = iter_raw(0);
            int64_t z = iter_raw(8), w = iter_raw(16) << 6;
            voodoo2_tri_t T;
            int64_t s[2], t[2], tw[2];
            tri_from(&T, s, t, tw, it);
            v2_pix_t p = {.x = px, .y = py, .dst_buf = 0};
            p.r = v2_iter_rgba(rgba[0], clamp);
            p.g = v2_iter_rgba(rgba[1], clamp);
            p.b = v2_iter_rgba(rgba[2], clamp);
            p.a = v2_iter_rgba(rgba[3], clamp);
            p.z_raw = z;
            p.z16 = v2_iter_z(z, clamp);
            p.w_raw = w;
            p.w8 = v2_iter_w8(w, clamp);
            p.tex_argb =
                st->uses_tex ? v2_texture_chain_full_plain(st, &s_tgt, &T, s, t, tw, st->skip_tmu1, px, py) : 0u;
            s_tgt.stipple = s_stipple[k];
            memset(s_tgt.fb, 0, FB_DEPTH + 64u * FB_STRIDE);
            bool kept = v2_pixel_pipe_plain(st, &s_tgt, &p);
            uint32_t c565 = v2_fb_load(st, &s_tgt, 0u, px, py), dz = v2_fb_load(st, &s_tgt, 3u, px, py);
            emit("pixel %d %d %d %lld %lld %lld %lld %lld %lld", k, px, py, (long long)rgba[0], (long long)rgba[1],
                 (long long)rgba[2], (long long)rgba[3], (long long)z, (long long)w);
            emit_tmu_it(&it[0]);
            emit_tmu_it(&it[1]);
            if (kept)
                emit(" = 1 %u %u %u %u\n", display_expand5((uint8_t)(c565 >> 11)),
                     display_expand6((uint8_t)((c565 >> 5) & 0x3F)), display_expand5((uint8_t)(c565 & 0x1F)), dz);
            else
                emit(" = 0 0 0 0 0\n");
        }
    }
}

#ifndef VECTORS_PATH
#define VECTORS_PATH "suites/voodoo2_stages/vectors.txt"
#endif

TEST(the_c_stages_reproduce_the_shared_vector_table) {
    build_table();
    build_draw_table();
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
