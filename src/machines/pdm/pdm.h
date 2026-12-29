// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// pdm.h
// The PDM family (Power Macintosh 6100/7100/8100) — the first machines whose
// main CPU is the PowerPC 601.
//
// Board model: HMC (memory controller: serial config, RAM bank windows,
// machine ID) + AMIC (everything I/O: decode, pseudo-VIA1/2, interrupt
// control, DMA register file, sound engine, video control) around silicon
// the repo already models (Cuda, 6522, 53C96, SCC).  Register truth is
// verified against the shipping ROM; source citations in the .c files use
// the primary documents (Apple Developer Notes, schematics, MPC601 UM).
//
// The core of the family is the machine skeleton that carries the HWInit
// boot ladder (pdm-rom-ladder rungs L1-L12): the memory map with all ROM
// alias windows, the HMC with both boot-time measurement mechanisms, the
// AMIC register file, and Cuda on the pseudo-VIA1 transport.

#ifndef GS_MACHINES_PDM_H
#define GS_MACHINES_PDM_H

#include "amic_enet.h" // amic_enet_t, the Ethernet DMA
#include "ariel.h" // ariel_t, the Ariel CLUT/DAC
#include "board_io.h" // board_io_t, the island decode engine
#include "cpuid_page.h" // cpuid_page_t, the machine-ID page
#include "display.h"
#include "display_class.h"
#include "display_ramdac.h"
#include "machine.h"
#include "memory.h"
#include "nubus.h" // struct nubus_slot_decl, for the shared slot table below
#include "ppc_build.h" // ppc_core_t
#include "ram_banks.h"
#include "swim3.h"
#include "system_internal.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct cuda; // the shared behavioral Cuda model (core/peripherals/cuda.h)
struct object;
struct scsi_53c96; // the shared 53C9x register core (peripherals/scsi_53c96.h)

// How the memory controller places SIMM banks (hmc.c).
typedef enum pdm_bank_layout {
    PDM_BANKS_MOVABLE = 0, // 6100: placement follows the SIMM_BANK_SIZE code
    PDM_BANKS_FIXED, // 7100/8100: fixed windows at $01000000 + n*$04000000
} pdm_bank_layout_t;

// Up to 8 SIMM banks (8100) plus the soldered motherboard bank.
#define PDM_MAX_BANKS 8

// Per-model board descriptor (pure data; the shared family interprets it).
typedef struct pdm_board_desc {
    uint16_t machine_id; // low half of $5FFFFFFC: $3010 / $3012 / $3013
    uint32_t bus_hz; // bus clock (30/33.33/40 MHz)
    pdm_bank_layout_t bank_layout;
    int bank_count; // SIMM bank windows this board decodes
    // Extra bus cycles charged per load while the HMC wait-state config bit
    // is set — sized so HWInit's bus-ratio measurement lands on the real
    // machine's CPU:bus ratio (pinned at pdm-rom-ladder rung L7).
    uint32_t wait_state_penalty;
    // 8100 only: the discrete 53CF96 on the fast internal bus (SCSI bus 0,
    // register file at island +$11000, AMIC DMA channel B).
    bool has_fast_scsi;
    // The lowest NuBus slot BART decodes and whose /NMRQ reaches AMIC's
    // pseudo-VIA2 slot bank (through $E): $B on the 6100/7100/8100 (decoded,
    // never a connector), $A on the Workgroup Server 9150, whose fourth
    // connector there lands on the FAT AMIC's slot bank bit 1 (wgs9150.c).
    uint8_t first_nubus_slot;
} pdm_board_desc_t;

// === HMC state (hmc.c) ======================================================

