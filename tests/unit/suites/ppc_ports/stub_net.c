// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// stub_net.c -- see stub_net.h.

#include "stub_net.h"

#include "appletalk_adsp.h"
#include "appletalk_internal.h"

#include <stdio.h>
#include <string.h>

ppc_link_t *g_link;
uint8_t stub_net_dialled;

static int g_stack_dummy;
static char g_ends[64]; // one address per dialled connection end
static int g_n_ends;
static const adsp_client_t *g_client;
static void *g_client_ctx;
static atalk_nbp_reply_fn g_lookup;
static void *g_lookup_ctx;

static adsp_conn_t *last_end(void) {
    return (adsp_conn_t *)(void *)&g_ends[g_n_ends - 1];
}

void stub_net_machine(const char *name, uint8_t node) {
    atalk_nbp_info_t info = {.type = PPC_NBP_TYPE, .zone = "*", .socket = 200, .node = node};
    snprintf(info.object, sizeof info.object, "%s", name);
    g_lookup(g_lookup_ctx, &info);
}

void stub_net_open(void) {
    g_client->on_open(g_client_ctx, last_end());
}

void stub_net_message(const uint8_t *data, int len) {
    g_client->on_data(g_client_ctx, last_end(), data, len, true);
}

// --- ADSP ---------------------------------------------------------------------

adsp_stack_t *atalk_adsp_stack(const struct atalk_conn *conn) {
    (void)conn;
    return (adsp_stack_t *)(void *)&g_stack_dummy;
}

adsp_conn_t *adsp_open(adsp_stack_t *s, const atalk_socket_addr_t *dest, uint8_t local_socket,
                       const adsp_client_t *client, void *client_ctx) {
    (void)s;
    (void)local_socket;
    stub_net_dialled = dest->node;
    g_client = client;
    g_client_ctx = client_ctx;
    g_n_ends++;
    return last_end();
}

void adsp_close(adsp_stack_t *s, adsp_conn_t *c, const char *reason) {
    (void)s;
    (void)c;
    (void)reason;
}

int adsp_listen(adsp_stack_t *s, uint8_t socket, const adsp_client_t *client, void *client_ctx) {
    (void)s;
    (void)socket;
    (void)client;
    (void)client_ctx;
    return 0;
}

int adsp_unlisten(adsp_stack_t *s, uint8_t socket) {
    (void)s;
    (void)socket;
    return 0;
}

int adsp_write(adsp_stack_t *s, adsp_conn_t *c, const uint8_t *data, int len, bool eom) {
    (void)s;
    (void)c;
    (void)data;
    (void)eom;
    return len;
}

int adsp_send_space(const adsp_conn_t *c) {
    (void)c;
    return 4096;
}

int adsp_conn_unacked(const adsp_conn_t *c) {
    (void)c;
    return 0;
}

const atalk_socket_addr_t *adsp_conn_remote(const adsp_conn_t *c) {
    (void)c;
    return NULL;
}

// --- NBP and the connection --------------------------------------------------------

int atalk_nbp_lookup(struct atalk_conn *conn, const char *object, const char *type, const char *zone,
                     uint8_t reply_socket, atalk_nbp_reply_fn cb, void *ctx) {
    (void)conn;
    (void)object;
    (void)type;
    (void)zone;
    (void)reply_socket;
    g_lookup = cb;
    g_lookup_ctx = ctx;
    return 0;
}

int atalk_nbp_name_check(const char *what, const char *name, char *err, size_t err_len) {
    (void)what;
    (void)name;
    (void)err;
    (void)err_len;
    return 0;
}

int atalk_nbp_rename(struct atalk_nbp_entry **entry, const char *what, const char *name, const char *type,
                     uint8_t socket, bool published, char *err, size_t err_len) {
    (void)entry;
    (void)what;
    (void)name;
    (void)type;
    (void)socket;
    (void)published;
    (void)err;
    (void)err_len;
    return 0;
}

void atalk_nbp_withdraw(atalk_nbp_entry_t **entry) {
    (void)entry;
}

bool atalk_conn_live(const struct atalk_conn *conn) {
    (void)conn;
    return true;
}

struct atalk_conn *atalk_plugged_conn(void) {
    return NULL;
}

struct ppc_link *atalk_conn_ppc(const struct atalk_conn *conn) {
    (void)conn;
    return g_link;
}
