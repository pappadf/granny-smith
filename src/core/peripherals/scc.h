// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// scc.h
// Public interface for Serial Communications Controller (SCC) emulation.

#ifndef SCC_H
#define SCC_H

// === Includes ===
#include "checkpoint.h"
#include "common.h"
#include "line.h"
#include "reg_port.h"

// === Forward Declarations ===
struct scheduler;

// === Type Definitions ===
struct scc;
typedef struct scc scc_t;

// Callback for a frame the guest finished transmitting in SDLC mode on
// channel B, the LocalTalk port: the LLAP header and payload, no CRC.
typedef void (*scc_frame_fn)(void *context, const uint8_t *frame, size_t len);

// The channel inputs a device on the far end of a port can drive.  RR0 reports
// each as the chip does: bit set when the (active-low) pin is asserted.
typedef enum {
    SCC_PIN_DCD = 0, // /DCD -> RR0 bit 3
    SCC_PIN_SYNC, // /SYNC -> RR0 bit 4, in asynchronous mode only
    SCC_PIN_CTS, // /CTS -> RR0 bit 5
} scc_pin_t;

// === Lifecycle (Constructor / Destructor / Checkpoint) ===

// Create an SCC; its interrupt starts unconnected (scc_irq).
// The chip's parameters: its BRG source clocks (Hz), for accurate baud-rate
// timing -- PCLK (7833600, C8M, on the 68k Macs) and RTxC (e.g. 3686400).
typedef struct scc_params {
    uint32_t pclk_hz;
    uint32_t rtxc_hz;
} scc_params_t;
scc_t *scc_init(struct scheduler *scheduler, uint32_t pclk_hz, uint32_t rtxc_hz);
// Load a saved scc over one as built.
void scc_load(scc_t *scc, checkpoint_t *checkpoint);

void scc_delete(scc_t *scc);

void scc_checkpoint(scc_t *restrict scc, checkpoint_t *checkpoint);

// === Operations ===

void scc_clock(scc_t *restrict scc, int n);

void scc_reset(scc_t *restrict scc);

void scc_set_dcd_a(scc_t *restrict scc, unsigned char val);

void scc_set_dcd_b(scc_t *restrict scc, unsigned char val);

void scc_dcd(scc_t *restrict scc, unsigned int ch, unsigned int dcd);

// A line into channel `ch`'s DCD input (the Plus mouse's X1 and Y1): its
// receiver, with scc_port_rx(scc, ch) as the context.
void scc_dcd_in(void *rx, bool level);

int scc_sdlc_send(scc_t *restrict scc, uint8_t *buf, size_t len);

// Route the guest's outgoing LocalTalk frames to `fn` (NULL detaches).  Only
// an SDLC frame on channel B is delivered; anything else the transmitter
// flushes -- async bytes, channel A -- is not a LocalTalk frame.
void scc_set_frame_sink(scc_t *scc, scc_frame_fn fn, void *context);

// A front end that owns channel B's LocalTalk link in place of the chip: an
// I/O processor whose firmware runs LLAP itself (the IIfx and Quadra 900 SCC
// IOP), so the guest's frames never pass through the Z8530's SDLC engine.
// While one is installed, scc_sdlc_send hands the network's frames to
// `rx_frame` instead of the receiver, scc_sdlc_ready asks `ready`, and the
// front end transmits through scc_sdlc_divert_tx.  Like the frame sink it is
// the cable's, not the chip's: a reset keeps it and a checkpoint does not
// carry it.  It is static wiring, installed once when the machine is built;
// `active` says whether the front end has the link now (its state, saved
// with it).
typedef struct scc_sdlc_divert {
    bool (*active)(void *ctx); // the front end runs the link now
    bool (*ready)(void *ctx); // its LocalTalk driver is up
    void (*rx_frame)(void *ctx, const uint8_t *frame, size_t len); // network -> front end
} scc_sdlc_divert_t;

// Install `divert` (NULL removes it).
void scc_set_sdlc_divert(scc_t *scc, const scc_sdlc_divert_t *divert, void *ctx);