typedef struct pdm_hmc {
    // The one software-visible register: 35 bits accessed serially, LSB
    // first (bits 0-31 in `cfg_lo`, 32-34 in `cfg_hi`), plus the bit
    // pointer reset by any byte write to +8.
    uint32_t cfg_lo;
    uint32_t cfg_hi;
    uint32_t bit_ptr;
    // Derived placement state (recomputed on config writes)
    uint32_t active_code; // SIMM_BANK_SIZE code currently mapped (0-3)
    bool wait_state; // config bit 8 — the bus-ratio measurement wait state
    // Bank inventory carved from the machine's RAM at init (host offsets into
    // the RAM allocation; motherboard bank is host offset 0)
    uint32_t mb_size; // soldered bank size (8 MB, or 4 MB small configs)
    uint32_t bank_size[PDM_MAX_BANKS];
    uint32_t bank_host_off[PDM_MAX_BANKS];

    // --- As built: outside the block (PDM_HMC_SAVED) and the reset ---------
    const struct pdm_board_desc *desc; // the bank layout and the wait-state penalty
    memory_map_t *map; // the DRAM it decodes
    memory_interface_t wait_interface; // page 0 while the wait state is on
    ram_banks_t ram; // the DRAM decode (ram_banks.h)
    struct pdm_video *video; // its scan base is configuration bit 33 (connect)
} pdm_hmc_t;

// The HMC's block: its registers and bank inventory, up to the as-built tail.
#define PDM_HMC_SAVED offsetof(pdm_hmc_t, desc)

// === AMIC state (amic.c) ====================================================

// Pseudo-VIA2 / slot+device interrupt bank ($50F26000)
typedef struct pdm_via2 {
    uint8_t slot_ifr; // $50F26002 — active-low slot levels + VBL latch; reset $7F
    uint8_t slot_ier; // $50F26012 — enables (slot_irq_bits | VBL)
    uint8_t dev_ier; // $50F26013 — enables (mask $3B)
    uint8_t dev_levels; // active-high internal view of the device sources
    uint8_t misc[8]; // +0/+1/+4/+5/+10... benign byte registers
} pdm_via2_t;

// One AMIC DMA channel's software-visible register set (control byte plus
// the address/count bytes the drivers program).
typedef struct pdm_dma_ch {
    uint32_t addr;
    uint16_t count;
    uint8_t ctrl;
    // Internal transfer offset (SCC channels): RST and any address-register
    // write zero it, transfers advance it, and the address bytes read back
    // as addr+offset — the live ring pointer.  The 8.1 SerialDMA HAL never
    // writes the address register at all; it relies on RST rewinding the
    // channel to its ring start for every frame.
    uint16_t xfer_off;
    // The count last written (SCC receive channels): with RELOAD set the
    // engine reloads it at terminal count and keeps running.
    uint16_t count_reload;
} pdm_dma_ch_t;

// SWIM3 floppy controller ($50F16000, 16 byte-wide registers at stride
// $200): the shared model (core/peripherals/swim3.h), bound to the AMIC
// floppy DMA channel and the pseudo-VIA2 interrupt bank in pdm/swim3.c.
// Drive and media state lives in the shared floppy module (the floppy object);
// the struct's prefix is checkpointed as its own block; its pointer tail is
// bound once, in connect (pdm_swim3_bind).  It is its own object
// (machine.board.amic.floppy.fdc); the AMIC's pointer to it is outside the
// part of the AMIC a reset clears.

