// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// sonic.c
// DP83932 SONIC Ethernet controller model — see sonic.h.  Register and
// descriptor semantics follow the DP83932B datasheet (§3 buffer management,
// §4 registers) cross-checked against what the Quadra ROM's SONIC
// self-tests (bit march, CAM DMA, interrupt, loopback) and the System 7.1
// SONIC driver expect of the chip.
// Evidence labels: [D] datasheet, [A] what Apple's self-tests and driver
// expect, [I] inferred.

#include "sonic.h"

#include "checkpoint.h"
#include "ether_common.h"

#include "log.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

LOG_CLASS(sonic, .role = "ethernet");

// === Register indices (RA5..RA0; datasheet Table 4-1) [D][A] ================
#define R_CR    0x00 // command
#define R_DCR   0x01 // data configuration
#define R_RCR   0x02 // receive control / status
#define R_TCR   0x03 // transmit control / status
#define R_IMR   0x04 // interrupt mask
#define R_ISR   0x05 // interrupt status (write-1-to-clear)
#define R_UTDA  0x06 // upper transmit descriptor address
#define R_CTDA  0x07 // current transmit descriptor address
#define R_TPS   0x08 // transmit packet size (reads inverted [A])
#define R_TFC   0x09 // transmit fragment count
#define R_TSA0  0x0A // transmit start address 0
#define R_TSA1  0x0B // transmit start address 1
#define R_TFS   0x0C // transmit fragment size (stores >> bus width [A])
#define R_URDA  0x0D // upper receive descriptor address
#define R_CRDA  0x0E // current receive descriptor address
#define R_CRBA0 0x0F // current receive buffer address 0
#define R_CRBA1 0x10 // current receive buffer address 1
#define R_RBWC0 0x11 // remaining buffer word count 0
#define R_RBWC1 0x12 // remaining buffer word count 1
#define R_EOBC  0x13 // end of buffer word count (bit 0 = 0)
#define R_URRA  0x14 // upper receive resource address
#define R_RSA   0x15 // resource start address (bit 0 = 0)
#define R_REA   0x16 // resource end address (bit 0 = 0)
#define R_RRP   0x17 // resource read pointer (bit 0 = 0)
#define R_RWP   0x18 // resource write pointer (bit 0 = 0)
#define R_TRBA0 0x19 // temporary receive buffer address 0
#define R_TRBA1 0x1A // temporary receive buffer address 1
#define R_TBWC0 0x1B // temporary buffer word count 0 (bit 0 = 0)
#define R_TBWC1 0x1C // temporary buffer word count 1
#define R_ADDR0 0x1D // address generator 0
#define R_ADDR1 0x1E // address generator 1
#define R_LLFA  0x1F // last link field address
#define R_TTDA  0x20 // temporary transmit descriptor address
#define R_CEP   0x21 // CAM entry pointer (low 4 bits)
#define R_CAP2  0x22 // CAM address port 2 (reads CAM cell)
#define R_CAP1  0x23 // CAM address port 1
#define R_CAP0  0x24 // CAM address port 0
#define R_CE    0x25 // CAM enable
#define R_CDP   0x26 // CAM descriptor pointer
#define R_CDC   0x27 // CAM descriptor count (low 5 bits)
#define R_SR    0x28 // silicon revision
#define R_WT0   0x29 // watchdog timer 0
#define R_WT1   0x2A // watchdog timer 1
#define R_RSC   0x2B // receive sequence counter
#define R_CRCT  0x2C // CRC error tally
#define R_FAET  0x2D // frame alignment error tally
#define R_MPT   0x2E // missed packet tally
#define R_DCR2  0x3F // data configuration 2 (rev > 3)

#define SONIC_REG_COUNT 0x40

// The Quadra SONIC answers the driver's rev-dependent DCR2 setup path
// (the driver sets that register only on the Quadras) [A][I].
#define SONIC_SILICON_REV 4

