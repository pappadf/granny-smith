// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// The WebGPU translator resolves the GPU texture of each TMU for every
// triangle.  Consecutive triangles almost always sample the texture the
// previous one did (98 % of resolves over Quake's demo, V2G-028), so the
// translator remembers each TMU's last resolve and skips the cache scan
// and the texture-RAM page check while nothing can have changed.  These
// tests pin when that shortcut may be taken and when it must not be; and
// likewise for the uniform block every triangle used to rebuild and
// compare (512 bytes; emscripten's memcmp walks them a byte at a time).

#include "voodoo2_gpu.c" // the static resolve and the counters

#include "test_assert.h"

#include <stdlib.h>

// --- A GPU worker that consumes everything at once --------------------------

static volatile uint32_t *s_ctrl;

bool platform_gpu_available(void) {
    return true;
}
bool platform_gpu_attach(void *ctrl, uint32_t bytes) {
    (void)bytes;
    s_ctrl = (volatile uint32_t *)ctrl;
    s_ctrl[V2GPU_C_STATUS] = V2GPU_STATUS_ATTACHED;
    return true;
}
void platform_gpu_detach(void *ctrl) {
    (void)ctrl;
    s_ctrl = NULL;
}
void platform_wake(volatile uint32_t *addr) {
    (void)addr;
}
// Every wait finds the ring drained and the last request acknowledged.
int platform_wait(volatile uint32_t *addr, uint32_t expected, uint32_t timeout_ms) {
    (void)addr;
    (void)expected;
    (void)timeout_ms;
    if (s_ctrl) {
        s_ctrl[V2GPU_C_TAIL] = s_ctrl[V2GPU_C_HEAD];
        s_ctrl[V2GPU_C_ACK] = s_ctrl[V2GPU_C_REQ];
    }
    return 0;
}
void platform_gpu_keepalive(void) {}

// --- Fixtures ---------------------------------------------------------------

static v2_target_t s_tgt;
static v2_draw_state_t s_st;

// A 16-bit 8x8 texture on TMU 0 whose LOD 0 is at `base` (level L at
// base + L * 128 KB; draws reach only LOD 0: lodmin = lodmax = 0), or an
// 8-bit palettised one when `pal` is set.
static void texture_at(uint32_t base, bool pal) {
    memset(&s_st, 0, sizeof(s_st));
    v2_tmu_state_t *tm = &s_st.tmu[0];
    tm->mask = 0x1FFFFFu; // 2 MB of texture RAM
    tm->fmt = pal ? 5u : 0xAu; // P8, RGB565
    tm->is8 = pal;
    for (int l = 0; l < V2_RASTER_LODS; l++) {
        tm->lod_base[l] = base + (uint32_t)l * 0x20000u;
        tm->lod_w[l] = 8;
        tm->lod_h[l] = 8;
    }
}

static v2_gpu_t *gpu(void) {
    memset(&s_tgt, 0, sizeof(s_tgt));
    for (int t = 0; t < V2_RASTER_TMUS; t++)
        s_tgt.tex[t] = calloc(1, 0x200000u);
    v2_gpu_t *g = v2_gpu_create(&s_tgt);
    ASSERT_TRUE(g != NULL);
    g->gen = 1; // as an engage leaves it
    return g;
}

static void done(v2_gpu_t *g) {
    v2_gpu_destroy(g);
    for (int t = 0; t < V2_RASTER_TMUS; t++)
        free(s_tgt.tex[t]);
}

static uint32_t resolve(v2_gpu_t *g) {
    uint32_t base_level = 99;
    uint32_t id = v2gpu_tex_resolve(g, &s_st, 0, &base_level);
    ASSERT_EQ_INT((int)base_level, 0);
    return id;
}

// A texture download of one word at `off` into TMU 0's LOD 0 rows.
static void tex_write(v2_gpu_t *g, uint32_t off) {
    v2_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.kind = V2_CMD_TEX_WRITE;
    cmd.u.tex.off = off;
    cmd.u.tex.n = 1;
    v2gpu_mark_tex_write(g, &s_st, &cmd);
}

// --- Tests ------------------------------------------------------------------

// The same texture again: the memo answers, nothing is scanned or uploaded.
TEST(the_same_texture_again_is_answered_by_the_memo) {
    v2_gpu_t *g = gpu();
    texture_at(0x1000, false);
    uint32_t a = resolve(g);
    ASSERT_TRUE(a != 0);
    uint64_t steps = g->n_resolve_steps, uploads = g->n_tex_upload;
    ASSERT_EQ_INT((int)resolve(g), (int)a);
    ASSERT_EQ_INT((int)g->n_resolve_memo, 1);
    ASSERT_TRUE(g->n_resolve_steps == steps);
    ASSERT_TRUE(g->n_tex_upload == uploads);
    done(g);
}

