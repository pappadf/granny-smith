// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// gossamer_bmac.c
// Heathrow's Ethernet cell at +$11000 on the core BMAC model (bmac.c):
// the bus edge (16-bit little-endian registers on 16-byte centres), the
// feature-control bits that enable and reset it, its interrupt (source
// $2A, bank 2) and DBDMA channels 2/3, and its object
// (machine.board.grackle.heathrow.ethernet).

#include "gossamer.h"

#include "appletalk.h"
#include "bmac.h"
#include "checkpoint.h"
#include "log.h"
#include "machine.h"
#include "object.h"
#include "object_order.h"

#include <stdio.h>
#include <string.h>

LOG_USE_CLASS(bmac);

// FCR bits 29-31 (Apple's kEnetEnabledBits / kResetEnetCell; Linux
// HRW_BMAC_IO_ENABLE / HRW_BMAC_RESET).
#define FCR_ENET_ENABLE 0x60000000u
#define FCR_ENET_RESET  0x80000000u

// The station address the cell's EEPROM holds: Apple's OUI and a fixed,
// recognisable tail, so every run of a row sees the same address.
static const uint8_t gos_bmac_mac[6] = {0x00, 0x05, 0x02, 0x47, 0x53, 0x01};

static void gos_bmac_irq(void *ctx, bool level) {
    gos_set_source(ctx, GOS_INT_BMAC, level);
}

// Its interrupt (source $2A, into Heathrow) and its DBDMA channels 2/3.
// The cell's transmit side: the frame is kept for `last_tx` and goes on to
// the network the port is cabled to
static void gos_bmac_wire_tx(void *ctx, const uint8_t *frame, int len) {
    struct gos_bmac_cable *c = ctx;
    int n = len < (int)sizeof c->last_tx ? len : (int)sizeof c->last_tx;
    memcpy(c->last_tx, frame, (size_t)n);
    c->last_tx_len = n;
    if (c->atalk)
        atalk_conn_ether_input(c->atalk, frame, (size_t)len);
}

void gos_bmac_connect(gos_heathrow_t *hr) {
    line_connect(bmac_irq(hr->bmac), gos_bmac_irq, hr, NULL);
    bmac_attach_dbdma(hr->bmac, hr->mio.dbdma, GOS_DMA_BMAC_TX, GOS_DMA_BMAC_RX);
    // The Ethernet port's cable, to the AppleTalk network (EtherTalk): the
    // cell transmits into it, and the network delivers into the cell's
    // receiver (ether_common.h).  The transceiver's link still reads as the
    // cell's own state (`link`).
    struct gos_bmac_cable *c = &hr->bmac_cable;
    c->atalk = machine_find_role("appletalk", 0);
    c->last_tx_len = 0;
    ether_link_t wire = {.tx = gos_bmac_wire_tx, .ctx = c};
    bmac_attach_wire(hr->bmac, &wire);
    if (c->atalk) {
        ether_link_t to_nic = bmac_rx_link(hr->bmac);
        atalk_conn_attach_ether(c->atalk, &to_nic);
    }
}

// The reset pulse (bit 31 rising) returns the cell to its power-on
// registers; the drivers enable it (bits 29-30) around the pulse.
void gos_bmac_fcr_changed(bmac_t *b, uint32_t old, uint32_t fcr) {
    if ((fcr & FCR_ENET_RESET) && !(old & FCR_ENET_RESET)) {
        LOG(2, "BMAC cell reset");
        bmac_reset(b);
    }
    if ((fcr ^ old) & FCR_ENET_ENABLE)
        LOG(2, "BMAC %s", (fcr & FCR_ENET_ENABLE) == FCR_ENET_ENABLE ? "enabled" : "disabled");
}

// ---- Bus edge ------------------------------------------------------------------

// A halfword cycle: the guest's lhbrx/sthbrx composes the little-endian
// register value, so the big-endian bus view is its byte swap.
uint16_t gos_bmac_read16(bmac_t *b, uint32_t off) {
    uint16_t v = bmac_read(b, off);
    return (uint16_t)((v >> 8) | (v << 8));
}

void gos_bmac_write16(bmac_t *b, uint32_t off, uint16_t value) {
    bmac_write(b, off, (uint16_t)((value >> 8) | (value << 8)));
}