typedef struct pdm_amic {
    // Interrupt control register $50F2A000
    uint8_t icr_mode; // INTMODE (bit 6)
    uint8_t icr_latch; // CPUINT latch (bit 7)
    uint8_t icr_seen; // source picture at the last recompute (edge detect)
    // DMA engine registers
    uint8_t dma_base[4]; // $50F31000-3: window base bytes [31:24]..[7:0]
    pdm_dma_ch_t scsi[2]; // $50F32000/4 addr, $50F32008/9 ctrl
    pdm_dma_ch_t floppy; // $50F32060/64/68
    pdm_dma_ch_t scc[4]; // $50F32080/90/A0/B0 (TxA RxA TxB RxB)
    amic_enet_regs_t enet; // Ethernet receive ring and transmit sets (amic_enet.h)
    uint16_t dma_berr_en, dma_berr_flag; // $50F32100/2 (inert)
    // Sound block $50F14000 (registers; engine + codec model in awacs.c)
    uint8_t snd[0x20];
    // Video control $50F28000 + Ariel CLUT $50F24000 (handlers in ariel.c)
    uint8_t vid_mode; // $50F28000 (reset $9F: blanked)
    uint8_t vid_depth; // $50F28001
    uint8_t vid_sense; // $50F28002 (drive bits; sense readback stubbed)
    uint8_t vid_test; // $50F28003
    ariel_t ariel; // the Ariel CLUT/DAC (runtime/ariel.h): sequencer, control, key, table
    uint8_t snd_out_buf; // sound-out ping-pong: next buffer to complete (0/1)
    uint8_t snd_in_buf; // sound-in ping-pong: next buffer to fill (0/1)
    pdm_via2_t via2;
    // AWACS codec register shadows (write-only on hardware, loaded through
    // the $40/hi/lo/$C0 command-port handshake; awacs.c).  Only 0/1/2/4 are
    // ever addressed by PDM software.
    uint16_t codec[8];
    double snd_half_start_ns; // when the in-flight output half began playing
    uint64_t snd_frames; // output sample frames rendered since power-on (machine.sound.frames)
    int32_t snd_peak; // loudest |sample| pushed to the host since power-on
    uint64_t snd_underruns; // half-buffers the guest never consumed (machine.sound.overruns)
    // ICR source levels (bits 0-5), recomputed by pdm_amic_recompute
    uint8_t icr_sources;

    // --- As built: outside the block (PDM_AMIC_SAVED) and the reset ---------
    // The infrastructure it reaches: the scheduler its engines run on, the
    // CPU whose external interrupt it drives, the clock its raster counts.
    struct scheduler *sched;
    sched_event_t ev_vbl, ev_scsi_pump, ev_scc_tx_a, ev_scc_tx_b, ev_scc_rx_a, ev_scc_rx_b, ev_sndout, ev_sndin,
        ev_enet_rx,
        ev_enet_tx; // its event types (scheduler handles)
    struct ppc *cpu;
    uint32_t cpu_hz;
    uint8_t slot_irq_bits; // the pseudo-VIA2 slot-bank bits the board's slot lines occupy
    // Its cells (typed pointers to its children): the PowerPC core's
    // low-speed chips the root moves under it (Curio's ESCC, the pseudo-VIA1,
    // Cuda, the RTC), the Curio SCSI bus (its 53C94 cell is scsi96[0]) and the
    // 8100's discrete 53CF96 (scsi96[1]; NULL elsewhere), the SuperDrive and
    // its SWIM3, Ariel's scanout and the sound engine's host side.
    ppc_core_t core;
    struct scsi *scsi_bus;
    struct scsi_53c96 *scsi96[2];
    struct floppy *fd;
    swim3_t *swim3;
    struct pdm_video *video;
    struct pdm_awacs *awacs;
    // The MACE in Curio and the Ethernet DMA between it and the window; the
    // AppleTalk network its AAUI port is cabled to (NULL: no cable).
    struct mace *mace;
    amic_enet_t enet_dma;
    struct atalk_conn *atalk;
    // Its island decode: the range table bound to its VIA and SCC.  Host
    // pointers, built at construction and in connect, never checkpointed.
    board_io_t io;
} pdm_amic_t;

// The AMIC's block: the register file and the ICR sources, up to the
// as-built tail.
#define PDM_AMIC_SAVED offsetof(pdm_amic_t, sched)

// === Monitor sense strap (ariel.c) ==========================================
// What is wired to the HDI-45.  The three open-collector sense lines are
// pulled up and a monitor grounds a subset, so the strap IS the monitor
// (Apple, *Designing Cards and Drivers for the Macintosh Family*, 3rd ed.,
// ch. 9).  Code 7 grounds nothing: no monitor connected.
//
// This is the switch that decides whether the machine HAS built-in video at
// all.  Given code 7 the shipping ROM does the rest by itself — it prunes
// every built-in video sResource, and its Start Manager skips allocating the
// DRAM framebuffer — so a NuBus display card becomes the machine's only
// screen, which is what a real PDM does with nothing plugged into the
// built-in port.
#define PDM_SENSE_NONE 0x7u // grounds nothing = nothing connected

