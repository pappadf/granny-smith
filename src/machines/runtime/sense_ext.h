// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// sense_ext.h
// The extended monitor-sense probe the Apple video decoders share (DAFB,
// Sonora, Control).  A monitor whose three sense lines read as no-connect (code 7)
// answers a tie matrix instead: the ROM drives one line low and reads the
// other two, three times, assembling a 6-bit code bc/ac/ab.  Line numbering
// is A/B/C = bit 2/1/0, and the drive masks are the code's complement: $3
// drives A, $5 drives B, $6 drives C.  Each probe is answered straight from
// the stored code rather than from a model of the diode matrix (the real
// codes are not symmetric, so a pairwise-tie model would be lossy).

#ifndef GS_MACHINES_RUNTIME_SENSE_EXT_H
#define GS_MACHINES_RUNTIME_SENSE_EXT_H

#include <stdbool.h>
#include <stdint.h>

// Apple's extended-sense codes for the monitors more than one decoder drives.
#define MAC_SENSE_EXT_VGA 0x17u // 640 x 480 VGA
#define MAC_SENSE_EXT_GF  0x2Du // the Apple 16" RGB, 832 x 624
// The Apple multiple-scan displays, by scan band (passive code 6):
#define MAC_SENSE_EXT_MSB1 0x03u // band 1: the 15" (to 832 x 624)
#define MAC_SENSE_EXT_MSB2 0x0Bu // band 2: the 17" (to 1024 x 768)
#define MAC_SENSE_EXT_MSB3 0x23u // band 3: the 20" (to 1152 x 870)

// The three line levels (bit 2 = A .. bit 0 = C, 1 = high) a monitor with
// extended code `ext` presents while the host drives `drive` (active low).
// The driven line reads low.  False for a drive pattern that is not a probe.
static inline bool mac_sense_extended(uint8_t ext, uint8_t drive, uint8_t *lines) {
    switch (drive & 7u) {
    case 0x3u: // A driven: ext[5:4] on B, C
        *lines = (uint8_t)((((ext >> 5) & 1u) << 1) | ((ext >> 4) & 1u));
        return true;
    case 0x5u: // B driven: ext[3:2] on A, C
        *lines = (uint8_t)((((ext >> 3) & 1u) << 2) | ((ext >> 2) & 1u));
        return true;
    case 0x6u: // C driven: ext[1:0] on A, B
        *lines = (uint8_t)((((ext >> 1) & 1u) << 2) | (((ext >> 0) & 1u) << 1));
        return true;
    default:
        return false;
    }
}

#endif // GS_MACHINES_RUNTIME_SENSE_EXT_H