// === Command register bits (datasheet 4.3.1) [D] ===
#define CR_LCAM  0x0200 // load CAM
#define CR_RRRA  0x0100 // read RRA
#define CR_RST   0x0080 // software reset
#define CR_ST    0x0020 // start watchdog timer
#define CR_STP   0x0010 // stop watchdog timer
#define CR_RXEN  0x0008 // receiver enable
#define CR_RXDIS 0x0004 // receiver disable
#define CR_TXP   0x0002 // transmit packet(s)
#define CR_HTX   0x0001 // halt transmission

// === Interrupt status/mask bits (datasheet 4.3.5/4.3.6) [D] ===
#define ISR_BR    0x4000 // bus retry
#define ISR_HBL   0x2000 // heartbeat lost
#define ISR_LCD   0x1000 // load CAM done
#define ISR_PINT  0x0800 // programmable interrupt
#define ISR_PKTRX 0x0400 // packet received
#define ISR_TXDN  0x0200 // transmission done
#define ISR_TXER  0x0100 // transmit error
#define ISR_TC    0x0080 // timer complete
#define ISR_RDE   0x0040 // receive descriptors exhausted
#define ISR_RBE   0x0020 // receive buffers exhausted
#define ISR_RBAE  0x0010 // receive buffer area exceeded
#define ISR_ALL   0x7FFF

// === RCR bits (datasheet 4.3.3) [D] ===
#define RCR_LB_MASK 0x0600 // LB1:LB0 — nonzero = a loopback mode is on
#define RCR_CTL     0xFE00 // writable control bits (ERR RNT BRD PRO AMC LB1 LB0)
#define RCR_BRD     0x2000 // accept broadcast packets
#define RCR_PRO     0x1000 // physical promiscuous
#define RCR_AMC     0x0800 // accept all multicast packets
#define RCR_MC      0x0100 // multicast packet received
#define RCR_BC      0x0080 // broadcast packet received
#define RCR_LPKT    0x0040 // last packet in RBA
#define RCR_LBK     0x0002 // loopback packet received
#define RCR_PRX     0x0001 // packet received OK

// === TCR bits (datasheet 4.3.4) [D] ===
#define TCR_PINTR 0x8000 // programmable interrupt request (from TXpkt.config)
#define TCR_CRCI  0x2000 // CRC inhibit
#define TCR_CTL   0xF000 // writable control bits (PINTR POWC CRCI EXDIS)
#define TCR_NCRS  0x0100 // no carrier sense (always set in MAC loopback)
#define TCR_CRSL  0x0080 // carrier sense lost (always set in MAC loopback)
#define TCR_BCM   0x0002 // byte count mismatch
#define TCR_PTX   0x0001 // packet transmitted OK

// Largest frame the model gathers/loops back (datasheet allows to 64 KB;
// the driver and tests stay below standard Ethernet sizes).
#define SONIC_FRAME_MAX 4096

struct sonic {
    uint16_t reg[SONIC_REG_COUNT];
    uint16_t cam[16][3]; // CAM cells: 3× 16-bit per entry (ap0/ap1/ap2)

    bool in_reset; // CR.RST latched
    bool rx_enabled; // receiver on (CR.RXEN/RXDIS)
    bool timer_on; // watchdog running (CR.ST/STP) — value is static in this model

    uint8_t rba_seq, pkt_seq; // RSC halves (datasheet 3.4.3.2)

    // The last transmit pass ended at an EOL link: CTDA names the descriptor
    // sent last, and a re-issued TXP resumes from its link field (at LLFA)
    // rather than sending it again (datasheet 3.5.4).  A CTDA write clears it.
    bool tx_at_eol;
    // The last reception found its descriptor's link at EOL: the SONIC kept
    // the descriptor (in_use not written) and re-reads that link field at
    // the next reception (datasheet 3.4.6.1, 3.4.7).
    bool rx_at_eol;

    // === Pointers last (not checkpointed; see sonic_checkpoint) ===
    line_t irq; // INT out; a load restores its level from ISR and IMR
    dma_mem_port_t mem; // guest-physical port (dma_mem.h)
    ether_link_t wire; // the cable (sonic_attach_wire)
};

// ============================================================
// Bus access (guest-physical; hooks or machine bus)
// ============================================================

