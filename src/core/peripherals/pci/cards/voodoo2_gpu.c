// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// voodoo2_gpu.c
// The WebGPU takeover's translator
// (docs/internals/core/peripherals/pci/cards/voodoo2.md, "The WebGPU takeover"):
// the raster pthread's GPU mode.  It consumes the SAME v2_cmd_t stream
// every backend consumes, and while ENGAGED turns it into records for
// the browser's GPU worker (voodoo2_gpu_protocol.h) instead of pixels:
// the setup unit's triangles become vertex-buffer entries under a
// cached pipeline plus a uniform block, fastfills and SGRAM fills
// become fill draws, texture memory becomes a cache of GPU mip chains
// converted from the shadow texture RAM by the normative
// v2_texel_expand, bypass LFB writes become texture uploads, and a
// swap's vblank becomes a present onto the overlay canvas.
//
// What stays on the CPU: the shadow.  The executor's target — texture
// RAM, palettes, NCC tables, counters, stipple — is kept coherent by
// running the non-pixel commands through the walker as usual; the
// FRAMEBUFFER shadow is patched only at fences, from readbacks of the
// rows a fence needs.  Bring-up runs on the walker: GPU mode engages
// when the card starts driving the monitor and disengages when it
// stops, on device loss, or on a readback storm.
//
// Anything the shader cannot express exactly enough — a rotate-mode
// stipple mask, the "colour before fog" destination blend factor, a
// zaColor depth compare — falls back: the touched rows are read back,
// the walker executes the command against the shadow, and the rectangle
// is uploaded again.  Correct by construction, slow only when it
// happens, counted by reason.
//
// Everything here runs on the raster pthread; the only other caller
// is v2_gpu_destroy (after the queue has been fenced).  Nothing reads
// live card state — the snapshot is the whole input, as for the walker.

#include "voodoo2_gpu.h"
#include "platform.h" // host_time_ms

#include "display.h" // display_expand5/6 -- the shared channel expansion
#include "log.h"
#include "platform_hooks.h"
#include "system.h"
#include "voodoo2_gpu_protocol.h"

#include "voodoo2_raster_priv.h"
#include "mailbox/mailbox_ring.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

LOG_USE_CLASS(voodoo2);

#define V2GPU_MAX_TARGETS     8
#define V2GPU_MAX_TEX         1024
#define V2GPU_TEX_BYTES_CAP   (64u << 20) // expanded texels held on the GPU
#define V2GPU_PAGE_SHIFT      12 // texture-RAM dirty tracking granularity (4 KB)
#define V2GPU_MAX_PAGES       (0x400000u >> V2GPU_PAGE_SHIFT) // 4 MB per TMU at most
#define V2GPU_STORM_BANDS     16 // readback bands per present interval that disengage
#define V2GPU_STORM_WINDOW_MS 250.0 // ...or per this much host time when no present comes
#define V2GPU_QUIET_FRAMES    8 // presents without a storm before re-engaging
#define V2GPU_ATTACH_MS       3000
#ifndef V2GPU_ACK_MS // overridable for a diagnostic build on a software adapter
#define V2GPU_ACK_MS 5000
#endif
#define V2GPU_MAX_ROWS 1024

// The fallback reasons, counted separately so a client that trips one
// constantly is visible in the stats line.
enum { V2GPU_FB_STIPPLE, V2GPU_FB_DSTFOG, V2GPU_FB_ZACMP, V2GPU_FB_COUNT };

// One render target: a physical framebuffer buffer the GPU holds as a
// colour or depth texture.  `rows_valid` marks the shadow rows that
// equal the GPU's (uploaded from the shadow, or read back) so a fence
// on a clean row costs no roundtrip.
typedef struct v2gpu_target {
    uint32_t id; // GPU-side id; 0 = unused slot
    uint32_t base; // physical byte base in the framebuffer
    uint32_t w, h; // pixels
    bool is_depth; // the aux buffer
    uint8_t rows_valid[V2GPU_MAX_ROWS / 8];
} v2gpu_target_t;

// One cached texture: a GPU mip chain built from the shadow texture RAM.
typedef struct v2gpu_tex {
    uint32_t id; // 0 = free
    int tmu;
    uint32_t hash;
    uint32_t fmt, ncc, pal_gen, mask;
    uint32_t lod_base[V2_RASTER_LODS];
    uint16_t lod_w0, lod_h0; // LOD-0 dims (the aspect/orientation)
    uint32_t base_level; // the GPU texture's level 0 is this Voodoo LOD
    uint32_t level_ok; // bit L set: LOD L is uploaded
    uint32_t level_gen[V2_RASTER_LODS]; // page generation the upload saw
    uint32_t bytes; // expanded bytes held on the GPU
    uint64_t last_use; // frame counter at last bind
} v2gpu_tex_t;

struct v2_gpu {
    v2_target_t *tgt;
    // The shared region and its views.
    uint8_t *region;
    uint32_t region_bytes;
    volatile uint32_t *ctrl;
    mbx_ring_t ring; // the op ring (mailbox_ring.h): HEAD/TAIL in ctrl
    uint8_t *rb;
    uint32_t rb_size;
    uint32_t seq; // last sync sequence requested
    bool attached, lost, warned_lost;
    // Mode.
    _Atomic int engaged;
    bool want; // the card drives the monitor
    uint32_t geom_stride, geom_h; // the engaged framebuffer geometry
    uint32_t geom_base[3]; // ...and its buffer bases: the two colour buffers (ordered), the aux
    bool warned_targets; // the "no free render target" line was logged
    uint32_t next_id;
    v2gpu_target_t targets[V2GPU_MAX_TARGETS];
    // The open DRAW record: triangles of one state append to it.
    bool draw_open;
    uint32_t draw_off; // record start (ring offset, masked)
    v2gpu_draw_hdr_t draw_hdr;
    uint32_t draw_uniform[V2GPU_U_WORDS];
    uint32_t draw_u_ver; // u_ver of the block the open draw holds (0: another block)
    // The uniform block of the last triangle or pipeline LFB pixel and the
    // per-draw inputs it was built from.  A command on the draw-state slot
    // of the command before it reads the same snapshot (the producer only
    // ever moves on to the NEXT slot, rq_state_advance), so with the same
    // inputs the block is the same: neither rebuilt nor compared against
    // the open draw again.  u_live drops when a command arrives on another
    // slot; u_ver counts the builds.
    uint32_t u_last[V2GPU_U_WORDS];
    uint32_t u_key[7];
    uint32_t u_ver, cmd_slot;
    bool u_live;
    // The open bypass-upload run: consecutive LFB pixels on one row.
    bool run_open;
    uint32_t run_off, run_tid, run_x, run_y, run_n;
    bool run_depth;
    // The texture cache and the texture-RAM dirty tracking.
    v2gpu_tex_t *tex;
    uint64_t tex_bytes;
    uint64_t frame; // presents so far (the LRU clock)
    uint32_t *page_gen[V2_RASTER_TMUS];
    uint32_t gen;
    uint32_t bound[V2_RASTER_TMUS]; // the last resolved texture per TMU (for the stats)
    // The last resolve per TMU: consecutive draws of one texture skip the
    // cache scan and the page check while no texture write intervened.
    struct {
        v2gpu_tex_t *e; // the entry (valid while e->id == id)
        uint32_t id, gen, lo, hi;
    } memo[V2_RASTER_TMUS];
    // The gamma ramp, assembled from its chunks.
    uint8_t gamma[3 * 256];
    // Readback storm detection.
    uint32_t bands_this_frame, quiet_frames;
    double window_t0; // host time the storm window opened (a present, or a timeout)
    // Statistics.
    uint64_t n_engage, n_disengage, n_storm, n_lost;
    uint64_t n_tris, n_draws, n_fills, n_lfb_runs, n_lfb_pipe, n_presents;
    uint64_t n_readback_bands, n_readback_rows;
    uint64_t n_tex_create, n_tex_upload, n_tex_upload_bytes, n_tex_evict;
    uint64_t n_fallback[V2GPU_FB_COUNT];
    uint64_t n_resync;
    // Translator per-command overhead (V2G-028): texture resolves, those
    // the per-TMU memo answered, the cache slots the scans visited, the
    // misses (a new entry), the texture-RAM pages the staleness check
    // visited; uniform blocks built, compared against the open draw, and
    // matched.
    uint64_t n_resolve, n_resolve_memo, n_resolve_steps, n_resolve_miss, n_resolve_pages;
    uint64_t n_uniform_build, n_uniform_cmp, n_uniform_eq;
};

// ============================================================
// The ring writer
// ============================================================

static inline uint32_t v2gpu_load(v2_gpu_t *g, int word) {
    return mbx_load(g->ctrl, word);
}

static inline void v2gpu_store(v2_gpu_t *g, int word, uint32_t v) {
    mbx_store(g->ctrl, word, v);
}

// The worker reported the device gone (or stopped answering): drop to
// walker mode for good.  Logged once.
static void v2gpu_mark_lost(v2_gpu_t *g, const char *why) {
    if (!g->warned_lost) {
        g->warned_lost = true;
        LOG(0, "webgpu: %s — the walker draws from here on (the shadow may be stale)", why);
    }
    g->lost = true;
    g->n_lost++;
    atomic_store(&g->engaged, 0);
    for (int i = 0; i < V2GPU_MAX_TARGETS; i++)
        g->targets[i].id = 0;
    for (int i = 0; i < V2GPU_MAX_TEX; i++)
        g->tex[i].id = 0;
    g->tex_bytes = 0;
    g->draw_open = false;
    g->run_open = false;
}

static bool v2gpu_worker_lost(v2_gpu_t *g) {
    if (g->lost)
        return true;
    uint32_t st = v2gpu_load(g, V2GPU_C_STATUS);
    if (st != V2GPU_STATUS_ATTACHED) {
        v2gpu_mark_lost(g, st == V2GPU_STATUS_LOST ? "the GPU device was lost" : "the GPU worker detached");
        return true;
    }
    return false;
}

// Publish everything written so far.
static void v2gpu_publish(v2_gpu_t *g) {
    if (!mbx_unpublished(&g->ring))
        return;
    mbx_publish(&g->ring);
    platform_wake(&g->ctrl[V2GPU_C_HEAD]);
}

// Reserve a record of `len` bytes (header included; the ring rounds it
// up to 8) that does not wrap, waiting for the worker to free room when
// the ring is full (the GPU policy: block with a deadline, then lost).
// Returns its ring offset or UINT32_MAX when lost.
static uint32_t v2gpu_reserve(v2_gpu_t *g, uint32_t kind, uint32_t len) {
    // The wait loops here and below bound real elapsed TIME (host_time_ms),
    // not wakeups -- a worker draining a backlog acks continuously, and every
    // notify ends a 20 ms wait early (counted as 20 ms, a 5 s budget once
    // expired in well under a second on a busy software adapter).
    double t0 = host_time_ms();
    for (;;) {
        uint32_t tail = v2gpu_load(g, V2GPU_C_TAIL);
        uint32_t at = mbx_reserve(&g->ring, kind, len);
        if (at != UINT32_MAX)
            return at;
        if (v2gpu_worker_lost(g))
            return UINT32_MAX;
        v2gpu_publish(g); // the worker can only free what it can see
        platform_wait(&g->ctrl[V2GPU_C_TAIL], tail, 20);
        platform_gpu_keepalive(); // the page's stall watch: busy, not dead
        if (host_time_ms() - t0 > (double)V2GPU_ACK_MS) {
            v2gpu_mark_lost(g, "the GPU worker stopped consuming the op ring");
            return UINT32_MAX;
        }
    }
}

// Payload pointer of a record reserved at `at`.
static inline uint8_t *v2gpu_payload(v2_gpu_t *g, uint32_t at) {
    return mbx_payload(&g->ring, at);
}