// A word cycle (Open Firmware's `rl@-flip` / `rl!-flip`): the register is
// the low half of the little-endian longword.
uint32_t gos_bmac_read32(bmac_t *b, uint32_t off) {
    uint16_t v = bmac_read(b, off);
    return ((uint32_t)(v & 0xFFu) << 24) | ((uint32_t)(v >> 8) << 16);
}

void gos_bmac_write32(bmac_t *b, uint32_t off, uint32_t value) {
    bmac_write(b, off, (uint16_t)(((value >> 24) & 0xFFu) | (((value >> 16) & 0xFFu) << 8)));
}

// A byte cycle: lane 0 of a register is its low byte.  (DBDMA's LOAD_QUAD
// of STATUS after each transmitted frame arrives this way; reading the
// register clears it whichever byte is asked for.)
uint8_t gos_bmac_read8(bmac_t *b, uint32_t off) {
    uint16_t v = bmac_read(b, off & ~1u);
    return (uint8_t)((off & 1u) ? v >> 8 : v);
}

// A byte write replaces its own lane of the 16-bit register (the lanes as
// gos_bmac_read8 presents them: odd offset = high byte) and keeps the other.
void gos_bmac_write8(bmac_t *b, uint32_t off, uint8_t value) {
    LOG(4, "byte write to BMAC +$%03X = $%02X", off & 0xFFFu, value);
    uint16_t v = bmac_peek(b, off & ~1u);
    v = (off & 1u) ? (uint16_t)((v & 0x00FFu) | ((uint16_t)value << 8)) : (uint16_t)((v & 0xFF00u) | value);
    bmac_write(b, off & ~1u, v);
}

// The same cycles as inspections: bmac_peek leaves a read-to-clear STATUS set.
uint16_t gos_bmac_peek16(bmac_t *b, uint32_t off) {
    uint16_t v = bmac_peek(b, off);
    return (uint16_t)((v >> 8) | (v << 8));
}

uint32_t gos_bmac_peek32(bmac_t *b, uint32_t off) {
    uint16_t v = bmac_peek(b, off);
    return ((uint32_t)(v & 0xFFu) << 24) | ((uint32_t)(v >> 8) << 16);
}

uint8_t gos_bmac_peek8(bmac_t *b, uint32_t off) {
    uint16_t v = bmac_peek(b, off & ~1u);
    return (uint8_t)((off & 1u) ? v >> 8 : v);
}

// ---- machine.bmac --------------------------------------------------------------

static bmac_t *obj_bmac(struct object *self) {
    return (bmac_t *)object_data(self);
}

static value_t bmac_attr_mac(struct object *self, const member_t *m) {
    (void)m;
    bmac_t *b = obj_bmac(self);
    if (!b)
        return val_err("bmac: no cell");
    uint8_t a[6];
    bmac_get_mac(b, a);
    char buf[24];
    snprintf(buf, sizeof buf, "%02x:%02x:%02x:%02x:%02x:%02x", a[0], a[1], a[2], a[3], a[4], a[5]);
    return val_str(buf);
}

static value_t bmac_attr_link(struct object *self, const member_t *m) {
    (void)m;
    bmac_t *b = obj_bmac(self);
    return val_bool(b && bmac_link(b));
}

static value_t bmac_attr_link_set(struct object *self, const member_t *m, value_t v) {
    (void)m;
    bmac_t *b = obj_bmac(self);
    if (!b)
        return val_err("bmac: no cell");
    bmac_set_link(b, v.b);
    return val_none();
}

static value_t bmac_attr_tx(struct object *self, const member_t *m) {
    (void)m;
    bmac_t *b = obj_bmac(self);
    return val_int(b ? (int64_t)bmac_tx_frames(b) : 0);
}

static value_t bmac_attr_rx(struct object *self, const member_t *m) {
    (void)m;
    bmac_t *b = obj_bmac(self);
    return val_int(b ? (int64_t)bmac_rx_frames(b) : 0);
}

// `last_tx`: the last frame the transmitter sent, as lower-case hex.
static value_t bmac_attr_last_tx(struct object *self, const member_t *m) {
    (void)m;
    bmac_t *b = obj_bmac(self);
    const ether_link_t *w = b ? bmac_wire(b) : NULL;
    const struct gos_bmac_cable *c = w && w->tx == gos_bmac_wire_tx ? w->ctx : NULL;
    int n = c ? c->last_tx_len : 0;
    char hex[2 * sizeof c->last_tx + 1];
    hex_encode(hex, c ? c->last_tx : (const uint8_t *)"", (size_t)n, false);
    return val_str(hex);
}