typedef struct pdm_monitor_kind {
    const char *id; // config token ("hires", "none", ...)
    const char *monitor; // its shared catalogue id (monitor_catalog.h)
    uint8_t sense; // the 3-bit strap this monitor presents
} pdm_monitor_kind_t;

// Straps this model can express.  Only the eight 3-bit codes are reachable:
// the monitors Apple reached through the EXTENDED sense walk (VGA, GoldFish)
// need a per-line strap this model does not carry, and are deliberately
// absent rather than half-supported.
extern const pdm_monitor_kind_t pdm_monitors[];
const pdm_monitor_kind_t *pdm_monitor_lookup(const char *id);

// hw_profile_t.builtin_video for the three PDM leaves: the registry walks the
// table above through this, and the pick reaches the machine as an argument of
// its construction (machine.boot `monitor=`), so it needs no pdm_ symbol and
// no knowledge of the sense strap.
extern const builtin_video_desc_t pdm_builtin_video;

// The three NuBus connectors behind BART ($B/$C/$D), shared by the 7100
// and the 8100 (pdm.c).  The 6100 declares NULL and no BART instead --
// its single slot needs the optional PDS adapter, which carries the bridge.
extern const struct nubus_slot_decl pdm_nubus_slots_bcd[];

// === The 8100's board, which the Workgroup Server 9150 is ==================
// The Workgroup Server 9150 is the 8100's board in a tower case (wgs9150.c):
// what the three profiles share is written once here.

// 8 MB soldered + four SIMM pairs, carved into fixed-window banks of
// {2,8,32} MB: every total the pairs make, up to 264 MB (pm8100.c).
extern const uint32_t pm8100_ram_options_kb[];
// Its two SCSI buses: the fast internal bus (the hard disk) and the Curio
// bus (the CD-ROM drive, the external connector) -- pm8100.c.
extern const storage_bus_decl_t pm8100_storage[];
extern const storage_device_decl_t pm8100_default_storage[];
// The board facts: a 40 MHz bus, eight fixed-window SIMM banks, and the
// discrete 53CF96 on the fast internal bus (island +$11000, DMA channel B).
#define PDM_8100_BOARD_COMMON                                                                                          \
    .bus_hz = 40000000u, .bank_layout = PDM_BANKS_FIXED, .bank_count = 8, .has_fast_scsi = true
// The profile fields: a 601 with the 4 MB ROM, 32 MB of the 264 MB, the
// 8100's SIMM totals, the SuperDrive, the Curio bus with its CD-ROM bay,
// LocalTalk, the AppleCD 300i Plus, Ariel's built-in video and the PDM PRAM
// and family.  A model file includes slot_tables.h and pram_defaults.h
// for the names it expands to.
#define PDM_8100_PROFILE_COMMON                                                                                        \
    .cpu_model = CPU_MODEL_PPC601, .mmu_kind = MMU_PPC_601, .address_bits = 32, .ram_default = 0x2000000,              \
    .ram_max = 0x10800000, .rom_size = 0x400000, .ram_options = pm8100_ram_options_kb,                                 \
    .floppy_slots = mac_floppy_slots_1hd, .floppy_path = "machine.board.amic.floppy", .storage = pm8100_storage,       \
    .default_storage = pm8100_default_storage, .appletalk = true, .cdrom_drive = &scsi_cd_drive_applecd_300i_plus,     \
    .builtin_video = &pdm_builtin_video, .pram = &pram_defaults_pdm, .family = &pdm_family.ops

// === Video presentation state (ariel.c) =====================================
// Everything here is DERIVED from the amic register file (vid_mode/vid_depth/
// clut) and rebuilt on init, reset and checkpoint restore — never saved.
typedef struct pdm_video {
    display_t display; // the display descriptor (pdm_video_display)
    // Where its registers are: the AMIC's register file (mode, depth, sense,
    // Ariel) and the HMC's configuration (the scan base, bit 33), joined in
    // connect; the DRAM it scans.
    const pdm_amic_t *amic;
    const pdm_hmc_t *hmc;
    memory_map_t *map;
    rgba8_t clut_view[256]; // depth-windowed palette the renderer indexes
    uint8_t *blank; // black raster presented while the blank bit is set
    uint8_t sense; // monitor strap (PDM_SENSE_NONE = nothing connected)
    bool mono; // that monitor is monochrome (the catalogue's `grays`)
    // The descriptor is derived from the AMIC's, Ariel's and the HMC's
    // registers; their loads mark it stale and the next reader derives it
    // (pdm_video_display)
    bool stale;
    // machine.video -- the framebuffer node every display source exposes
    // (display_class.h).
    display_fb_node_t fb_node;
    struct object *video_node;
} pdm_video_t;

