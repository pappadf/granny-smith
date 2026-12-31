// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// cirrus54m30.c
// The Cirrus Logic 54M30 — the Apple Network Server's on-board video, and
// the first REAL PCI framebuffer for an Old World Power Macintosh in this
// repository.  Not a Control/Valkyrie-style framebuffer hung off the memory
// controller: a discrete PCI SVGA part on Bandit 1 at IDSEL 15, with a
// standard VGA connector and DDC-2 rather than Apple's DA-15.
//
// Identity is settled three ways: the production ROM's own `54m30-config`
// word; the Alpine family technical reference manual, whose PCI ID reset
// value is `00A0h 1013h`; and AIX 4.1.5's driver fileset
// `devices.pci.pci1013+a0` ("Cirrus Graphics Adapter Software", driver
// `cirrusdd`, config method `cfgcirrus`), whose ODM PdDv record reads
// `devid = "pci1013,a0"`.  The die is a GD5430/5440-family part — the 1 MB
// framebuffer and the 1024x768 ceiling both fit the lower-end member, and
// the register map is family-wide either way.
//
// THE ENDIANNESS TRAP, and the gift inside it.  Apple:
//
// > "This controller implements only a little-endian window into the
// >  packed-pixel frame buffer, hence Big Endian operating systems are
// >  limited to 8 bits per pixel unless low-level transformation routines
// >  are written."
//
// At 8 bpp each pixel is ONE BYTE, so byte order does not matter, and the
// advertised 1024x768x8 maximum is a byte-order ceiling rather than a
// memory one (1 MB holds that with room to spare).  AIX drove the part at
// 8 bpp as its console framebuffer.  So the initial goal needs no new
// pixel format at all; deeper colour needs a little-endian framebuffer
// window in display_t and is a separate piece of work.
//
// NO EXPANSION ROM, AND NO INTERRUPT.  Unlike the Mach64 GX, this card's
// Open Firmware node is built by `54m30-config` in the MAIN ROM, so there
// is no FCode PROM to provision and the expansion-ROM BAR reads zero.  (In
// another machine's PCI socket the same holds: the card brings no FCode,
// so only an OS with its own driver uses it.)  And
// Apple states plainly that the part has no interrupt line — allocating it
// a Grand Central external would corrupt the interrupt map.
//
// LITTLE ACCELERATION IN USE.  Apple was candid about why the part was
// chosen: "Pure bit-mapped mode will undoubtedly be visibly slow… Screen
// savers should be discouraged for maximum system performance."  Period
// Mac software drove it as a dumb framebuffer; the part's BitBLT engine
// (GR30-GR32 and the memory-mapped block, modelled below) serves the OSes
// that bring their own driver.
//
// Register truth: Cirrus Logic, "Alpine VGA Family CL-GD543X/4X Technical
// Reference Manual", 4th ed. (Feb 1995), §4.14-§4.20.

#include "card.h"
#include "checkpoint.h"
#include "config_space.h"
#include "display.h"
#include "display_ramdac.h"
#include "log.h"
#include "monitor_catalog.h"
#include "pci.h"
#include "scheduler.h"
#include "system.h"
#include "system_internal.h"

#include <stdlib.h>
#include <string.h>

LOG_CLASS(cirrus54m30, .role = "display");

// === PCI identity (Alpine TRM §4.14-§4.17) ==================================
#define C54M30_VENDOR_ID 0x1013u // Cirrus Logic
#define C54M30_DEVICE_ID 0x00A0u // CL-GD5430 / CL-GD5440 (and Apple's "54M30")
// "No application program should ever take any action based on the
// contents of this field" (Alpine TRM §4.17), so zero is as good as
// anything and is what a reset part reports.
#define C54M30_REVISION 0x00u
#define C54M30_CLASS    0x030000u // display / VGA-compatible / no prog. interface

// BAR geometry.  Base Address Zero is the display-memory aperture, whose
// base occupies bits 31:24 — a contiguous 16 MB block, of which the fitted
// DRAM occupies the bottom.  Base Address One is the relocatable 512-byte
// VGA I/O range ('30/'40 only), whose base occupies bits 15:10.
#define C54M30_BAR_FB  0
#define C54M30_BAR_IO  1
#define C54M30_FB_SPAN 0x01000000u // the 16 MB aperture the chip decodes
#define C54M30_IO_SPAN 0x200u // 512 relocatable I/O bytes
#define C54M30_VRAM    0x00100000u // 1 MB of fitted DRAM (Apple, HDN §2.8)
#define C54M30_REGS    0x100u // the shadowed VGA/extension register file

// The legacy VGA window, and where THIS MODEL puts it.  The part decodes it at $A0000, which
// is an address no CPU on this machine can reach across Bandit; the long comment above the
// window code says what that costs and why the top of BAR0's aperture is the answer.
#define C54M30_WIN_BASE 0x00FE0000u // the mirror's base inside the 16 MB aperture
#define C54M30_WIN_SPAN 0x00020000u // 128 KB: $A0000-$BFFFF
#define C54M30_WIN_MMIO 0x00018000u // $B8000 within it: the memory-mapped BLT registers
_Static_assert(C54M30_WIN_BASE >= C54M30_VRAM, "the mirror must sit above the fitted DRAM");
_Static_assert(C54M30_WIN_BASE + C54M30_WIN_SPAN <= C54M30_FB_SPAN, "the mirror must fit inside BAR0");

#define C54M30_CMD_DAC_SNOOP 0x0020u // PCI04[5]: enable DAC shadowing (palette snoop)

static const pci_config_decl_t c54m30_decl = {
    .vendor_id = C54M30_VENDOR_ID,
    .device_id = C54M30_DEVICE_ID,
    .revision = C54M30_REVISION,
    .class_code = C54M30_CLASS,
    .header_type = 0x00u,
    // NO INTERRUPT LINE (Apple, HDN §4.2).  interrupt_pin stays 0, so the
    // device tree carries no routed `interrupts` property for this node.
    .interrupt_pin = 0u,
    // PCI04 has only bits 0, 1 and 5 (DAC shadowing); 4:2 are reserved and
    // "the CL-GD543X/4X is never a bus master" (TRM §4.15, Appendix D8).
    .command_writable = PCI_CMD_IO_SPACE | PCI_CMD_MEM_SPACE | C54M30_CMD_DAC_SNOOP,
    .bar =
        {
              [C54M30_BAR_FB] = {.size = C54M30_FB_SPAN, .kind = PCI_BAR_MEM_PREFETCH},
              [C54M30_BAR_IO] = {.size = C54M30_IO_SPAN, .kind = PCI_BAR_IO},
              },
    // No expansion ROM: this board fits none, and Open Firmware builds the
    // node from the main ROM's own `54m30-config`.
    .rom_size = 0,
};

// === Card state =============================================================
// The three indexed register blocks, each an index port and a data port,
// plus the DAC's own palette port pair.  These are the classic VGA files;
// the Cirrus extensions live at indices above the VGA range in the same
// blocks (SR07 selects the packed-pixel depth, CR1B/CR1D extend the start
// address), which is why a flat per-block array is enough.
#define C54M30_SEQ_REGS  0x20u
#define C54M30_CRTC_REGS 0x40u
#define C54M30_GR_REGS                                                                                                 \
    0x40u // GR00-GR3F: the VGA nine plus Cirrus's extensions, the BitBLT engine's GR20-GR35 among them
#define C54M30_ATTR_REGS 0x20u

// Two registers in those blocks are not RAM, and every Alpine driver leans
// on both to decide the part is a Cirrus at all (TRM §4.4 and §4.16).
//
// SR06, "Unlock ALL Extensions": writing $12 unlocks the extension
// registers and the register then READS BACK $12; writing anything else
// locks them and it reads back $0F.  A driver's presence test is exactly
// that round trip, so a plain byte of storage here fails it.
#define C54M30_SR06_UNLOCK 0x12u
#define C54M30_SR06_LOCKED 0x0Fu
// CR27, "ID": read-only, bits 7:2 the device and 1:0 the die revision.
// $A0 is the CL-GD5430 (the GD5430/5440-family die this card carries, and
// the value that agrees with its $00A0 PCI device ID), revision 0.
#define C54M30_CR27_ID 0xA0u

// The hardware cursor (TRM 9.7-9.10, Appendix D3).  A write to SR10 (X) or
// SR11 (Y) takes the position's low three bits from bits 7:5 of the index it
// is made through, and its high eight from the data.
#define C54M30_SR_CURSOR_X     0x10u
#define C54M30_SR_CURSOR_Y     0x11u
#define C54M30_SR_CURSOR_ATTR  0x12u
#define C54M30_SR_CURSOR_SEL   0x13u
#define C54M30_CURSOR_ENABLE   0x01u // SR12[0]
#define C54M30_CURSOR_DAC      0x02u // SR12[1]: the palette ports reach the extra DAC entries
#define C54M30_CURSOR_64       0x04u // SR12[2]: 64 x 64, else 32 x 32
#define C54M30_CURSOR_PATTERNS (C54M30_VRAM - 0x4000u) // the top 16 KB of display memory
// The extra entries, by the low four index bits: cursor colours 0 and 1.
#define C54M30_XDAC_ENTRIES 16u
#define C54M30_XDAC_COLOUR0 0x0u
#define C54M30_XDAC_COLOUR1 0xFu
// SR14/SR15, "Scratch Pad 2, 3" (TRM §9.11): plain read/write, reset 0,
// reserved for the Cirrus video BIOS.  A PC's BIOS records the display
// memory in SR15 bits 3:0 (2 = 1 MB), and NT's cirrus.sys sizes its mode
// list from that field.  A Network Server has no PC BIOS, so nothing puts a
// size there unless the OS's own code does (powermac-nt-hal's mode-set
// writes 2): the model keeps the register as memory, as the part does.

// The parameters of one BLT, latched from the register file when the start bit is written.
// Laid out widest-first so the struct has no interior padding: it is checkpointed whole.
typedef struct {
    uint32_t width, height; // destination bytes per scan line, and scan lines
    uint32_t dst, src; // start addresses into display memory
    uint32_t clip; // GR2F[2:0] in bytes: destination skipped at the left of every scan line
    uint32_t pixel; // bytes a colour-expanded pixel occupies
    uint32_t fg, bg; // the expansion colours, low byte first
    uint32_t pat_base, pat_row, pat_pitch; // the 8 x 8 pattern: array, first row, row stride
    uint32_t mono_pitch; // bytes of monochrome source consumed per scan line
    int32_t dpitch, spitch; // scan-line strides
    int32_t step; // +1, or -1 when GR30[0] runs the BLT backwards
    uint8_t mode, rop, truth; // GR30, GR32, and GR32 decoded into a truth table
    uint8_t reserved;
} c54m30_blt_params_t;

// A system-to-screen BLT in flight: the engine is busy and the CPU is still delivering the
// source, one write into display memory at a time.
typedef struct {
    c54m30_blt_params_t p;
    uint32_t x, y; // how far the transfer has got, in destination bytes and scan lines
    uint32_t dst, line; // the current destination address, and where this scan line began
    uint32_t dword; // bytes taken from the current DWORD transfer
    uint32_t skip; // bytes still to be discarded at the end of a scan line
    bool active;
    uint8_t reserved[3];
} c54m30_blt_t;

