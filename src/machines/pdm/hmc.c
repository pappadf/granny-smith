// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// hmc.c
// HMC ("High-speed Memory Controller") — the PDM memory controller.  One
// software-visible register: a 35-bit configuration accessed bit-serially
// through the AMIC-decoded window at $50F40000 (byte write to +8 resets the
// bit pointer; each byte access to +0 moves one bit, LSB first).  Plus the
// software-visible consequences this model honors:
//
//   - RAM bank windows with probe semantics: undersized banks alias (wrap)
//     within their decode window, empty banks read nothing back, and the
//     6100's SIMM banks MOVE when the SIMM_BANK_SIZE code is written
//     (contiguous after motherboard RAM); 7100/8100 banks are fixed.
//   - the wait-state bit (bit 8) that HWInit's bus-ratio measurement
//     toggles: while set, physical page 0 takes a slow path that charges
//     extra bus cycles per access, so the measured delta yields the real
//     machine's CPU:bus ratio.
//   - the machine-ID register at $5FFFFFFC (byte-readable; a 32-bit read
//     must NOT show the $A55A signature — the ROM's long-probe has to fail),
//     the shared CPU-ID page (cpuid_page.h) that pdm.c installs.
//
// Everything else (DRAM timing fields, refresh divider, L2 controls) is
// store-and-readback: no L2 is modeled, which is fully self-consistent with
// every ROM path (the cache-size sense bits 0-1 read 0 = "no cache SIMM",
// so POST skips the L2 test with the "Lisa" marker).
//
// Register truth: Apple, "Power Macintosh Computers" Developer Note (1994)
// and the shipping 1994-03 ROM's hardware-init sequence.

#include "pdm.h"

#include "log.h"

#include "machine_build.h"
#include "ppc.h"

#include <stdlib.h>
#include <string.h>

LOG_CLASS(hmc);

// Config bit assignments (bit N = Nth bit shifted, LSB first; masks on the
// low 32-bit word)
#define HMC_TIMING    0x0000FFFCu // bits 2-15: DRAM timing field
#define HMC_L2_DIAG   0x02000000u // bit 25: cache test window redirect
#define HMC_SIMM_SIZE 0x60000000u // bits 29-30: SIMM bank size code (6100)
#define HMC_MB_4MB    0x80000000u // bit 31: motherboard bank is 4 MB

// ============================================================
// Bank inventory: carve the machine's RAM into motherboard + SIMM banks
// ============================================================
// 8 MB soldered on every model; the remainder splits into banks of the
// sizes the ROM accepts ({2, 8, 32} MB — 128 MB configs are beyond every
// profile's ram_max), largest first, bank n >= bank n+1 as the ROM
// requires.  Host storage is contiguous: motherboard at offset 0, banks
// following in order.

static void pdm_hmc_wait_state_changed(pdm_hmc_t *h);

// The HMC at power-on: its banks from the installed RAM (`ram` bytes).
static void hmc_init(pdm_hmc_t *h, uint32_t ram) {
    const pdm_board_desc_t *bd = h->desc;

    memset(h, 0, PDM_HMC_SAVED);
    h->wait_state = true; // power-on: DRAM timing field zero = slow
    h->mb_size = ram < 0x800000u ? ram : 0x800000u;
    uint32_t rest = ram - h->mb_size;
    uint32_t off = h->mb_size;
    static const uint32_t sizes[] = {0x2000000u, 0x800000u, 0x200000u}; // 32/8/2 MB
    for (int b = 0; b < bd->bank_count && rest > 0; b++) {
        for (unsigned s = 0; s < 3; s++) {
            if (rest >= sizes[s]) {
                h->bank_size[b] = sizes[s];
                h->bank_host_off[b] = off;
                off += sizes[s];
                rest -= sizes[s];
                break;
            }
        }
    }
    if (rest)
        LOG(0, "RAM size $%X does not decompose into PDM banks; $%X unmapped", ram, rest);
}

// ============================================================
// RAM decode
// ============================================================

// The DRAM decode space, $00000000-$3FFFFFFF: everything the HMC decodes.
#define HMC_DECODE_TOP 0x40000000u

// One bank window: [base, base + window) shows `size` bytes of host RAM from
// `host_off`, wrapping so undersized banks alias -- the sizing probe depends
// on finding the aliases.
typedef struct {
    uint32_t base, window, host_off, size;
} hmc_window_t;

// Most windows a configuration places: the motherboard bank and one per bank
#define HMC_WINDOWS_MAX (1 + PDM_MAX_BANKS)

