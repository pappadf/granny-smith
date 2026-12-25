// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// awacs.h
// The AWACS codec's shared "expanded command set" semantics — the ITT
// ASCO 2300-family converter behind both the PDM sound block (AMIC face,
// machines/pdm/awacs.c) and the DBDMA-fed sound block of the TNT and beige
// G3 machines (the DAVbus face, core/peripherals/davbus.c).  Each family owns its software-visible
// register file, command transport and DMA datapath; what the chip
// itself defines — the shadow-register meanings and the D/A attenuation
// law — lives here (the 53C96 chip-in-core / glue-in-family split).
//
// Register truth: the ITT ASCO 2300 codec datasheet, the shipping PDM
// and TNT ROM sound drivers, and the Linux/NetBSD awacs drivers.

#ifndef GS_PERIPHERALS_AWACS_H
#define GS_PERIPHERALS_AWACS_H

#include <stdbool.h>
#include <stdint.h>

// Expanded-command shadow registers (write-only on hardware; families
// keep the 12-bit shadows in their own checkpointed state):
//   0  input mux / gain          1  mutes, rate, loopthrough
//   2  volume A (headphones)     4  volume C (speaker)
//   5-7  Screamer extensions (stored, not interpreted)
#define AWACS_CODEC_REGS 8

// Register-1 bits this model interprets: the output C (speaker) and output
// A (headphone / line) mutes.
#define AWACS_R1_SPEAKER_MUTE   0x0080u
#define AWACS_R1_HEADPHONE_MUTE 0x0200u

// The D/A attenuation ladder (4-bit code, 0 = loudest, -1.5 dB per step; the
// chime volume law (7-vol)*2 rides on it) is audio_atten_1p5db_x65536 in
// audio_out.h, shared with the AV Singer.

// The speaker output path ("volume C", register 4: left code in bits
// 9:6, right in 3:0) plus the register-1 speaker mute, as x65536 gains.
void awacs_speaker_gains(const uint16_t regs[AWACS_CODEC_REGS], uint32_t *gl_x65536, uint32_t *gr_x65536, bool *mute);
// The output the listener hears: output C while it is unmuted, otherwise
// output A ("volume A", register 2, the same field layout) -- the headphone
// and line path, which is the only one some machines drive (the beige G3's
// codec passes sound through output A to a TDA7433 that feeds its speaker,
// and its driver keeps output C muted).  `mute` is set when neither is live.
void awacs_output_gains(const uint16_t regs[AWACS_CODEC_REGS], uint32_t *gl_x65536, uint32_t *gr_x65536, bool *mute);
// The left attenuation code (0-15) of the output awacs_output_gains selects
// (output C unless it is muted, then output A): what machine.sound reports
// as the volume.
unsigned awacs_output_atten(const uint16_t regs[AWACS_CODEC_REGS]);

#endif // GS_PERIPHERALS_AWACS_H