typedef struct c54m30 {
    pci_device_t *dev;
    config_t *cfg;
    uint8_t *vram; // C54M30_VRAM bytes of fitted display memory
    uint8_t *compose; // the frame with the hardware cursor over it, as many bytes
    bool compose_stale; // `compose` is behind VRAM and the cursor registers
    uint8_t reg[C54M30_REGS]; // the raw I/O-space port shadow
    uint8_t seq[C54M30_SEQ_REGS]; // sequencer   ($3C4 index / $3C5 data)
    uint8_t crtc[C54M30_CRTC_REGS]; // CRTC        ($3D4 index / $3D5 data)
    uint8_t gr[C54M30_GR_REGS]; // graphics    ($3CE index / $3CF data)
    uint8_t attr[C54M30_ATTR_REGS]; // attribute   ($3C0, index/data alternating)
    uint8_t seq_index, crtc_index, gr_index, attr_index;
    bool attr_data; // the attribute port's index/data flip-flop
    ramdac_seq_t dac_seq; // the VGA DAC's separate write/read indices over one R/G/B phase
    uint8_t dac[256][3]; // the palette, as written: six bits (VGA) or eight (hidden DAC, below)
    // The Cirrus "hidden DAC register" sits behind the pel mask: four consecutive reads of
    // $3C6 and the fifth access to $3C6 reaches it instead.  Bit 1 puts the palette DAC in its
    // 8-bit mode, and NT's Cirrus display driver loads 8-bit RGB once it has -- with a 6-bit-only
    // model every grey that is a multiple of 64 (the dialog's 192, disabled text's 128) came out
    // black, and GUI Setup's pages drew as a black void with one grey button.
    uint8_t pelmask_reads; // consecutive $3C6 reads so far; any other access resets it
    uint8_t hidden_dac;
    bool dac_8bit; // palette data is 8-bit RGB (hidden DAC bit 1, or seen from the values)
    uint16_t cursor_x, cursor_y; // the hardware cursor's top left pixel, 11 bits each
    uint8_t xdac[C54M30_XDAC_ENTRIES][3]; // the DAC's extra entries, as written
    uint8_t bpp_reported; // the last unpresentable depth logged (c54m30_update), 0 = none
    uint32_t scan_start; // byte offset the scanout starts at (after the fall-back)
    display_t display;
    rgba8_t clut[256]; // the palette materialised for the renderer
    c54m30_blt_t blt; // the BitBLT engine's only state that outlives a register write
    uint32_t win_logged; // accesses to the legacy-window mirror logged loudly so far
} c54m30_t;

static void c54m30_update(c54m30_t *c);

// ============================================================
// The BitBLT engine
// ============================================================
// Alpine TRM 4th ed. (Feb 1995): the registers in sections 9.39-9.42, the engine in
// Appendix D8 "BitBLT", the memory-mapped register block in Appendix B20.
//
// The engine runs SYNCHRONOUSLY: a screen BLT is finished by the time the write that set the
// start bit returns.  Nothing in this emulator needs a blit to take time, and a driver polling
// the status bit sees completion on its first read -- which is the whole point, because the
// driver that prompted this work spins on that bit forever when there is no engine behind it.

// GR31, Start/Status (TRM 9.40).
#define C54M30_BLT_BUSY     0x01u // bit 0: BLT in progress (read-only)
#define C54M30_BLT_START    0x02u // bit 1: start -- and cleared by the part when the BLT ends
#define C54M30_BLT_RESET    0x04u // bit 2: reset the engine, abandoning any BLT in progress
#define C54M30_BLT_PROGRESS 0x08u // bit 3: progress status (read-only)

// GR30, BLT Mode (TRM 9.39).
#define C54M30_BLT_EXPAND   0x80u // bit 7: the ROP source is colour-expanded from a bitmap
#define C54M30_BLT_PATTERN  0x40u // bit 6: the source is an 8 x 8 pattern, copied repeatedly
#define C54M30_BLT_WIDTH    0x30u // bits 5:4: colour-expand width, 00 = 8 bpp, 01 = 16 bpp
#define C54M30_BLT_TRANSP   0x08u // bit 3: colour expand with transparency
#define C54M30_BLT_SYSTEM   0x04u // bit 2: the source is system memory, delivered by the CPU
#define C54M30_BLT_BACKWARD 0x01u // bit 0: addresses decrement rather than increment

// GR32 selects one of sixteen two-operand raster operations, and TRM Table D8-3 gives each one
// as a truth table over (source, destination).  Returning it as four bits indexed by
// (S << 1) | D lets one table serve every operation and reduces the ROP itself to three lines
// of bitwise algebra.  The SAME code means pattern-op-destination when GR30[6] is set -- "the
// value actually programmed into GR32 is independent of whether a source or pattern is used"
// (Appendix D8 section 4) -- which is why there is one table here and not two.
#define C54M30_ROP_BAD 0xFFu

static uint8_t c54m30_rop_truth(uint8_t code) {
    switch (code) {
    case 0x00u:
        return 0x0u; // 0                 BLACKNESS
    case 0x90u:
        return 0x1u; // ~S & ~D           NOTSRCERASE / DPon
    case 0x50u:
        return 0x2u; // ~S & D            DSna / DPna
    case 0xD0u:
        return 0x3u; // ~S                NOTSRCCOPY / Pn
    case 0x09u:
        return 0x4u; // S & ~D            SRCERASE / PDna
    case 0x0Bu:
        return 0x5u; // ~D                DSTINVERT
    case 0x59u:
        return 0x6u; // S ^ D             SRCINVERT / PATINVERT
    case 0xDAu:
        return 0x7u; // ~S | ~D           DSan / DPan
    case 0x05u:
        return 0x8u; // S & D             SRCAND / DPa
    case 0x95u:
        return 0x9u; // ~(S ^ D)          DSxn / PDxn
    case 0x06u:
        return 0xAu; // D
    case 0xD6u:
        return 0xBu; // ~S | D            MERGEPAINT / DPno
    case 0x0Du:
        return 0xCu; // S                 SRCCOPY / PATCOPY
    case 0xADu:
        return 0xDu; // S | ~D            SDno / PDno
    case 0x6Du:
        return 0xEu; // S | D             SRCPAINT / DPo
    case 0x0Eu:
        return 0xFu; // 1                 WHITENESS
    default:
        return C54M30_ROP_BAD;
    }
}

static inline uint8_t c54m30_rop(uint8_t truth, uint8_t s, uint8_t d) {
    uint8_t r = 0u;
    if (truth & 0x8u)
        r |= (uint8_t)(s & d);
    if (truth & 0x4u)
        r |= (uint8_t)(s & (uint8_t)~d);
    if (truth & 0x2u)
        r |= (uint8_t)((uint8_t)~s & d);
    if (truth & 0x1u)
        r |= (uint8_t)((uint8_t)~s & (uint8_t)~d);
    return r;
}

// Display memory as the engine sees it.  Both start addresses are 21 bits on this part ("Each
// start address is a 21-bit value for the CL-GD5430/'40, allowing up to 2 Mbytes", Appendix D8
// section 2), which is twice the DRAM this board fits.  Anything past the fitted 1 MB reads as
// zero and swallows writes -- the same promise the aperture makes, and the reason a runaway
// blit cannot scribble outside the buffer.
static inline uint8_t blt_peek(const c54m30_t *c, uint32_t addr) {
    return addr < C54M30_VRAM ? c->vram[addr] : 0u;
}

static inline void blt_poke(c54m30_t *c, uint32_t addr, uint8_t value) {
    if (addr < C54M30_VRAM)
        c->vram[addr] = value;
}

// Latch the register file into one BLT's parameters.  False means the BLT cannot be executed
// and the destination must be left alone; the reason is logged.
static bool c54m30_blt_gather(const c54m30_t *c, c54m30_blt_params_t *p) {
    const uint8_t *g = c->gr;
    memset(p, 0, sizeof(*p));
    // Width and height are eleven bits on the '30/'40 -- GR21 and GR23 carry three bits each
    // (Table D8-11) -- and both are programmed one less than the count.  Width counts BYTES of
    // destination, not pixels.
    p->width = ((uint32_t)g[0x20] | ((uint32_t)(g[0x21] & 0x07u) << 8)) + 1u;
    p->height = ((uint32_t)g[0x22] | ((uint32_t)(g[0x23] & 0x07u) << 8)) + 1u;
    // The pitches are thirteen bits.  They are magnitudes: GR30[0] decides whether a scan line
    // steps forward or back, rather than the pitch carrying a sign.
    p->dpitch = (int32_t)((uint32_t)g[0x24] | ((uint32_t)(g[0x25] & 0x1Fu) << 8));
    p->spitch = (int32_t)((uint32_t)g[0x26] | ((uint32_t)(g[0x27] & 0x1Fu) << 8));
    p->dst = (uint32_t)g[0x28] | ((uint32_t)g[0x29] << 8) | ((uint32_t)(g[0x2A] & 0x1Fu) << 16);
    p->src = (uint32_t)g[0x2C] | ((uint32_t)g[0x2D] << 8) | ((uint32_t)(g[0x2E] & 0x1Fu) << 16);
    p->mode = g[0x30];
    p->rop = g[0x32];
    p->step = (p->mode & C54M30_BLT_BACKWARD) ? -1 : 1;

    p->truth = c54m30_rop_truth(p->rop);
    if (p->truth == C54M30_ROP_BAD) {
        LOG(1, "BLT: GR32 $%02X is not one of the sixteen ROPs in TRM Table D8-3; destination left alone", p->rop);
        return false;
    }

    // GR30[5:4] gives the width a colour-expanded pixel expands to.  The '30/'40 have 8 and
    // 16 bpp only (Table D8-4); 24 and 32 belong to the '34/'36 and this part would not have
    // executed them either.
    p->pixel = 1u;
    if (p->mode & C54M30_BLT_EXPAND) {
        uint32_t sel = (uint32_t)(p->mode & C54M30_BLT_WIDTH) >> 4;
        if (sel > 1u) {
            LOG(1, "BLT: colour-expand width %u is a '34/'36 mode this part does not have (GR30 $%02X)", sel, p->mode);
            return false;
        }
        p->pixel = sel + 1u;
    }
    // The expansion colours, low byte first: GR1/GR11 foreground, GR0/GR10 background
    // (Tables D8-5 and D8-6).  On the '30/'40 the background registers are ignored outright
    // when transparency is on (Table D8-7), which falls out of never reading them there.
    p->fg = (uint32_t)g[0x01] | ((uint32_t)g[0x11] << 8);
    p->bg = (uint32_t)g[0x00] | ((uint32_t)g[0x10] << 8);
    // GR2F[2:0] skips the first n PIXELS of every destination scan line, so that a colour
    // expanded source need not be re-aligned to start part-way through a pattern (Appendix D8
    // section 7).  In bytes that is n times the destination pixel size, which for every mode
    // this model presents is one byte, or the expansion width when expanding.
    p->clip = (uint32_t)(g[0x2F] & 0x07u) * p->pixel;
    // The 8 x 8 pattern.  Its three low source-address bits are the VERTICAL PRESET -- the
    // pattern scan line to start on -- so the array itself begins at the address with those
    // bits cleared (Appendix D8 section 9).  Rows are one byte apart when the pattern is
    // monochrome and colour-expanded, and eight bytes apart for the 8 bpp colour pattern that
    // is the only screen depth this model presents (Table D8-10).
    p->pat_base = p->src & ~7u;
    p->pat_row = p->src & 7u;
    p->pat_pitch = (p->mode & C54M30_BLT_EXPAND) ? 1u : 8u;
    // A colour-expanded source in display memory is a string of bytes restarted at a byte
    // boundary on every scan line, and the source pitch is ignored (Appendix D8 section 5).
    p->mono_pitch = ((p->width / p->pixel) + 7u) / 8u;
    return true;
}