// The windows the configuration places, in decode priority (a later window
// wins where two meet), at most HMC_WINDOWS_MAX.  Returns how many.
static int hmc_windows(const pdm_hmc_t *h, hmc_window_t *w) {
    const pdm_board_desc_t *bd = h->desc;
    int n = 0;
    // Motherboard bank at 0: 8 MB window, 4 MB parts alias twice.
    uint32_t mb_decode = (h->cfg_lo & HMC_MB_4MB) ? 0x400000u : 0x800000u;
    w[n++] = (hmc_window_t){0, 0x800000u, 0, h->mb_size < mb_decode ? h->mb_size : mb_decode};
    if (bd->bank_layout == PDM_BANKS_FIXED) {
        // 7100/8100: bank n in its fixed 32 MB window at $01000000 +
        // n*$04000000, independent of the config.
        for (int b = 0; b < bd->bank_count && b < PDM_MAX_BANKS; b++)
            w[n++] = (hmc_window_t){0x01000000u + (uint32_t)b * 0x04000000u, 0x02000000u, h->bank_host_off[b],
                                    h->bank_size[b]};
        return n;
    }
    // 6100: placement is a pure function of the SIMM_BANK_SIZE code.
    uint32_t code = (h->cfg_lo & HMC_SIMM_SIZE) >> 29;
    if (code == 0) {
        // Reset map ("128 MB banks"): bank 1 decodes from the motherboard
        // top up to bank 2's window at $08000000, and again in its 128 MB
        // probe window at $10000000; bank 2 at $08000000.  Code 0 is also
        // the configured state when bank 2 is empty: the ROM then records
        // bank 1 at the motherboard top (any size up to 120 MB = $08000000
        // - 8 MB), so that is where it must be.
        w[n++] = (hmc_window_t){0x800000u, 0x08000000u - 0x800000u, h->bank_host_off[0], h->bank_size[0]};
        w[n++] = (hmc_window_t){0x10000000u, 0x08000000u, h->bank_host_off[0], h->bank_size[0]};
        w[n++] = (hmc_window_t){0x08000000u, 0x08000000u, h->bank_host_off[1], h->bank_size[1]};
    } else {
        // Sized: banks contiguous after motherboard RAM, each with a
        // bank-size decode window.
        uint32_t bank_decode = 0x200000u << (2 * (code - 1)); // 2/8/32 MB
        uint32_t base = 0x800000u; // motherboard top (8 MB model)
        for (int b = 0; b < 2; b++) {
            w[n++] = (hmc_window_t){base, bank_decode, h->bank_host_off[b], h->bank_size[b]};
            base += bank_decode;
        }
    }
    return n;
}

// The DRAM decode for one page (the claim's resolve): physical page 0 is
// the wait-state device while the timing field is zero; otherwise the bank
// window that covers the page, or nothing -- unmapped pages read 0 (outside
// the bus-error range), so empty windows fail the probe's signature compare
// (the "empty banks must not echo" requirement).
static void hmc_resolve(void *owner, uint32_t page, decode_side_t *rd, decode_side_t *wr) {
    pdm_hmc_t *h = owner;
    if (page == 0 && h->wait_state) {
        *rd = *wr = (decode_side_t){.kind = DECODE_DEVICE, .dev = &h->wait_interface, .dev_context = h};
        return;
    }
    hmc_window_t w[HMC_WINDOWS_MAX];
    int n = hmc_windows(h, w);
    uint32_t a = page << MEM_PAGE_SHIFT;
    uint8_t *host = NULL;
    for (int i = 0; i < n; i++)
        if (w[i].size && a >= w[i].base && a - w[i].base < w[i].window)
            host = ram_native_pointer(h->map, 0) + w[i].host_off + ((a - w[i].base) % w[i].size);
    if (host)
        *rd = *wr = (decode_side_t){.kind = DECODE_HOST, .host = host};
    else
        *rd = *wr = (decode_side_t){.kind = DECODE_EMPTY};
}

// The DRAM decode follows the configuration: at power-on, after a config
// write changes the placement-relevant fields (a load marks it stale: hmc_life_load).
static void hmc_remap(pdm_hmc_t *h) {
    if (h->desc->bank_layout != PDM_BANKS_FIXED)
        h->active_code = (h->cfg_lo & HMC_SIMM_SIZE) >> 29;
    memory_decode_changed(h->map, 0, HMC_DECODE_TOP);
}

void pdm_hmc_reset(pdm_hmc_t *h) {
    h->cfg_lo = 0;
    h->cfg_hi = 0;
    h->bit_ptr = 0;
    h->wait_state = true; // timing field zero = slow, as at power-on
    hmc_remap(h);
}