// Emit a fixed-size record from `words`.
static bool v2gpu_emit(v2_gpu_t *g, uint32_t kind, const uint32_t *words, uint32_t n_words) {
    uint32_t at = v2gpu_reserve(g, kind, 8u + 4u * n_words);
    if (at == UINT32_MAX)
        return false;
    memcpy(v2gpu_payload(g, at), words, 4u * n_words);
    return true;
}

// Publish and wait until the worker has acknowledged `seq`.
static bool v2gpu_wait_ack(v2_gpu_t *g, uint32_t seq) {
    v2gpu_publish(g);
    double t0 = host_time_ms();
    for (;;) {
        uint32_t ack = v2gpu_load(g, V2GPU_C_ACK);
        if ((int32_t)(ack - seq) >= 0)
            return true;
        if (v2gpu_worker_lost(g))
            return false;
        platform_wait(&g->ctrl[V2GPU_C_ACK], ack, 20);
        platform_gpu_keepalive(); // the page's stall watch: busy, not dead
        if (host_time_ms() - t0 > (double)V2GPU_ACK_MS) {
            v2gpu_mark_lost(g, "the GPU worker stopped answering");
            return false;
        }
    }
}

// ============================================================
// The open records: the draw range and the bypass run
// ============================================================

// Close the open DRAW record: patch its length and vertex count.
static void v2gpu_close_draw(v2_gpu_t *g) {
    if (!g->draw_open)
        return;
    g->draw_open = false;
    uint32_t len = 8u + (uint32_t)sizeof(v2gpu_draw_hdr_t) + V2GPU_U_BYTES + g->draw_hdr.n_verts * V2GPU_VERTEX_BYTES;
    memcpy(v2gpu_payload(g, g->draw_off), &g->draw_hdr, sizeof(g->draw_hdr));
    // The open record is always the last reserved (every other reserve
    // closes it first): give the unused reservation back.
    mbx_shrink_last(&g->ring, len);
    g->n_draws++;
}

// Close the open bypass-upload run.
static void v2gpu_close_run(v2_gpu_t *g) {
    if (!g->run_open)
        return;
    g->run_open = false;
    uint32_t *p = (uint32_t *)v2gpu_payload(g, g->run_off);
    uint32_t bpp = g->run_depth ? 2u : 4u;
    uint32_t len = 8u + 20u + ((g->run_n * bpp + 3u) & ~3u);
    p[0] = g->run_tid;
    p[1] = g->run_x;
    p[2] = g->run_y;
    p[3] = g->run_n;
    p[4] = 1;
    mbx_shrink_last(&g->ring, len); // the open run is always the last reserved
    g->n_lfb_runs++;
}

static void v2gpu_close_all(v2_gpu_t *g) {
    v2gpu_close_draw(g);
    v2gpu_close_run(g);
}

// ============================================================
// Targets
// ============================================================

static inline void v2gpu_rows_set(v2gpu_target_t *t, uint32_t y0, uint32_t y1, bool valid) {
    for (uint32_t y = y0; y < y1 && y < V2GPU_MAX_ROWS; y++) {
        if (valid)
            t->rows_valid[y >> 3] |= (uint8_t)(1u << (y & 7));
        else
            t->rows_valid[y >> 3] &= (uint8_t) ~(1u << (y & 7));
    }
}

static inline bool v2gpu_row_valid(const v2gpu_target_t *t, uint32_t y) {
    return (t->rows_valid[y >> 3] >> (y & 7)) & 1u;
}

// Expand one 5-6-5 pixel to the rgba8 the colour attachment holds.
static inline void v2gpu_expand565(uint16_t px, uint8_t *out) {
    uint32_t r5 = (px >> 11) & 0x1Fu, g6 = (px >> 5) & 0x3Fu, b5 = px & 0x1Fu;
    out[0] = display_expand5(r5);
    out[1] = display_expand6(g6);
    out[2] = display_expand5(b5);
    out[3] = 0xFF;
}

// Upload a rectangle of the target from the shadow (rows y0..y1, all
// columns x0..x1), in bands so no record exceeds a fraction of the ring.
static bool v2gpu_upload_rect(v2_gpu_t *g, v2gpu_target_t *t, uint32_t x0, uint32_t x1, uint32_t y0, uint32_t y1) {
    v2gpu_close_all(g);
    if (x1 > t->w)
        x1 = t->w;
    if (y1 > t->h)
        y1 = t->h;
    if (x0 >= x1 || y0 >= y1)
        return true;
    uint32_t bpp = t->is_depth ? 2u : 4u;
    uint32_t w = x1 - x0;
    uint32_t band = V2GPU_RB_ROWS;
    for (uint32_t y = y0; y < y1; y += band) {
        uint32_t n = y1 - y < band ? y1 - y : band;
        uint32_t bytes = w * n * bpp;
        uint32_t at = v2gpu_reserve(g, V2GPU_R_UPLOAD, 8u + 20u + ((bytes + 3u) & ~3u));
        if (at == UINT32_MAX)
            return false;
        uint32_t *p = (uint32_t *)v2gpu_payload(g, at);
        p[0] = t->id;
        p[1] = x0;
        p[2] = y;
        p[3] = w;
        p[4] = n;
        uint8_t *dst = v2gpu_payload(g, at) + 20u;
        for (uint32_t row = 0; row < n; row++) {
            uint32_t src = (t->base + (y + row) * g->geom_stride + x0 * 2u) & V2_FB_MASK;
            for (uint32_t x = 0; x < w; x++) {
                uint32_t a = (src + 2u * x) & V2_FB_MASK;
                uint16_t px = (uint16_t)(g->tgt->fb[a] | ((uint16_t)g->tgt->fb[(a + 1u) & V2_FB_MASK] << 8));
                if (t->is_depth) {
                    dst[0] = (uint8_t)px;
                    dst[1] = (uint8_t)(px >> 8);
                    dst += 2;
                } else {
                    v2gpu_expand565(px, dst);
                    dst += 4;
                }
            }
        }
    }
    return true;
}

// Read rows [y0, y1) of the target back into the shadow, band by band,
// skipping bands whose rows are already valid.  Each band is one
// roundtrip through the worker (one fence).
static bool v2gpu_readback_rows(v2_gpu_t *g, v2gpu_target_t *t, uint32_t y0, uint32_t y1) {
    v2gpu_close_all(g);
    if (y1 > t->h)
        y1 = t->h;
    uint32_t band = V2GPU_RB_ROWS;
    for (uint32_t b = y0 - (y0 % band); b < y1; b += band) {
        uint32_t b1 = b + band < t->h ? b + band : t->h;
        bool dirty = false;
        for (uint32_t y = b; y < b1; y++) {
            if (!v2gpu_row_valid(t, y)) {
                dirty = true;
                break;
            }
        }
        if (!dirty)
            continue;
        uint32_t words[4] = {++g->seq, t->id, b, b1};
        v2gpu_store(g, V2GPU_C_REQ, g->seq);
        if (!v2gpu_emit(g, V2GPU_R_READBACK, words, 4))
            return false;
        if (!v2gpu_wait_ack(g, g->seq))
            return false;
        // The worker left 16-bit pixels, w per row, packed; copy them
        // into the shadow at the buffer's own addresses.
        const uint8_t *src = g->rb;
        for (uint32_t y = b; y < b1; y++) {
            // A row may wrap past the end of the 4 MB framebuffer (the
            // aliasing the addressing models): split the copy there, so
            // the row is really in the shadow when it is marked valid.
            uint32_t dst = (t->base + y * g->geom_stride) & V2_FB_MASK;
            uint32_t len = t->w * 2u;
            uint32_t first = len < V2_RASTER_FB_SIZE - dst ? len : V2_RASTER_FB_SIZE - dst;
            memcpy(g->tgt->fb + dst, src, first);
            if (first < len)
                memcpy(g->tgt->fb, src + first, len - first);
            src += len;
        }
        v2gpu_rows_set(t, b, b1, true);
        g->n_readback_bands++;
        g->n_readback_rows += b1 - b;
        g->bands_this_frame++;
    }
    return true;
}

// Find or create the target for a software buffer select (0 front, 1
// back, 3 aux) under the snapshot's geometry.
static v2gpu_target_t *v2gpu_target_for_buffer(v2_gpu_t *g, const v2_draw_state_t *st, uint32_t buffer) {
    uint32_t base = st->buf_base[buffer & 3u];
    bool is_depth = (buffer & 3u) == 3u;
    v2gpu_target_t *free_slot = NULL;
    for (int i = 0; i < V2GPU_MAX_TARGETS; i++) {
        v2gpu_target_t *t = &g->targets[i];
        if (t->id && t->base == base)
            return t;
        if (!t->id && !free_slot)
            free_slot = t;
    }
    if (!free_slot) {
        // Unreachable while the geometry key holds every base: a new
        // base disengages and re-engages first (v2gpu_check_geometry).
        if (!g->warned_targets) {
            g->warned_targets = true;
            LOG(1, "webgpu: no free render target (base %06X) — the command is dropped", base);
        }
        return NULL;
    }
    v2gpu_target_t *t = free_slot;
    memset(t, 0, sizeof(*t));
    t->id = ++g->next_id;
    t->base = base;
    t->w = st->stride / 2u;
    if (t->w > 1024u)
        t->w = 1024u;
    t->h = st->screen_h > V2GPU_MAX_ROWS ? V2GPU_MAX_ROWS : st->screen_h;
    t->is_depth = is_depth;
    uint32_t words[4] = {t->id, is_depth ? V2GPU_ROLE_DEPTH : V2GPU_ROLE_COLOR, t->w, t->h};
    v2gpu_close_all(g);
    if (!v2gpu_emit(g, V2GPU_R_TARGET, words, 4))
        return NULL;
    // A new target starts as the shadow's contents: nothing has drawn
    // into it on the GPU yet, so the shadow is exact.
    if (!v2gpu_upload_rect(g, t, 0, t->w, 0, t->h))
        return NULL;
    v2gpu_rows_set(t, 0, t->h, true);
    return t;
}

// The target whose rows cover framebuffer byte address `addr`, if any.
static v2gpu_target_t *v2gpu_target_for_addr(v2_gpu_t *g, uint32_t addr) {
    for (int i = 0; i < V2GPU_MAX_TARGETS; i++) {
        v2gpu_target_t *t = &g->targets[i];
        if (t->id && addr >= t->base && addr < t->base + t->h * g->geom_stride)
            return t;
    }
    return NULL;
}

// ============================================================
// Engagement
// ============================================================

static void v2gpu_emit_mode(v2_gpu_t *g, bool on, uint32_t w, uint32_t h) {
    uint32_t words[3] = {on ? 1u : 0u, w, h};
    v2gpu_emit(g, V2GPU_R_MODE, words, 3);
}

static void v2gpu_free_textures(v2_gpu_t *g) {
    for (int i = 0; i < V2GPU_MAX_TEX; i++) {
        if (g->tex[i].id) {
            uint32_t w = g->tex[i].id;
            v2gpu_emit(g, V2GPU_R_TEX_FREE, &w, 1);
            g->tex[i].id = 0;
        }
    }
    g->tex_bytes = 0;
    g->bound[0] = g->bound[1] = 0;
}

// The buffer bases of the snapshot's geometry: the two colour buffers in
// address order (a swap exchanges front and back, which is not a change
// of geometry), then the aux buffer.
static void v2gpu_geom_bases(const v2_draw_state_t *st, uint32_t out[3]) {
    uint32_t a = st->buf_base[0], b = st->buf_base[1];
    out[0] = a < b ? a : b;
    out[1] = a < b ? b : a;
    out[2] = st->buf_base[3];
}