// The ROP's source operand for the destination byte at column x of scan line y, where s is the
// source address this column has reached.  This is where the modes differ: a plain BLT reads
// the source rectangle, a pattern copy reads the same 8 x 8 array over and over, and colour
// expansion turns one source BIT into a pixel of foreground or background.  False means
// transparency says this destination byte must not be written at all.
static bool c54m30_blt_source(const c54m30_t *c, const c54m30_blt_params_t *p, uint32_t x, uint32_t y, uint32_t s,
                              uint8_t *out) {
    uint32_t row = (p->pat_row + y) & 7u;
    if (!(p->mode & C54M30_BLT_EXPAND)) {
        *out = (p->mode & C54M30_BLT_PATTERN) ? blt_peek(c, p->pat_base + row * p->pat_pitch + (x % p->pat_pitch))
                                              : blt_peek(c, s);
        return true;
    }
    // "the most-significant-bit of the first source byte will become the first pixel in the
    // screen destination" (TRM 9.39).  A monochrome pattern is eight bytes, one per row.
    uint32_t px = x / p->pixel;
    uint8_t mono = (p->mode & C54M30_BLT_PATTERN) ? blt_peek(c, p->pat_base + row)
                                                  : blt_peek(c, p->src + y * p->mono_pitch + (px >> 3));
    uint32_t colour;
    if ((mono >> (7u - (px & 7u))) & 1u)
        colour = p->fg;
    else if (p->mode & C54M30_BLT_TRANSP)
        return false;
    else
        colour = p->bg;
    *out = (uint8_t)(colour >> (8u * (x % p->pixel)));
    return true;
}

// A BLT whose source is display memory: executed here and now, start to finish.
static void c54m30_blt_screen(c54m30_t *c, const c54m30_blt_params_t *p) {
    uint32_t dline = p->dst, sline = p->src;
    for (uint32_t y = 0; y < p->height; y++) {
        uint32_t d = dline, s = sline;
        for (uint32_t x = 0; x < p->width; x++) {
            uint8_t sv;
            if (x >= p->clip && c54m30_blt_source(c, p, x, y, s, &sv))
                blt_poke(c, d, c54m30_rop(p->truth, sv, blt_peek(c, d)));
            d += (uint32_t)p->step;
            s += (uint32_t)p->step;
        }
        dline += (uint32_t)(p->step * p->dpitch);
        sline += (uint32_t)(p->step * p->spitch);
    }
    display_mark_dirty(&c->display);
}

// A system-to-screen BLT starts or ends: while one waits for its source, every write into
// display memory is that source, so the fitted DRAM's pages leave host memory (fb_host_page).
static void blt_set_active(c54m30_t *c, bool active) {
    if (c->blt.active != active && c->dev)
        pci_bar_host_changed(c->dev);
    c->blt.active = active;
}

// Finish the current scan line of a system-to-screen BLT and move to the next.  False once the
// whole transfer is done and the engine has gone idle.
static bool c54m30_blt_next_line(c54m30_t *c) {
    display_mark_dirty(&c->display);
    if (++c->blt.y >= c->blt.p.height) {
        blt_set_active(c, false);
        c->gr[0x31] &= (uint8_t) ~(C54M30_BLT_START | C54M30_BLT_BUSY | C54M30_BLT_PROGRESS);
        LOG(3, "BLT: system-to-screen transfer complete");
        return false;
    }
    c->blt.line += (uint32_t)c->blt.p.dpitch;
    c->blt.dst = c->blt.line;
    c->blt.x = 0u;
    return true;
}

// One byte of a system-to-screen BLT's source, delivered by a CPU write anywhere in display
// memory -- "the address provided by the CPU with such transfers is ignored" (Appendix D8
// section 13).  The CPU is required to transfer DWORDs; the byte counter here is what makes
// the end-of-scan-line discard rules come out right for that, and a driver that wrote bytes
// instead would merely be treated more kindly than the real part treats it.
static void c54m30_blt_feed(c54m30_t *c, uint8_t byte) {
    const c54m30_blt_params_t *p = &c->blt.p;
    c->blt.dword = (c->blt.dword + 1u) & 3u;
    if (c->blt.skip) {
        c->blt.skip--; // discarding the tail of a DWORD at the end of a scan line
        return;
    }
    if (!(p->mode & C54M30_BLT_EXPAND)) {
        // "up to three bytes of the last transfer for each scanline will be ignored... The next
        // scan line will begin with the next DWORD transfer."
        if (c->blt.x >= p->clip)
            blt_poke(c, c->blt.dst, c54m30_rop(p->truth, byte, blt_peek(c, c->blt.dst)));
        c->blt.dst++;
        if (++c->blt.x >= p->width) {
            c->blt.skip = (4u - c->blt.dword) & 3u;
            c54m30_blt_next_line(c);
        }
        return;
    }
    // Colour expansion: eight pixels per source byte.  "up to seven bits of the last (partially
    // used) byte will be ignored at the end of each scanline, and unused bytes will be used at
    // the beginning of the next scan line" -- so the discard is to the end of this BYTE, and
    // the next scan line starts with the next one.  (The DWORD-granular variant is GR33[0],
    // which is a '36 register.)
    for (unsigned b = 0; b < 8u; b++) {
        bool one = ((byte >> (7u - b)) & 1u) != 0u;
        if (one || !(p->mode & C54M30_BLT_TRANSP)) {
            uint32_t colour = one ? p->fg : p->bg;
            for (uint32_t k = 0; k < p->pixel; k++) {
                uint32_t d = c->blt.dst + k;
                if (c->blt.x + k >= p->clip)
                    blt_poke(c, d, c54m30_rop(p->truth, (uint8_t)(colour >> (8u * k)), blt_peek(c, d)));
            }
        }
        c->blt.x += p->pixel;
        c->blt.dst += p->pixel;
        if (c->blt.x >= p->width) {
            if (!c54m30_blt_next_line(c))
                return;
            break; // the rest of this source byte belongs to nothing
        }
    }
}

// The start bit has been written.  Gather the parameters and either run the BLT to completion
// or, for a system-to-screen BLT, leave the engine busy waiting for the CPU to deliver it.
static void c54m30_blt_start(c54m30_t *c) {
    c54m30_blt_params_t p;
    if (!c54m30_blt_gather(c, &p)) {
        blt_set_active(c, false);
        return;
    }
    LOG(3,
        "BLT start: %u x %u bytes, mode $%02X (%s%s%s%s%s), rop $%02X, dst $%06X pitch %d, src $%06X pitch %d, clip %u",
        p.width, p.height, p.mode, (p.mode & C54M30_BLT_EXPAND) ? "expand " : "",
        (p.mode & C54M30_BLT_PATTERN) ? "pattern " : "", (p.mode & C54M30_BLT_TRANSP) ? "transparent " : "",
        (p.mode & C54M30_BLT_SYSTEM) ? "system-source " : "", (p.mode & C54M30_BLT_BACKWARD) ? "backwards" : "forwards",
        p.rop, p.dst, p.dpitch, p.src, p.spitch, p.clip);
    if (!(p.mode & C54M30_BLT_SYSTEM)) {
        blt_set_active(c, false);
        c54m30_blt_screen(c, &p);
        return;
    }
    // The source is system memory, so the BLT cannot finish now: the engine stays busy and
    // every subsequent CPU write into display memory is its source.
    memset(&c->blt, 0, sizeof(c->blt));
    c->blt.p = p;
    c->blt.dst = p.dst;
    c->blt.line = p.dst;
    blt_set_active(c, true);
}

// A write to a graphics register, from either door -- the $3CE/$3CF index/data pair or the
// memory-mapped block.  GR31 is the one with a side effect.
static void c54m30_gr_write(c54m30_t *c, uint8_t index, uint8_t value) {
    index &= (uint8_t)(C54M30_GR_REGS - 1u);
    if (index != 0x31u) {
        c->gr[index] = value;
        return;
    }
    if (value & C54M30_BLT_RESET) {
        // "the entire BLT engine will be immediately reset and any operation in progress will
        // be terminated... GR31[3] and GR31[0] will be forced to '0'" (Appendix D8 section 14.2).
        blt_set_active(c, false);
        c->gr[0x31] = (uint8_t)(value & ~(C54M30_BLT_START | C54M30_BLT_BUSY | C54M30_BLT_PROGRESS));
        LOG(2, "BLT engine reset");
        return;
    }
    // Bits 3 and 0 are read-only status (TRM §9.40): a write keeps what
    // the engine reports, busy while a system-to-screen BLT still takes
    // the CPU's data.
    uint8_t status = c->blt.active ? (uint8_t)(C54M30_BLT_BUSY | C54M30_BLT_PROGRESS) : 0u;
    c->gr[0x31] = (uint8_t)((value & ~(C54M30_BLT_BUSY | C54M30_BLT_PROGRESS)) | status);
    if (!(value & C54M30_BLT_START))
        return;
    c->gr[0x31] |= (uint8_t)(C54M30_BLT_BUSY | C54M30_BLT_PROGRESS);
    c54m30_blt_start(c);
    if (!c->blt.active)
        // The BLT is over before the write returns.  "This bit will be cleared to '0' when the
        // BLT is completed" is said of the START bit (TRM 9.40) as well as of the status bit,
        // so all three go: a driver polling either one sees a finished engine.
        c->gr[0x31] = (uint8_t)(value & ~(C54M30_BLT_START | C54M30_BLT_BUSY | C54M30_BLT_PROGRESS));
}

// ============================================================
// The memory-mapped BLT register block
// ============================================================

// Appendix B20, Table B20-1: the BLT registers seen as 256 bytes of memory.  The offsets are
// NOT the register indices -- the colour registers are interleaved and GR31 sits on its own at
// $40 -- so the mapping is spelled out rather than computed.  $FF marks an offset the table
// leaves reserved.
#define C54M30_MMIO_NONE 0xFFu

