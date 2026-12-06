// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// cuda.h
// Behavioral model of the Apple "Cuda" (68HC05, firmware 2.37, part
// 341S0788) system-management MCU on the AV Quadras — Egret's successor,
// owning ADB, PRAM/RTC, the one-second tick, and power control.  Modelled
// functionally (not as an HC05 core) against BOTH sides of the wire:
//   * host side — OS/CudaMgr.a (SendCudaCmd / CudaShiftRegIRQ / CudaInit)
//   * Cuda side — the firmware disassembly distilled in
//     docs/internals/core/peripherals/cuda.md (handshake pin map,
//     the 37-entry pseudo-command dispatch with its 12 REJECTED commands,
//     PRAM = 256 bytes at $0100-$01FF, the RTC counter)
//
// Transport: VIA1's shift register (Cuda is the external shift clock) plus
// three port-B pins:
//   * vCudaTREQ    (PB3, host input)  — active-LOW: Cuda holds it low while
//     it owns the bus / has bytes to send, raises it with the last byte.
//   * vCudaBYTEACK (PB4, host output) — a LEVEL toggled once per byte
//     ("byte serviced, next please"); also the sync-cycle strobe.
//   * vCudaTIP     (PB5, host output) — active-LOW transaction-in-progress.
//
// Distinct from Egret: the BYTEACK toggle (vs viaFull pulse), the inverted
// TIP polarity (vs sysSes active-high), the sync cycle CudaInit runs
// (ByteAck asserted while TIP negated), and the trailing "idle acknowledge"
// byte Cuda clocks after every terminated response — the host spin-waits
// on it (CudaMgr.a <SM6>).

#ifndef GS_CORE_PERIPHERALS_CUDA_H
#define GS_CORE_PERIPHERALS_CUDA_H

#include "checkpoint.h"
#include "common.h"
#include "line.h"
#include "rtc.h"

#include <stdbool.h>
#include <stdint.h>

struct via;
struct rtc;
struct adb;
struct scheduler;

struct cuda;
typedef struct cuda cuda_t;

// === Lifecycle ==============================================================

// Create a Cuda instance.  `adb` backs ADB packets; `sched` drives the
// 1-second tick, autopoll, and the delayed byte pushes the sync protocol
// needs.  Its VIA1 transport and the RTC's store start unconnected
// (Connections, below).
// mode3_clock enables the Mode3Clock RdTime one-second tick (the tick carries
// the RTC). Every machine on this Cuda passes true: System 7.1 on the AV
// Quadras never sends RdTime at boot -- it asks for one-second mode 3 and
// seeds lowmem Time from those ticks, so with the bare tick the guest clock
// counted up from 1 January 1904.
cuda_t *cuda_init(struct adb *adb, struct scheduler *sched, bool mode3_clock);
// Load a saved Cuda over one as built (cuda_checkpoint's block).
void cuda_load(cuda_t *cuda, checkpoint_t *cp);
void cuda_delete(cuda_t *cuda);

// The machine was power-cycled.  Cuda itself stays powered (it is what turns
// the machine on, and it keeps the clock and PRAM), but the host side of the
// VIA1 handshake lost power under it: the transport returns to idle with no
// transaction, response or push in flight, and the asynchronous sources go
// off until the next sync enables them -- the state cuda_init leaves.
void cuda_host_power_cycle(cuda_t *cuda);
void cuda_checkpoint(cuda_t *cuda, checkpoint_t *cp);

// === Connections (line.h) ===================================================
//
// The VIA1 transport, connected by the board: the host's port B (TIP and
// BYTEACK edges) into cuda_pb_in (a port8 receiver), its shift register's
// output into cuda_sr_in (a pulse receiver), and back TREQ (cuda_treq, PB3:
// a computed line whose receiver hears every drive) and each byte Cuda
// clocks into the host's shift register (cuda_sr_out, a pulse).  Cuda pulls
// the host's shift direction (cuda_host_sr_ext_out: the slot for VIA1's
// via_sr_ext_out line).  The clock and PRAM are the RTC's store
// (cuda_rtc_store, rtc.h).  New data on its ADB bus arrives as adb_data's
// pulse (cuda_adb_data_in).
void cuda_pb_in(void *rx, uint8_t level, uint8_t changed);
void cuda_sr_in(void *rx, uint32_t byte);
void cuda_adb_data_in(void *rx, uint32_t word);
line_t *cuda_treq(cuda_t *cuda);
pulse_t *cuda_sr_out(cuda_t *cuda);
const line_t **cuda_host_sr_ext_out(cuda_t *cuda);
rtc_store_t *cuda_rtc_store(cuda_t *cuda);