// === BART state (bart.c) ====================================================

// Base of the BART register file — "slot $0 standard slot space" by NuBus
// numbering, and the address the ROM's presence probe reads.
#define PDM_BART_BASE 0xF0000000u

// One address window BART claims with nothing behind it (empty slot space,
// or the whole register page on a board with no bridge).  The context a
// fault handler needs: what address it was and what to call it in a log.
typedef struct pdm_bart_window {
    uint32_t base;
    char what[24]; // window name, used in the memory map and in fault logs
} pdm_bart_window_t;

// Three connectors x (standard + super slot space), the PDS slot-$E window,
// and the no-bridge register page — plus the 9150's slot $A pair.
#define PDM_BART_WINDOWS 10

typedef struct pdm_bart {
    uint8_t slow; // $F0000001 — wait-state bit (latch; the ROM never writes it)
    uint8_t slot_e_off; // $F0000011 — $80 = BART's slot-$E path disabled
    uint8_t burst[14]; // per-slot block-transfer enables, slot 1..14 (bit 0)
    uint32_t reset_pulses; // NuBus /RESET pulses issued (diagnostic)

    // --- As built: outside the block (PDM_BART_SAVED) and the reset ---------
    struct config *machine; // the machine whose cards its /RESET pulse reaches
    uint8_t first_slot; // the lowest slot it decodes and routes a line for
    pdm_amic_t *amic; // where its slots' /NMRQ lines land (the board's connect)
    struct nubus_decode *slots; // its decode of its slots' space
    memory_interface_t reg_interface; // $F0000000, its register file
    // The windows it claims with nothing behind them: empty slot space
    pdm_bart_window_t window[PDM_BART_WINDOWS];
    int window_count;
} pdm_bart_t;

// BART's block: its register latches, up to the as-built tail.
#define PDM_BART_SAVED offsetof(pdm_bart_t, machine)

// === The board ==============================================================

// The AWACS sound engine's host side (awacs.c): the staging buffers, the
// machine.board.amic.sound node and its audio-in source.  Its registers are
// the AMIC's, which it reaches through `amic` (joined by the AMIC's
// connect).
typedef struct pdm_awacs {
    int16_t *stage; // one output half-buffer of staged stereo samples
    int16_t *in_stage; // one input half-buffer
    struct object *object; // the sound node
    struct audio_in_source *ain; // the microphone source (machine.board.amic.sound.audioin)
    const pdm_amic_t *amic;
} pdm_awacs_t;

// machine.board: the glue that decodes the CPU bus -- the I/O island it
// splits between the AMIC and the HMC, the ROM windows, the machine-ID page
// -- with typed pointers to its chips (its children).
typedef struct pdm_board {
    const struct pdm_board_desc *desc;
    config_t *cfg; // the machine the board is (its frame tick's way back)
    pdm_hmc_t *hmc; // machine.board.memory_controller
    pdm_amic_t *amic; // machine.board.amic
    pdm_bart_t *bart; // machine.board.nubus_bridge; NULL on a 6100 (no bridge)
    // With no bridge (the 6100) the board claims BART's register page empty:
    // the presence probe at $F0000000 must fault.
    pdm_bart_window_t no_bridge;
    memory_interface_t io_interface; // $50F00000..$50F4FFFF island
    cpuid_page_t cpuid; // $5FFFF000 machine-ID page (cpuid_page.h)
} pdm_board_t;

static inline const pdm_board_desc_t *pdm_board(config_t *cfg) {
    return (const pdm_board_desc_t *)cfg->machine->board;
}

