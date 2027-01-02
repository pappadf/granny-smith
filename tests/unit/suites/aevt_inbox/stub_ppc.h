// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// stub_ppc.h -- what the stub PPC layer lets a test see (stub_ppc.c).

#ifndef STUB_PPC_H
#define STUB_PPC_H

#include "appletalk_ppc.h"

extern int stub_ppc_blocks; // blocks written: the endpoint's replies
extern const ppc_session_t *stub_ppc_last_block_session;

ppc_session_t *stub_ppc_session(void); // the one open session
void stub_ppc_reset(void);

// Port "Finder" can be opened: the session the endpoint gets is in
// CONNECTING until stub_ppc_dial_ready() opens it (calling the client's
// on_ready); stub_ppc_dial_sent() reports everything on it acknowledged.
extern int stub_ppc_closes; // atalk_ppc_close calls
extern char stub_ppc_open_machine[64]; // the machine the last open named
ppc_session_t *stub_ppc_dial(void);
void stub_ppc_dial_ready(void);
void stub_ppc_dial_sent(void);

#endif