// Engage GPU mode under the snapshot's geometry: the colour and aux
// buffers go up from the shadow (exact at this instant — the fence
// audit guarantees it), the page tracking resets.
static void v2gpu_engage_ex(v2_gpu_t *g, const v2_draw_state_t *st, bool announce);
static void v2gpu_engage(v2_gpu_t *g, const v2_draw_state_t *st) {
    v2gpu_engage_ex(g, st, true);
}
static void v2gpu_engage_ex(v2_gpu_t *g, const v2_draw_state_t *st, bool announce) {
    if (g->lost || atomic_load(&g->engaged))
        return;
    g->geom_stride = st->stride;
    g->geom_h = st->screen_h;
    v2gpu_geom_bases(st, g->geom_base);
    for (int i = 0; i < V2GPU_MAX_TARGETS; i++)
        g->targets[i].id = 0;
    atomic_store(&g->engaged, 1); // the target helpers require it
    v2gpu_target_t *front = v2gpu_target_for_buffer(g, st, 0);
    v2gpu_target_for_buffer(g, st, 1);
    v2gpu_target_for_buffer(g, st, 3);
    if (!front || g->lost) {
        atomic_store(&g->engaged, 0);
        return;
    }
    for (int t = 0; t < V2_RASTER_TMUS; t++)
        memset(g->page_gen[t], 0, V2GPU_MAX_PAGES * sizeof(uint32_t));
    g->gen = 1;
    memset(g->memo, 0, sizeof(g->memo)); // its generations are of the old count
    g->u_live = false;
    g->bands_this_frame = 0;
    // The page shows the overlay only after the first present that
    // follows this record (the worker holds it back), so what appears
    // is a new frame, never the canvas's last one.
    if (announce)
        v2gpu_emit_mode(g, true, front->w, front->h);
    v2gpu_publish(g);
    g->n_engage++;
    LOG(2, "webgpu: engaged (%ux%u, stride %u)", front->w, front->h, st->stride);
}

// Leave GPU mode: read every target back unless `discard`, then drop
// every GPU resource.  The walker continues from the shadow.
static void v2gpu_disengage_ex(v2_gpu_t *g, bool discard, bool announce);
static void v2gpu_disengage(v2_gpu_t *g, bool discard) {
    v2gpu_disengage_ex(g, discard, true);
}
static void v2gpu_disengage_ex(v2_gpu_t *g, bool discard, bool announce) {
    if (!atomic_load(&g->engaged))
        return;
    v2gpu_close_all(g);
    if (!discard && !g->lost) {
        for (int i = 0; i < V2GPU_MAX_TARGETS; i++) {
            if (g->targets[i].id)
                v2gpu_readback_rows(g, &g->targets[i], 0, g->targets[i].h);
        }
    }
    if (!g->lost) {
        for (int i = 0; i < V2GPU_MAX_TARGETS; i++) {
            if (g->targets[i].id) {
                uint32_t w = g->targets[i].id;
                v2gpu_emit(g, V2GPU_R_TARGET_FREE, &w, 1);
            }
        }
        v2gpu_free_textures(g);
        // The overlay is HIDDEN by the display path, once the WebGL
        // canvas underneath holds a fresh frame (em_video.c) — never
        // here, where the canvas underneath is still stale.  The MODE
        // record only tells the worker to stop presenting.
        if (announce)
            v2gpu_emit_mode(g, false, 0, 0);
        v2gpu_publish(g);
    }
    for (int i = 0; i < V2GPU_MAX_TARGETS; i++)
        g->targets[i].id = 0;
    atomic_store(&g->engaged, 0);
    g->n_disengage++;
    LOG(2, "webgpu: disengaged (%s)", discard ? "discarding the GPU's pixels" : "read back into the shadow");
}

// The framebuffer geometry moved under an engaged GPU: read the old
// layout back, then come back up under the new one.
static bool v2gpu_check_geometry(v2_gpu_t *g, const v2_draw_state_t *st) {
    if (!atomic_load(&g->engaged))
        return false;
    uint32_t bases[3];
    v2gpu_geom_bases(st, bases);
    if (st->stride == g->geom_stride && st->screen_h == g->geom_h && !memcmp(bases, g->geom_base, sizeof(bases)))
        return true;
    g->n_resync++;
    v2gpu_disengage_ex(g, false, false); // no overlay toggling: the same
    v2gpu_engage_ex(g, st, false); // engagement continues under new geometry
    return atomic_load(&g->engaged) != 0;
}

// ============================================================
// The texture cache
// ============================================================

static inline uint32_t v2gpu_hash32(uint32_t h, uint32_t v) {
    h ^= v + 0x9E3779B9u + (h << 6) + (h >> 2);
    return h;
}

// Mark the texture-RAM pages a download touched (the executor already
// wrote the bytes; this records that any cached level over them is
// stale).
static void v2gpu_mark_tex_write(v2_gpu_t *g, const v2_draw_state_t *st, const v2_cmd_t *cmd) {
    g->gen++;
    for (uint32_t i = 0; i < cmd->u.tex.n; i++) {
        uint32_t off = cmd->u.tex.off + 4u * i;
        int tmu = (off >> 21) & 3u;
        if (tmu >= V2_RASTER_TMUS)
            tmu &= 1;
        const v2_tmu_state_t *tm = &st->tmu[tmu];
        uint32_t lod = (off >> 17) & 0xFu;
        if (lod >= V2_RASTER_LODS)
            lod = V2_RASTER_LODS - 1u;
        uint32_t t = (off >> 9) & 0xFFu;
        uint32_t s;
        if (!tm->is8)
            s = ((off >> 2) & 0x7Fu) << 1;
        else if (tm->mode & (1u << 31))
            s = ((off >> 2) & 0x7Fu) << 2;
        else
            s = ((off >> 3) & 0x3Fu) << 2;
        uint32_t a0 = v2_texel_addr(tm, (int)lod, s, t);
        uint32_t a1 = (a0 + 8u) & tm->mask; // one word spans at most 8 bytes
        g->page_gen[tmu][a0 >> V2GPU_PAGE_SHIFT] = g->gen;
        g->page_gen[tmu][a1 >> V2GPU_PAGE_SHIFT] = g->gen;
    }
}

// Newest page generation over the byte range [lo, lo + len) of a TMU's
// RAM, wrapping at its addressable size.
static uint32_t v2gpu_range_gen(v2_gpu_t *g, int tmu, uint32_t mask, uint32_t lo, uint32_t len) {
    uint32_t newest = 0;
    uint32_t size = mask + 1u;
    if (len > size)
        len = size;
    uint32_t p0 = (lo & mask) >> V2GPU_PAGE_SHIFT;
    uint32_t p1 = ((lo + len - 1u) & mask) >> V2GPU_PAGE_SHIFT;
    uint32_t last = mask >> V2GPU_PAGE_SHIFT;
    g->n_resolve_pages += p1 >= p0 ? p1 - p0 + 1u : last - p0 + 1u + p1 + 1u;
    if (p1 >= p0) {
        for (uint32_t p = p0; p <= p1; p++)
            if (g->page_gen[tmu][p] > newest)
                newest = g->page_gen[tmu][p];
    } else { // wrapped
        for (uint32_t p = p0; p <= last; p++)
            if (g->page_gen[tmu][p] > newest)
                newest = g->page_gen[tmu][p];
        for (uint32_t p = 0; p <= p1; p++)
            if (g->page_gen[tmu][p] > newest)
                newest = g->page_gen[tmu][p];
    }
    return newest;
}

static bool v2gpu_fmt_uses_tables(uint32_t fmt) {
    return fmt == 1u || fmt == 5u || fmt == 6u || fmt == 9u || fmt == 14u;
}

static void v2gpu_tex_free(v2_gpu_t *g, v2gpu_tex_t *e) {
    uint32_t w = e->id;
    v2gpu_emit(g, V2GPU_R_TEX_FREE, &w, 1);
    g->tex_bytes -= e->bytes;
    if (g->bound[e->tmu] == e->id)
        g->bound[e->tmu] = 0;
    e->id = 0;
}

// Evict least-recently-used entries (never one bound this frame) until
// the GPU holds less than the cap.
static void v2gpu_tex_trim(v2_gpu_t *g) {
    while (g->tex_bytes > V2GPU_TEX_BYTES_CAP) {
        v2gpu_tex_t *victim = NULL;
        for (int i = 0; i < V2GPU_MAX_TEX; i++) {
            v2gpu_tex_t *e = &g->tex[i];
            if (!e->id || e->last_use == g->frame)
                continue;
            if (!victim || e->last_use < victim->last_use)
                victim = e;
        }
        if (!victim)
            return;
        v2gpu_tex_free(g, victim);
        g->n_tex_evict++;
    }
}

// Convert and upload one LOD level from the shadow texture RAM through
// the normative expansion.
static bool v2gpu_tex_upload_level(v2_gpu_t *g, const v2_tmu_state_t *tm, int tmu, v2gpu_tex_t *e, uint32_t lod) {
    uint32_t w = tm->lod_w[lod], h = tm->lod_h[lod];
    if (!w || !h)
        return true;
    uint32_t bytes = w * h * 4u;
    uint32_t at = v2gpu_reserve(g, V2GPU_R_TEX_UPLOAD, 8u + 16u + bytes);
    if (at == UINT32_MAX)
        return false;
    uint32_t *p = (uint32_t *)v2gpu_payload(g, at);
    p[0] = e->id;
    p[1] = lod - e->base_level;
    p[2] = w;
    p[3] = h;
    uint8_t *dst = v2gpu_payload(g, at) + 16u;
    const uint32_t *lut = tm->is8 ? v2_expand_lut(tm, g->tgt, tmu) : NULL;
    for (uint32_t t = 0; t < h; t++) {
        for (uint32_t s = 0; s < w; s++) {
            uint32_t raw = v2_texel_raw(tm, g->tgt, tmu, (int)lod, s, t);
            uint32_t argb = lut ? lut[raw] : v2_texel_expand(tm, g->tgt, tmu, raw);
            dst[0] = (uint8_t)(argb >> 16);
            dst[1] = (uint8_t)(argb >> 8);
            dst[2] = (uint8_t)argb;
            dst[3] = (uint8_t)(argb >> 24);
            dst += 4;
        }
    }
    e->level_ok |= 1u << lod;
    e->level_gen[lod] = g->gen;
    g->n_tex_upload++;
    g->n_tex_upload_bytes += bytes;
    return true;
}

// Does cache entry `c` hold the texture TMU `tmu` names under `tm`?
static inline bool v2gpu_tex_is(const v2gpu_tex_t *c, const v2_tmu_state_t *tm, int tmu, uint32_t pal_gen) {
    return c->tmu == tmu && c->fmt == tm->fmt && c->ncc == tm->ncc_table && c->pal_gen == pal_gen &&
           c->mask == tm->mask && c->lod_w0 == tm->lod_w[0] && c->lod_h0 == tm->lod_h[0] &&
           memcmp(c->lod_base, tm->lod_base, sizeof(c->lod_base)) == 0;
}