// The last NuBus slot with a decoded window and a slot-bank line: $E, the
// PDS video pseudo-slot.
#define PDM_LAST_NUBUS_SLOT 0x0E

// The pseudo-VIA2 slot-bank bits the board's slot lines occupy (bit =
// slot - 9, from first_nubus_slot through $E): $3C, or $3E with slot $A.
static inline uint8_t pdm_slot_irq_bits(const pdm_board_desc_t *bd) {
    return (uint8_t)((0x3Fu << (bd->first_nubus_slot - 9u)) & 0x3Fu);
}

// === hmc.c ==================================================================

// machine.board.memory_controller: its banks from the installed RAM, and its
// claim on the DRAM decode space (construction).
extern const class_desc_t pdm_hmc_class;
uint8_t pdm_hmc_read(pdm_hmc_t *h, uint32_t offset); // island offset $40000+
uint8_t pdm_hmc_peek(pdm_hmc_t *h, uint32_t offset); // the same, bit pointer left alone
void pdm_hmc_write(pdm_hmc_t *h, uint32_t offset, uint8_t value);
// The /RESET values of the configuration, and the decode they give.
void pdm_hmc_reset(pdm_hmc_t *h);

// === amic.c =================================================================

// AMIC answers the first 256 KB of the $50F00000 island; HMC the rest.
#define PDM_AMIC_ISLAND_SIZE 0x40000u

// The /RESET values of the register file (the as-built tail is untouched).
void pdm_amic_reset(pdm_amic_t *a);
// Hand the AMIC the PowerPC core's low-speed cells the root moved under it,
// and bind its VIA and SCC island rows (the root's connect).
void pdm_amic_take_core(pdm_amic_t *a, const ppc_core_t *core, const char *model);
uint8_t pdm_amic_read(pdm_amic_t *a, uint32_t offset); // island offsets < PDM_AMIC_ISLAND_SIZE
uint8_t pdm_amic_peek(pdm_amic_t *a, uint32_t offset); // the same, side-effect-free
void pdm_amic_write(pdm_amic_t *a, uint32_t offset, uint8_t value);
// Recompute the ICR source levels and drive the 601 EXT line (level-
// sensitive; called after every flag/enable write).
void pdm_amic_recompute(pdm_amic_t *a);
// The AMIC DMA window's physical base (256 KB aligned), shared by every
// channel and the sound engine.
uint32_t pdm_dma_window_base(const pdm_amic_t *a);
// The host byte a bus master reaches at physical `phys`, through the page
// table (the 7100/8100 fixed bank windows are not host-identity): NULL
// where no host memory decodes it (device space, ROM on a write).
uint8_t *pdm_dma_host_ptr(uint32_t phys, bool write);
// External source lines into the ICR
#define PDM_ICR_VIA1 0
#define PDM_ICR_VIA2 1
#define PDM_ICR_SCC  2
#define PDM_ICR_ENET 3
#define PDM_ICR_DMA  4
#define PDM_ICR_NMI  5
// The receivers of VIA1's and the SCC's interrupt lines (their context the
// AMIC): ICR sources 0 and 2.
void pdm_amic_via1_irq(void *amic, bool active);
void pdm_amic_scc_irq(void *amic, bool active);

// machine.board.amic: the register file and the ICR sources, with the cells
// it decodes as its children.
extern const class_desc_t pdm_amic_class;
// NuBus slot /NMRQ levels into the pseudo-VIA2 slot bank (slot $B -> bit 2,
// $C -> 3, $D -> 4, $E -> 5; the register reads active-low).
void pdm_amic_set_slot_irq(pdm_amic_t *a, int slot, bool level);
// SWIM3's IRQ pin into the pseudo-VIA2 device bank (bit 5, 68k level 2).
void pdm_amic_set_fdc_irq(pdm_amic_t *a, bool level);
// The AMIC floppy DMA channel, as the SWIM3 engine uses it: RUN/direction
// state and one byte in either direction (address advance, count decrement
// and the terminal-count interrupt are the movers' business).
bool pdm_amic_fd_dma_running(pdm_amic_t *a);
bool pdm_amic_fd_dma_get(pdm_amic_t *a, uint8_t *out);
bool pdm_amic_fd_dma_put(pdm_amic_t *a, uint8_t value);