// The machine installs a guest-physical port via sonic_set_memory_port (the
// chip is a bus master); with none installed, DMA reads as zero and writes
// vanish — logged so a missing wiring is visible.

static uint32_t bus_read(sonic_t *s, uint32_t phys, unsigned width) {
    if (dma_mem_port_bound(&s->mem))
        return dma_mem_read(&s->mem, phys, width);
    LOG(1, "DMA read $%08X with no memory port installed", phys);
    return 0;
}

static void bus_write(sonic_t *s, uint32_t phys, uint32_t value, unsigned width) {
    if (dma_mem_port_bound(&s->mem)) {
        dma_mem_write(&s->mem, phys, value, width);
        return;
    }
    (void)value;
    (void)width;
    LOG(1, "DMA write $%08X with no memory port installed", phys);
}

// Descriptor-field step: 32-bit bus mode (DCR.DW set) puts each 16-bit
// field in the low half of a longword slot; 16-bit mode packs them [D].
static inline unsigned field_step(const sonic_t *s) {
    return (s->reg[R_DCR] & 0x0020) ? 4 : 2;
}

static uint16_t field_read(sonic_t *s, uint32_t addr) {
    if (field_step(s) == 4)
        return (uint16_t)bus_read(s, addr, 4); // low 16 bits of the BE longword
    return (uint16_t)bus_read(s, addr, 2);
}

static void field_write(sonic_t *s, uint32_t addr, uint16_t value) {
    if (field_step(s) == 4)
        bus_write(s, addr, value, 4); // upper half writes as zero
    else
        bus_write(s, addr, value, 2);
}

// ============================================================
// Interrupt line
// ============================================================

// The INT level the registers ask for
static bool irq_wanted(const sonic_t *s) {
    return (s->reg[R_ISR] & s->reg[R_IMR]) != 0;
}

static void update_irq(sonic_t *s) {
    line_set(&s->irq, irq_wanted(s));
}

static void raise_isr(sonic_t *s, uint16_t bits) {
    s->reg[R_ISR] |= bits;
    update_irq(s);
}

// ============================================================
// Commands
// ============================================================

// Load CAM (CR.LCAM): DMA the CAM descriptor area — CDC entries of
// {entry#, ap0, ap1, ap2} followed by the CAM enable word — then set LCD.
// CDP ends past the enable field, CDC reaches zero (datasheet 4.1.1) [D].
static void cmd_load_cam(sonic_t *s) {
    unsigned step = field_step(s);
    uint32_t addr = ((uint32_t)s->reg[R_URRA] << 16) | s->reg[R_CDP];
    unsigned count = s->reg[R_CDC] & 0x1F;
    for (unsigned i = 0; i < count; i++) {
        uint16_t idx = field_read(s, addr) & 0xF;
        s->cam[idx][0] = field_read(s, addr + step);
        s->cam[idx][1] = field_read(s, addr + 2 * step);
        s->cam[idx][2] = field_read(s, addr + 3 * step);
        addr += 4 * step;
        LOG(2, "LCAM entry %u: %04X %04X %04X", idx, s->cam[idx][0], s->cam[idx][1], s->cam[idx][2]);
    }
    s->reg[R_CE] = field_read(s, addr);
    addr += step;
    s->reg[R_CDP] = (uint16_t)addr;
    s->reg[R_CDC] = 0;
    raise_isr(s, ISR_LCD);
}