// Resolve the GPU texture for one TMU under the snapshot: find the
// cache entry by identity, (re)create it when its base level must
// drop, and bring every level the draw can sample up to date.
// Returns the GPU id, or 0 when the GPU is gone.
static uint32_t v2gpu_tex_resolve(v2_gpu_t *g, const v2_draw_state_t *st, int tmu, uint32_t *base_level_out) {
    const v2_tmu_state_t *tm = &st->tmu[tmu];
    uint32_t pal_gen = v2gpu_fmt_uses_tables(tm->fmt) ? g->tgt->pal_gen[tmu] : 0u;
    // The levels the draw can reach: lodmin..lodmax in whole levels,
    // one more for the split-texture parity snap, never past 8.
    uint32_t lo = (uint32_t)(tm->lodmin < 0 ? 0 : tm->lodmin) >> 2;
    uint32_t hi = (uint32_t)(tm->lodmax < 0 ? 0 : tm->lodmax) >> 2;
    if (tm->tsplit && hi < 8u)
        hi++;
    if (lo > 8u)
        lo = 8u;
    if (hi > 8u)
        hi = 8u;
    if (hi < lo)
        hi = lo;
    g->n_resolve++;
    // The same texture as this TMU's last resolve, with no texture write
    // since (g->gen unchanged: no page can be newer than the levels the
    // last resolve checked or uploaded) and the same reachable levels:
    // nothing to find and nothing to upload.
    v2gpu_tex_t *m = g->memo[tmu].e;
    if (m && m->id == g->memo[tmu].id && g->memo[tmu].gen == g->gen && g->memo[tmu].lo == lo && g->memo[tmu].hi == hi &&
        v2gpu_tex_is(m, tm, tmu, pal_gen)) {
        g->n_resolve_memo++;
        m->last_use = g->frame;
        *base_level_out = m->base_level;
        g->bound[tmu] = m->id;
        return m->id;
    }
    uint32_t hash = v2gpu_hash32(0x811C9DC5u, (uint32_t)tmu);
    hash = v2gpu_hash32(hash, tm->fmt | (tm->ncc_table << 4) | (tm->mask << 8));
    hash = v2gpu_hash32(hash, pal_gen);
    for (int l = 0; l < V2_RASTER_LODS; l++)
        hash = v2gpu_hash32(hash, tm->lod_base[l]);
    hash = v2gpu_hash32(hash, tm->lod_w[0] | ((uint32_t)tm->lod_h[0] << 16));
    v2gpu_tex_t *e = NULL;
    v2gpu_tex_t *free_slot = NULL;
    v2gpu_tex_t *oldest = NULL;
    int i;
    for (i = 0; i < V2GPU_MAX_TEX; i++) {
        v2gpu_tex_t *c = &g->tex[i];
        if (!c->id) {
            if (!free_slot)
                free_slot = c;
            continue;
        }
        if (!oldest || c->last_use < oldest->last_use)
            oldest = c;
        if (c->hash != hash || !v2gpu_tex_is(c, tm, tmu, pal_gen))
            continue;
        e = c;
        break;
    }
    g->n_resolve_steps += (uint64_t)(e ? i + 1 : i);
    if (!e)
        g->n_resolve_miss++;
    if (e && lo < e->base_level) {
        // The chain must start higher than it was built: rebuild.
        v2gpu_tex_free(g, e);
        e = NULL;
    }
    if (!e) {
        if (!free_slot) {
            if (!oldest)
                return 0;
            v2gpu_tex_free(g, oldest);
            g->n_tex_evict++;
            free_slot = oldest;
        }
        e = free_slot;
        memset(e, 0, sizeof(*e));
        e->id = ++g->next_id;
        e->tmu = tmu;
        e->hash = hash;
        e->fmt = tm->fmt;
        e->ncc = tm->ncc_table;
        e->pal_gen = pal_gen;
        e->mask = tm->mask;
        e->lod_w0 = tm->lod_w[0];
        e->lod_h0 = tm->lod_h[0];
        memcpy(e->lod_base, tm->lod_base, sizeof(e->lod_base));
        e->base_level = lo;
        uint32_t levels = 9u - lo;
        uint32_t words[4] = {e->id, tm->lod_w[lo], tm->lod_h[lo], levels};
        v2gpu_close_all(g);
        if (!v2gpu_emit(g, V2GPU_R_TEX, words, 4))
            return 0;
        for (uint32_t l = lo; l <= 8u; l++)
            e->bytes += (uint32_t)tm->lod_w[l] * tm->lod_h[l] * 4u;
        g->tex_bytes += e->bytes;
        g->n_tex_create++;
        v2gpu_tex_trim(g);
    }
    e->last_use = g->frame;
    // Bring the reachable levels up to date against the page tracking.
    for (uint32_t l = lo; l <= hi; l++) {
        uint32_t len = (uint32_t)tm->lod_w[l] * tm->lod_h[l] * (tm->is8 ? 1u : 2u);
        bool stale =
            !(e->level_ok & (1u << l)) || v2gpu_range_gen(g, tmu, tm->mask, tm->lod_base[l], len) > e->level_gen[l];
        if (stale) {
            v2gpu_close_all(g);
            if (!v2gpu_tex_upload_level(g, tm, tmu, e, l))
                return 0;
        }
    }
    *base_level_out = e->base_level;
    g->bound[tmu] = e->id;
    g->memo[tmu].e = e;
    g->memo[tmu].id = e->id;
    g->memo[tmu].gen = g->gen;
    g->memo[tmu].lo = lo;
    g->memo[tmu].hi = hi;
    return e->id;
}

// ============================================================
// Draw records
// ============================================================

static inline uint32_t v2gpu_bits(float f) {
    uint32_t u;
    memcpy(&u, &f, sizeof(u));
    return u;
}

// The pipeline key: the state WebGPU bakes into a render pipeline.
static uint32_t v2gpu_pipe_key(const v2_draw_state_t *st, bool fill, bool write_color, bool write_depth) {
    uint32_t key = 0;
    if (fill) {
        if (write_depth)
            key |= V2GPU_PK_DEPTH_WRITE;
        if (write_color)
            key |= V2GPU_PK_COLOR_WRITE;
        return key;
    }
    uint32_t fbz = st->fbz, amode = st->amode;
    if (amode & 0x10u) {
        key |= V2GPU_PK_BLEND;
        key |= ((amode >> 8) & 0xFu) << V2GPU_PK_SRC_SHIFT;
        key |= ((amode >> 12) & 0xFu) << V2GPU_PK_DST_SHIFT;
    }
    if (fbz & 0x10u) {
        key |= V2GPU_PK_DEPTH_TEST;
        key |= ((fbz >> 5) & 7u) << V2GPU_PK_DFUNC_SHIFT;
    }
    if (fbz & 0x400u)
        key |= V2GPU_PK_DEPTH_WRITE;
    if (fbz & 0x200u)
        key |= V2GPU_PK_COLOR_WRITE;
    return key;
}

// The Y flip in the continuous coordinate: walker row y covers [y, y+1)
// and lands on row y_sub - y, i.e. coordinate Y maps to y_sub + 1 - Y.
static inline int32_t v2gpu_flip_h(const v2_draw_state_t *st) {
    return (int32_t)st->y_sub + 1;
}

// Fill the uniform block from the snapshot.
static void v2gpu_build_uniform(uint32_t *u, const v2_draw_state_t *st, uint32_t flags, uint32_t fill, float tw,
                                float th, const uint32_t base_level[2], const bool bound[2]) {
    memset(u, 0, V2GPU_U_BYTES);
    u[V2GPU_U_FBZ] = st->fbz;
    u[V2GPU_U_FCP] = st->fcp;
    u[V2GPU_U_AMODE] = st->amode;
    u[V2GPU_U_FOGMODE] = st->fogmode;
    u[V2GPU_U_FOGCOLOR] = st->fogcolor;
    u[V2GPU_U_COLOR0] = st->color0;
    u[V2GPU_U_COLOR1] = st->color1;
    u[V2GPU_U_ZACOLOR] = st->zacolor;
    u[V2GPU_U_CHROMAKEY] = st->chromakey;
    u[V2GPU_U_CHROMARANGE] = st->chromarange;
    u[V2GPU_U_STIPPLE] = 0; // filled by the caller from the target
    u[V2GPU_U_FLAGS] = flags;
    u[V2GPU_U_SCREEN_H] = v2gpu_bits((float)v2gpu_flip_h(st));
    u[V2GPU_U_TARGET_W] = v2gpu_bits(tw);
    u[V2GPU_U_TARGET_H] = v2gpu_bits(th);
    u[V2GPU_U_FILL] = fill;
    memcpy(&u[V2GPU_U_FOGTABLE], st->fogtable, sizeof(st->fogtable));
    for (int t = 0; t < V2_RASTER_TMUS; t++) {
        const v2_tmu_state_t *tm = &st->tmu[t];
        uint32_t *ut = &u[t == 0 ? V2GPU_U_TMU0 : V2GPU_U_TMU1];
        ut[V2GPU_UT_MODE] = tm->mode;
        ut[V2GPU_UT_TLOD] = tm->tlod;
        ut[V2GPU_UT_TREX1] = tm->trex1;
        ut[V2GPU_UT_LODMIN] = (uint32_t)tm->lodmin;
        ut[V2GPU_UT_LODMAX] = (uint32_t)tm->lodmax;
        ut[V2GPU_UT_LODBIAS] = (uint32_t)tm->lodbias;
        uint32_t tf = 0;
        if (tm->bilin_min)
            tf |= V2GPU_TF_BILIN_MIN;
        if (tm->bilin_mag)
            tf |= V2GPU_TF_BILIN_MAG;
        if (tm->clamp_s)
            tf |= V2GPU_TF_CLAMP_S;
        if (tm->clamp_t)
            tf |= V2GPU_TF_CLAMP_T;
        if (tm->persp)
            tf |= V2GPU_TF_PERSP;
        if (tm->tclampw)
            tf |= V2GPU_TF_TCLAMPW;
        if (tm->send_config)
            tf |= V2GPU_TF_SEND_CFG;
        if (tm->tsplit)
            tf |= V2GPU_TF_TSPLIT;
        if (tm->lod_odd)
            tf |= V2GPU_TF_LOD_ODD;
        if (tm->lod_pinned)
            tf |= V2GPU_TF_LOD_PINNED;
        if (bound[t])
            tf |= V2GPU_TF_BOUND;
        ut[V2GPU_UT_FLAGS] = tf;
        ut[V2GPU_UT_BASE_LEVEL] = base_level[t];
        ut[V2GPU_UT_W0] = tm->lod_w[0];
        ut[V2GPU_UT_H0] = tm->lod_h[0];
    }
}

// The uniform block of a triangle or pipeline LFB pixel drawn into `ct`
// (g->u_last): rebuilt only when the snapshot or the per-draw inputs
// changed since the last one.
static const uint32_t *v2gpu_uniform(v2_gpu_t *g, const v2_draw_state_t *st, uint32_t flags, const v2gpu_target_t *ct,
                                     const uint32_t base_level[2], const bool bound[2], uint32_t stipple) {
    const uint32_t key[7] = {
        flags, ct->w, ct->h, base_level[0], base_level[1], (uint32_t)bound[0] | ((uint32_t)bound[1] << 1), stipple};
    bool same = g->u_live;
    for (int i = 0; same && i < 7; i++)
        same = key[i] == g->u_key[i];
    if (same)
        return g->u_last;
    v2gpu_build_uniform(g->u_last, st, flags, 0, (float)ct->w, (float)ct->h, base_level, bound);
    g->u_last[V2GPU_U_STIPPLE] = stipple;
    memcpy(g->u_key, key, sizeof(key));
    g->u_live = true;
    if (++g->u_ver == 0) // 0 means "another block" in draw_u_ver
        g->u_ver = 1;
    g->n_uniform_build++;
    return g->u_last;
}