// The front end puts a frame on the wire: it goes to the frame sink, as a
// frame the guest transmitted through the chip would.
void scc_sdlc_divert_tx(scc_t *scc, const uint8_t *frame, size_t len);

// A front end's serial driver transmits `len` asynchronous bytes on channel
// `ch` (0 = A, 1 = B) without the chip: they reach the capture, the port's
// output file and its device exactly as bytes the chip sent would.
void scc_port_tx_bytes(scc_t *scc, unsigned int ch, const uint8_t *buf, size_t len);

// Send every byte the guest transmits on channel `ch` (0 = A, 1 = B) in
// asynchronous mode to the host file `path`, created or truncated; NULL
// closes it.  An open output is a device on the cable, so the port's
// ready input (scc_wire_port_ready) goes to its ready level while it is
// open.  False, with nothing changed, when the file cannot be opened.
bool scc_set_output(scc_t *scc, unsigned int ch, const char *path);

// The host file channel `ch`'s output goes to, or NULL when none.
const char *scc_get_output(const scc_t *scc, unsigned int ch);

// How the board wires channel `ch`'s ready input (a printer's DTR): input
// `pin`, at `ready_level` (asserted or not) when the device on the cable is
// ready.  With nothing on the cable the input is not driven, unless
// `driven_empty` (then it reads not-ready).  Static wiring, made when the
// machine is built.  The input follows an open `output` and the port peer's
// lines (scc_set_port_peer).
void scc_wire_port_ready(scc_t *scc, unsigned int ch, scc_pin_t pin, bool ready_level, bool driven_empty);

// A device on channel `ch` drives input `pin` to `asserted`.  The level is
// the device's, not the chip's, so a channel or chip reset keeps it; RR0
// reflects it (SYNC only in asynchronous mode) and a change raises the
// external/status interrupt when the guest enabled it for that input.
void scc_set_input_pin(scc_t *scc, unsigned int ch, scc_pin_t pin, bool asserted);

// The device at the far end of both serial ports' cables (a printer),
// joined to both in the machine's connect.  Which port it is on is its own
// state: per port it drives two lines into the chip, `present` (it is on
// this port's cable) and `ready` (it takes data), whose receivers are
// scc_port_present_in and scc_port_ready_in with the port's scc_port_rx
// context.  The chip keeps a copy of each (its saved state;
// scc_port_present_copy, scc_port_ready_copy) and hands the peer every byte
// the guest transmits on a port it is present on.
typedef struct scc_port_peer {
    const char *(*name)(void *ctx, unsigned int ch); // what `machine.scc.<ch>.device` reports
    void (*tx_byte)(void *ctx, unsigned int ch, uint8_t byte); // guest -> device
} scc_port_peer_t;
typedef struct scc_port_rx {
    scc_t *scc;
    unsigned int ch;
} scc_port_rx_t;
void scc_set_port_peer(scc_t *scc, const scc_port_peer_t *peer, void *ctx);
void *scc_port_rx(scc_t *scc, unsigned int ch);
void scc_port_present_in(void *rx, bool present);
void scc_port_ready_in(void *rx, bool ready);
const bool *scc_port_present_copy(const scc_t *scc, unsigned int ch);
const bool *scc_port_ready_copy(const scc_t *scc, unsigned int ch);

// Device -> guest: `byte` arrives on channel `ch`'s receiver as if from the
// wire (receive FIFO, Rx Character Available, the receive interrupt).
// False when the FIFO is full (Rx Overrun latched, the byte dropped).
bool scc_port_rx_byte(scc_t *scc, unsigned int ch, uint8_t byte);

// Host -> guest as a terminal on the cable sends it (`receive`): the bytes
// queue host-side and arrive at the receiver one character time apart, at the
// channel's programmed rate.  Returns how many fit in the queue (4 KB per
// channel); without a scheduler they arrive at once.
size_t scc_line_send(scc_t *scc, unsigned int ch, const uint8_t *bytes, size_t len);