// Read RRA (CR.RRRA or automatic refill): load CRBA/RBWC from the resource
// at RRP and advance it, wrapping REA -> RSA (datasheet 3.4.1) [D].
// Returns false when no resource is available (RRP has caught up with RWP).
static bool cmd_read_rra(sonic_t *s) {
    unsigned step = field_step(s);
    if (s->reg[R_RRP] == s->reg[R_RWP]) {
        LOG(1, "read RRA with empty resource area (RRP=RWP=$%04X)", s->reg[R_RRP]);
        return false;
    }
    uint32_t addr = ((uint32_t)s->reg[R_URRA] << 16) | s->reg[R_RRP];
    s->reg[R_CRBA0] = field_read(s, addr);
    s->reg[R_CRBA1] = field_read(s, addr + step);
    s->reg[R_RBWC0] = field_read(s, addr + 2 * step);
    s->reg[R_RBWC1] = field_read(s, addr + 3 * step);
    uint16_t rrp = (uint16_t)(s->reg[R_RRP] + 4 * step);
    if (rrp >= s->reg[R_REA])
        rrp = s->reg[R_RSA];
    s->reg[R_RRP] = rrp;
    // RBE is the early warning: set when the SONIC reads the last RRA
    // descriptor, not when it finds none left (datasheet 3.4.7)
    if (rrp == s->reg[R_RWP])
        raise_isr(s, ISR_RBE);
    LOG(3, "read RRA: buffer $%04X%04X words %u", s->reg[R_CRBA1], s->reg[R_CRBA0],
        ((uint32_t)s->reg[R_RBWC1] << 16) | s->reg[R_RBWC0]);
    return true;
}

// Deliver one frame -- looped back, or off the cable -- through the receive
// buffer management: packet bytes into the current RBA, then a filled RDA
// descriptor (datasheet 3.4.3-3.4.6) [D].  `frame` excludes the FCS; four
// CRC bytes are appended unless a looped-back frame's TCR.CRCI suppressed
// them on transmit.
static void rx_deliver(sonic_t *s, const uint8_t *frame, uint32_t len, bool loopback) {
    unsigned step = field_step(s);
    uint32_t rx_len = len + ((loopback && (s->reg[R_TCR] & TCR_CRCI)) ? 0 : ETH_FCS);

    // The last reception left the descriptor list at EOL: re-read that
    // descriptor's link.  Still EOL: no descriptor to receive into.
    if (s->rx_at_eol) {
        uint32_t last = ((uint32_t)s->reg[R_URDA] << 16) | s->reg[R_CRDA];
        uint16_t link = field_read(s, last + 5 * step);
        if (link & 1) {
            LOG(1, "RX %u bytes: receive descriptors exhausted, dropped", rx_len);
            raise_isr(s, ISR_RDE);
            return;
        }
        s->reg[R_CRDA] = link & 0xFFFE;
        s->rx_at_eol = false;
    }

    // The frame's FCS, as the receiver stores it after the data
    uint8_t fcs[ETH_FCS];
    uint32_t crc = eth_fcs(frame, (int)len);
    for (int i = 0; i < ETH_FCS; i++)
        fcs[i] = (uint8_t)(crc >> (8 * i));

    uint32_t rba = ((uint32_t)s->reg[R_CRBA1] << 16) | s->reg[R_CRBA0];
    // The packet's space in the RBA: CRBA moves on to the next field
    // boundary (a longword in 32-bit mode), and the word count drops by the
    // same amount, so the two never drift apart
    uint32_t span = (rx_len + (step - 1)) & ~(uint32_t)(step - 1);
    uint32_t words = span >> 1;
    uint32_t rbwc = ((uint32_t)s->reg[R_RBWC1] << 16) | s->reg[R_RBWC0];

    // RBA limit exceeded (datasheet 3.4.7): the packet does not fit in what
    // is left of the RBA.  The SONIC buffers no further than the RBA's end
    // -- it halts DMA "to prevent writing into unauthorized memory" -- sets
    // up no RDA for the truncated packet, does not reuse the space, reads
    // the RRA for another RBA and raises RBAE.  Writing it all used to
    // clobber whatever guest memory followed the RBA the driver had sized.
    if (words > rbwc) {
        uint32_t fit = rbwc * 2u;
        for (uint32_t i = 0; i < fit; i++)
            bus_write(s, rba + i, i < len ? frame[i] : fcs[(i - len) & 3], 1);
        LOG(1, "RX %u bytes exceed the RBA (%u words left): truncated, RBAE", rx_len, rbwc);
        s->rba_seq++;
        s->pkt_seq = 0;
        if (!cmd_read_rra(s))
            raise_isr(s, ISR_RBE);
        raise_isr(s, ISR_RBAE);
        return;
    }

    for (uint32_t i = 0; i < len; i++)
        bus_write(s, rba + i, frame[i], 1);
    for (uint32_t i = len; i < rx_len; i++)
        bus_write(s, rba + i, fcs[i - len], 1);

    // Buffer accounting: word count consumed, LPKT when the remainder
    // drops below EOBC (datasheet 3.4.2).
    rbwc -= words;
    s->reg[R_RBWC0] = (uint16_t)rbwc;
    s->reg[R_RBWC1] = (uint16_t)(rbwc >> 16);
    bool last_in_rba = rbwc < s->reg[R_EOBC];

    // Receive status: OK (+ loopback, broadcast or multicast, last-packet),
    // mirrored into RCR's status half and the descriptor status field [D].
    uint16_t status = RCR_PRX | (loopback ? RCR_LBK : 0) | (last_in_rba ? RCR_LPKT : 0);
    if (eth_is_broadcast(frame))
        status |= RCR_BC;
    else if (frame[0] & 1u)
        status |= RCR_MC;
    s->reg[R_RCR] = (uint16_t)((s->reg[R_RCR] & RCR_CTL) | status);

    // Fill the current RDA descriptor: status, byte_count, ptr0/1, seq_no;
    // then follow the link (below).
    uint32_t rda = ((uint32_t)s->reg[R_URDA] << 16) | s->reg[R_CRDA];
    field_write(s, rda, status);
    field_write(s, rda + 1 * step, (uint16_t)rx_len);
    field_write(s, rda + 2 * step, (uint16_t)rba);
    field_write(s, rda + 3 * step, (uint16_t)(rba >> 16));
    field_write(s, rda + 4 * step, (uint16_t)(((uint16_t)s->rba_seq << 8) | s->pkt_seq));
    uint16_t link = field_read(s, rda + 5 * step);
    s->pkt_seq++;
    s->reg[R_RSC] = (uint16_t)(((uint16_t)s->rba_seq << 8) | s->pkt_seq);

    // Advance CRBA past the packet (longword-aligned in 32-bit mode [D]).
    uint32_t next_rba = rba + span;
    s->reg[R_CRBA0] = (uint16_t)next_rba;
    s->reg[R_CRBA1] = (uint16_t)(next_rba >> 16);

    // Datasheet 3.4.6.1: with EOL = 1 the SONIC keeps the descriptor (it
    // does not write in_use), raises RDE and re-reads the link at the next
    // reception; with EOL = 0 it releases the descriptor (in_use = 0) and
    // advances CRDA.  The chip never reads in_use itself.
    if (link & 1) {
        s->rx_at_eol = true;
        raise_isr(s, ISR_RDE);
    } else {
        field_write(s, rda + 6 * step, 0); // in_use: SONIC is done with this one
        s->reg[R_CRDA] = link & 0xFFFE;
    }

    // Exhausted RBA: fetch the next resource, RBE when the RRA is dry.
    if (last_in_rba) {
        s->rba_seq++;
        s->pkt_seq = 0;
        if (!cmd_read_rra(s))
            raise_isr(s, ISR_RBE);
    }
    raise_isr(s, ISR_PKTRX);
}