// Open a DRAW record (closing the previous one) with the given header
// and uniform block; vertices are appended by the caller.
static bool v2gpu_open_draw(v2_gpu_t *g, const v2gpu_draw_hdr_t *hdr, const uint32_t *uniform) {
    v2gpu_close_all(g);
    uint32_t max_len = 8u + (uint32_t)sizeof(v2gpu_draw_hdr_t) + V2GPU_U_BYTES + V2GPU_MAX_VERTS * V2GPU_VERTEX_BYTES;
    uint32_t at = v2gpu_reserve(g, V2GPU_R_DRAW, max_len);
    if (at == UINT32_MAX)
        return false;
    g->draw_open = true;
    g->draw_off = at;
    g->draw_hdr = *hdr;
    g->draw_hdr.n_verts = 0;
    memcpy(g->draw_uniform, uniform, V2GPU_U_BYTES);
    g->draw_u_ver = uniform == g->u_last ? g->u_ver : 0u;
    memcpy(v2gpu_payload(g, at) + sizeof(v2gpu_draw_hdr_t), uniform, V2GPU_U_BYTES);
    return true;
}

// Can `n` more vertices under this header/uniform join the open record?
static bool v2gpu_draw_matches(v2_gpu_t *g, const v2gpu_draw_hdr_t *hdr, const uint32_t *uniform, uint32_t n) {
    if (!g->draw_open || g->draw_hdr.n_verts + n > V2GPU_MAX_VERTS)
        return false;
    const v2gpu_draw_hdr_t *o = &g->draw_hdr;
    if (o->color_id != hdr->color_id || o->depth_id != hdr->depth_id || o->tex_id[0] != hdr->tex_id[0] ||
        o->tex_id[1] != hdr->tex_id[1] || o->pipe_key != hdr->pipe_key || o->sx0 != hdr->sx0 || o->sy0 != hdr->sy0 ||
        o->sx1 != hdr->sx1 || o->sy1 != hdr->sy1)
        return false;
    if (uniform == g->u_last && g->draw_u_ver == g->u_ver)
        return true; // the very block the draw was opened or last matched with
    g->n_uniform_cmp++;
    bool eq = memcmp(g->draw_uniform, uniform, V2GPU_U_BYTES) == 0;
    g->n_uniform_eq += eq;
    if (eq && uniform == g->u_last)
        g->draw_u_ver = g->u_ver;
    return eq;
}

static float *v2gpu_vertex_ptr(v2_gpu_t *g) {
    uint32_t off = (uint32_t)sizeof(v2gpu_draw_hdr_t) + V2GPU_U_BYTES + g->draw_hdr.n_verts * V2GPU_VERTEX_BYTES;
    g->draw_hdr.n_verts++;
    return (float *)(v2gpu_payload(g, g->draw_off) + off);
}

// One vertex of a triangle: the walker's iterators, evaluated in closed
// form at the vertex's real 12.4 position.  The walker gives pixel
// (x, y), sampled at its centre (x + 0.5, y + 0.5), the value
// start + d*(x - Ax_int): the plane in the continuous coordinate is
// therefore anchored half a pixel off A's truncated position, and the
// GPU's linear interpolation at the same centres reproduces it.
static void v2gpu_vertex(float *o, const voodoo2_tri_t *T, int32_t vx, int32_t vy) {
    double x = vx / 16.0, y = vy / 16.0;
    double dx = x - 0.5 - (double)(T->ax >> 4), dy = y - 0.5 - (double)(T->ay >> 4);
    o[0] = (float)x;
    o[1] = (float)y;
    o[2] = (float)(((double)T->z + (double)T->dzdx * dx + (double)T->dzdy * dy) / 4096.0);
    o[3] = (float)(((double)T->w + (double)T->dwdx * dx + (double)T->dwdy * dy) / 1073741824.0);
    o[4] = (float)(((double)T->r + (double)T->drdx * dx + (double)T->drdy * dy) / 4096.0);
    o[5] = (float)(((double)T->g + (double)T->dgdx * dx + (double)T->dgdy * dy) / 4096.0);
    o[6] = (float)(((double)T->b + (double)T->dbdx * dx + (double)T->dbdy * dy) / 4096.0);
    o[7] = (float)(((double)T->a + (double)T->dadx * dx + (double)T->dady * dy) / 4096.0);
    for (int t = 0; t < V2_RASTER_TMUS; t++) {
        o[8 + 3 * t] = (float)(((double)T->s[t] + (double)T->dsdx[t] * dx + (double)T->dsdy[t] * dy) / 262144.0);
        o[9 + 3 * t] = (float)(((double)T->t[t] + (double)T->dtdx[t] * dx + (double)T->dtdy[t] * dy) / 262144.0);
        o[10 + 3 * t] =
            (float)(((double)T->tw[t] + (double)T->dtwdx[t] * dx + (double)T->dtwdy[t] * dy) / 1073741824.0);
    }
    o[14] = 0.0f;
    o[15] = 0.0f;
}

// A vertex carrying literal iterator values (fills, LFB pixels).
static void v2gpu_vertex_flat(float *o, float x, float y, float z, float w, float r, float gg, float b, float a) {
    memset(o, 0, V2GPU_VERTEX_BYTES);
    o[0] = x;
    o[1] = y;
    o[2] = z;
    o[3] = w;
    o[4] = r;
    o[5] = gg;
    o[6] = b;
    o[7] = a;
}

// The scissor rectangle in target rows for a walker-space clip rect.
static void v2gpu_scissor(const v2_draw_state_t *st, const v2gpu_target_t *t, int32_t x0, int32_t x1, int32_t y0,
                          int32_t y1, bool flip, v2gpu_draw_hdr_t *hdr) {
    if (flip) {
        int32_t h = v2gpu_flip_h(st);
        int32_t fy0 = h - y1, fy1 = h - y0;
        y0 = fy0;
        y1 = fy1;
    }
    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    if (x1 > (int32_t)t->w)
        x1 = (int32_t)t->w;
    if (y1 > (int32_t)t->h)
        y1 = (int32_t)t->h;
    hdr->sx0 = x0;
    hdr->sy0 = y0;
    hdr->sx1 = x1 < x0 ? x0 : x1;
    hdr->sy1 = y1 < y0 ? y0 : y1;
}

// Emit a fill draw over [x0,x1) x [y0,y1) (walker coordinates when
// `flip` follows fbzMode[17], target rows otherwise).
static bool v2gpu_fill(v2_gpu_t *g, const v2_draw_state_t *st, v2gpu_target_t *ct, v2gpu_target_t *dt, int32_t x0,
                       int32_t x1, int32_t y0, int32_t y1, bool flip, uint32_t fill, bool raw565, uint32_t depth16,
                       bool write_color, bool write_depth) {
    if (x0 >= x1 || y0 >= y1)
        return true;
    // Every draw binds BOTH attachments: the shader writes frag_depth, and
    // WebGPU refuses a pipeline without a depth attachment for it (an
    // invalid pipeline poisons the whole command buffer — Quake's per-frame
    // colour clear, a fill with no depth side, once dropped every draw of
    // its submission).  What lands is decided by the write masks.
    if (!ct)
        ct = v2gpu_target_for_buffer(g, st, ((st->fbz >> 14) & 3u) > 1u ? 0u : (st->fbz >> 14) & 3u);
    if (!dt)
        dt = v2gpu_target_for_buffer(g, st, 3);
    if (!ct || !dt)
        return true;
    v2gpu_target_t *dims = ct;
    v2gpu_draw_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.color_id = ct->id;
    hdr.depth_id = dt->id;
    hdr.pipe_key = v2gpu_pipe_key(st, true, write_color, write_depth);
    hdr.sx0 = 0;
    hdr.sy0 = 0;
    hdr.sx1 = (int32_t)dims->w;
    hdr.sy1 = (int32_t)dims->h;
    uint32_t flags = V2GPU_F_FILL | (raw565 ? V2GPU_F_FILL_RAW : 0u) | (flip ? V2GPU_F_Y_FLIP : 0u);
    uint32_t uniform[V2GPU_U_WORDS];
    uint32_t base_level[2] = {0, 0};
    bool bound[2] = {false, false};
    v2gpu_build_uniform(uniform, st, flags, fill, (float)dims->w, (float)dims->h, base_level, bound);
    uniform[V2GPU_U_ZACOLOR] = (st->zacolor & 0xFFFF0000u) | (depth16 & 0xFFFFu);
    if (!v2gpu_open_draw(g, &hdr, uniform))
        return false;
    // The rectangle's pixel centres (x + 0.5, y + 0.5) lie inside the
    // quad from (x0, y0) to (x1, y1): the walker's and the GPU's sample
    // points are the same.
    float fx0 = (float)x0, fx1 = (float)x1, fy0 = (float)y0, fy1 = (float)y1;
    v2gpu_vertex_flat(v2gpu_vertex_ptr(g), fx0, fy0, 0, 0, 0, 0, 0, 0);
    v2gpu_vertex_flat(v2gpu_vertex_ptr(g), fx1, fy0, 0, 0, 0, 0, 0, 0);
    v2gpu_vertex_flat(v2gpu_vertex_ptr(g), fx0, fy1, 0, 0, 0, 0, 0, 0);
    v2gpu_vertex_flat(v2gpu_vertex_ptr(g), fx1, fy0, 0, 0, 0, 0, 0, 0);
    v2gpu_vertex_flat(v2gpu_vertex_ptr(g), fx1, fy1, 0, 0, 0, 0, 0, 0);
    v2gpu_vertex_flat(v2gpu_vertex_ptr(g), fx0, fy1, 0, 0, 0, 0, 0, 0);
    v2gpu_close_draw(g);
    // The rows the fill touched are the GPU's now.
    int32_t ry0 = y0, ry1 = y1;
    if (flip) {
        ry0 = v2gpu_flip_h(st) - y1;
        ry1 = v2gpu_flip_h(st) - y0;
    }
    if (ry0 < 0)
        ry0 = 0;
    if (write_color)
        v2gpu_rows_set(ct, (uint32_t)ry0, (uint32_t)ry1, false);
    if (write_depth)
        v2gpu_rows_set(dt, (uint32_t)ry0, (uint32_t)ry1, false);
    g->n_fills++;
    return true;
}

// ============================================================
// Fallback: the walker draws, bracketed by a readback and an upload
// ============================================================

static void v2gpu_fallback(v2_gpu_t *g, const v2_draw_state_t *st, v2_target_t *tgt, const v2_cmd_t *cmd, int reason,
                           int32_t x0, int32_t x1, int32_t y0, int32_t y1) {
    g->n_fallback[reason]++;
    bool flip = (st->fbz >> 17) & 1u;
    uint32_t draw_buf = (st->fbz >> 14) & 3u;
    if (draw_buf > 1u)
        draw_buf = 0;
    if (x0 < st->clip_x0)
        x0 = st->clip_x0;
    if (x1 > st->clip_x1)
        x1 = st->clip_x1;
    if (y0 < st->clip_y0)
        y0 = st->clip_y0;
    if (y1 > st->clip_y1)
        y1 = st->clip_y1;
    if (x0 >= x1 || y0 >= y1)
        return;
    int32_t ry0 = flip ? v2gpu_flip_h(st) - y1 : y0;
    int32_t ry1 = flip ? v2gpu_flip_h(st) - y0 : y1;
    if (ry0 < 0)
        ry0 = 0;
    v2gpu_target_t *ct = v2gpu_target_for_buffer(g, st, draw_buf);
    v2gpu_target_t *dt = v2gpu_target_for_buffer(g, st, 3);
    if (!ct || !dt)
        return;
    v2gpu_readback_rows(g, ct, (uint32_t)ry0, (uint32_t)ry1);
    v2gpu_readback_rows(g, dt, (uint32_t)ry0, (uint32_t)ry1);
    v2_raster_execute(st, tgt, cmd);
    if (st->fbz & 0x200u)
        v2gpu_upload_rect(g, ct, (uint32_t)x0, (uint32_t)x1, (uint32_t)ry0, (uint32_t)ry1);
    if (st->fbz & 0x400u)
        v2gpu_upload_rect(g, dt, (uint32_t)x0, (uint32_t)x1, (uint32_t)ry0, (uint32_t)ry1);
}