// True once channel B is in SDLC mode — the guest's AppleTalk driver is up
// and a frame we originate has somewhere to go.
bool scc_sdlc_ready(const scc_t *restrict scc);

// A DMA engine finished feeding a transmit frame into channel `ch` (0 = A,
// 1 = B): flush it as a Tx underrun/EOM would on real hardware.
void scc_dma_tx_complete(scc_t *restrict scc, unsigned int ch);

// Which channels are requesting an interrupt now (bit 0 = channel A, bit 1
// = channel B): an enabled RR3 source of that channel with WR9 MIE set.
// For a host that routes each channel's interrupt to its own source, as
// Heathrow does (ESCC ch-a $0F, ch-b $10); scc_irq still carries the OR.
unsigned scc_irq_channels(const scc_t *scc);

// A DMA engine drains up to `n` received bytes from channel `ch`'s FIFO
// (0 = A, 1 = B) into `dst`, with the same status side effects as CPU data
// reads.  Returns the count transferred.
size_t scc_dma_rx(scc_t *restrict scc, unsigned int ch, uint8_t *dst, size_t n);

// The chip's registers in its own terms: channel 0 (A) or 1 (B), and D/C --
// the data register, or the register WR0's pointer selects.  The SCC knows
// no address: its decoder wires A/B and D/C to whatever address bits the
// board uses.  A read with `peek` leaves the pointer and the FIFO alone.
uint8_t scc_reg_read(scc_t *scc, unsigned channel, bool data, bool peek);
void scc_reg_write(scc_t *scc, unsigned channel, bool data, uint8_t value);
// The same, as a register port: `reg` bit 0 is A/B (1 = channel A), bit 1
// is D/C (1 = data).
extern const reg_port8_t scc_reg_port;

// Enable/disable external loopback (port A TX → port B RX, port B TX → port A RX)
void scc_set_external_loopback(scc_t *scc, bool enabled);

// Query external loopback state
bool scc_get_external_loopback(scc_t *scc);

// === Object-model accessors =================================================
//
// Read-only views used by the `scc` / `scc.a` / `scc.b` object classes.
// `ch` is 0 (A) or 1 (B). Out-of-range channels return false / 0.

uint32_t scc_get_pclk_hz(const scc_t *scc);
uint32_t scc_get_rtxc_hz(const scc_t *scc);

// Channel-level read-out: DCD line, TX-empty, queued RX bytes.
bool scc_channel_dcd(const scc_t *scc, unsigned int ch);
bool scc_channel_tx_empty(const scc_t *scc, unsigned int ch);
unsigned scc_channel_rx_pending(const scc_t *scc, unsigned int ch);
// Bytes the host side is still sending on channel `ch` (`receive`), paced at
// one per character time and not yet in the receive FIFO.
unsigned scc_channel_line_in_pending(const scc_t *scc, unsigned int ch);

// Host-side transmit capture (the mirror of `receive`): every byte the guest
// transmits is held until a driving script drains it, so an emulated serial
// console can be asserted on instead of read out of the `z8530` class's log.
size_t scc_channel_sent_pending(const scc_t *scc, unsigned int ch);
uint64_t scc_channel_sent_dropped(const scc_t *scc, unsigned int ch);
size_t scc_channel_take_sent(scc_t *scc, unsigned int ch, uint8_t *out, size_t max);

// The SCC's node in the machine's tree (its checkpoint block is keyed by
// the node's path, checkpoint_blocks.h).
struct object *scc_object(scc_t *self);

// The SCC as the build engine makes it (machine_build.h), with no parameters;
// the board connects its interrupt.
struct class_desc;
extern const struct class_desc scc_class;

// The interrupt output (/INT, active high here): a computed line whose
// receiver hears every recompute (line_notify), as the boards' IPL
// bookkeeping expects.
line_t *scc_irq(scc_t *scc);
// A received byte or frame landed in a channel's receive buffer (a pulse:
// the word is the channel index, 0 = A) -- what a receive DMA serves on.
pulse_t *scc_rx_arrived(scc_t *scc);

#endif // SCC_H