// ============================================================
// Wait-state slow path for the bus-ratio measurement
// ============================================================
// While the DRAM timing field (bits 2-15) is all zero — the power-on state
// and the ROM's $00090000 test pattern — physical page 0 is remapped to
// this device interface: accesses still hit RAM, but each one charges the
// board's wait-state penalty through the phantom-instruction channel.
// HWInit times its 1024x4 `lwz` loop once in this state and once with a
// timing bit set ($00090100), and the delta over its add-loop timebase is
// exactly the per-load penalty — the CPU:bus ratio.  (The ROM's subtract
// order proves the zero-field run is the SLOW one; every production
// timing value leaves the field non-zero, so configured machines never
// see the penalty.)

static uint8_t *pdm_wait_ram(void *ctx) {
    return ram_native_pointer(((pdm_hmc_t *)ctx)->map, 0);
}

// The board's wait-state penalty, charged per access.
static void wait_penalty(void *ctx) {
    memory_io_penalty(((pdm_hmc_t *)ctx)->desc->wait_state_penalty);
}

static uint8_t wait_read8(void *ctx, uint32_t offset) {
    wait_penalty(ctx);
    return pdm_wait_ram(ctx)[offset];
}

static uint16_t wait_read16(void *ctx, uint32_t offset) {
    wait_penalty(ctx);
    return LOAD_BE16(pdm_wait_ram(ctx) + offset);
}

// An inspection reads the RAM without charging the wait state (which only
// ever applies inside a sprint, but a debugger can read from one).
static uint8_t wait_peek8(void *ctx, uint32_t offset) {
    return pdm_wait_ram(ctx)[offset];
}
static uint16_t wait_peek16(void *ctx, uint32_t offset) {
    return LOAD_BE16(pdm_wait_ram(ctx) + offset);
}
static uint32_t wait_peek32(void *ctx, uint32_t offset) {
    return LOAD_BE32(pdm_wait_ram(ctx) + offset);
}

static uint32_t wait_read32(void *ctx, uint32_t offset) {
    wait_penalty(ctx);
    return LOAD_BE32(pdm_wait_ram(ctx) + offset);
}

static void wait_write8(void *ctx, uint32_t offset, uint8_t v) {
    wait_penalty(ctx);
    pdm_wait_ram(ctx)[offset] = v;
}

static void wait_write16(void *ctx, uint32_t offset, uint16_t v) {
    wait_penalty(ctx);
    STORE_BE16(pdm_wait_ram(ctx) + offset, v);
}

static void wait_write32(void *ctx, uint32_t offset, uint32_t v) {
    wait_penalty(ctx);
    STORE_BE32(pdm_wait_ram(ctx) + offset, v);
}

// Physical page 0 changes between RAM and the wait-state device.
static void pdm_hmc_wait_state_changed(pdm_hmc_t *h) {
    // the claim reads hmc.wait_state
    memory_decode_changed(h->map, 0, MEM_PAGE_SIZE);
}

// Claim the DRAM decode space at construction; the wait-state device is
// fixed, and the claim answers whether page 0 is it.
static void hmc_claim(pdm_hmc_t *h) {
    h->wait_interface.read_uint8 = wait_read8;
    h->wait_interface.read_uint16 = wait_read16;
    h->wait_interface.read_uint32 = wait_read32;
    h->wait_interface.write_uint8 = wait_write8;
    h->wait_interface.write_uint16 = wait_write16;
    h->wait_interface.write_uint32 = wait_write32;
    h->wait_interface.peek_uint8 = wait_peek8;
    h->wait_interface.peek_uint16 = wait_peek16;
    h->wait_interface.peek_uint32 = wait_peek32;
    memory_claim(
        h->map,
        &(decode_claim_t){
            .owner = h, .base = 0, .size = HMC_DECODE_TOP, .level = 1, .resolve = hmc_resolve, .name = "HMC DRAM"});
}

// ============================================================
// The serial config port
// ============================================================

