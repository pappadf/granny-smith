// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// The PPC session layer beneath the Apple-event endpoint, stubbed: one open
// session a test can deliver events on, a count of the blocks written to it
// (the endpoint's replies), and an open that always fails -- no port is ever
// found -- so outbound events fail at once but keep their slot.

#include "stub_ppc.h"
#include "appletalk_ppc.h"

#include <stdio.h>
#include <string.h>

struct ppc_session {
    int id;
};

static struct ppc_session g_session = {.id = 0x12345}; // wider than 16 bits
static struct ppc_session g_dial = {.id = 0x200};
static ppc_session_state_t g_dial_state;
static const ppc_client_t *g_dial_client;
static void *g_dial_ctx;
int stub_ppc_blocks;
int stub_ppc_closes;
char stub_ppc_open_machine[64];
const ppc_session_t *stub_ppc_last_block_session;

ppc_session_t *stub_ppc_dial(void) {
    return &g_dial;
}

void stub_ppc_dial_ready(void) {
    g_dial_state = PPC_SESSION_OPEN;
    if (g_dial_client && g_dial_client->on_ready)
        g_dial_client->on_ready(g_dial_ctx, &g_dial);
}

void stub_ppc_dial_sent(void) {
    if (g_dial_client && g_dial_client->on_sent)
        g_dial_client->on_sent(g_dial_ctx, &g_dial);
}

ppc_session_t *stub_ppc_session(void) {
    return &g_session;
}

void stub_ppc_reset(void) {
    stub_ppc_blocks = 0;
    stub_ppc_closes = 0;
    stub_ppc_last_block_session = NULL;
    g_dial_state = PPC_SESSION_FREE;
    g_dial_client = NULL;
}

int atalk_ppc_set_host_port(const char *name, bool enabled, char *err, size_t err_len) {
    (void)name;
    (void)enabled;
    (void)err;
    (void)err_len;
    return 0;
}

const char *atalk_ppc_host_port_name(void) {
    return PPC_HOST_PORT_DEFAULT;
}

bool atalk_ppc_host_port_enabled(void) {
    return true;
}

void atalk_ppc_set_inbound_client(const ppc_client_t *client, void *ctx) {
    (void)client;
    (void)ctx;
}

ppc_session_t *atalk_ppc_open(ppc_link_t *link, const char *machine, const char *port_name, const ppc_client_t *client,
                              void *ctx, char *err, size_t err_len) {
    (void)link;
    snprintf(stub_ppc_open_machine, sizeof stub_ppc_open_machine, "%s", machine ? machine : "");
    if (port_name && !strcmp(port_name, "Finder") && g_dial_state == PPC_SESSION_FREE) {
        g_dial_state = PPC_SESSION_CONNECTING;
        g_dial_client = client;
        g_dial_ctx = ctx;
        return &g_dial;
    }
    snprintf(err, err_len, "no port '%s' on this wire", port_name ? port_name : "");
    return NULL;
}

int atalk_ppc_send_block(ppc_session_t *s, uint32_t creator, uint32_t type, uint32_t user_data, const uint8_t *payload,
                         int len) {
    (void)creator;
    (void)type;
    (void)user_data;
    (void)payload;
    (void)len;
    stub_ppc_blocks++;
    stub_ppc_last_block_session = s;
    return 0;
}

void atalk_ppc_close(ppc_session_t *s, const char *reason) {
    (void)reason;
    stub_ppc_closes++;
    if (s == &g_dial) {
        g_dial_state = PPC_SESSION_FREE;
        g_dial_client = NULL;
    }
}

ppc_session_state_t atalk_ppc_session_state(const ppc_session_t *s) {
    return s == &g_dial ? g_dial_state : PPC_SESSION_OPEN;
}

const char *atalk_ppc_session_port(const ppc_session_t *s) {
    (void)s;
    return "guest";
}