static uint8_t c54m30_mmio_reg(uint8_t off) {
    // $00-$07: background bytes 0-3 then foreground bytes 0-3.  Bytes 2 and 3 (GR12-GR15) are
    // "No" for the CL-GD5430/'40 in Table B20-1; they are shadowed anyway, where they cost
    // nothing and make a driver's setup visible, and the engine never reads them.
    static const uint8_t colour[8] = {0x00u, 0x10u, 0x12u, 0x14u, 0x01u, 0x11u, 0x13u, 0x15u};
    if (off < 0x08u)
        return colour[off];
    // $08-$1B run GR20 upwards in step with the offset, with $19 reserved -- GR31 is not there.
    if (off <= 0x1Bu && off != 0x19u)
        return (uint8_t)(0x20u + off - 0x08u);
    if (off == 0x40u)
        return 0x31u;
    return C54M30_MMIO_NONE;
}

// Linear addressing, as the part defines it: "linear addressing is selected whenever SR7[7:4]
// is programmed to any value other than '0'" (TRM 9.5 and the PCI system considerations in
// Appendix B15).  BAR0 being the aperture is necessary but not sufficient; the sequencer bit
// is the enable, and a driver in a legacy VGA mode leaves it clear.
static bool c54m30_linear_enabled(const c54m30_t *c) {
    return (c->seq[0x07] & 0xF0u) != 0;
}

// Where SR17 has put the register block, if anywhere.  SR17[2] enables it at $B8000 inside the
// legacy window, aliased at every 256-byte boundary up to $BFF00 because "Address bits 14:8 are
// 'don't care'" (Appendix B20 section 1).  With SR17[6] also set AND linear addressing enabled,
// the '30/'36/'40 move it instead to the last 256 bytes of the linear address space: the top of
// the 16 MB aperture the chip decodes, NOT the top of the 1 MB of fitted DRAM.  The manuals at
// hand say only that SR17[6] "selects the address space"; the placement is fixed by Apple's
// Network Server Diagnostic Utility 1.1, which leaves SR17 = $66 with linear addressing on
// (SR07 = $11) and then passes its VGA RAM test over the whole megabyte on real hardware.  A
// block over the last 256 bytes of DRAM fails that test at $FFF19 (suite-ans,
// ans500-diag-floppy).  It lands where the legacy-window mirror already aliases $BFF00, so
// either placement reaches the same registers.  Otherwise SR17[6] is ignored:
// "If Memory-mapped I/O is not enabled, or if linear addressing is not enabled, this bit is
// ignored" (TRM 9.13).
//
// An earlier version of this function took linear addressing as always enabled, on the
// grounds that BAR0 is the aperture and there was "no separate enable to consult".  There is:
// SR7[7:4].  Open Firmware's Cirrus driver leaves SR17 = $62 behind when its console is on the
// screen, cirrus.sys ORs in bit 2 and gets $66, and with bit 6 honoured unconditionally the
// registers moved out from under a driver still writing them at $B8000 -- every write logged
// as a "window write" into display memory, START reading back $0, no BLT ever starting.  That
// was wall E28 (17 September, browser only: every headless run had the OF console on ttya, so
// the card was untouched before NT and SR17 started from zero).
static bool c54m30_mmio_hit(const c54m30_t *c, uint32_t offset, uint8_t *reg) {
    uint8_t sr17 = c->seq[0x17];
    if (!(sr17 & 0x04u))
        return false;
    if ((sr17 & 0x40u) && c54m30_linear_enabled(c)) {
        if (offset < C54M30_FB_SPAN - 0x100u || offset >= C54M30_FB_SPAN)
            return false;
    } else {
        if (offset < C54M30_WIN_BASE + C54M30_WIN_MMIO || offset >= C54M30_WIN_BASE + C54M30_WIN_SPAN)
            return false;
    }
    *reg = (uint8_t)(offset & 0xFFu);
    return true;
}

static uint8_t c54m30_mmio_read(const c54m30_t *c, uint8_t off) {
    uint8_t index = c54m30_mmio_reg(off);
    // "All registers are write-only with memory-mapped I/O, except GR31 which is read/write...
    // the data are indeterminate" (Appendix B20 section 1).  Answering every offset with its
    // shadow is a superset of that: it cannot mislead a driver that follows the manual, and it
    // makes a trace of the block readable.
    return index == C54M30_MMIO_NONE ? 0xFFu : c->gr[index];
}

static void c54m30_mmio_write(c54m30_t *c, uint8_t off, uint8_t value) {
    uint8_t index = c54m30_mmio_reg(off);
    if (index == C54M30_MMIO_NONE) {
        LOG(1, "MMIO write to reserved offset +$%02X = $%02X", off, value);
        return;
    }
    c54m30_gr_write(c, index, value);
}

// ============================================================
// The legacy VGA window, mirrored inside BAR0
// ============================================================
// The chip decodes the 128 KB VGA window at $A0000 and memory-maps the BitBLT registers inside
// it at $B8000.  THIS BOARD CANNOT USE THAT ADDRESS.  Bandit does not forward CPU accesses to
// PCI addresses below $80000000, which is why the NT miniport's access range had to be moved in
// the first place, and a window the CPU cannot reach is a driver spinning on all-ones.
//
// So this model exposes the same 128 KB at an address the CPU can reach: the top 128 KB of
// BAR0's 16 MB aperture.  THAT PLACEMENT IS A CONVENTION OF THIS MODEL AND NOT A PROPERTY OF
// THE PART -- a real GD5430 decodes this window at $A0000 and nowhere else.  It sits above the
// 1 MB of fitted DRAM, in aperture space the chip drives nothing into, so nothing real is
// displaced.  Inside the mirror the offsets are the window's own: $00000 is $A0000, and
// $18000 is $B8000.

// GR6[3:2], the VGA memory map select: which part of the window is display memory, and where
// within display memory the access starts from.  The TRM requires '01' -- 64 KB at $A0000 --
// whenever memory-mapped I/O is enabled, which is what leaves $B8000 free for the registers.
static bool c54m30_win_display(const c54m30_t *c, uint32_t o, uint32_t *sa) {
    switch ((c->gr[0x06] >> 2) & 3u) {
    case 0: // $A0000, 128 KB
        *sa = o;
        return true;
    case 1: // $A0000, 64 KB
        *sa = o;
        return o < 0x10000u;
    case 2: // $B0000, 32 KB
        *sa = o - 0x10000u;
        return o >= 0x10000u && o < 0x18000u;
    default: // $B8000, 32 KB
        *sa = o - 0x18000u;
        return o >= 0x18000u;
    }
}

// GR9 and GRA hold the window's offset into display memory and GRB says how they are applied
// (TRM 9.19-9.21): the offset is added to XA[19:12] in 4 KB pages, or to XA[21:14] in 16 KB
// pages when GRB[5] is set, and GRB[0] makes SA15 choose between the two offset registers.
//
// MODELLED FROM THE MANUAL AND UNTESTED.  Nothing on this machine drives the window through a
// bank register: this HAL's console writes BAR0 linearly, and the NT miniport maps the window
// only to reach the BitBLT registers above.  Do not claim this arithmetic is verified on the
// strength of a run that never exercised it.
static uint32_t c54m30_win_translate(const c54m30_t *c, uint32_t sa) {
    uint32_t xa = sa & 0x1FFFFu;
    bool dual = (c->gr[0x0B] & 0x01u) != 0u; // GRB[0]: Offset register 1 enabled
    uint8_t off = (dual && (xa & 0x8000u)) ? c->gr[0x0A] : c->gr[0x09];
    if (dual)
        xa &= ~0x8000u; // "XA[15] = 0" once Offset 1 is enabled (TRM 9.19)
    uint32_t page = (xa >> 12) & 0x1Fu; // XA[16:15] and SA[14:12]
    if (c->gr[0x0B] & 0x20u)
        return (((page + ((uint32_t)off << 2)) & 0x3FFu) << 12) | (xa & 0xFFFu);
    return (((page + off) & 0xFFu) << 12) | (xa & 0xFFFu);
}

// ============================================================
// The display-memory aperture
// ============================================================
// The chip decodes a contiguous 16 MB block and the fitted DRAM occupies
// the bottom 1 MB of it.  Above that the part drives nothing; reads return
// zero and writes vanish, which is what a sizing probe expects to find and
// keeps a runaway blit from scribbling outside the buffer.
//
// Three things are decoded inside this one aperture, in this order: the
// memory-mapped BLT register block wherever SR17 has put it, the legacy VGA
// window mirrored at C54M30_WIN_BASE, and the fitted DRAM at the bottom.
// One BAR and one decode -- the alternative, a second backing interface for
// the mirror, would need Open Firmware to assign it an address the card does
// not really decode.

// The aperture page at `offset` as host bytes (pci_bar_backing_host): the fitted DRAM, a
// byte for a byte, unless a system-to-screen BLT is taking every write as its source.  The
// register block and the legacy window both sit far above it.
static uint8_t *fb_host_page(void *ctx, uint32_t offset) {
    c54m30_t *c = (c54m30_t *)ctx;
    return !c->blt.active && offset + MEM_PAGE_SIZE <= C54M30_VRAM ? c->vram + offset : NULL;
}

// One byte into the aperture, with no logging: the decode itself.
static uint8_t aperture_read8(c54m30_t *c, uint32_t offset) {
    uint8_t reg;
    if (c54m30_mmio_hit(c, offset, &reg))
        return c54m30_mmio_read(c, reg);
    if (offset >= C54M30_WIN_BASE && offset < C54M30_WIN_BASE + C54M30_WIN_SPAN) {
        uint32_t sa;
        if (!c54m30_win_display(c, offset - C54M30_WIN_BASE, &sa))
            return 0u; // outside the map GR6[3:2] selects, the window decodes nothing
        return blt_peek(c, c54m30_win_translate(c, sa));
    }
    return offset < C54M30_VRAM ? c->vram[offset] : 0u;
}

static void aperture_write8(c54m30_t *c, uint32_t offset, uint8_t value) {
    uint8_t reg;
    if (c54m30_mmio_hit(c, offset, &reg)) {
        c54m30_mmio_write(c, reg, value);
        return;
    }
    if (c->blt.active) {
        // A system-to-screen BLT is waiting for its source and every write into display memory
        // IS that source, wherever it is aimed (TRM Appendix D8 section 13).  This sits below
        // the register decode so that GR31 stays reachable, which is how such a BLT is paused
        // or reset.
        c54m30_blt_feed(c, value);
        return;
    }
    if (offset >= C54M30_WIN_BASE && offset < C54M30_WIN_BASE + C54M30_WIN_SPAN) {
        uint32_t sa;
        if (!c54m30_win_display(c, offset - C54M30_WIN_BASE, &sa))
            return;
        offset = c54m30_win_translate(c, sa);
    }
    if (offset < C54M30_VRAM) {
        c->vram[offset] = value;
        display_host_written(&c->display, c->vram + offset, 1);
    }
}