// ============================================================
// Command translation
// ============================================================

static void v2gpu_triangle(v2_gpu_t *g, const v2_draw_state_t *st, v2_target_t *tgt, const v2_cmd_t *cmd) {
    const voodoo2_tri_t *T = &cmd->u.tri;
    uint32_t fbz = st->fbz, amode = st->amode;
    int32_t minx, maxx, miny, maxy;
    v2_tri_bbox(T, &minx, &maxx, &miny, &maxy);
    int32_t bx0 = minx >> 4, bx1 = (maxx + 15) >> 4, by0 = miny >> 4, by1 = (maxy + 15) >> 4;
    // The fallbacks: a rotate-mode stipple MASK (per-pixel register order),
    // the "colour before fog" destination factor, and the zaColor depth
    // compare — none expressible on the GPU.
    int reason = -1;
    if ((fbz & 4u) && !(fbz & 0x1000u))
        reason = V2GPU_FB_STIPPLE;
    else if ((amode & 0x10u) && ((amode >> 12) & 0xFu) == 0xFu)
        reason = V2GPU_FB_DSTFOG;
    else if ((fbz & 0x10u) && (fbz & 0x100000u))
        reason = V2GPU_FB_ZACMP;
    if (reason >= 0) {
        v2gpu_fallback(g, st, tgt, cmd, reason, bx0, bx1, by0, by1);
        return;
    }
    // Orientation: a command sign that disagrees with the geometry draws
    // nothing on the walker; the GPU would draw it, so drop it here.
    int64_t area = (int64_t)(T->bx - T->ax) * (T->cy - T->ay) - (int64_t)(T->by - T->ay) * (T->cx - T->ax);
    if (area == 0 || (area < 0) != T->area_sign)
        return;
    bool flip = (fbz >> 17) & 1u;
    uint32_t draw_buf = (fbz >> 14) & 3u;
    if (draw_buf > 1u)
        draw_buf = 0;
    v2gpu_target_t *ct = v2gpu_target_for_buffer(g, st, draw_buf);
    v2gpu_target_t *dt = v2gpu_target_for_buffer(g, st, 3);
    if (!ct || !dt)
        return;
    // Textures, when the pipeline reads the chain at all.
    uint32_t tex_id[2] = {0, 0};
    uint32_t base_level[2] = {0, 0};
    bool bound[2] = {false, false};
    uint32_t flags = 0;
    if (flip)
        flags |= V2GPU_F_Y_FLIP;
    if (st->tex_on)
        flags |= V2GPU_F_TEX_ON;
    if (st->uses_tex)
        flags |= V2GPU_F_USES_TEX;
    if (st->skip_tmu1)
        flags |= V2GPU_F_SKIP_TMU1;
    if (st->tex_on && st->uses_tex) {
        for (int t = 0; t < V2_RASTER_TMUS; t++) {
            if (t == 1 && st->skip_tmu1)
                continue;
            if (st->tmu[t].send_config)
                continue; // the chain echoes a configuration word, no texels
            tex_id[t] = v2gpu_tex_resolve(g, st, t, &base_level[t]);
            if (!tex_id[t] && g->lost)
                return;
            bound[t] = tex_id[t] != 0;
        }
    }
    v2gpu_draw_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.color_id = ct->id;
    hdr.depth_id = dt->id;
    hdr.tex_id[0] = tex_id[0];
    hdr.tex_id[1] = tex_id[1];
    hdr.pipe_key = v2gpu_pipe_key(st, false, false, false);
    v2gpu_scissor(st, ct, st->clip_x0, st->clip_x1, st->clip_y0, st->clip_y1, flip, &hdr);
    // A y-flipped triangle with a horizontal edge ON a row of pixel centres ties
    // there, and the walker settles the tie in WALKER space: a "top" edge
    // (o*dx > 0, the interior at larger y) includes its row, a bottom edge
    // excludes it.  The GPU's top-left rule runs in screen space, where
    // the flip has swapped top and bottom, so it would do the opposite —
    // Quake's status bar, a flipped quad on integer rows, landed one row
    // high.  A top edge's row is added back as a one-row quad on the same
    // plane (its ends carry the corners' left/right ties); a bottom edge's
    // row is cut with the scissor — the triangle has nothing else on it.
    // Unflipped, the two rules coincide; slanted edges never differ.
    int32_t tie_y = INT32_MIN, tie_xa = 0, tie_xb = 0;
    bool tie_top = false;
    if (flip) {
        const int32_t ex[3][4] = {
            {T->ax, T->ay, T->bx, T->by},
            {T->bx, T->by, T->cx, T->cy},
            {T->cx, T->cy, T->ax, T->ay}
        };
        int64_t o = T->area_sign ? -1 : 1;
        for (int e = 0; e < 3; e++) {
            if (ex[e][1] != ex[e][3] || (ex[e][1] & 15) != 8)
                continue; // only an edge through a row of pixel centres ties
            tie_y = ex[e][1];
            tie_top = o * (int64_t)(ex[e][2] - ex[e][0]) > 0;
            tie_xa = ex[e][0] < ex[e][2] ? ex[e][0] : ex[e][2];
            tie_xb = ex[e][0] < ex[e][2] ? ex[e][2] : ex[e][0];
        }
        if (tie_y != INT32_MIN && !tie_top) {
            int32_t r = (int32_t)st->y_sub - (tie_y >> 4);
            if (hdr.sy0 <= r)
                hdr.sy0 = r + 1;
        }
    }
    bool tie_row = tie_y != INT32_MIN && tie_top;
    if (hdr.sx0 >= hdr.sx1 || hdr.sy0 >= hdr.sy1)
        return;
    const uint32_t *uniform = v2gpu_uniform(g, st, flags, ct, base_level, bound, tgt->stipple);
    if (!v2gpu_draw_matches(g, &hdr, uniform, tie_row ? 9u : 3u)) {
        if (!v2gpu_open_draw(g, &hdr, uniform))
            return;
    }
    v2gpu_vertex(v2gpu_vertex_ptr(g), T, T->ax, T->ay);
    v2gpu_vertex(v2gpu_vertex_ptr(g), T, T->bx, T->by);
    v2gpu_vertex(v2gpu_vertex_ptr(g), T, T->cx, T->cy);
    if (tie_row) {
        // Half a pixel either side of the edge: the quad's own horizontal
        // edges fall between sample rows, so only the tie row is covered.
        v2gpu_vertex(v2gpu_vertex_ptr(g), T, tie_xa, tie_y - 8);
        v2gpu_vertex(v2gpu_vertex_ptr(g), T, tie_xb, tie_y - 8);
        v2gpu_vertex(v2gpu_vertex_ptr(g), T, tie_xa, tie_y + 8);
        v2gpu_vertex(v2gpu_vertex_ptr(g), T, tie_xb, tie_y - 8);
        v2gpu_vertex(v2gpu_vertex_ptr(g), T, tie_xb, tie_y + 8);
        v2gpu_vertex(v2gpu_vertex_ptr(g), T, tie_xa, tie_y + 8);
    }
    g->n_tris++;
    // The rows the triangle can touch belong to the GPU now.
    int32_t y0 = by0 < st->clip_y0 ? st->clip_y0 : by0, y1 = by1 > st->clip_y1 ? st->clip_y1 : by1;
    if (y0 < y1) {
        int32_t ry0 = flip ? v2gpu_flip_h(st) - y1 : y0, ry1 = flip ? v2gpu_flip_h(st) - y0 : y1;
        if (ry0 < 0)
            ry0 = 0;
        if (fbz & 0x200u)
            v2gpu_rows_set(ct, (uint32_t)ry0, (uint32_t)ry1, false);
        if (fbz & 0x400u)
            v2gpu_rows_set(dt, (uint32_t)ry0, (uint32_t)ry1, false);
    }
    // The statistics counters are APPROXIMATE in GPU mode: the analytic
    // covered area, clipped by the bounding box's visible fraction; the
    // failure counters do not move.
    double pixels = (double)(area < 0 ? -area : area) / 512.0;
    double bw = (double)(bx1 - bx0), bh = (double)(by1 - by0);
    int32_t cx0 = bx0 < st->clip_x0 ? st->clip_x0 : bx0, cx1 = bx1 > st->clip_x1 ? st->clip_x1 : bx1;
    if (bw > 0 && bh > 0 && cx1 > cx0 && y1 > y0)
        pixels *= ((double)(cx1 - cx0) * (double)(y1 - y0)) / (bw * bh);
    else
        pixels = 0;
    uint32_t n = (uint32_t)(pixels + 0.5);
    tgt->pixels_in = (tgt->pixels_in + n) & 0xFFFFFFu;
    tgt->pixels_out = (tgt->pixels_out + n) & 0xFFFFFFu;
}

static void v2gpu_fastfill(v2_gpu_t *g, const v2_draw_state_t *st) {
    uint32_t fbz = st->fbz;
    uint32_t draw_buf = (fbz >> 14) & 3u;
    if (draw_buf > 1u)
        draw_buf = 0;
    bool wc = fbz & 0x200u, wd = fbz & 0x400u;
    if (!wc && !wd)
        return;
    v2gpu_target_t *ct = wc ? v2gpu_target_for_buffer(g, st, draw_buf) : NULL;
    v2gpu_target_t *dt = wd ? v2gpu_target_for_buffer(g, st, 3) : NULL;
    v2gpu_fill(g, st, ct, dt, st->fill_x0, st->fill_x1, st->fill_y0, st->fill_y1, (fbz >> 17) & 1u,
               st->color1 & 0xFFFFFFu, false, st->zacolor & 0xFFFFu, wc, wd);
}

// One contiguous framebuffer byte range filled with a 16-bit value:
// rows of whichever target(s) it crosses, as at most three rectangles
// per target (a partial first row, whole rows, a partial last row).
static void v2gpu_fill_range(v2_gpu_t *g, const v2_draw_state_t *st, uint32_t a0, uint32_t a1, uint16_t color) {
    for (int i = 0; i < V2GPU_MAX_TARGETS; i++) {
        v2gpu_target_t *t = &g->targets[i];
        if (!t->id)
            continue;
        uint32_t tb = t->base, te = t->base + t->h * g->geom_stride;
        uint32_t lo = a0 > tb ? a0 : tb, hi = a1 < te ? a1 : te;
        if (lo >= hi)
            continue;
        uint32_t off0 = lo - tb, off1 = hi - tb;
        uint32_t row0 = off0 / g->geom_stride, x0 = (off0 % g->geom_stride) / 2u;
        uint32_t row1 = (off1 - 1u) / g->geom_stride, x1 = ((off1 - 1u) % g->geom_stride) / 2u + 1u;
        uint32_t fill = t->is_depth ? 0u : color;
        uint32_t depth = color;
        v2gpu_target_t *ct = t->is_depth ? NULL : t;
        v2gpu_target_t *dt = t->is_depth ? t : NULL;
        if (row0 == row1) {
            v2gpu_fill(g, st, ct, dt, (int32_t)x0, (int32_t)x1, (int32_t)row0, (int32_t)row0 + 1, false, fill, true,
                       depth, !t->is_depth, t->is_depth);
            continue;
        }
        v2gpu_fill(g, st, ct, dt, (int32_t)x0, (int32_t)t->w, (int32_t)row0, (int32_t)row0 + 1, false, fill, true,
                   depth, !t->is_depth, t->is_depth);
        if (row1 > row0 + 1u)
            v2gpu_fill(g, st, ct, dt, 0, (int32_t)t->w, (int32_t)row0 + 1, (int32_t)row1, false, fill, true, depth,
                       !t->is_depth, t->is_depth);
        v2gpu_fill(g, st, ct, dt, 0, (int32_t)x1, (int32_t)row1, (int32_t)row1 + 1, false, fill, true, depth,
                   !t->is_depth, t->is_depth);
    }
}