// A download over the texture's pages since: the level is checked and
// uploaded again, under the same id.
TEST(a_texture_write_since_forces_the_page_check) {
    v2_gpu_t *g = gpu();
    texture_at(0x1000, false);
    uint32_t a = resolve(g);
    uint64_t uploads = g->n_tex_upload;
    tex_write(g, 0); // TMU 0, LOD 0, (s, t) = (0, 0): the texture's first texel
    ASSERT_EQ_INT((int)resolve(g), (int)a);
    ASSERT_EQ_INT((int)g->n_resolve_memo, 0);
    ASSERT_TRUE(g->n_tex_upload == uploads + 1);
    // ...and with no further write, the memo answers again.
    ASSERT_EQ_INT((int)resolve(g), (int)a);
    ASSERT_EQ_INT((int)g->n_resolve_memo, 1);
    done(g);
}

// A write to some other page still ends the memo (any write bumps the
// generation) but uploads nothing.
TEST(an_unrelated_texture_write_rescans_without_upload) {
    v2_gpu_t *g = gpu();
    texture_at(0x1000, false);
    uint32_t a = resolve(g);
    uint64_t uploads = g->n_tex_upload;
    tex_write(g, 0x100000); // TMU 0, LOD 8: lod_base[8], 1 MB past LOD 0
    ASSERT_EQ_INT((int)resolve(g), (int)a);
    ASSERT_EQ_INT((int)g->n_resolve_memo, 0);
    ASSERT_TRUE(g->n_tex_upload == uploads);
    done(g);
}

// Another texture and back: each switch is found by the scan, the old
// entry is reused (no new texture), and the memo follows the last one.
TEST(switching_textures_reuses_the_cached_entries) {
    v2_gpu_t *g = gpu();
    texture_at(0x1000, false);
    uint32_t a = resolve(g);
    texture_at(0x2000, false);
    uint32_t b = resolve(g);
    ASSERT_TRUE(b != a);
    texture_at(0x1000, false);
    ASSERT_EQ_INT((int)resolve(g), (int)a);
    ASSERT_EQ_INT((int)g->n_tex_create, 2);
    ASSERT_EQ_INT((int)g->n_resolve_memo, 0);
    ASSERT_EQ_INT((int)resolve(g), (int)a);
    ASSERT_EQ_INT((int)g->n_resolve_memo, 1);
    done(g);
}

// A palette change makes a palettised texture a new one.
TEST(a_palette_change_is_a_new_texture) {
    v2_gpu_t *g = gpu();
    texture_at(0x1000, true);
    uint32_t a = resolve(g);
    s_tgt.pal_gen[0]++;
    uint32_t b = resolve(g);
    ASSERT_TRUE(b != a);
    ASSERT_EQ_INT((int)g->n_resolve_memo, 0);
    ASSERT_EQ_INT((int)g->n_tex_create, 2);
    done(g);
}

// A wider level range than the memo saw: the scan runs and the new
// levels are uploaded.
TEST(a_wider_level_range_is_not_answered_by_the_memo) {
    v2_gpu_t *g = gpu();
    texture_at(0x1000, false);
    uint32_t a = resolve(g);
    uint64_t uploads = g->n_tex_upload;
    s_st.tmu[0].lodmax = 4; // whole level 1
    ASSERT_EQ_INT((int)resolve(g), (int)a);
    ASSERT_EQ_INT((int)g->n_resolve_memo, 0);
    ASSERT_TRUE(g->n_tex_upload == uploads + 1);
    done(g);
}

// The memo's entry freed (evicted, or all textures dropped at a
// disengage): never handed back.
TEST(a_freed_entry_is_never_handed_back) {
    v2_gpu_t *g = gpu();
    texture_at(0x1000, false);
    uint32_t a = resolve(g);
    v2gpu_free_textures(g);
    uint32_t b = resolve(g);
    ASSERT_TRUE(b != 0 && b != a);
    ASSERT_EQ_INT((int)g->n_resolve_memo, 0);
    ASSERT_EQ_INT((int)g->n_tex_create, 2);
    done(g);
}

// --- The uniform block -----------------------------------------------------

static const uint32_t s_levels[2] = {0, 0};
static const bool s_bound[2] = {true, false};

// A command through the translator on draw-state slot `slot` (one that
// draws nothing: a statistics clear).
static void command_on_slot(v2_gpu_t *g, uint16_t slot) {
    v2_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.kind = V2_CMD_STAT_CLEAR;
    cmd.state = slot;
    v2_gpu_execute(g, &s_st, &s_tgt, &cmd);
}