// Every access to the mirror, as offset, SIZE and value, before anything interprets it.
//
// This is the calibration the whole legacy-window route turns on.  The NT display driver's
// register block was captured sitting in VRAM at the window's $B8000 with every byte at the
// offset Appendix B20 gives XOR 7, and there are two ways that can happen: the driver computes
// its register addresses pre-XORed, the way a PowerPC NT driver written for a byte-swapping
// host bridge would, or it reaches them with an access size whose byte lanes fall differently.
// Bandit's lane reversal is not a candidate -- pci.c's lane_offset already cancels the
// little-endian CPU's address munge exactly once, and this HAL's own console depends on that,
// writing every pixel as a plain byte store through this same BAR with no compensation.
//
// So the decode above is written against the DOCUMENTED offsets and this log says what really
// arrives.  Byte-sized accesses at offset ^ 7 mean the driver pre-XORs, and the model must NOT
// compensate: a correctly written driver would then be the one that breaks.  Wider accesses
// mean the lane rule is to be worked through from the size instead.
//
// Deliberately at level 1, because the run that answers this turns the category on at level 1
// and nothing else in that run is interpretable until it does.  The answer is in the first few
// hundred lines, so after that the same accesses drop to level 3 rather than filling a log.
static void win_log(c54m30_t *c, uint32_t offset, unsigned size, uint32_t value, bool write) {
    if (offset < C54M30_WIN_BASE || offset >= C54M30_WIN_BASE + C54M30_WIN_SPAN)
        return;
    int level = c->win_logged < 512u ? 1 : 3;
    c->win_logged++;
    LOG(level, "window %s +$%05X.%u = $%X", write ? "write" : "read", offset - C54M30_WIN_BASE, size, value);
}

// The interface proper.  The wider accessors decompose into aperture_read8/aperture_write8
// rather than into each other, so that one bus access produces exactly one log line carrying
// its true size.  The byte order is this interface's usual one -- most significant byte at the
// lowest offset -- which is what pci.c hands down after undoing the bus's lane reversal.

// `peek`: an inspection (memory_interface_t.peek_*).  The decode itself has
// no read side effects; an inspection is just not a bus access to log.
static uint32_t fb_rd(c54m30_t *c, uint32_t offset, unsigned size, bool peek) {
    uint32_t v = 0;
    for (unsigned i = 0; i < size; i++)
        v = (v << 8) | aperture_read8(c, offset + i);
    if (!peek)
        win_log(c, offset, size, v, false);
    return v;
}

static uint8_t fb_read8(void *ctx, uint32_t offset) {
    return (uint8_t)fb_rd(ctx, offset, 1, false);
}
static uint8_t fb_peek8(void *ctx, uint32_t offset) {
    return (uint8_t)fb_rd(ctx, offset, 1, true);
}

static void fb_write8(void *ctx, uint32_t offset, uint8_t value) {
    c54m30_t *c = (c54m30_t *)ctx;
    win_log(c, offset, 1, value, true);
    aperture_write8(c, offset, value);
}

static uint16_t fb_read16(void *ctx, uint32_t offset) {
    return (uint16_t)fb_rd(ctx, offset, 2, false);
}
static uint16_t fb_peek16(void *ctx, uint32_t offset) {
    return (uint16_t)fb_rd(ctx, offset, 2, true);
}

static void fb_write16(void *ctx, uint32_t offset, uint16_t value) {
    c54m30_t *c = (c54m30_t *)ctx;
    win_log(c, offset, 2, value, true);
    aperture_write8(c, offset, (uint8_t)(value >> 8));
    aperture_write8(c, offset + 1, (uint8_t)value);
}

static uint32_t fb_read32(void *ctx, uint32_t offset) {
    return fb_rd(ctx, offset, 4, false);
}
static uint32_t fb_peek32(void *ctx, uint32_t offset) {
    return fb_rd(ctx, offset, 4, true);
}

static void fb_write32(void *ctx, uint32_t offset, uint32_t value) {
    c54m30_t *c = (c54m30_t *)ctx;
    win_log(c, offset, 4, value, true);
    aperture_write8(c, offset, (uint8_t)(value >> 24));
    aperture_write8(c, offset + 1, (uint8_t)(value >> 16));
    aperture_write8(c, offset + 2, (uint8_t)(value >> 8));
    aperture_write8(c, offset + 3, (uint8_t)value);
}

// ============================================================
// The VGA I/O ranges — the relocatable one AND the legacy one
// ============================================================
// A VGA-compatible part answers the fixed legacy I/O ports whether or not
// its relocatable window is enabled: "Enable Offset: If a pull-down is
// installed on MD51, this bit will be read as a '1' and relocatable I/O
// addressing will be enabled" (Alpine TRM §4.19), and this board installs
// none.  So the BAR is sized and assigned by Open Firmware — it lands at
// $00010000, above the 16 bits a Bandit even drives — while every actual
// access goes to the legacy addresses.
//
// This is a STRAPPED decode rather than a BAR, which is exactly what
// pci_device_add_fixed_region exists for (the Mach64 GX precedent).  It is
// also load-bearing rather than cosmetic: without it the firmware's write
// to $3C4 (the VGA sequencer index) lands on an unclaimed bus window, takes
// a recoverable transfer error, and the machine check that follows takes
// down the rest of Open Firmware's device installation with it.
#define C54M30_VGA_IO_BASE 0x3B0u // $3B0-$3DF: the legacy VGA port block
#define C54M30_VGA_IO_SPAN 0x030u

// ============================================================
// The relocatable VGA I/O range
// ============================================================
// A 512-byte window carrying the classic VGA register file plus the Alpine
// extensions, all reached through index/data port pairs.  Store-and-readback
// for the mode registers, which the model reads a display geometry back out
// of; the exceptions are the handful of registers that are not memory on the
// real part — Input Status 1 below, and SR06 / CR27 above, which a driver
// uses to decide the chip is there.

// Input Status Register 1 ($3BA mono / $3DA colour) — the one VGA register
// that MUST NOT be store-and-readback, because software does not read it
// for a value, it reads it for an EDGE.  Every VGA console waits on bit 3
// (vertical retrace) or bit 0 (display enable inactive) before touching the
// CRTC or the palette, and a register that never toggles turns that wait
// into a hang with nothing to diagnose.
//
// The bits are derived from the scheduler's cycle count rather than from a
// read counter, so the duty cycle is right for code that measures the
// blanking interval as well as for code that merely waits for it — and so
// the answer is a function of emulated time, which keeps a run
// deterministic.
#define C54M30_STATUS1_MONO   0xBAu // $3BA
#define C54M30_STATUS1_COLOUR 0xDAu // $3DA
#define C54M30_STAT_DE        0x01u // display enable INACTIVE (blanking)
#define C54M30_STAT_VR        0x08u // vertical retrace in progress
#define C54M30_RASTER_VTOTAL  525u
#define C54M30_RASTER_VACTIVE 480u
#define C54M30_RASTER_HTOTAL  800u
#define C54M30_RASTER_HACTIVE 640u

static uint8_t status1_value(c54m30_t *c) {
    if (!c->cfg || !c->cfg->scheduler || !c->dev)
        return 0;
    // The raster of a 640 x 480 timing (525 lines, 480 shown; 800 dots a
    // line, 640 shown), framed by the VBL that runs on_vbl
    // (pci_card_frame_pos): retrace begins there.  Display enable goes
    // inactive in every line's horizontal blank as well as in the vertical
    // one, so a wait for the horizontal blank sees it each line.
    uint64_t period;
    uint64_t at = pci_card_frame_pos(c->dev, c->cfg, &period);
    at %= period;
    uint32_t line;
    bool vr = display_beam(at, period, C54M30_RASTER_VACTIVE, C54M30_RASTER_VTOTAL, &line);
    uint64_t in_line = (at * C54M30_RASTER_VTOTAL) % period; // the beam's place in its line
    bool hblank = in_line * C54M30_RASTER_HTOTAL >= (uint64_t)C54M30_RASTER_HACTIVE * period;
    return (uint8_t)((vr ? C54M30_STAT_VR : 0u) | (vr || hblank ? C54M30_STAT_DE : 0u));
}

// The VGA port map, as low bytes of the legacy block.
#define C54M30_ATTR            0xC0u // $3C0: attribute index/data, alternating
#define C54M30_ATTR_READ       0xC1u // $3C1: attribute data read-back
#define C54M30_SEQ_INDEX       0xC4u // $3C4 / $3C5
#define C54M30_SEQ_DATA        0xC5u
#define C54M30_DAC_RINDEX      0xC7u // $3C7: palette read index
#define C54M30_DAC_WINDEX      0xC8u // $3C8: palette write index
#define C54M30_DAC_DATA        0xC9u // $3C9: palette data, R-G-B per entry
#define C54M30_GR_INDEX        0xCEu // $3CE / $3CF
#define C54M30_GR_DATA         0xCFu
#define C54M30_CRTC_INDEX      0xD4u // $3D4 / $3D5 (colour; $3B4/$3B5 mono)
#define C54M30_CRTC_DATA       0xD5u
#define C54M30_CRTC_INDEX_MONO 0xB4u // $3B4 / $3B5: the monochrome CRTC pair
#define C54M30_CRTC_DATA_MONO  0xB5u
// Miscellaneous Output: written at $3C2, read back at $3CC.  Bit 0 is the
// I/O Address Select that puts the CRTC pair and Input Status 1 at the
// colour addresses; a driver reads $3CC to learn which pair to use, so the
// read address has to answer with what was written rather than with the
// zero a store-and-readback shadow would give it.  Both CRTC pairs are
// decoded here whatever bit 0 says: no guest on this machine depends on the
// pair it did not choose being dead, and answering both keeps software that
// never writes $3C2 working.
#define C54M30_MISC_WRITE 0xC2u
#define C54M30_MISC_READ  0xCCu

// Fold the monochrome CRTC addresses onto the colour ones.
static uint32_t c54m30_port(uint32_t port) {
    if (port == C54M30_CRTC_INDEX_MONO)
        return C54M30_CRTC_INDEX;
    if (port == C54M30_CRTC_DATA_MONO)
        return C54M30_CRTC_DATA;
    return port;
}

// One DAC entry as the renderer takes it: six-bit values are expanded by
// replicating the top two bits (so $3F is $FF exactly), eight-bit ones are as is.
static rgba8_t c54m30_dac_colour(const c54m30_t *c, const uint8_t v[3]) {
    if (c->dac_8bit)
        return (rgba8_t){v[0], v[1], v[2], 0xFFu};
    return (rgba8_t){display_expand6(v[0] & 0x3Fu), display_expand6(v[1] & 0x3Fu), display_expand6(v[2] & 0x3Fu),
                     0xFFu};
}

static void c54m30_materialise(c54m30_t *c, unsigned i) {
    c->clut[i] = c54m30_dac_colour(c, c->dac[i]);
}

// The entry the palette ports reach at index `idx`: SR12[1] swaps the extra
// entries in.
static uint8_t *c54m30_dac_entry(c54m30_t *c, uint8_t idx) {
    return c->seq[C54M30_SR_CURSOR_ATTR] & C54M30_CURSOR_DAC ? c->xdac[idx & (C54M30_XDAC_ENTRIES - 1u)] : c->dac[idx];
}

#define C54M30_DAC_MASK 0xC6u // $3C6: pel mask, and the door to the hidden DAC register