// Transmit (CR.TXP): walk the TDA list — per descriptor gather the
// fragments, post status, follow the link until EOL (datasheet 3.5) [D].
static void cmd_transmit(sonic_t *s) {
    unsigned step = field_step(s);
    uint8_t frame[SONIC_FRAME_MAX];

    // A TXP after a pass that ended at EOL resumes from the last
    // descriptor's link field, which the driver may since have linked on
    // (datasheet 3.5.4, "Re-issuing the Transmit command")
    if (s->tx_at_eol) {
        uint32_t llfa = ((uint32_t)s->reg[R_UTDA] << 16) | s->reg[R_LLFA];
        uint16_t link = field_read(s, llfa);
        if (link & 1) {
            raise_isr(s, ISR_TXDN); // nothing new queued
            return;
        }
        s->reg[R_CTDA] = link & 0xFFFE;
        s->tx_at_eol = false;
    }

    for (int guard = 0; guard < 64; guard++) { // bounded against mis-linked lists
        uint32_t tda = ((uint32_t)s->reg[R_UTDA] << 16) | s->reg[R_CTDA];
        uint16_t config = field_read(s, tda + 1 * step);
        uint16_t pkt_size = field_read(s, tda + 2 * step);
        uint16_t frag_count = field_read(s, tda + 3 * step);

        // TXpkt.config bits 15-12 load into the TCR control half [D].
        s->reg[R_TCR] = (uint16_t)((s->reg[R_TCR] & ~TCR_CTL) | (config & TCR_CTL));
        if (config & TCR_PINTR)
            raise_isr(s, ISR_PINT);

        // Gather the fragment list.
        uint32_t total = 0;
        bool truncated = false; // fragment bytes past SONIC_FRAME_MAX
        uint32_t off = tda + 4 * step;
        for (unsigned f = 0; f < frag_count; f++) {
            uint16_t p0 = field_read(s, off);
            uint16_t p1 = field_read(s, off + step);
            uint16_t fsize = field_read(s, off + 2 * step);
            uint32_t src = ((uint32_t)p1 << 16) | p0;
            if (fsize > sizeof(frame) - total)
                truncated = true;
            for (uint32_t i = 0; i < fsize && total < sizeof(frame); i++)
                frame[total++] = (uint8_t)bus_read(s, src + i, 1);
            off += 3 * step;
            s->reg[R_TSA0] = p0;
            s->reg[R_TSA1] = p1;
            s->reg[R_TFS] = (uint16_t)(fsize >> ((step == 4) ? 2 : 1));
        }
        uint16_t link = field_read(s, off);
        s->reg[R_LLFA] = (uint16_t)off;
        s->reg[R_TPS] = pkt_size;
        s->reg[R_TFC] = frag_count;

        uint16_t status;
        if (total != pkt_size || truncated) {
            // Byte count mismatch aborts the transmission [D].  A frame larger
            // than the model gathers is reported the same way rather than
            // sent short as if it were whole.
            if (truncated)
                LOG(1, "TX frame larger than %u bytes is not modelled; reported as BCM", (unsigned)SONIC_FRAME_MAX);
            status = TCR_BCM;
            s->reg[R_TCR] = (uint16_t)((s->reg[R_TCR] & TCR_CTL) | status);
            field_write(s, tda, status);
            raise_isr(s, ISR_TXER);
            return;
        }

        // Success — in loopback CRS is never seen (NCRS+CRSL, datasheet
        // 4.3.4 notes); same result stands for the wireless void.
        status = TCR_PTX | TCR_NCRS | TCR_CRSL;
        s->reg[R_TCR] = (uint16_t)((s->reg[R_TCR] & TCR_CTL) | status);
        field_write(s, tda, status);
        LOG(3, "TX %u bytes (%u frags)%s", total, frag_count,
            (s->reg[R_RCR] & RCR_LB_MASK) ? " -> loopback" : " -> wire");

        // Loop the frame back when a loopback mode is programmed and the
        // receiver is listening.
        if ((s->reg[R_RCR] & RCR_LB_MASK) && s->rx_enabled)
            rx_deliver(s, frame, total, true);
        else
            ether_link_send(&s->wire, frame, (int)total);

        if (link & 1) {
            s->tx_at_eol = true; // CTDA stays on the descriptor sent last
            raise_isr(s, ISR_TXDN);
            return;
        }
        s->reg[R_CTDA] = link & 0xFFFE;
    }
    // A list longer than the model walks in one pass: report a transmit
    // error rather than stall silently
    LOG(1, "transmit: descriptor list did not terminate within 64 descriptors (EOL missing?)");
    raise_isr(s, ISR_TXER);
}