// Same slot, same inputs: the last block, not rebuilt.  Another stipple,
// another target size, or a command on another slot in between: rebuilt.
TEST(the_uniform_block_is_rebuilt_only_when_its_inputs_change) {
    v2_gpu_t *g = gpu();
    texture_at(0x1000, false);
    v2gpu_target_t ct = {.w = 640, .h = 480};
    command_on_slot(g, 7);
    const uint32_t *u = v2gpu_uniform(g, &s_st, 0, &ct, s_levels, s_bound, 0x5555u);
    ASSERT_EQ_INT((int)g->n_uniform_build, 1);
    ASSERT_TRUE(v2gpu_uniform(g, &s_st, 0, &ct, s_levels, s_bound, 0x5555u) == u);
    ASSERT_EQ_INT((int)g->n_uniform_build, 1);
    command_on_slot(g, 7); // the same snapshot
    v2gpu_uniform(g, &s_st, 0, &ct, s_levels, s_bound, 0x5555u);
    ASSERT_EQ_INT((int)g->n_uniform_build, 1);
    v2gpu_uniform(g, &s_st, 0, &ct, s_levels, s_bound, 0xAAAAu);
    ASSERT_EQ_INT((int)g->n_uniform_build, 2);
    ASSERT_EQ_INT((int)u[V2GPU_U_STIPPLE], 0xAAAA);
    ct.h = 400;
    v2gpu_uniform(g, &s_st, 0, &ct, s_levels, s_bound, 0xAAAAu);
    ASSERT_EQ_INT((int)g->n_uniform_build, 3);
    s_st.fbz = 0x123u; // the producer's next snapshot, on the next slot
    command_on_slot(g, 8);
    v2gpu_uniform(g, &s_st, 0, &ct, s_levels, s_bound, 0xAAAAu);
    ASSERT_EQ_INT((int)g->n_uniform_build, 4);
    ASSERT_EQ_INT((int)u[V2GPU_U_FBZ], 0x123);
    done(g);
}

// The open draw is matched against the block it was opened with without a
// compare; a rebuilt block is compared once, and joins when equal.
TEST(the_open_draw_is_matched_without_a_compare_while_the_block_stands) {
    v2_gpu_t *g = gpu();
    texture_at(0x1000, false);
    v2gpu_target_t ct = {.w = 640, .h = 480};
    v2gpu_draw_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.sx1 = 640;
    hdr.sy1 = 480;
    command_on_slot(g, 1);
    const uint32_t *u = v2gpu_uniform(g, &s_st, 0, &ct, s_levels, s_bound, 0);
    ASSERT_TRUE(v2gpu_open_draw(g, &hdr, u));
    ASSERT_TRUE(v2gpu_draw_matches(g, &hdr, v2gpu_uniform(g, &s_st, 0, &ct, s_levels, s_bound, 0), 3));
    ASSERT_EQ_INT((int)g->n_uniform_cmp, 0);
    command_on_slot(g, 2); // a new snapshot with the same contents
    ASSERT_TRUE(v2gpu_draw_matches(g, &hdr, v2gpu_uniform(g, &s_st, 0, &ct, s_levels, s_bound, 0), 3));
    ASSERT_EQ_INT((int)g->n_uniform_cmp, 1);
    ASSERT_TRUE(v2gpu_draw_matches(g, &hdr, v2gpu_uniform(g, &s_st, 0, &ct, s_levels, s_bound, 0), 3));
    ASSERT_EQ_INT((int)g->n_uniform_cmp, 1);
    command_on_slot(g, 3); // a snapshot that differs
    s_st.amode = 0x10u;
    ASSERT_TRUE(!v2gpu_draw_matches(g, &hdr, v2gpu_uniform(g, &s_st, 0, &ct, s_levels, s_bound, 0), 3));
    ASSERT_EQ_INT((int)g->n_uniform_cmp, 2);
    done(g);
}

int main(void) {
    RUN(the_same_texture_again_is_answered_by_the_memo);
    RUN(a_texture_write_since_forces_the_page_check);
    RUN(an_unrelated_texture_write_rescans_without_upload);
    RUN(switching_textures_reuses_the_cached_entries);
    RUN(a_palette_change_is_a_new_texture);
    RUN(a_wider_level_range_is_not_answered_by_the_memo);
    RUN(a_freed_entry_is_never_handed_back);
    RUN(the_uniform_block_is_rebuilt_only_when_its_inputs_change);
    RUN(the_open_draw_is_matched_without_a_compare_while_the_block_stands);
    return 0;
}