// One port read: the guest's (`peek` false) or an inspection's, which returns
// the same byte and leaves the attribute flip-flop and the palette read
// cursor alone.  The $3C6 read counter is `*pelmask_reads`: the card's own
// for the guest, a copy for an inspection, so that the bytes of one wider
// peek see the counter as the bytes of the matching read would.
static uint8_t io_rd8(c54m30_t *c, uint32_t offset, bool peek, uint8_t *pelmask_reads) {
    uint32_t port = c54m30_port(offset & (C54M30_REGS - 1u));
    if (port == C54M30_DAC_MASK) {
        if (*pelmask_reads >= 4) {
            *pelmask_reads = 0;
            return c->hidden_dac;
        }
        (*pelmask_reads)++;
        return c->reg[C54M30_DAC_MASK];
    }
    *pelmask_reads = 0;
    switch (port) {
    case C54M30_MISC_READ:
        return c->reg[C54M30_MISC_WRITE];
    case C54M30_STATUS1_MONO:
    case C54M30_STATUS1_COLOUR:
        // Reading Input Status 1 also resets the attribute controller's
        // index/data flip-flop, which is how software resynchronises it.
        if (!peek)
            c->attr_data = false;
        return status1_value(c);
    case C54M30_SEQ_INDEX: {
        // A cursor position's index reads back with the low bits last written
        uint8_t i = c->seq_index & (C54M30_SEQ_REGS - 1u);
        if (i == C54M30_SR_CURSOR_X)
            return (uint8_t)(i | (c->cursor_x & 7u) << 5);
        if (i == C54M30_SR_CURSOR_Y)
            return (uint8_t)(i | (c->cursor_y & 7u) << 5);
        return c->seq_index;
    }
    case C54M30_SEQ_DATA:
        return c->seq[c->seq_index & (C54M30_SEQ_REGS - 1u)];
    case C54M30_CRTC_DATA:
        if ((c->crtc_index & (C54M30_CRTC_REGS - 1u)) == 0x27u)
            return C54M30_CR27_ID;
        return c->crtc[c->crtc_index & (C54M30_CRTC_REGS - 1u)];
    case C54M30_GR_DATA:
        return c->gr[c->gr_index & (C54M30_GR_REGS - 1u)];
    case C54M30_ATTR_READ:
        return c->attr[c->attr_index & (C54M30_ATTR_REGS - 1u)];
    case C54M30_DAC_DATA: {
        // Stored as written (see the write side), but read back the way the DAC holds it:
        // six bits unless the hidden DAC register has put the palette in 8-bit mode.
        uint8_t comp;
        uint8_t idx = ramdac_seq_read(&c->dac_seq, peek, &comp);
        uint8_t v = c54m30_dac_entry(c, idx)[comp];
        if (!c->dac_8bit)
            v &= 0x3Fu;
        return v;
    }
    default:
        return c->reg[port];
    }
}

// `size` consecutive ports, most significant byte first.
static uint32_t io_rd(c54m30_t *c, uint32_t offset, unsigned size, bool peek) {
    uint8_t pelmask_reads = c->pelmask_reads;
    uint8_t *counter = peek ? &pelmask_reads : &c->pelmask_reads;
    uint32_t v = 0;
    for (unsigned i = 0; i < size; i++)
        v = (v << 8) | io_rd8(c, offset + i, peek, counter);
    return v;
}

static uint8_t io_read8(void *ctx, uint32_t offset) {
    return (uint8_t)io_rd(ctx, offset, 1, false);
}

static void io_write8(void *ctx, uint32_t offset, uint8_t value) {
    c54m30_t *c = (c54m30_t *)ctx;
    uint32_t port = c54m30_port(offset & (C54M30_REGS - 1u));
    LOG(4, "54M30: VGA I/O +$%03X = $%02X", port, value);
    if (port == C54M30_DAC_MASK && c->pelmask_reads >= 4) {
        c->pelmask_reads = 0;
        c->hidden_dac = value;
        bool eight = (value & 0x02u) != 0;
        LOG(2, "hidden DAC register = $%02X (%d-bit palette)", value, eight ? 8 : 6);
        if (eight != c->dac_8bit) {
            c->dac_8bit = eight;
            for (unsigned i = 0; i < 256; i++)
                c54m30_materialise(c, i);
            c->display.clut_dirty = true;
        }
        return;
    }
    c->pelmask_reads = 0;
    c->reg[port] = value;
    switch (port) {
    case C54M30_SEQ_INDEX:
        c->seq_index = value;
        return;
    case C54M30_SEQ_DATA:
        if ((c->seq_index & (C54M30_SEQ_REGS - 1u)) == 0x06u) {
            c->seq[0x06] = (value == C54M30_SR06_UNLOCK) ? C54M30_SR06_UNLOCK : C54M30_SR06_LOCKED;
            return;
        }
        // SR17[2] is what puts the BitBLT register block into memory, and SR17[6] is where.
        // Worth a line at level 1: if a driver never sets bit 2, none of its register writes
        // are register writes at all -- on the real part or here -- and the log says so before
        // anything else is worth reading.
        if ((c->seq_index & (C54M30_SEQ_REGS - 1u)) == 0x17u) {
            bool lin = c54m30_linear_enabled(c);
            LOG(2, "SR17 = $%02X: memory-mapped BLT registers %s%s", value,
                (value & 0x04u) ? ((value & 0x40u) && lin ? "at the top of the linear aperture" : "at $B8000")
                                : "disabled",
                ((value & 0x40u) && !lin) ? " (bit 6 set but linear addressing off: ignored)" : "");
        }
        // SR07 is the other half of that decision (and the pixel depth), so it earns a line too:
        // the ORDER of SR07 and SR17 writes is what decides where a driver's registers land.
        if ((c->seq_index & (C54M30_SEQ_REGS - 1u)) == 0x07u)
            LOG(2, "SR07 = $%02X: %s, linear addressing %s", value, (value & 0x01u) ? "packed pixel" : "VGA planar",
                (value & 0xF0u) ? "on" : "off");
        if ((c->seq_index & (C54M30_SEQ_REGS - 1u)) == C54M30_SR_CURSOR_X)
            c->cursor_x = (uint16_t)(value << 3 | c->seq_index >> 5);
        if ((c->seq_index & (C54M30_SEQ_REGS - 1u)) == C54M30_SR_CURSOR_Y)
            c->cursor_y = (uint16_t)(value << 3 | c->seq_index >> 5);
        c->seq[c->seq_index & (C54M30_SEQ_REGS - 1u)] = value;
        c54m30_update(c);
        return;
    case C54M30_CRTC_INDEX:
        c->crtc_index = value;
        return;
    case C54M30_CRTC_DATA:
        if ((c->crtc_index & (C54M30_CRTC_REGS - 1u)) == 0x27u)
            return; // CR27 is the read-only ID
        c->crtc[c->crtc_index & (C54M30_CRTC_REGS - 1u)] = value;
        c54m30_update(c);
        return;
    case C54M30_GR_INDEX:
        c->gr_index = value;
        return;
    case C54M30_GR_DATA:
        // The same door as the memory-mapped block above, and the same side effects: a BLT can
        // be started through $3CF as well, even though no driver on this machine has been seen
        // to do it.
        c54m30_gr_write(c, c->gr_index, value);
        c54m30_update(c);
        return;
    case C54M30_ATTR:
        // One port, alternating index and data, with the flip-flop reset by
        // a read of Input Status 1.
        if (!c->attr_data)
            c->attr_index = value & 0x1Fu;
        else
            c->attr[c->attr_index & (C54M30_ATTR_REGS - 1u)] = value;
        c->attr_data = !c->attr_data;
        return;
    case C54M30_DAC_WINDEX:
        ramdac_seq_set_waddr(&c->dac_seq, value);
        return;
    case C54M30_DAC_RINDEX:
        ramdac_seq_set_raddr(&c->dac_seq, value);
        return;
    case C54M30_DAC_DATA: {
        // Three writes per entry, R then G then B, latched and stored on B,
        // and the index auto-advances — which is how a driver loads 256
        // colours with one index write and 768 data writes.
        // Stored as written; the hidden DAC register decides whether six or eight bits count.
        // (A guess from the values -- "above $3F must mean 8-bit" -- was tried and was wrong:
        // one stray $FF darkened a driver's whole 6-bit palette.)
        uint8_t idx;
        if (ramdac_seq_write(&c->dac_seq, value, &idx)) {
            memcpy(c54m30_dac_entry(c, idx), c->dac_seq.pending, 3);
            c54m30_materialise(c, idx);
            c->display.clut_dirty = true;
        }
        return;
    }
    default:
        return;
    }
}

// ============================================================
// Deriving the mode
// ============================================================
// The part is a VGA, so the mode lives in the CRTC, the sequencer and the
// Cirrus extension registers rather than in anything resembling a mode
// register.  What Open Firmware 1.1.22 actually programs on this machine —
// captured by logging every port write across a cold boot — is a plain
// 640x480 packed-pixel 8 bpp:
//
//   SR01 = $01   8 dots per character clock
//   SR07 = $F1   Cirrus extended mode, bits [3:1] = 000 = 8 bpp
//   CR01 = $4F   horizontal display end 79 -> (79 + 1) * 8 = 640 pixels
//   CR12 = $DF   vertical display end 223, with CR07 bit 1 = VDE bit 8
//                -> 479 -> 480 lines
//   CR13 = $50   offset 80 -> 80 * 8 = 640 bytes per scan line
//   CR0C/CR0D    start address 0
//   GR05 = $40   256-colour shift mode
//
// which is exactly the 8 bpp Apple's own note says a big-endian host is
// limited to on this part — and at one byte per pixel, byte order does not
// matter, so no new pixel format is needed.

// The Cirrus packed-pixel depth: SR07 bit 0 enables the extended modes and
// bits [3:1] select the depth.  Anything but 8 bpp needs the little-endian
// framebuffer window this display layer does not have, so it is reported
// and the mode is left at the last good one.
static uint32_t c54m30_bpp(const c54m30_t *c) {
    if (!(c->seq[0x07] & 0x01u))
        return 0; // plain VGA text/planar: not a packed-pixel mode
    switch ((c->seq[0x07] >> 1) & 7u) {
    case 0:
        return 8;
    case 1:
        return 16; // 5-5-5
    case 2:
        return 24;
    case 3:
        return 32;
    case 5:
        return 16; // 5-6-5
    default:
        return 0;
    }
}

// What the cursor row decoder reads.
typedef struct {
    const uint8_t *pattern; // the selected pattern, plane 0 first
    uint32_t size; // 32 or 64 pixels a side
} c54m30_cursor_t;

// One row of the cursor: two one-bit planes, the leftmost pixel in the top
// bit.  A 32 x 32 pattern holds plane 0 whole, then plane 1; a 64 x 64 one
// alternates them row by row (Appendix D3, sections 3 and 4).
static void c54m30_cursor_row(const void *ctx, uint32_t row, uint8_t *codes) {
    // Plane 1 clear: transparent, inverted.  Set: colour 0, colour 1.
    static const uint8_t code[4] = {DISPLAY_CURSOR_TRANSPARENT, DISPLAY_CURSOR_INVERT, DISPLAY_CURSOR_CLR0,
                                    DISPLAY_CURSOR_CLR1};
    const c54m30_cursor_t *cur = (const c54m30_cursor_t *)ctx;
    bool large = cur->size == 64u;
    const uint8_t *plane0 = cur->pattern + row * (large ? 16u : 4u);
    const uint8_t *plane1 = plane0 + (large ? 8u : 128u);
    for (uint32_t x = 0; x < cur->size; x++) {
        unsigned bit = 7u - (x & 7u);
        codes[x] = code[((plane1[x >> 3] >> bit) & 1u) << 1 | ((plane0[x >> 3] >> bit) & 1u)];
    }
}

