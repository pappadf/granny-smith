// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// appletalk_capture.c
// The plugged cable's frames to a pcapng file, for Wireshark, which decodes
// the whole AppleTalk suite.  LocalTalk frames are LLAP (link type 114),
// EtherTalk frames Ethernet (link type 1); each port is an interface of its
// own, described the first time a frame of it is written.  Timestamps are
// guest time in nanoseconds.  A machine taking the cable (or leaving it)
// starts a new section, whose header says why: the guest clock starts over.

#include "appletalk_internal.h"

#include "log.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_CLASS(appletalk);

// pcapng block types and link types
#define PCAPNG_SHB          0x0A0D0D0Au
#define PCAPNG_IDB          0x00000001u
#define PCAPNG_EPB          0x00000006u
#define PCAPNG_BYTE_ORDER   0x1A2B3C4Du
#define LINKTYPE_ETHERNET   1u
#define LINKTYPE_LOCALTALK  114u
#define PCAPNG_OPT_END      0u
#define PCAPNG_OPT_COMMENT  1u
#define PCAPNG_IF_NAME      2u
#define PCAPNG_IF_TSRESOL   9u
#define PCAPNG_SHB_USERAPPL 4u

// The open capture
static struct {
    FILE *f;
    char path[512];
    int iface[2]; // per port: its interface id in the current section, -1 before its first frame
    int n_ifaces;
    unsigned long frames;
} g_cap = {
    .iface = {-1, -1}
};

// Writes `n` bytes, little-endian words being the host's (pcapng says so
// in the section header's byte-order magic)
static void cap_write(const void *p, size_t n) {
    if (g_cap.f && fwrite(p, 1, n, g_cap.f) != n) {
        LOG(1, "appletalk capture: write to %s failed: %s; capture stopped", g_cap.path, strerror(errno));
        fclose(g_cap.f);
        g_cap.f = NULL;
    }
}

// Writes a 32-bit word
static void cap_u32(uint32_t v) {
    cap_write(&v, 4);
}

// The size of option `len` bytes long, padded
static uint32_t opt_size(size_t len) {
    return 4u + (uint32_t)((len + 3u) & ~(size_t)3u);
}

// Writes an option: code, length, value padded to 4
static void cap_opt(uint16_t code, const void *v, size_t len) {
    uint16_t h[2] = {code, (uint16_t)len};
    cap_write(h, 4);
    cap_write(v, len);
    static const uint8_t zero[4] = {0};
    cap_write(zero, ((len + 3u) & ~(size_t)3u) - len);
}

// Starts a section: its header, with `comment` (may be NULL).  The
// interfaces of the last section end with it.
static void cap_section(const char *comment) {
    static const char appl[] = "Granny Smith";
    size_t clen = comment ? strlen(comment) : 0;
    uint32_t len = 28 + opt_size(sizeof appl - 1) + (clen ? opt_size(clen) : 0) + 4;
    cap_u32(PCAPNG_SHB);
    cap_u32(len);
    cap_u32(PCAPNG_BYTE_ORDER);
    uint16_t ver[2] = {1, 0};
    cap_write(ver, 4);
    uint64_t section_len = UINT64_MAX; // not given
    cap_write(&section_len, 8);
    cap_opt(PCAPNG_SHB_USERAPPL, appl, sizeof appl - 1);
    if (clen)
        cap_opt(PCAPNG_OPT_COMMENT, comment, clen);
    cap_u32(PCAPNG_OPT_END);
    cap_u32(len);
    g_cap.iface[0] = g_cap.iface[1] = -1;
    g_cap.n_ifaces = 0;
}

// Describes port `port`'s interface in the current section
static void cap_interface(int port) {
    const char *name = port == ATALK_PORT_ETHER ? "ethertalk" : "localtalk";
    uint8_t tsresol = 9; // nanoseconds
    uint32_t len = 20 + opt_size(strlen(name)) + opt_size(1) + 4;
    cap_u32(PCAPNG_IDB);
    cap_u32(len);
    uint16_t lt[2] = {(uint16_t)(port == ATALK_PORT_ETHER ? LINKTYPE_ETHERNET : LINKTYPE_LOCALTALK), 0};
    cap_write(lt, 4);
    cap_u32(0); // no snap length
    cap_opt(PCAPNG_IF_NAME, name, strlen(name));
    cap_opt(PCAPNG_IF_TSRESOL, &tsresol, 1);
    cap_u32(PCAPNG_OPT_END);
    cap_u32(len);
    g_cap.iface[port] = g_cap.n_ifaces++;
}

bool atalk_capture_start(const char *path, char *err, size_t err_cap) {
    atalk_capture_stop();
    if (!path || !path[0]) {
        snprintf(err, err_cap, "no file named");
        return false;
    }
    FILE *f = fopen(path, "wb");
    if (!f) {
        snprintf(err, err_cap, "%s", strerror(errno));
        return false;
    }
    g_cap.f = f;
    snprintf(g_cap.path, sizeof g_cap.path, "%s", path);
    g_cap.frames = 0;
    cap_section(NULL);
    if (!g_cap.f) {
        // The section header's write failed and closed the stream
        snprintf(err, err_cap, "cannot write the capture file");
        return false;
    }
    LOG(2, "appletalk capture: writing %s", path);
    return true;
}

void atalk_capture_stop(void) {
    if (!g_cap.f)
        return;
    fclose(g_cap.f);
    g_cap.f = NULL;
    LOG(2, "appletalk capture: %s closed after %lu frames", g_cap.path, g_cap.frames);
}

bool atalk_capture_active(void) {
    return g_cap.f != NULL;
}

void atalk_capture_frame(int port, const uint8_t *buf, size_t len, double time_ns) {
    if (!g_cap.f || !buf || port < 0 || port > 1)
        return;
    if (g_cap.iface[port] < 0)
        cap_interface(port);
    uint64_t ts = time_ns > 0 ? (uint64_t)time_ns : 0;
    uint32_t padded = (uint32_t)((len + 3u) & ~(size_t)3u);
    uint32_t block = 32 + padded;
    cap_u32(PCAPNG_EPB);
    cap_u32(block);
    cap_u32((uint32_t)g_cap.iface[port]);
    cap_u32((uint32_t)(ts >> 32));
    cap_u32((uint32_t)ts);
    cap_u32((uint32_t)len);
    cap_u32((uint32_t)len);
    cap_write(buf, len);
    static const uint8_t zero[4] = {0};
    cap_write(zero, padded - len);
    cap_u32(block);
    g_cap.frames++;
}

void atalk_capture_epoch(const char *why) {
    if (g_cap.f)
        cap_section(why);
}