// The SGRAM page-space fill: coalesce its page rows into contiguous
// byte ranges, then fill the targets they cross.
static void v2gpu_blt_fill(v2_gpu_t *g, const v2_draw_state_t *st, v2_target_t *tgt, const v2_cmd_t *cmd) {
    (void)tgt;
    uint32_t base = cmd->u.blt.base, x0 = cmd->u.blt.x0, y0 = cmd->u.blt.y0;
    uint32_t span = cmd->u.blt.units * 8u;
    uint32_t run0 = 0, run1 = 0;
    bool open = false;
    for (uint32_t r = 0; r < cmd->u.blt.rows; r++) {
        uint32_t a = (base + (y0 + r) * 4096u + x0 * 8u) & V2_FB_MASK;
        uint32_t b = a + span;
        if (open && a == run1) {
            run1 = b;
            continue;
        }
        if (open)
            v2gpu_fill_range(g, st, run0, run1, cmd->u.blt.color);
        run0 = a;
        run1 = b;
        open = true;
    }
    if (open)
        v2gpu_fill_range(g, st, run0, run1, cmd->u.blt.color);
}

// Append one bypass pixel (already stored in the shadow) to the open
// upload run, or start a new run.
static void v2gpu_run_pixel(v2_gpu_t *g, v2gpu_target_t *t, uint32_t x, uint32_t y, uint16_t px) {
    if (x >= t->w || y >= t->h)
        return;
    bool extend = g->run_open && g->run_tid == t->id && g->run_y == y && g->run_x + g->run_n == x &&
                  g->run_depth == t->is_depth && g->run_n < t->w;
    if (!extend) {
        v2gpu_close_all(g);
        uint32_t bpp = t->is_depth ? 2u : 4u;
        uint32_t at = v2gpu_reserve(g, V2GPU_R_UPLOAD, 8u + 20u + t->w * bpp);
        if (at == UINT32_MAX)
            return;
        g->run_open = true;
        g->run_off = at;
        g->run_tid = t->id;
        g->run_x = x;
        g->run_y = y;
        g->run_n = 0;
        g->run_depth = t->is_depth;
    }
    uint8_t *dst = v2gpu_payload(g, g->run_off) + 20u + g->run_n * (t->is_depth ? 2u : 4u);
    if (t->is_depth) {
        dst[0] = (uint8_t)px;
        dst[1] = (uint8_t)(px >> 8);
    } else {
        v2gpu_expand565(px, dst);
    }
    g->run_n++;
}

// A bypass store the walker made into the shadow at (buffer, x, y):
// mirror it onto the GPU.
static void v2gpu_mirror_store(v2_gpu_t *g, const v2_draw_state_t *st, uint32_t buffer, uint32_t x, uint32_t y) {
    v2gpu_target_t *t = v2gpu_target_for_buffer(g, st, buffer);
    if (!t)
        return;
    uint32_t at = v2_fb_addr(st, buffer, x, y);
    uint16_t px = (uint16_t)(g->tgt->fb[at] | ((uint16_t)g->tgt->fb[(at + 1u) & V2_FB_MASK] << 8));
    v2gpu_run_pixel(g, t, x, y, px);
}

static void v2gpu_lfb_pixel(v2_gpu_t *g, const v2_draw_state_t *st, v2_target_t *tgt, const v2_cmd_t *cmd) {
    if (!((st->lfbmode >> 8) & 1u)) {
        // The bypass: the walker stores the exact 5-6-5 (dithered) into
        // the shadow; the same pixel goes up as an upload run.
        v2_raster_execute(st, tgt, cmd);
        if (cmd->u.lfb.write_color)
            v2gpu_mirror_store(g, st, cmd->u.lfb.buffer, cmd->u.lfb.x, cmd->u.lfb.y);
        if (cmd->u.lfb.write_z)
            v2gpu_mirror_store(g, st, 3u, cmd->u.lfb.x, cmd->u.lfb.y);
        return;
    }
    // Pipeline-processed: one pixel through the shader, as a 1x1 quad
    // whose vertices carry the pixel's iterator values (V2 p.51-52).
    // The colour buffer is lfbMode's write buffer, as the walker's.
    uint32_t fbz = st->fbz;
    uint32_t draw_buf = cmd->u.lfb.buffer > 1u ? 0u : cmd->u.lfb.buffer;
    bool flip = (fbz >> 17) & 1u;
    v2gpu_target_t *ct = v2gpu_target_for_buffer(g, st, draw_buf);
    v2gpu_target_t *dt = v2gpu_target_for_buffer(g, st, 3);
    if (!ct || !dt)
        return;
    v2gpu_draw_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.color_id = ct->id;
    hdr.depth_id = dt->id;
    hdr.pipe_key = v2gpu_pipe_key(st, false, false, false);
    v2gpu_scissor(st, ct, st->clip_x0, st->clip_x1, st->clip_y0, st->clip_y1, flip, &hdr);
    if (hdr.sx0 >= hdr.sx1 || hdr.sy0 >= hdr.sy1)
        return;
    uint32_t flags = V2GPU_F_LFB_PIXEL | (flip ? V2GPU_F_Y_FLIP : 0u);
    uint32_t base_level[2] = {0, 0};
    bool bound[2] = {false, false};
    const uint32_t *uniform = v2gpu_uniform(g, st, flags, ct, base_level, bound, tgt->stipple);
    uint16_t z16 = cmd->u.lfb.has_z ? cmd->u.lfb.z : (uint16_t)(st->zacolor & 0xFFFFu);
    uint16_t wsrc = (st->lfbmode & 0x4000u) ? (uint16_t)(st->zacolor & 0xFFFFu) : z16;
    float z = (float)z16, w = (float)((int64_t)wsrc << 14) / 1073741824.0f;
    float x = (float)cmd->u.lfb.x, y = (float)cmd->u.lfb.y;
    float r = (float)cmd->u.lfb.r, gg = (float)cmd->u.lfb.g, b = (float)cmd->u.lfb.b, a = (float)cmd->u.lfb.a;
    if (!v2gpu_draw_matches(g, &hdr, uniform, 6)) {
        if (!v2gpu_open_draw(g, &hdr, uniform))
            return;
    }
    v2gpu_vertex_flat(v2gpu_vertex_ptr(g), x, y, z, w, r, gg, b, a);
    v2gpu_vertex_flat(v2gpu_vertex_ptr(g), x + 1.0f, y, z, w, r, gg, b, a);
    v2gpu_vertex_flat(v2gpu_vertex_ptr(g), x, y + 1.0f, z, w, r, gg, b, a);
    v2gpu_vertex_flat(v2gpu_vertex_ptr(g), x + 1.0f, y, z, w, r, gg, b, a);
    v2gpu_vertex_flat(v2gpu_vertex_ptr(g), x + 1.0f, y + 1.0f, z, w, r, gg, b, a);
    v2gpu_vertex_flat(v2gpu_vertex_ptr(g), x, y + 1.0f, z, w, r, gg, b, a);
    int32_t py = flip ? (int32_t)st->y_sub - (int32_t)cmd->u.lfb.y : (int32_t)cmd->u.lfb.y;
    if (py >= 0) {
        if (fbz & 0x200u)
            v2gpu_rows_set(ct, (uint32_t)py, (uint32_t)py + 1u, false);
        if (fbz & 0x400u)
            v2gpu_rows_set(dt, (uint32_t)py, (uint32_t)py + 1u, false);
    }
    g->n_lfb_pipe++;
    tgt->pixels_in = (tgt->pixels_in + 1u) & 0xFFFFFFu;
    tgt->pixels_out = (tgt->pixels_out + 1u) & 0xFFFFFFu;
}

// A vblank while driving: present the displayed buffer, tick the
// frame clock, and re-engage after a quiet spell if a storm dropped
// the GPU.
static void v2gpu_present(v2_gpu_t *g, const v2_draw_state_t *st, uint32_t fb_base) {
    g->frame++;
    g->bands_this_frame = 0;
    g->window_t0 = host_time_ms();
    if (!atomic_load(&g->engaged)) {
        if (g->want && !g->lost && ++g->quiet_frames >= V2GPU_QUIET_FRAMES) {
            g->quiet_frames = 0;
            v2gpu_engage(g, st);
        }
        return;
    }
    v2gpu_close_all(g);
    v2gpu_target_t *t = v2gpu_target_for_addr(g, fb_base);
    if (!t) {
        // Never drawn on the GPU: bring it up from the shadow (front is
        // buffer 0 after the producer's swap bookkeeping).
        for (uint32_t b = 0; b < 2u && !t; b++) {
            if (st->buf_base[b] == fb_base)
                t = v2gpu_target_for_buffer(g, st, b);
        }
        if (!t)
            return;
    }
    v2gpu_emit(g, V2GPU_R_PRESENT, &t->id, 1);
    v2gpu_publish(g);
    g->n_presents++;
}

static void v2gpu_gamma_chunk(v2_gpu_t *g, const v2_cmd_t *cmd) {
    uint32_t off = cmd->u.tex.off * 192u;
    if (off + 192u > sizeof(g->gamma))
        return;
    memcpy(g->gamma + off, cmd->u.tex.words, 192u);
    if (cmd->u.tex.off == 3u && atomic_load(&g->engaged)) {
        v2gpu_close_all(g);
        uint32_t at = v2gpu_reserve(g, V2GPU_R_GAMMA, 8u + sizeof(g->gamma));
        if (at != UINT32_MAX)
            memcpy(v2gpu_payload(g, at), g->gamma, sizeof(g->gamma));
    }
}

// A fence wants the shadow bytes [addr, addr+len): read back the rows
// of whichever targets cover them — and, for the GUEST's own reads,
// watch for a storm.  A checkpoint or a screenshot reads everything
// back once; counting those would drop the GPU every 15 seconds under
// web2's background checkpoint, and the walker frames in between would
// flash the stale scanout underneath the overlay.
static void v2gpu_readback_range(v2_gpu_t *g, uint32_t addr, uint32_t len, bool guest) {
    if (!atomic_load(&g->engaged))
        return;
    v2gpu_close_all(g);
    // The storm window is a present interval — or, when no present comes
    // (a halted scheduler, a client that never swaps), a bounded slice of
    // host time: a client reading the frame wholesale reads it in a
    // burst, never spread over a quarter second.
    double now = host_time_ms();
    if (now - g->window_t0 > V2GPU_STORM_WINDOW_MS) {
        g->bands_this_frame = 0;
        g->window_t0 = now;
    }
    uint32_t bands_before = g->bands_this_frame;
    uint32_t end = addr + len;
    for (int i = 0; i < V2GPU_MAX_TARGETS; i++) {
        v2gpu_target_t *t = &g->targets[i];
        if (!t->id)
            continue;
        uint32_t tb = t->base, te = t->base + t->h * g->geom_stride;
        uint32_t lo = addr > tb ? addr : tb, hi = end < te ? end : te;
        if (lo >= hi)
            continue;
        uint32_t y0 = (lo - tb) / g->geom_stride, y1 = (hi - 1u - tb) / g->geom_stride + 1u;
        v2gpu_readback_rows(g, t, y0, y1);
    }
    if (!guest)
        g->bands_this_frame = bands_before;
    if (g->bands_this_frame > V2GPU_STORM_BANDS) {
        // A client reading the framebuffer wholesale every frame: the
        // walker serves it better.  Come back after a quiet spell.
        g->n_storm++;
        g->quiet_frames = 0;
        LOG(2, "webgpu: readback storm (%u bands this frame) — disengaging", g->bands_this_frame);
        v2gpu_disengage(g, false);
    }
}