// Build the frame with the cursor over it.  The DAC's cursor colours are true
// colour; the 8 bpp composite takes their nearest palette entries.
static void c54m30_compose(c54m30_t *c) {
    c->compose_stale = false;
    display_t *d = &c->display;
    memcpy(c->compose, c->vram + c->scan_start, (size_t)d->stride * d->height);
    bool large = (c->seq[C54M30_SR_CURSOR_ATTR] & C54M30_CURSOR_64) != 0;
    uint32_t sel = c->seq[C54M30_SR_CURSOR_SEL] & (large ? 0x3Cu : 0x3Fu);
    c54m30_cursor_t cur = {.pattern = c->vram + C54M30_CURSOR_PATTERNS + sel * 256u, .size = large ? 64u : 32u};
    uint32_t clr[2];
    for (int k = 0; k < 2; k++) {
        rgba8_t rgb = c54m30_dac_colour(c, c->xdac[k ? C54M30_XDAC_COLOUR1 : C54M30_XDAC_COLOUR0]);
        clr[k] = display_nearest_index(c->clut, (uint32_t)rgb.r << 16 | (uint32_t)rgb.g << 8 | rgb.b);
    }
    display_cursor_overlay(c->compose, d->stride, d->width, d->height, 1, c->cursor_x, c->cursor_y, 0, 0, cur.size,
                           c54m30_cursor_row, &cur, clr);
}

static void c54m30_sync_pixels(void *ctx) {
    c54m30_t *c = (c54m30_t *)ctx;
    if (c->compose_stale && c->display.bits == c->compose)
        c54m30_compose(c);
}

// Point the scanout at what the part puts out: display memory as it is, or,
// with the cursor on, a copy with the cursor over it, built when somebody
// reads it (display_sync_pixels).
static void c54m30_present(c54m30_t *c) {
    if (!c->display.bits)
        return; // no raster to put a cursor on
    if (c->seq[C54M30_SR_CURSOR_ATTR] & C54M30_CURSOR_ENABLE) {
        c->display.bits = c->compose;
        c->compose_stale = true;
        display_mark_dirty(&c->display);
    } else {
        c->display.bits = c->vram + c->scan_start;
    }
}

static void c54m30_on_vbl(pci_device_t *dev, config_t *cfg) {
    (void)cfg;
    c54m30_t *c = (c54m30_t *)dev->priv;
    if (c && c->display.bits == c->compose)
        c54m30_present(c); // the frame under the cursor, or the cursor, may have changed
}

static void c54m30_update(c54m30_t *c) {
    if (!c->vram)
        return;
    uint32_t bpp = c54m30_bpp(c);
    if (bpp != 8) {
        // Not a mode this layer can present: keep the last good one, and say
        // so once per depth the guest selects.
        if (bpp && bpp != c->bpp_reported) {
            c->bpp_reported = (uint8_t)bpp;
            LOG(1, "54M30: the guest selected %u bpp; only 8 bpp is presented, the screen keeps its last mode", bpp);
        }
        return;
    }

    // Horizontal: CR01 is the display end in character clocks, and SR01
    // bit 0 selects 8 dots per clock (the only setting this ROM uses).
    uint32_t dots = (c->seq[0x01] & 0x01u) ? 8u : 9u;
    uint32_t width = ((uint32_t)c->crtc[0x01] + 1u) * dots;
    // Vertical: CR12 plus its two overflow bits in CR07 (bit 1 = VDE bit 8,
    // bit 6 = VDE bit 9).
    uint32_t vde = c->crtc[0x12];
    if (c->crtc[0x07] & 0x02u)
        vde |= 0x100u;
    if (c->crtc[0x07] & 0x40u)
        vde |= 0x200u;
    uint32_t height = vde + 1u;
    // Stride: the Offset register counts in units of eight bytes in a
    // 256-colour mode (mode 13h's 40 for 320 pixels is the canonical case).
    uint32_t stride = (uint32_t)c->crtc[0x13] * 8u;
    // Start address: CR0C/CR0D, extended upward by the Cirrus CR1B/CR1D
    // bits so the whole 1 MB is reachable.
    uint32_t start = ((uint32_t)c->crtc[0x0C] << 8) | c->crtc[0x0D];
    start |= ((uint32_t)(c->crtc[0x1B] & 0x01u) << 16);
    start |= ((uint32_t)(c->crtc[0x1B] & 0x0Cu) >> 2) << 17;
    start *= 4u; // the address counter steps a doubleword per unit

    if (width == 0 || width > 2048u || height == 0 || height > 1536u || stride < width)
        return; // a half-programmed CRTC mid-mode-set; wait for the rest
    // A start address that pushes the raster off the end is the BASE being
    // wrong, not the mode: scanning from 0 is the useful recovery and the one
    // this has always done.  It is not a bound on the SPAN, though -- the
    // Offset register reaches stride 2040 and height reaches 1536, which is
    // 3,133,440 bytes of raster over a 1 MB store, and resetting the base does
    // nothing about that.
    if ((uint64_t)start + (uint64_t)stride * height > C54M30_VRAM)
        start = 0;
    c->scan_start = start;

    uint32_t prev_w = c->display.width, prev_h = c->display.height, prev_stride = c->display.stride;
    const uint8_t *prev_bits = c->display.bits;
    c->display.format = PIXEL_8BPP;
    // The card has no blank buffer, so a raster its 1 MB cannot back scans
    // nothing rather than showing some other part of VRAM as a picture.
    display_set_scanout(&c->display, c->vram, C54M30_VRAM, start, stride, width, height, NULL, 0);
    c54m30_present(c);

    if (c->display.width != prev_w || c->display.height != prev_h || c->display.stride != prev_stride ||
        c->display.bits != prev_bits) {
        c->display.shape_dirty = true;
        LOG(2, "54M30: mode set: %ux%u 8 bpp, stride %u, start $%05X", c->display.width, c->display.height,
            c->display.stride, start);
    }
}

static uint16_t io_read16(void *ctx, uint32_t offset) {
    return (uint16_t)io_rd(ctx, offset, 2, false);
}

static void io_write16(void *ctx, uint32_t offset, uint16_t value) {
    io_write8(ctx, offset, (uint8_t)(value >> 8));
    io_write8(ctx, offset + 1, (uint8_t)value);
}

static uint32_t io_read32(void *ctx, uint32_t offset) {
    return io_rd(ctx, offset, 4, false);
}

static uint8_t io_peek8(void *ctx, uint32_t offset) {
    return (uint8_t)io_rd(ctx, offset, 1, true);
}
static uint16_t io_peek16(void *ctx, uint32_t offset) {
    return (uint16_t)io_rd(ctx, offset, 2, true);
}
static uint32_t io_peek32(void *ctx, uint32_t offset) {
    return io_rd(ctx, offset, 4, true);
}

static void io_write32(void *ctx, uint32_t offset, uint32_t value) {
    io_write16(ctx, offset, (uint16_t)(value >> 16));
    io_write16(ctx, offset + 2, (uint16_t)value);
}

// The legacy block, indexed by the real port number so both windows land
// in one register file.
// A wider access's later ports wrap within the 256-byte port file, which
// io_rd8's decode applies to each byte.
static uint8_t vga_read8(void *ctx, uint32_t offset) {
    return (uint8_t)io_rd(ctx, (C54M30_VGA_IO_BASE + offset) & 0xFFu, 1, false);
}

static void vga_write8(void *ctx, uint32_t offset, uint8_t value) {
    io_write8(ctx, (C54M30_VGA_IO_BASE + offset) & 0xFFu, value);
}

static uint16_t vga_read16(void *ctx, uint32_t offset) {
    return (uint16_t)io_rd(ctx, (C54M30_VGA_IO_BASE + offset) & 0xFFu, 2, false);
}

static void vga_write16(void *ctx, uint32_t offset, uint16_t value) {
    vga_write8(ctx, offset, (uint8_t)(value >> 8));
    vga_write8(ctx, offset + 1, (uint8_t)value);
}

static uint32_t vga_read32(void *ctx, uint32_t offset) {
    return io_rd(ctx, (C54M30_VGA_IO_BASE + offset) & 0xFFu, 4, false);
}

static uint8_t vga_peek8(void *ctx, uint32_t offset) {
    return (uint8_t)io_rd(ctx, (C54M30_VGA_IO_BASE + offset) & 0xFFu, 1, true);
}
static uint16_t vga_peek16(void *ctx, uint32_t offset) {
    return (uint16_t)io_rd(ctx, (C54M30_VGA_IO_BASE + offset) & 0xFFu, 2, true);
}
static uint32_t vga_peek32(void *ctx, uint32_t offset) {
    return io_rd(ctx, (C54M30_VGA_IO_BASE + offset) & 0xFFu, 4, true);
}

static void vga_write32(void *ctx, uint32_t offset, uint32_t value) {
    vga_write16(ctx, offset, (uint16_t)(value >> 16));
    vga_write16(ctx, offset + 2, (uint16_t)value);
}

// ============================================================
// Device lifecycle
// ============================================================

static const char *c54m30_name(const pci_device_t *dev) {
    (void)dev;
    return "Cirrus 54M30";
}

// The card's display, once a mode has been programmed.  Before that the
// descriptor has no geometry and the card advertises nothing.
static display_t *c54m30_display(pci_device_t *dev) {
    c54m30_t *c = (c54m30_t *)dev->priv;
    return (c && c->display.width && c->display.height) ? &c->display : NULL;
}

// The guest physical address of the first displayed byte: BAR0's base plus
// where the scanout actually starts, as c54m30_update derived it (CR0C/CR0D
// with the CR1B extension, and the fall-back to 0 for a start that runs the
// raster off the end).  The display memory sits at the bottom of the 16 MB
// aperture, byte for byte.  0 with no scanout or no aperture decoded.
static uint64_t c54m30_fb_base(pci_device_t *dev) {
    c54m30_t *c = (c54m30_t *)dev->priv;
    if (!c || !c->display.bits || !pci_cfg_bar_enabled(dev, C54M30_BAR_FB))
        return 0;
    return (uint64_t)pci_cfg_bar_base(dev, C54M30_BAR_FB) + c->scan_start;
}

// The display memory a power cycle loses (the bus default, card_slots_power_cycle).
static size_t c54m30_vram(pci_device_t *dev, uint8_t **base) {
    c54m30_t *c = (c54m30_t *)dev->priv;
    *base = c ? c->vram : NULL;
    return c ? C54M30_VRAM : 0;
}