// The host shifted a byte OUT to Cuda; the host's port B changed.  The
// receivers above, typed.
void cuda_via1_shift_input(cuda_t *cuda, uint8_t byte);
void cuda_via1_pb_input(cuda_t *cuda, uint8_t port_b);

// === Object-model / test helpers ============================================

// Firmware identity string ("Cuda 2.37").

// A fixed set of I2C targets behind pseudo-command $22, consulted after the
// write hook below: the AV video digitizer's DMSD + VDC (av_vdc_attach_cuda,
// wired from av_build_devices once both exist).  `slave_known` names the
// addresses on the bus (a transaction to any other is rejected with an error
// packet); `read` fills `out` with up to `max` bytes from `slave` (odd
// address; with `has_sub`, from subaddress `sub`) and returns the count;
// `write` takes the bytes after the address, subaddress first.  With none
// attached every $22 slave is a NAK.
typedef struct cuda_i2c_targets {
    bool (*slave_known)(uint8_t slave);
    int (*read)(void *ctx, uint8_t slave, bool has_sub, uint8_t sub, uint8_t *out, int max);
    void (*write)(void *ctx, uint8_t slave, const uint8_t *data, int len);
} cuda_i2c_targets_t;
void cuda_attach_i2c_targets(cuda_t *cuda, const cuda_i2c_targets_t *targets, void *ctx);

// A machine-level I2C WRITE target behind pseudo-command $22, consulted
// before the digitizer bus: `slave` is the wire address (bit 0 clear =
// write), `data` the bytes after it (subaddress first).  Returns true when
// the slave is its own.  The TNT's Control pixel-clock synthesiser (device
// $50) is the one such target; a write nobody claims stays the header-only
// acknowledgement it always was.
typedef bool (*cuda_i2c_write_fn)(void *ctx, uint8_t slave, const uint8_t *data, int len);
void cuda_attach_i2c_write(cuda_t *cuda, cuda_i2c_write_fn fn, void *ctx);

// A machine-level I2C BUS behind pseudo-commands $22 and $25: every
// transaction goes to it, and a slave neither hook claims is a NAK (an
// error packet, which is how firmware learns a device is absent).  `rd`
// fills `out` with up to `max` bytes read from `addr8` (bit 0 set; with
// `has_sub`, from subaddress `sub`) and returns the count, or -1 for a
// NAK.  Takes precedence over the digitizer bus and the write hook.
typedef int (*cuda_i2c_read_fn)(void *ctx, uint8_t addr8, bool has_sub, uint8_t sub, uint8_t *out, int max);
void cuda_attach_i2c_bus(cuda_t *cuda, cuda_i2c_read_fn rd, cuda_i2c_write_fn wr, void *ctx);

// Model the 341S0060 part with firmware 2.40 (the beige G3's): the
// dispatch table extends to $26, adding $25 COMBINED_FORMAT_IIC and the
// undocumented $26.  Wiring, not guest state.
void cuda_set_firmware_240(cuda_t *cuda);

struct object;
// The companion as the build engine makes it (machine_build.h): a node of
// this class, built by machine_companion_build_ops (machine_checkpoint.h).
struct class_desc;
extern const struct class_desc cuda_object_class;

// The ADB bus the companion services (NULL: none).
struct adb *cuda_adb(cuda_t *cuda);

// Put the companion in the machine's tree as `cuda` under `parent`; its
// checkpoint part is keyed by the node's path.
struct object *cuda_attach_object(cuda_t *self, struct object *parent);
// Its node, or NULL before it is attached.
struct object *cuda_object(cuda_t *self);

#endif // GS_CORE_PERIPHERALS_CUDA_H