// === bart.c =================================================================
// The NuBus '90 bridge: the $F0000000 register file, the slot-space windows,
// and the recoverable faults an empty slot answers with.  The windows are
// the level beneath the slots' claims.
extern const class_desc_t pdm_bart_class;
// The register page of a board with no bridge (the 6100), claimed empty: the
// presence probe must fault.
void pdm_bart_claim_absent(pdm_bart_window_t *w, memory_map_t *map);
// A card's /NMRQ, which reaches the CPU through AMIC and not through BART:
// the receiver of the bridge's slots' lines (card_slots_connect_irq).
void pdm_bart_slot_irq(void *bart, int slot, bool active);
// The /RESET values of its latches.
void pdm_bart_reset(pdm_bart_t *b);

// === awacs.c ================================================================
// The AWACS codec + AMIC sound engine: the $50F14000 register block, the
// command-port handshake, and the output datapath (half-buffer render into
// the host audio stream).  State lives in pdm_amic_t; these are the
// behavior.
void pdm_awacs_register_events(pdm_amic_t *a); // at the AMIC's construction
// The AWACS host side as the build engine makes it: machine.board.amic.sound,
// a node of sound_class_named("amic_sound").
extern const struct object_build_ops pdm_awacs_build_ops;
uint8_t pdm_awacs_read(pdm_amic_t *a, uint32_t offset); // block offsets 0..$1F
void pdm_awacs_write(pdm_amic_t *a, uint32_t offset, uint8_t value);
// Combinational ICR mirror bytes ($50F2A008/$50F2A00A): per-channel flag
// AND enable summaries the interrupt fabric folds into the DMA source bit.
uint8_t pdm_awacs_irq_summary(const pdm_amic_t *a); // the $0A sound byte

// === swim3.c ================================================================
// The PDM face of the shared SWIM3 model: island offsets 0..$1FFF from
// $50F16000 (index = offset >> 9), the AMIC DMA movers and the pseudo-VIA2
// interrupt sink.  machine.board.amic.floppy.fdc.
extern const class_desc_t pdm_swim3_class;
uint8_t pdm_swim3_read(pdm_amic_t *a, uint32_t off);
// The same register without the read's side effects (an inspection).
uint8_t pdm_swim3_peek(pdm_amic_t *a, uint32_t off);
void pdm_swim3_write(pdm_amic_t *a, uint32_t off, uint8_t value);
void pdm_swim3_bind(pdm_amic_t *a); // in the AMIC's connect

// === ariel.c ================================================================
// Onboard video: the Sonora-model control registers ($50F28000), the Ariel II
// CLUT/DAC ($50F24000), and the scanout descriptor over physical DRAM 0.
// machine.board.amic.display, for the monitor `sense` strapped to the port
// (a sense code, or PDM_SENSE_NONE): a construction parameter.  Its
// descriptor is derived from the registers, on demand once a load marked it
// stale.
extern const class_desc_t pdm_video_class;
void pdm_video_update(pdm_video_t *v); // re-derive the descriptor from the regs
// A load changed registers the descriptor is derived from: the next reader
// derives it again.
void pdm_video_mark_stale(pdm_video_t *v);
display_t *pdm_video_display(pdm_video_t *v);
uint8_t pdm_video_ctl_read(pdm_amic_t *a, uint32_t off); // $50F28000 block
void pdm_video_ctl_write(pdm_amic_t *a, uint32_t off, uint8_t value);
uint8_t pdm_ariel_read(pdm_amic_t *a, uint32_t off); // $50F24000 block
// The same register without the read's RGB-phase step (memory_interface_t.peek_*).
uint8_t pdm_ariel_peek(pdm_amic_t *a, uint32_t off);
void pdm_ariel_write(pdm_amic_t *a, uint32_t off, uint8_t value);

// === pdm.c ==================================================================

extern const struct ppc_family pdm_family;

#endif // GS_MACHINES_PDM_H