static void c54m30_reset(pci_device_t *dev, config_t *cfg) {
    (void)cfg;
    c54m30_t *c = (c54m30_t *)dev->priv;
    if (!c)
        return;
    // PCI RST# clears the register file; display memory is DRAM and its
    // contents are not defined by reset, so the buffer is left alone.
    memset(c->reg, 0, sizeof(c->reg));
    memset(c->seq, 0, sizeof(c->seq));
    memset(c->crtc, 0, sizeof(c->crtc));
    memset(c->gr, 0, sizeof(c->gr));
    memset(c->attr, 0, sizeof(c->attr));
    memset(&c->blt, 0, sizeof(c->blt)); // and no BLT survives RST#
    c->win_logged = 0;
    c->seq[0x06] = C54M30_SR06_LOCKED; // extensions locked out of reset
    c->seq_index = 0;
    c->crtc_index = 0;
    c->gr_index = 0;
    c->attr_index = 0;
    c->attr_data = false;
    ramdac_seq_init(&c->dac_seq, RAMDAC_SPLIT_INDEX);
    // The hidden DAC register is part of that register file, and it powers up at zero: six-bit
    // palette data, and the $3C6 door shut.  Carrying an eight-bit selection across a reset
    // makes every VGA palette write afterwards four times too dark for a guest rebooting out
    // of a session where its Cirrus driver ran in eight-bit mode.
    c->hidden_dac = 0;
    c->dac_8bit = false;
    c->pelmask_reads = 0;
    c->cursor_x = c->cursor_y = 0;
    memset(c->xdac, 0, sizeof(c->xdac));
    // The palette powers up all-zero — i.e. black — which is what a
    // monitor shows before the video circuitry drives it.
    memset(c->dac, 0, sizeof(c->dac));
    for (int i = 0; i < 256; i++)
        c->clut[i] = (rgba8_t){0, 0, 0, 0xFFu};
    c->display.clut = c->clut;
    c->display.clut_len = 256;
    c->display.format = PIXEL_8BPP;
    // The mode is derived from the registers just cleared, so there is none
    // until the firmware programs one: without this the display op kept
    // presenting the old geometry over stale memory, because "keep the last
    // good mode" (c54m30_update) also ignores the reset state.
    c->display.width = 0;
    c->display.height = 0;
    c->display.bits = NULL;
    c->scan_start = 0;
    c->display.clut_dirty = true;
    c->display.shape_dirty = true;
}

static void c54m30_teardown(pci_device_t *dev, config_t *cfg) {
    (void)cfg;
    c54m30_t *c = (c54m30_t *)dev->priv;
    if (!c)
        return;
    free(c->compose);
    free(c->vram); // `c` itself is the bus's (priv_size)
}

static void c54m30_checkpoint_save(pci_device_t *dev, checkpoint_t *cp) {
    c54m30_t *c = (c54m30_t *)dev->priv;
    if (!c || !cp)
        return;
    system_write_checkpoint_data(cp, c->reg, sizeof(c->reg));
    system_write_checkpoint_data(cp, c->seq, sizeof(c->seq));
    system_write_checkpoint_data(cp, c->crtc, sizeof(c->crtc));
    system_write_checkpoint_data(cp, c->gr, sizeof(c->gr));
    system_write_checkpoint_data(cp, c->attr, sizeof(c->attr));
    system_write_checkpoint_data(cp, c->dac, sizeof(c->dac));
    // The port latches: a checkpoint taken between an index write and its
    // data write, or partway through a palette entry, must resume there.
    // The hidden DAC goes with them: its 8-bit mode decides how the palette
    // below is materialised, and the $3C6 read count is its unlock sequence.
    uint8_t latches[11] = {c->seq_index,           c->crtc_index,   c->gr_index,          c->attr_index,
                           c->attr_data ? 1u : 0u, c->dac_seq.widx, c->dac_seq.ridx,      c->dac_seq.phase,
                           c->pelmask_reads,       c->hidden_dac,   c->dac_8bit ? 1u : 0u};
    system_write_checkpoint_data(cp, latches, sizeof(latches));
    // ...and the components of a palette entry written partway
    system_write_checkpoint_data(cp, c->dac_seq.pending, sizeof(c->dac_seq.pending));
    system_write_checkpoint_data(cp, &c->cursor_x, sizeof(c->cursor_x));
    system_write_checkpoint_data(cp, &c->cursor_y, sizeof(c->cursor_y));
    system_write_checkpoint_data(cp, c->xdac, sizeof(c->xdac));
    system_write_checkpoint_data(cp, c->vram, C54M30_VRAM);
    // A system-to-screen BLT half-fed by the CPU is the only engine state not already in the
    // register shadows; without it a restore would leave the guest polling a status bit that
    // no longer has a transfer behind it.
    system_write_checkpoint_data(cp, &c->blt, sizeof(c->blt));
}

static void c54m30_checkpoint_restore(pci_device_t *dev, checkpoint_t *cp) {
    c54m30_t *c = (c54m30_t *)dev->priv;
    if (!c || !cp)
        return;
    system_read_checkpoint_data(cp, c->reg, sizeof(c->reg));
    system_read_checkpoint_data(cp, c->seq, sizeof(c->seq));
    system_read_checkpoint_data(cp, c->crtc, sizeof(c->crtc));
    system_read_checkpoint_data(cp, c->gr, sizeof(c->gr));
    system_read_checkpoint_data(cp, c->attr, sizeof(c->attr));
    system_read_checkpoint_data(cp, c->dac, sizeof(c->dac));
    uint8_t latches[11] = {0};
    system_read_checkpoint_data(cp, latches, sizeof(latches));
    c->seq_index = latches[0];
    c->crtc_index = latches[1];
    c->gr_index = latches[2];
    // attr_index and dac_phase index fixed arrays; the live write paths keep
    // them in range (& 0x1F, wrap at 3), and a checkpoint is file content.
    c->attr_index = latches[3] & (C54M30_ATTR_REGS - 1u);
    c->attr_data = latches[4] != 0;
    ramdac_seq_init(&c->dac_seq, RAMDAC_SPLIT_INDEX);
    c->dac_seq.widx = latches[5];
    c->dac_seq.ridx = latches[6];
    c->dac_seq.phase = latches[7] < 3u ? latches[7] : 0u;
    c->pelmask_reads = latches[8];
    c->hidden_dac = latches[9];
    c->dac_8bit = latches[10] != 0; // before c54m30_materialise reads it
    system_read_checkpoint_data(cp, c->dac_seq.pending, sizeof(c->dac_seq.pending));
    system_read_checkpoint_data(cp, &c->cursor_x, sizeof(c->cursor_x));
    system_read_checkpoint_data(cp, &c->cursor_y, sizeof(c->cursor_y));
    system_read_checkpoint_data(cp, c->xdac, sizeof(c->xdac));
    system_read_checkpoint_data(cp, c->vram, C54M30_VRAM);
    system_read_checkpoint_data(cp, &c->blt, sizeof(c->blt));
    // The palette view and the scanout descriptor are DERIVED: rebuild them
    // rather than checkpointing pointers into a buffer that has moved.
    for (unsigned i = 0; i < 256; i++)
        c54m30_materialise(c, i);
    c->display.bits = NULL; // force c54m30_update to re-derive
    c->display.width = 0;
    c54m30_update(c);
    c->display.clut_dirty = true;
    c->display.shape_dirty = true;
    display_mark_dirty(&c->display);
}

static const pci_device_ops_t c54m30_ops = {
    .display = c54m30_display,
    .fb_base = c54m30_fb_base,
    .on_vbl = c54m30_on_vbl,
    .vram = c54m30_vram,
    .reset = c54m30_reset,
    .teardown = c54m30_teardown,
    .checkpoint_save = c54m30_checkpoint_save,
    .checkpoint_restore = c54m30_checkpoint_restore,
    .name = c54m30_name,
};

// The card's faces: the BAR0 framebuffer, the BAR1 registers and the fixed
// legacy $3B0-$3DF block.  One table each serves every card.
MEMORY_IFACE(fb);
MEMORY_IFACE(io);
MEMORY_IFACE(vga);

// The bus has allocated `dev` and its c54m30_t and reset the header.
static int c54m30_init(pci_device_t *dev, config_t *cfg, const rom_image_t *rom, const slot_opts_t *opts) {
    (void)rom;
    (void)opts;
    c54m30_t *c = (c54m30_t *)dev->priv;
    uint8_t *vram = (uint8_t *)calloc(1, C54M30_VRAM);
    uint8_t *compose = (uint8_t *)calloc(1, C54M30_VRAM);
    if (!vram || !compose) {
        free(vram);
        free(compose);
        return -ENOMEM;
    }
    c->dev = dev;
    c->cfg = cfg;
    c->vram = vram;
    c->compose = compose;
    c->display.sync_pixels = c54m30_sync_pixels;
    c->display.sync_ctx = c;
    c->display.cpu_mem = vram; // CPU stores into it are tracked (display.h)
    c->display.cpu_mem_size = C54M30_VRAM;
    display_set_monitor(&c->display, "vga"); // the one monitor its port takes

    c54m30_reset(dev, cfg);

    pci_bar_backing_iface(dev, C54M30_BAR_FB, &fb_iface, c);
    pci_bar_backing_host(dev, C54M30_BAR_FB, fb_host_page);
    pci_bar_backing_iface(dev, C54M30_BAR_IO, &io_iface, c);
    // The legacy VGA block: a contiguous strapped claim (match mask 0), not
    // a BAR.  Faking a BAR for it would be worse than doing nothing —
    // Open Firmware would size it, assign it, and invent an address the
    // card does not decode.
    pci_device_add_fixed_region(dev, PCI_SPACE_IO, C54M30_VGA_IO_BASE, C54M30_VGA_IO_SPAN, 0, 0, &vga_iface, c);

    LOG(2, "54M30: seated in slot %d: %u KB display memory, no interrupt line", dev->slot_index, C54M30_VRAM >> 10);
    return 0;
}

// The monitor a socketed card can drive.  Without one the configuration
// could not plug a monitor into the card at all: the screen stayed on the
// Mac's own video, which an operating system driving the 54M30 (OS/2 Warp
// for the PowerPC on an 8500, Windows NT) never draws on.  The mode is the
// guest's, programmed through the VGA CRTC; this row only says what is
// connected.  A VGA monitor, as on the Network Server's own port.
static const int c54m30_depths[] = {8, 0}; // what c54m30_update presents
static const struct nubus_monitor c54m30_monitors[] = {
    {.id = "vga", .monitor = "vga", .width = 640, .height = 480, .depths = c54m30_depths, .sense_code = 6},
    {.id = NULL},
};

// A PCI device like any other: soldered down on the Network Server logic
// board, where the slot table names it, and offered on every PCI socket
// besides.  In a socket it is a PC card in a Mac: with no FCode PROM, Open
// Firmware and the Mac OS leave it alone (a Mac's own video stays the
// console), and an operating system with its own Cirrus driver -- Windows
// NT's cirrus.sys -- drives it through BAR0 and the legacy VGA window.
const pci_card_kind_t cirrus_54m30_kind = {
    .id = "cirrus_54m30",
    .class_name = "cirrus54m30",
    .display_name = "Cirrus Logic 54M30 VGA card",
    .attach = PCI_ATTACH_PCI,
    .card_class = "display",
    .ops = &c54m30_ops,
    .decl = &c54m30_decl,
    .priv_size = sizeof(c54m30_t),
    .init = c54m30_init,
    .monitors = c54m30_monitors,
};