// Read/write one bit at the current pointer; the pointer auto-increments.
// Per-bit immediate commit: nothing in the ROM distinguishes immediate vs
// latch-on-35th, and its failure path does read-modify-write of the whole
// register, so a partial write must leave the untouched bits intact.
static void hmc_shift_in(pdm_hmc_t *h, uint32_t bit) {
    uint32_t n = h->bit_ptr;
    if (n >= 35)
        return; // extra accesses past the register fall off the end
    uint32_t old_lo = h->cfg_lo;
    bool old_wait = h->wait_state;
    if (n < 32)
        h->cfg_lo = (h->cfg_lo & ~(1u << n)) | (bit << n);
    else
        h->cfg_hi = (h->cfg_hi & ~(1u << (n - 32))) | (bit << (n - 32));
    h->bit_ptr = n + 1;

    // Bit 33 selects the scanout base: set = physical 0 (the ROM's and Mac
    // OS's constant state), clear = $100000 (MkLinux's VPDM_PHYSADDR — and
    // Copland's, whose kernel owns physical 0 for its vector page); AMIC
    // has no framebuffer-base register.
    if (n == 33) {
        LOG(2, "video base bit <- %u (scan from $%X)", bit, bit ? 0u : 0x100000u);
        pdm_video_update(h->video); // scan base moves with the bit (ariel.c)
    }

    // Derived consequences, applied only when the relevant field changed
    if ((old_lo ^ h->cfg_lo) & (HMC_SIMM_SIZE | HMC_MB_4MB)) {
        LOG(2, "config remap: lo=$%08X hi=$%X", h->cfg_lo, h->cfg_hi);
        hmc_remap(h);
    }
    h->wait_state = (h->cfg_lo & HMC_TIMING) == 0;
    if (h->wait_state != old_wait) {
        LOG(2, "wait state %d (timing field $%04X)", h->wait_state, h->cfg_lo & HMC_TIMING);
        pdm_hmc_wait_state_changed(h);
    }
}

// The next configuration bit; the guest's read advances the bit pointer, an
// inspection (`peek`) does not.
static uint32_t hmc_shift_out(pdm_hmc_t *h, bool peek) {
    uint32_t n = h->bit_ptr;
    if (n >= 35)
        return 0;
    if (!peek)
        h->bit_ptr = n + 1;
    // Bits 0-1 read back the cache-SIMM size-sense pins: no L2 modeled, so
    // both read 0 ("no cache SIMM") regardless of what was written.
    if (n < 2)
        return 0;
    if (n < 32)
        return (h->cfg_lo >> n) & 1u;
    return (h->cfg_hi >> (n - 32)) & 1u;
}

uint8_t pdm_hmc_read(pdm_hmc_t *h, uint32_t offset) {
    if ((offset & 0xF) == 0)
        return (uint8_t)hmc_shift_out(h, false);
    return 0;
}

uint8_t pdm_hmc_peek(pdm_hmc_t *h, uint32_t offset) {
    if ((offset & 0xF) == 0)
        return (uint8_t)hmc_shift_out(h, true);
    return 0;
}

void pdm_hmc_write(pdm_hmc_t *h, uint32_t offset, uint8_t value) {
    if (offset & 0x8) {
        h->bit_ptr = 0; // any byte write to +8 resets the pointer
        LOG(3, "bit pointer reset");
    } else {
        hmc_shift_in(h, value & 1u);
    }
}

// ============================================================
// The object (machine_build.h)
// ============================================================

// The HMC's block is its configuration and bank inventory.  Its own decode
// follows the configuration just read, so the load marks it stale, and the
// scan base (configuration bit 33) with it.
static void hmc_life_save(void *self, checkpoint_t *cp) {
    system_write_checkpoint_data(cp, self, PDM_HMC_SAVED, "hmc");
}
static void hmc_life_load(void *self, checkpoint_t *cp) {
    pdm_hmc_t *h = self;
    system_read_checkpoint_data(cp, h, PDM_HMC_SAVED, "hmc");
    memory_decode_changed(h->map, 0, HMC_DECODE_TOP);
    pdm_video_mark_stale(h->video);
}
static const object_life_t hmc_life = {.save = hmc_life_save, .load = hmc_life_load};

// The HMC: its banks from the installed RAM, at power-on, and its claim on
// the DRAM decode space (with the decode its power-on configuration gives).
static void *hmc_construct(struct object *self, const void *params, config_t *cfg) {
    (void)self;
    (void)params;
    pdm_hmc_t *h = calloc(1, sizeof *h);
    if (!h)
        return NULL;
    h->desc = pdm_board(cfg);
    h->map = cfg->memory_map;
    hmc_init(h, memory_ram_size(cfg->memory_map));
    hmc_claim(h);
    hmc_remap(h);
    return h;
}
static void hmc_destroy(void *state, config_t *cfg) {
    (void)cfg;
    free(state);
}
static const object_build_ops_t hmc_build = {.construct = hmc_construct, .destroy = hmc_destroy};
const class_desc_t pdm_hmc_class = {
    .build = &hmc_build,
    .life = &hmc_life,
    .name = "hmc",
    .doc = "HMC, the memory controller: the bank configuration shift register and the wait state",
};