// ============================================================
// Register file
// ============================================================

uint16_t sonic_reg_read(sonic_t *s, uint32_t reg) {
    reg &= 0x3F;
    switch (reg) {
    case R_CR:
        return (uint16_t)((s->in_reset ? CR_RST : 0) | (s->timer_on ? CR_ST : CR_STP) |
                          (s->rx_enabled ? CR_RXEN : CR_RXDIS));
    case R_TPS:
        return (uint16_t)~s->reg[R_TPS]; // reads inverted [A] (BitMarch)
    case R_CAP0:
    case R_CAP1:
    case R_CAP2:
        // CAM ports present the cell CEP points at (valid in reset) [D].
        return s->cam[s->reg[R_CEP] & 0xF][R_CAP0 - reg];
    case R_SR:
        return SONIC_SILICON_REV;
    default:
        return s->reg[reg];
    }
}

void sonic_reg_write(sonic_t *s, uint32_t reg, uint16_t value) {
    reg &= 0x3F;
    switch (reg) {
    case R_CR:
        if (value & CR_RST) {
            // Software reset: latch RST with the receiver stopped; pending
            // commands are dropped.  The timer's ST/STP state is among the
            // bits a software reset leaves alone (datasheet 4.3.1) [D].
            s->in_reset = true;
            s->rx_enabled = false;
            return;
        }
        if (s->in_reset) {
            s->in_reset = false; // leaving reset; fall through to commands
        }
        if (value & CR_RXDIS)
            s->rx_enabled = false;
        else if (value & CR_RXEN)
            s->rx_enabled = true;
        if (value & CR_STP)
            s->timer_on = false;
        else if (value & CR_ST)
            s->timer_on = true;
        if (value & CR_LCAM)
            cmd_load_cam(s);
        if (value & CR_RRRA)
            cmd_read_rra(s);
        if (value & CR_TXP)
            cmd_transmit(s);
        return;
    case R_ISR:
        s->reg[R_ISR] &= (uint16_t)~value; // write-1-to-clear [D]
        update_irq(s);
        return;
    case R_IMR:
        s->reg[R_IMR] = value & ISR_ALL;
        update_irq(s);
        return;
    case R_RCR:
        s->reg[R_RCR] = (uint16_t)((value & RCR_CTL) | (s->reg[R_RCR] & ~RCR_CTL));
        return;
    case R_TCR: {
        // A 0->1 transition of PINTR raises PINT immediately — Apple's
        // interrupt self-test generates its test interrupt this way [A]
        // (clear PINTR, set PINTR, expect PINT).
        bool pintr_rose = !(s->reg[R_TCR] & TCR_PINTR) && (value & TCR_PINTR);
        s->reg[R_TCR] = (uint16_t)((value & TCR_CTL) | (s->reg[R_TCR] & ~TCR_CTL));
        if (pintr_rose)
            raise_isr(s, ISR_PINT);
        return;
    }
    case R_TFS:
        // Stores pre-shifted by the bus width [A] (the bit-march self-test).
        s->reg[R_TFS] = (uint16_t)(value >> ((field_step(s) == 4) ? 2 : 1));
        return;
    case R_EOBC:
    case R_RSA:
    case R_REA:
    case R_RRP:
    case R_RWP:
    case R_TBWC0:
        s->reg[reg] = value & 0xFFFE; // word pointers: bit 0 forced 0 [A][D]
        return;
    case R_CEP:
        s->reg[R_CEP] = value & 0x000F;
        return;
    case R_CDC:
        s->reg[R_CDC] = value & 0x001F;
        return;
    case R_SR:
    case R_CAP0:
    case R_CAP1:
    case R_CAP2:
        return; // read-only
    case R_CTDA:
        s->reg[R_CTDA] = value;
        s->tx_at_eol = false; // a new list: the next TXP starts here
        return;
    default:
        s->reg[reg] = value;
        return;
    }
}

