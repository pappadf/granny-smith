// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// stub_net.h -- the network beneath the PPC layer, as the test plays it
// (stub_net.c): who answers the NBP lookup, and what arrives on a dialled
// ADSP connection.

#ifndef STUB_NET_H
#define STUB_NET_H

#include "appletalk.h"
#include "appletalk_ppc.h"

#include <stdint.h>

extern ppc_link_t *g_link; // the plugged-in connection's PPC part
extern uint8_t stub_net_dialled; // the node the last adsp_open called

// Answer the outstanding lookup: a machine of that name at `node`.
void stub_net_machine(const char *name, uint8_t node);
// The last dialled connection opens, and a complete message arrives on it.
void stub_net_open(void);
void stub_net_message(const uint8_t *data, int len);

#endif