// ============================================================
// The public face
// ============================================================

void v2_gpu_execute(v2_gpu_t *g, const v2_draw_state_t *st, v2_target_t *tgt, const v2_cmd_t *cmd) {
    bool on = atomic_load(&g->engaged) != 0;
    if (cmd->state != g->cmd_slot) { // another snapshot: the last uniform block is no longer known to match it
        g->cmd_slot = cmd->state;
        g->u_live = false;
    }
    switch ((v2_cmd_kind_t)cmd->kind) {
    // The draws.  A translation that cannot complete has lost the device
    // (every other "cannot translate" exit is closed by the geometry key);
    // the GPU then owns nothing and the shadow is the only framebuffer, so
    // the command in hand is replayed on the walker rather than dropped.
    case V2_CMD_TRIANGLE:
        if (on && v2gpu_check_geometry(g, st)) {
            v2gpu_triangle(g, st, tgt, cmd);
            if (g->lost)
                v2_raster_execute(st, tgt, cmd);
        } else {
            v2_raster_execute(st, tgt, cmd);
        }
        return;
    case V2_CMD_FASTFILL:
        if (on && v2gpu_check_geometry(g, st)) {
            v2gpu_fastfill(g, st);
            if (g->lost)
                v2_raster_execute(st, tgt, cmd);
        } else {
            v2_raster_execute(st, tgt, cmd);
        }
        return;
    case V2_CMD_LFB_SPAN:
        // A packet-5 LFB run: each pixel through the LFB-pixel path.
        for (uint32_t i = 0; i < cmd->u.span.n; i++) {
            v2_cmd_t px;
            v2_lfb_span_pixel(cmd, i, &px);
            v2_gpu_execute(g, st, tgt, &px);
        }
        return;
    case V2_CMD_LFB_PIXEL:
        if (on && v2gpu_check_geometry(g, st)) {
            v2gpu_lfb_pixel(g, st, tgt, cmd);
            if (g->lost) // (a bypass store replays idempotently)
                v2_raster_execute(st, tgt, cmd);
        } else {
            v2_raster_execute(st, tgt, cmd);
        }
        return;
    case V2_CMD_FB_STORE16:
        v2_raster_execute(st, tgt, cmd);
        if (on && v2gpu_check_geometry(g, st))
            v2gpu_mirror_store(g, st, cmd->u.store.buffer, cmd->u.store.x, cmd->u.store.y);
        return;
    case V2_CMD_BLT_FILL:
        // The memset always lands in the shadow too: bytes of the fill
        // outside the live targets (rows past the screen, the third
        // colour buffer, off-screen memory) exist nowhere else, and over
        // the targets it is harmless — the rows become the GPU's.
        v2_raster_execute(st, tgt, cmd);
        if (on && v2gpu_check_geometry(g, st))
            v2gpu_blt_fill(g, st, tgt, cmd);
        return;
    case V2_CMD_TEX_WRITE:
        v2_raster_execute(st, tgt, cmd);
        if (on)
            v2gpu_mark_tex_write(g, st, cmd);
        return;
    case V2_CMD_PALETTE:
    case V2_CMD_NCC:
    case V2_CMD_STAT_CLEAR:
    case V2_CMD_STIPPLE:
        v2_raster_execute(st, tgt, cmd);
        return;
    case V2_CMD_GPU_ENGAGE:
        g->want = cmd->u.gpu.flags & 1u;
        if (g->want && !on && !g->lost)
            v2gpu_engage(g, st);
        else if (!g->want && on)
            v2gpu_disengage(g, !(cmd->u.gpu.flags & 2u));
        return;
    case V2_CMD_GPU_PRESENT:
        v2gpu_present(g, st, cmd->u.gpu.addr);
        return;
    case V2_CMD_GPU_GAMMA:
        v2gpu_gamma_chunk(g, cmd);
        return;
    case V2_CMD_GPU_READBACK:
        v2gpu_readback_range(g, cmd->u.gpu.addr, cmd->u.gpu.len, (cmd->u.gpu.flags & 1u) != 0);
        return;
    }
}

void v2_gpu_idle(v2_gpu_t *g) {
    if (!atomic_load(&g->engaged))
        return;
    v2gpu_close_all(g);
    v2gpu_publish(g);
}

bool v2_gpu_engaged(const v2_gpu_t *g) {
    return g && atomic_load(&g->engaged) != 0;
}

const char *v2_gpu_stats(v2_gpu_t *g, char *buf, size_t n) {
    if (!g) {
        if (n)
            buf[0] = 0;
        return buf;
    }
    uint32_t live = 0;
    for (int i = 0; i < V2GPU_MAX_TEX; i++)
        live += g->tex[i].id != 0;
    snprintf(
        buf, n,
        "engaged=%d lost=%d engages=%llu disengages=%llu storms=%llu resyncs=%llu tris=%llu draws=%llu "
        "fills=%llu lfb_runs=%llu lfb_pipe=%llu presents=%llu readback_bands=%llu readback_rows=%llu "
        "tex_create=%llu tex_upload=%llu tex_upload_bytes=%llu tex_evict=%llu tex_bytes=%llu "
        "fallback_stipple=%llu fallback_dstfog=%llu fallback_zacmp=%llu gpu_frames=%u gpu_draws=%u "
        "gpu_flushes=%u gpu_pipelines=%u gpu_readbacks=%u resolves=%llu resolve_memo=%llu "
        "resolve_steps=%llu resolve_miss=%llu resolve_pages=%llu uniform_build=%llu uniform_cmp=%llu uniform_eq=%llu "
        "tex_live=%u",
        atomic_load(&g->engaged), g->lost ? 1 : 0, (unsigned long long)g->n_engage, (unsigned long long)g->n_disengage,
        (unsigned long long)g->n_storm, (unsigned long long)g->n_resync, (unsigned long long)g->n_tris,
        (unsigned long long)g->n_draws, (unsigned long long)g->n_fills, (unsigned long long)g->n_lfb_runs,
        (unsigned long long)g->n_lfb_pipe, (unsigned long long)g->n_presents, (unsigned long long)g->n_readback_bands,
        (unsigned long long)g->n_readback_rows, (unsigned long long)g->n_tex_create,
        (unsigned long long)g->n_tex_upload, (unsigned long long)g->n_tex_upload_bytes,
        (unsigned long long)g->n_tex_evict, (unsigned long long)g->tex_bytes,
        (unsigned long long)g->n_fallback[V2GPU_FB_STIPPLE], (unsigned long long)g->n_fallback[V2GPU_FB_DSTFOG],
        (unsigned long long)g->n_fallback[V2GPU_FB_ZACMP], g->ctrl ? v2gpu_load(g, V2GPU_C_STAT_FRAMES) : 0u,
        g->ctrl ? v2gpu_load(g, V2GPU_C_STAT_DRAWS) : 0u, g->ctrl ? v2gpu_load(g, V2GPU_C_STAT_FLUSHES) : 0u,
        g->ctrl ? v2gpu_load(g, V2GPU_C_STAT_PIPELINES) : 0u, g->ctrl ? v2gpu_load(g, V2GPU_C_STAT_READBACKS) : 0u,
        (unsigned long long)g->n_resolve, (unsigned long long)g->n_resolve_memo, (unsigned long long)g->n_resolve_steps,
        (unsigned long long)g->n_resolve_miss, (unsigned long long)g->n_resolve_pages,
        (unsigned long long)g->n_uniform_build, (unsigned long long)g->n_uniform_cmp,
        (unsigned long long)g->n_uniform_eq, live);
    return buf;
}

// ============================================================
// Lifetime
// ============================================================

v2_gpu_t *v2_gpu_create(v2_target_t *tgt) {
    if (!platform_gpu_available()) {
        LOG(1, "raster=webgpu: no WebGPU transport on this host — using the thread backend");
        return NULL;
    }
    v2_gpu_t *g = (v2_gpu_t *)calloc(1, sizeof(*g));
    if (!g)
        return NULL;
    g->tgt = tgt;
    g->cmd_slot = UINT32_MAX; // no command yet
    g->tex = (v2gpu_tex_t *)calloc(V2GPU_MAX_TEX, sizeof(v2gpu_tex_t));
    for (int t = 0; t < V2_RASTER_TMUS; t++)
        g->page_gen[t] = (uint32_t *)calloc(V2GPU_MAX_PAGES, sizeof(uint32_t));
    uint32_t ctrl_bytes = V2GPU_CTRL_WORDS * 4u;
    uint32_t ring_size = V2GPU_RING_BYTES;
    g->rb_size = V2GPU_RB_BYTES;
    g->region_bytes = 64u + ctrl_bytes + ring_size + g->rb_size;
    g->region = (uint8_t *)calloc(1, g->region_bytes);
    if (!g->tex || !g->page_gen[0] || !g->page_gen[1] || !g->region) {
        v2_gpu_destroy(g);
        return NULL;
    }
    // 64-byte align the control block inside the allocation.
    uintptr_t base = ((uintptr_t)g->region + 63u) & ~(uintptr_t)63u;
    g->ctrl = (volatile uint32_t *)base;
    mbx_ring_init(&g->ring, g->ctrl, V2GPU_C_HEAD, V2GPU_C_TAIL, (uint8_t *)(base + ctrl_bytes), ring_size);
    g->rb = g->ring.buf + ring_size;
    for (int i = 0; i < V2GPU_CTRL_WORDS; i++)
        g->ctrl[i] = 0;
    g->ctrl[V2GPU_C_MAGIC] = V2GPU_MAGIC;
    g->ctrl[V2GPU_C_VERSION] = V2GPU_PROTOCOL_VERSION;
    g->ctrl[V2GPU_C_RING_OFF] = ctrl_bytes;
    g->ctrl[V2GPU_C_RING_SIZE] = ring_size;
    g->ctrl[V2GPU_C_RB_OFF] = ctrl_bytes + ring_size;
    g->ctrl[V2GPU_C_RB_SIZE] = g->rb_size;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (!platform_gpu_attach((void *)g->ctrl, ctrl_bytes + ring_size + g->rb_size)) {
        LOG(0, "raster=webgpu: the host refused to attach a GPU worker — using the thread backend");
        v2_gpu_destroy(g);
        return NULL;
    }
    double t0 = host_time_ms();
    while (v2gpu_load(g, V2GPU_C_STATUS) != V2GPU_STATUS_ATTACHED) {
        if (host_time_ms() - t0 >= (double)V2GPU_ATTACH_MS) {
            LOG(0, "raster=webgpu: the GPU worker did not attach within %u ms — using the thread backend",
                V2GPU_ATTACH_MS);
            platform_gpu_detach((void *)g->ctrl);
            v2_gpu_destroy(g);
            return NULL;
        }
        platform_wait(&g->ctrl[V2GPU_C_STATUS], V2GPU_STATUS_DETACHED, 20);
        platform_gpu_keepalive(); // the page's stall watch: busy, not dead
    }
    g->attached = true;
    LOG(2, "raster=webgpu: GPU worker attached (op ring %u KB)", g->ring.size >> 10);
    return g;
}

void v2_gpu_destroy(v2_gpu_t *g) {
    if (!g)
        return;
    if (g->attached && !g->lost) {
        v2gpu_close_all(g);
        uint32_t seq = ++g->seq;
        v2gpu_store(g, V2GPU_C_REQ, seq);
        v2gpu_emit(g, V2GPU_R_SHUTDOWN, &seq, 1);
        v2gpu_wait_ack(g, seq);
    }
    if (g->attached)
        platform_gpu_detach((void *)g->ctrl);
    free(g->region);
    free(g->tex);
    for (int t = 0; t < V2_RASTER_TMUS; t++)
        free(g->page_gen[t]);
    free(g);
}