// ============================================================
// Lifecycle
// ============================================================

void sonic_hard_reset(sonic_t *s) {
    memset(s->reg, 0, sizeof(s->reg));
    memset(s->cam, 0, sizeof(s->cam));
    s->in_reset = true; // comes up in software-reset state [D]
    s->rx_enabled = false;
    s->timer_on = false;
    s->rba_seq = s->pkt_seq = 0;
    s->tx_at_eol = false;
    s->rx_at_eol = false;
    // TCR.NCRS and TCR.BCM are set by a hardware reset (datasheet 4.3.4).
    s->reg[R_TCR] = TCR_NCRS | TCR_BCM;
    // EOBC comes up at $02F8 (datasheet 4.3.9), not zero.  It is the word
    // count below which the receiver treats the remaining RBA space as too
    // small for another packet; at zero the "last buffer in the RBA" test in
    // rx_place is `rbwc < 0`, which is never true, so a driver that never
    // programs EOBC would fill the RBA past its end instead of switching.
    s->reg[R_EOBC] = 0x02F8;
    line_set(&s->irq, false);
}

// The checkpointed plain-data prefix, up to the first host pointer
CHECKPOINT_PREFIX(sonic_t, irq);

sonic_t *sonic_init(void) {
    sonic_t *s = calloc(1, sizeof(*s));
    if (!s)
        return NULL;
    sonic_hard_reset(s);
    return s;
}