// `receive(hex)`: a frame (destination address first, no FCS) arrives on
// the wire.  Spaces between bytes are allowed.  True when the receive
// filter queued it for DMA.
static value_t bmac_method_receive(struct object *self, const member_t *m, int argc, const value_t *argv) {
    (void)m;
    (void)argc;
    bmac_t *b = obj_bmac(self);
    if (!b)
        return val_err("bmac: no cell");
    uint8_t f[1600];
    int n = 0;
    for (const char *p = argv[0].s; *p;) {
        if (*p == ' ' || *p == ':') {
            p++;
            continue;
        }
        int hi = hex_digit(p[0]), lo = p[1] ? hex_digit(p[1]) : -1;
        if (hi < 0 || lo < 0)
            return val_err("bmac.receive: '%s' is not hex bytes", argv[0].s);
        if (n == (int)sizeof f)
            return val_err("bmac.receive: frame longer than %d bytes", (int)sizeof f);
        f[n++] = (uint8_t)(hi << 4 | lo);
        p += 2;
    }
    return val_bool(bmac_wire_rx(b, f, n));
}

static const arg_decl_t bmac_receive_args[] = {
    {.name = "frame", .kind = VK_STRING, .doc = "the frame as hex bytes, destination address first, no FCS"},
};

static const member_t bmac_members[] = {
    {.kind = MK_ATTR,
     .name = "mac",
     .doc = "Station address in the cell's serial EEPROM",
     .attr = {.type = VK_STRING, .get = bmac_attr_mac, .set = NULL}                                 },
    {.kind = MK_ATTR,
     .name = "link",
     .doc = "Link state the transceiver reports (XCVRIF bit 8)",
     .attr = {.type = VK_BOOL, .get = bmac_attr_link, .set = bmac_attr_link_set}                    },
    {.kind = MK_ATTR,
     .name = "tx_frames",
     .doc = "Frames the transmitter has sent",
     .attr = {.type = VK_INT, .get = bmac_attr_tx, .set = NULL}                                     },
    {.kind = MK_ATTR,
     .name = "rx_frames",
     .doc = "Frames the receiver has handed to DMA",
     .attr = {.type = VK_INT, .get = bmac_attr_rx, .set = NULL}                                     },
    {.kind = MK_ATTR,
     .name = "last_tx",
     .doc = "The last frame transmitted (padded, no FCS), as hex",
     .attr = {.type = VK_STRING, .get = bmac_attr_last_tx, .set = NULL}                             },
    {.kind = MK_METHOD,
     .name = "receive",
     .doc = "Deliver a frame to the receiver as if from the wire; true when the address filter queued it",
     .method = {.args = bmac_receive_args, .nargs = 1, .result = VK_BOOL, .fn = bmac_method_receive}},
};

// The cell's block.
static void bmac_life_save(void *self, checkpoint_t *cp) {
    bmac_checkpoint((bmac_t *)self, cp);
}
static void bmac_life_load(void *self, checkpoint_t *cp) {
    bmac_load((bmac_t *)self, cp);
}
static const object_life_t bmac_life = {.save = bmac_life_save, .load = bmac_life_load};

// The cell with its station address; the board wires its interrupt and
// DMA (gos_bmac_connect).
static void *bmac_build_construct(struct object *self, const void *params, config_t *cfg) {
    (void)params;
    (void)cfg;
    object_set_label(self, "BMAC Ethernet");
    object_set_order(self, OBJ_ORDER_ETHERNET);
    return bmac_init(gos_bmac_mac);
}
static void bmac_build_destroy(void *state, config_t *cfg) {
    (void)cfg;
    // Unplug the cable first: the network must not deliver into a freed cell
    const ether_link_t *w = state ? bmac_wire(state) : NULL;
    const struct gos_bmac_cable *c = w && w->tx == gos_bmac_wire_tx ? w->ctx : NULL;
    if (c && c->atalk)
        atalk_conn_attach_ether(c->atalk, NULL);
    bmac_delete(state);
}
static const object_build_ops_t bmac_build = {.construct = bmac_build_construct, .destroy = bmac_build_destroy};

const class_desc_t gos_bmac_class = {
    .build = &bmac_build,
    .life = &bmac_life,
    .name = "bmac",
    .role = "ethernet",
    .members = bmac_members,
    .n_members = sizeof(bmac_members) / sizeof(bmac_members[0]),
};