// Load a saved SONIC over one as built: the plain-data prefix in one block
// (it stops at the host pointers -- the IRQ callback, the DMA port), then
// the INT level last driven.
void sonic_load(sonic_t *s, checkpoint_t *cp) {
    checkpoint_load_prefix(cp, s, sonic_t);
    line_restore(&s->irq, irq_wanted(s)); // the level follows the registers
}

void sonic_delete(sonic_t *s) {
    free(s);
}

void sonic_checkpoint(sonic_t *s, checkpoint_t *cp) {
    // Up to the first pointer.  This was the last whole-struct checkpoint
    // write in the tree.
    checkpoint_save_prefix(cp, s, sonic_t);
}

line_t *sonic_irq(sonic_t *s) {
    return &s->irq;
}

void sonic_set_memory_port(sonic_t *s, const dma_mem_port_t *port) {
    if (port)
        s->mem = *port;
    else
        s->mem = (dma_mem_port_t){0};
}

// The address filter (datasheet 3.4.1): every frame in promiscuous mode,
// broadcast with RCR.BRD, any multicast with RCR.AMC, else a match on an
// enabled CAM entry (ap0 holds address bytes 0-1, byte 0 in its low half)
static bool rx_accept(const sonic_t *s, const uint8_t *da) {
    uint16_t rcr = s->reg[R_RCR];
    if (rcr & RCR_PRO)
        return true;
    if (eth_is_broadcast(da))
        return (rcr & RCR_BRD) != 0;
    if ((da[0] & 1u) && (rcr & RCR_AMC))
        return true;
    for (int i = 0; i < 16; i++) {
        if (!(s->reg[R_CE] & (1u << i)))
            continue;
        const uint16_t *e = s->cam[i];
        if (e[0] == (uint16_t)(da[0] | (da[1] << 8)) && e[1] == (uint16_t)(da[2] | (da[3] << 8)) &&
            e[2] == (uint16_t)(da[4] | (da[5] << 8)))
            return true;
    }
    return false;
}

bool sonic_wire_rx(sonic_t *s, const uint8_t *frame, int len) {
    if (len < ETH_HDR || len > SONIC_FRAME_MAX - ETH_FCS) {
        LOG(1, "RX %d-byte frame off the cable dropped", len);
        return false;
    }
    if (s->in_reset || !s->rx_enabled || (s->reg[R_RCR] & RCR_LB_MASK))
        return false; // the receiver is off, or listening to its own loopback
    if (!rx_accept(s, frame)) {
        LOG(4, "RX frame for %02X:%02X:%02X:%02X:%02X:%02X filtered", frame[0], frame[1], frame[2], frame[3], frame[4],
            frame[5]);
        return false;
    }
    uint8_t padded[ETH_MIN];
    if (len < ETH_MIN) { // the sender padded it on the wire
        memcpy(padded, frame, (size_t)len);
        len = eth_pad_min(padded, len);
        frame = padded;
    }
    rx_deliver(s, frame, (uint32_t)len, false);
    return true;
}

void sonic_attach_wire(sonic_t *s, const ether_link_t *wire) {
    s->wire = wire ? *wire : (ether_link_t){0};
}

// The cable's receive side as a link (ether_common.h)
static void wire_rx_link(void *ctx, const uint8_t *frame, int len) {
    sonic_wire_rx((sonic_t *)ctx, frame, len);
}

ether_link_t sonic_rx_link(sonic_t *s) {
    return (ether_link_t){.tx = wire_rx_link, .ctx = s};
}
