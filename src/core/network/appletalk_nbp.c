// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// appletalk_nbp.c
// NBP, the Name Binding Protocol: the names this host registers, the
// lookups, confirms and replies, and the registry's object-model views.

#define ATALK_STACK_PRIVATE
#include "appletalk.h"
#include "ether_common.h"
#include "iw_printer.h"
#include "system_internal.h"

#include "afp_server.h"
#include "appletalk_adsp.h"
#include "appletalk_aevt.h"
#include "appletalk_asp.h"
#include "appletalk_internal.h"
#include "appletalk_ppc.h"
#include "atalk_id.h"
#include "checkpoint.h"
#include "common.h"
#include "gs_assert.h"
#include "laserwriter_job.h"
#include "log.h"
#include "macroman.h"
#include "object.h"
#include "scc.h"
#include "scheduler.h"
#include "shell.h"
#include "system.h"
#include "value.h"
#include "job/job.h" // EMU_THREAD_CHECK

#include <assert.h>
#include <ctype.h>
#include <inttypes.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

LOG_USE_CLASS(appletalk);

#define NBP_BRRQ       1
#define NBP_LKUP       2
#define NBP_LKUP_REPLY 3
#define NBP_FWDREQ     4

// Returns a terse description of the NBP function code or NULL if unknown.
static const char *nbp_function_name(int function) {
    switch (function) {
    case NBP_BRRQ:
        return "BrRq";
    case NBP_LKUP:
        return "Lookup";
    case NBP_LKUP_REPLY:
        return "LookupReply";
    case NBP_FWDREQ:
        return "FwdReq";
    default:
        return NULL;
    }
}

// The wire packs function and tuple count into one byte, four bits each.
// They were `int : 4` bit-fields here, which gcc and clang make signed: a count
// of 8..15 read back as -8..-1, so an inbound packet with eight or more tuples
// was dropped whole and a reply carrying exactly eight said "8" and carried
// none.  The struct never touches the wire; plain bytes.
typedef struct {
    uint8_t function;
    uint8_t tuple_count;
    uint8_t nbp_id;
} nbp_header_t;

typedef struct {

    uint16_t net;
    uint8_t node;
    uint8_t socket;
    uint8_t enumerator;
    int object_len;
    uint8_t object[33];
    int type_len;
    uint8_t type[33];
    int zone_len;
    uint8_t zone[33];

} nbp_tuple_t;

// Helper: parse an NBP length-prefixed (P-string style) up to 32 bytes.
// Advances *p and reduces *len; writes dst and dst_len on success.
// `dst_cap` is the capacity of `dst`, asserted at compile-time by callers
// who pass `sizeof(field)`; minimum 33 (32 payload + NUL).
static bool nbp_parse_pstr32(const uint8_t **p, int *len, uint8_t *dst, size_t dst_cap, int *dst_len) {
    if (!p || !*p || !len || *len < 1 || !dst || !dst_len || dst_cap < 33)
        return false;
    uint8_t n = (*p)[0];
    if (n > 32)
        return false;
    if (*len < 1 + (int)n)
        return false;
    *dst_len = n;
    if (n)
        memcpy(dst, (*p) + 1, n);
    dst[n] = '\0';
    *p += 1 + n;
    *len -= 1 + n;
    return true;
}

// ATP layer wrappers (parallel to DDP): parse, setup reply, and send

// =============================== NBP (Name Binding Protocol) ===============================

static void nbp_send(atalk_conn_t *c, const ddp_header_t *ddp_header, const nbp_header_t *nbp_header,
                     const nbp_tuple_t *nbp_tuple);
static void nbp_deliver_lookup_reply(atalk_conn_t *c, uint8_t nbp_id, const nbp_tuple_t *tuples, int count);

// === NBP registry views (object model: `appletalk.nbp`) ====================

int atalk_nbp_entry_max(void) {
    return NBP_MAX_ENTRIES;
}

bool atalk_nbp_entry_in_use(int index) {
    return index >= 0 && index < NBP_MAX_ENTRIES && g_net.nbp_entries[index].in_use;
}

bool atalk_nbp_entry_info(int index, atalk_nbp_info_t *out) {
    if (!atalk_nbp_entry_in_use(index) || !out)
        return false;
    const atalk_nbp_entry_t *e = &g_net.nbp_entries[index];
    memset(out, 0, sizeof(*out));
    macroman_to_utf8((const uint8_t *)e->object, e->object_len, out->object, sizeof(out->object));
    macroman_to_utf8((const uint8_t *)e->type, e->type_len, out->type, sizeof(out->type));
    macroman_to_utf8((const uint8_t *)e->zone, e->zone_len, out->zone, sizeof(out->zone));
    out->socket = e->socket;
    out->node = e->node;
    out->net = e->net;
    return true;
}

// What nbp_entry_index returns when the entry is not registered.
#define NBP_ENTRY_NONE (-1)

static int nbp_entry_index(const atalk_nbp_entry_t *entry) {
    if (!entry)
        return NBP_ENTRY_NONE;
    for (int i = 0; i < NBP_MAX_ENTRIES; i++) {
        if (&g_net.nbp_entries[i] == entry)
            return i;
    }
    return NBP_ENTRY_NONE;
}

// The UTF-8 field `src` as MacRoman in `dst` (NUL-terminated, for logging):
// its length, or a negative errno when MacRoman cannot hold it or it does not fit.
static int nbp_copy_field(char *dst, size_t dst_cap, const char *src, bool allow_empty) {
    if (!dst || dst_cap == 0)
        return -EINVAL;
    int len = macroman_from_utf8(src ? src : "", (uint8_t *)dst, dst_cap - 1);
    if (len < 0 || (!allow_empty && len == 0))
        return -EINVAL;
    dst[len] = '\0';
    return len;
}

int atalk_nbp_name_check(const char *what, const char *name, char *err, size_t err_len) {
    uint8_t mac[ATALK_NBP_NAME_MAX * 4];
    const char *n = name ? name : "";
    if (!*n) {
        snprintf(err, err_len, "%s is required", what);
        return -EINVAL;
    }
    int len = macroman_from_utf8(n, mac, sizeof(mac));
    if (len < 0) {
        // Name the first character MacRoman lacks (or the bad byte).
        const uint8_t *p = (const uint8_t *)n;
        while (*p) {
            size_t cl = (*p < 0x80) ? 1 : (*p >= 0xF0) ? 4 : (*p >= 0xE0) ? 3 : (*p >= 0xC0) ? 2 : 1;
            char one[5] = {0};
            for (size_t i = 0; i < cl && p[i]; i++)
                one[i] = (char)p[i];
            uint8_t b;
            if (macroman_from_utf8(one, &b, 1) != 1) {
                snprintf(err, err_len, "%s '%s': '%s' cannot be written in MacRoman, the Mac's character set", what, n,
                         one);
                return -EINVAL;
            }
            p += strlen(one);
        }
        snprintf(err, err_len, "%s '%s' cannot be written in MacRoman", what, n);
        return -EINVAL;
    }
    if (len > ATALK_NBP_NAME_MAX) {
        snprintf(err, err_len, "%s max %d characters ('%s' is %d)", what, ATALK_NBP_NAME_MAX, n, len);
        return -EINVAL;
    }
    return 0;
}

// Enumerators tell apart entities on one socket, 1..255 (Inside AppleTalk 7-8).
static bool nbp_enumerator_in_use(uint32_t e, const void *ctx) {
    uint8_t socket = *(const uint8_t *)ctx;
    for (int i = 0; i < NBP_MAX_ENTRIES; i++) {
        const atalk_nbp_entry_t *entry = &g_net.nbp_entries[i];
        if (entry->in_use && entry->socket == socket && entry->enumerator == e)
            return true;
    }
    return false;
}

static uint8_t nbp_alloc_enumerator(uint8_t socket) {
    uint32_t cursor = g_net.nbp_next_enum, e = 1;
    // Cannot fail: at most NBP_MAX_ENTRIES of 255 are held.
    atalk_id_alloc(&cursor, 1, 255, nbp_enumerator_in_use, &socket, &e);
    g_net.nbp_next_enum = (uint8_t)cursor;
    return (uint8_t)e;
}

static bool nbp_field_equals_ci(const char *lhs, uint8_t lhs_len, const char *rhs, uint8_t rhs_len) {
    if (lhs_len != rhs_len)
        return false;
    for (uint8_t i = 0; i < lhs_len; i++) {
        if (macroman_fold((uint8_t)lhs[i]) != macroman_fold((uint8_t)rhs[i]))
            return false;
    }
    return true;
}

static bool nbp_entry_conflicts(const atalk_nbp_entry_t *candidate, int skip_index) {
    for (int i = 0; i < NBP_MAX_ENTRIES; i++) {
        if (i == skip_index)
            continue;
        const atalk_nbp_entry_t *existing = &g_net.nbp_entries[i];
        if (!existing->in_use)
            continue;
        if (!nbp_field_equals_ci(existing->object, existing->object_len, candidate->object, candidate->object_len))
            continue;
        if (!nbp_field_equals_ci(existing->type, existing->type_len, candidate->type, candidate->type_len))
            continue;
        if (!nbp_field_equals_ci(existing->zone, existing->zone_len, candidate->zone, candidate->zone_len))
            continue;
        return true;
    }
    return false;
}

static int nbp_populate_entry(atalk_nbp_entry_t *dst, const atalk_nbp_service_desc_t *desc) {
    if (!dst || !desc || !desc->object || !desc->type || desc->socket == 0)
        return -EINVAL;
    atalk_nbp_entry_t temp;
    memset(&temp, 0, sizeof(temp));
    temp.net = desc->net;
    temp.node = desc->node ? desc->node : ATALK_HOST_NODE;
    temp.socket = desc->socket;

    int obj_len = nbp_copy_field(temp.object, sizeof(temp.object), desc->object, false);
    if (obj_len < 0)
        return -EINVAL;
    temp.object_len = (uint8_t)obj_len;

    int type_len = nbp_copy_field(temp.type, sizeof(temp.type), desc->type, false);
    if (type_len < 0)
        return -EINVAL;
    temp.type_len = (uint8_t)type_len;

    const char *zone_src = (desc->zone && desc->zone[0]) ? desc->zone : "*";
    int zone_len = nbp_copy_field(temp.zone, sizeof(temp.zone), zone_src, false);
    if (zone_len < 0)
        return -EINVAL;
    temp.zone_len = (uint8_t)zone_len;

    *dst = temp;
    return 0;
}

static int nbp_register(const atalk_nbp_service_desc_t *desc, atalk_nbp_entry_t **out_entry) {
    if (!desc)
        return -EINVAL;
    int free_slot = -1;
    for (int i = 0; i < NBP_MAX_ENTRIES; i++) {
        if (!g_net.nbp_entries[i].in_use) {
            free_slot = i;
            break;
        }
    }
    if (free_slot < 0) {
        LOG(1, "NBP: registry full, cannot register '%s:%s'", desc->object ? desc->object : "",
            desc->type ? desc->type : "");
        return -ENOSPC;
    }

    atalk_nbp_entry_t candidate;
    if (nbp_populate_entry(&candidate, desc) != 0)
        return -EINVAL;
    candidate.enumerator = nbp_alloc_enumerator(candidate.socket);
    candidate.in_use = true;

    if (nbp_entry_conflicts(&candidate, -1)) {
        LOG(2, "NBP: name conflict for '%s:%s@%s'", candidate.object, candidate.type, candidate.zone);
        return -EINVAL;
    }

    g_net.nbp_entries[free_slot] = candidate;
    if (out_entry)
        *out_entry = &g_net.nbp_entries[free_slot];
    log_event(&nbp_ev_register, atalk_nbp_object(), (unsigned)candidate.enumerator, (const char *)candidate.object,
              (const char *)candidate.type, (const char *)candidate.zone, (unsigned)candidate.node,
              (unsigned)candidate.socket);
    return 0;
}

static int nbp_update(atalk_nbp_entry_t *entry, const atalk_nbp_service_desc_t *desc) {
    int idx = nbp_entry_index(entry);
    if (idx < 0 || !desc)
        return -EINVAL;

    atalk_nbp_entry_t candidate;
    if (nbp_populate_entry(&candidate, desc) != 0)
        return -EINVAL;
    candidate.in_use = true;
    if (candidate.socket == g_net.nbp_entries[idx].socket)
        candidate.enumerator = g_net.nbp_entries[idx].enumerator;
    else
        candidate.enumerator = nbp_alloc_enumerator(candidate.socket);

    if (nbp_entry_conflicts(&candidate, idx))
        return -EINVAL;

    g_net.nbp_entries[idx] = candidate;
    return 0;
}

static int nbp_unregister(atalk_nbp_entry_t *entry) {
    int idx = nbp_entry_index(entry);
    if (idx < 0)
        return -EINVAL;
    if (!g_net.nbp_entries[idx].in_use)
        return 0;
    LOG(3, "NBP unregister: object='%s' type='%s'", g_net.nbp_entries[idx].object, g_net.nbp_entries[idx].type);
    memset(&g_net.nbp_entries[idx], 0, sizeof(g_net.nbp_entries[idx]));
    return 0;
}

int atalk_nbp_publish(atalk_nbp_entry_t **entry, const atalk_nbp_service_desc_t *desc) {
    if (!entry || !desc)
        return -EINVAL;
    return *entry ? nbp_update(*entry, desc) : nbp_register(desc, entry);
}

void atalk_nbp_withdraw(atalk_nbp_entry_t **entry) {
    if (!entry || !*entry)
        return;
    nbp_unregister(*entry);
    *entry = NULL;
}

static bool nbp_pattern_is_all(const uint8_t *field, int len) {
    return (len == 1 && field[0] == '=');
}

static bool nbp_zone_query_is_wildcard(const nbp_tuple_t *tuple) {
    return (tuple->zone_len == 0) || (tuple->zone_len == 1 && tuple->zone[0] == '*');
}

// Iterative two-pointer glob matcher with backtracking.  NBP_APPROX_CHAR
// (`≈`) is a `*`-style wildcard matching any run of bytes.  The recursive
// formulation was O(2^n) for patterns with many wildcards (a crafted NBP
// lookup tuple could DoS the server).  This version is O(n*m) worst-case.
// Both sides are MacRoman; case folds by Inside AppleTalk Table D-2.
static bool nbp_glob_match_ci(const char *value, int value_len, const uint8_t *pattern, int pat_len) {
    int v = 0;
    int p = 0;
    int star_p = -1;
    int star_v = 0;
    while (v < value_len) {
        if (p < pat_len && pattern[p] == NBP_APPROX_CHAR) {
            // Collapse consecutive wildcards into a single backtrack point.
            while (p < pat_len && pattern[p] == NBP_APPROX_CHAR)
                p++;
            star_p = p;
            star_v = v;
            continue;
        }
        if (p < pat_len && macroman_fold((uint8_t)value[v]) == macroman_fold(pattern[p])) {
            v++;
            p++;
            continue;
        }
        if (star_p >= 0) {
            // Backtrack: let the wildcard consume one more byte and retry.
            p = star_p;
            star_v++;
            v = star_v;
            continue;
        }
        return false;
    }
    // Skip trailing wildcards on the pattern side.
    while (p < pat_len && pattern[p] == NBP_APPROX_CHAR)
        p++;
    return p == pat_len;
}

static bool nbp_field_matches(const char *value, uint8_t value_len, const uint8_t *pattern, int pattern_len) {
    if (pattern_len <= 0)
        return value_len == 0;
    if (nbp_pattern_is_all(pattern, pattern_len))
        return true;
    return nbp_glob_match_ci(value, value_len, pattern, pattern_len);
}

static bool nbp_zone_matches(const nbp_tuple_t *query, const atalk_nbp_entry_t *entry) {
    if (nbp_zone_query_is_wildcard(query))
        return true;
    if (entry->zone_len == 1 && entry->zone[0] == '*')
        return true; // default zone matches all queries
    return nbp_field_matches(entry->zone, entry->zone_len, query->zone, query->zone_len);
}

static void nbp_build_tuple_from_entry(const atalk_nbp_entry_t *entry, nbp_tuple_t *tuple) {
    memset(tuple, 0, sizeof(*tuple));
    tuple->net = entry->net;
    tuple->node = entry->node;
    tuple->socket = entry->socket;
    tuple->enumerator = entry->enumerator;
    tuple->object_len = entry->object_len;
    memcpy(tuple->object, entry->object, entry->object_len);
    tuple->type_len = entry->type_len;
    memcpy(tuple->type, entry->type, entry->type_len);
    tuple->zone_len = entry->zone_len;
    memcpy(tuple->zone, entry->zone, entry->zone_len);
}

static void nbp_send_reply_batch(atalk_conn_t *c, const ddp_header_t *request, uint8_t nbp_id,
                                 const nbp_tuple_t *tuples, int count) {
    if (count <= 0)
        return;
    ddp_header_t reply;
    nbp_header_t nbp_header;
    ddp_setup_reply(request, &reply);
    nbp_header.function = NBP_LKUP_REPLY;
    nbp_header.tuple_count = (count > 15) ? 15 : count;
    nbp_header.nbp_id = nbp_id;
    if (reply.port == ATALK_PORT_ETHER) {
        // An extended network needs the host's real network number in the
        // tuple: the entries carry 0, LocalTalk's "this network".
        nbp_tuple_t on_net[NBP_MAX_TUPLES_PER_PACKET];
        int n = count < NBP_MAX_TUPLES_PER_PACKET ? count : NBP_MAX_TUPLES_PER_PACKET;
        memcpy(on_net, tuples, sizeof(on_net[0]) * (size_t)n);
        for (int i = 0; i < n; i++)
            if (on_net[i].net == 0)
                on_net[i].net = c->ether.net;
        nbp_header.tuple_count = (uint8_t)n;
        nbp_send(c, &reply, &nbp_header, on_net);
        return;
    }
    nbp_send(c, &reply, &nbp_header, tuples);
}

static void nbp_handle_lookup_tuple(atalk_conn_t *c, const ddp_header_t *request, uint8_t nbp_id,
                                    const nbp_tuple_t *query) {
    if (!request || !query)
        return;
    nbp_tuple_t batch[NBP_MAX_TUPLES_PER_PACKET];
    int batch_len = 0;
    // A reply is limited by bytes, not only by tuples: the 2-byte header and
    // each tuple's 5 bytes plus three length-prefixed names must fit one
    // datagram, or nbp_send refuses the whole batch.  Eight long names do
    // not fit, so a batch is sent when the next tuple would not.
    int batch_bytes = 2;

    for (int i = 0; i < NBP_MAX_ENTRIES; i++) {
        const atalk_nbp_entry_t *entry = &g_net.nbp_entries[i];
        if (!entry->in_use)
            continue;
        if (!nbp_zone_matches(query, entry))
            continue;
        if (!nbp_field_matches(entry->type, entry->type_len, query->type, query->type_len))
            continue;
        if (!nbp_field_matches(entry->object, entry->object_len, query->object, query->object_len))
            continue;
        int tuple_bytes = 5 + 3 + entry->object_len + entry->type_len + entry->zone_len;
        if (batch_len > 0 && batch_bytes + tuple_bytes > DDP_MAX_DATA_SIZE) {
            nbp_send_reply_batch(c, request, nbp_id, batch, batch_len);
            batch_len = 0;
            batch_bytes = 2;
        }
        nbp_build_tuple_from_entry(entry, &batch[batch_len++]);
        batch_bytes += tuple_bytes;
        if (batch_len == NBP_MAX_TUPLES_PER_PACKET) {
            nbp_send_reply_batch(c, request, nbp_id, batch, batch_len);
            batch_len = 0;
            batch_bytes = 2;
        }
    }
    if (batch_len > 0)
        nbp_send_reply_batch(c, request, nbp_id, batch, batch_len);
}

static void nbp_dispatch(atalk_conn_t *c, const ddp_header_t *ddp_header, const nbp_header_t *header,
                         nbp_tuple_t *tuples, int tuple_count) {
    if (!header || !ddp_header)
        return;
    switch (header->function) {
    case NBP_BRRQ:
    case NBP_LKUP:
    case NBP_FWDREQ:
        for (int i = 0; i < tuple_count; i++)
            nbp_handle_lookup_tuple(c, ddp_header, header->nbp_id, &tuples[i]);
        break;
    case NBP_LKUP_REPLY:
        // Replies to a lookup we issued (the PPC browse is the only client).
        nbp_deliver_lookup_reply(c, header->nbp_id, tuples, tuple_count);
        break;
    default:
        atalk_drop(c, ATALK_DROP_UNHANDLED, "NBP function %d", (int)header->function);
        break;
    }
}

static void nbp_parse_and_dispatch(atalk_conn_t *c, const ddp_header_t *ddp, const uint8_t *buf, size_t len) {
    if (!ddp || !buf)
        return;
    if (len < 2) {
        atalk_drop(c, ATALK_DROP_MALFORMED, "NBP packet of %zu bytes", len);
        return;
    }
    nbp_header_t header;
    nbp_tuple_t tuples[16]; // the tuple count is a 4-bit field: at most 15
    int parsed = 0;

    const uint8_t *p = buf;
    int rem = (int)len;
    header.function = (p[0] >> 4) & 0x0F;
    header.tuple_count = p[0] & 0x0F;
    header.nbp_id = p[1];
    p += 2;
    rem -= 2;

    for (int i = 0; i < header.tuple_count && parsed < (int)GS_ARRAY_COUNT(tuples); i++) {
        if (rem < 8)
            break;
        tuples[parsed].net = RD_BE16(p);
        tuples[parsed].node = p[2];
        tuples[parsed].socket = p[3];
        tuples[parsed].enumerator = p[4];
        p += 5;
        rem -= 5;
        if (!nbp_parse_pstr32(&p, &rem, tuples[parsed].object, sizeof(tuples[parsed].object),
                              &tuples[parsed].object_len))
            break;
        if (!nbp_parse_pstr32(&p, &rem, tuples[parsed].type, sizeof(tuples[parsed].type), &tuples[parsed].type_len))
            break;
        if (!nbp_parse_pstr32(&p, &rem, tuples[parsed].zone, sizeof(tuples[parsed].zone), &tuples[parsed].zone_len))
            break;
        parsed++;
    }
    // A packet whose tuples run out before its count does is not a shorter
    // packet: drop it rather than act on the part that parsed.
    if (parsed != header.tuple_count) {
        atalk_drop(c, ATALK_DROP_MALFORMED, "NBP packet claims %d tuples, %d parse", (int)header.tuple_count, parsed);
        return;
    }

    nbp_dispatch(c, ddp, &header, tuples, parsed);
}

static void nbp_send(atalk_conn_t *c, const ddp_header_t *ddp_header, const nbp_header_t *nbp_header,
                     const nbp_tuple_t *nbp_tuple) {
    uint8_t buffer[DDP_MAX_DATA_SIZE];
    int size = 0;

#define NBP_ENSURE(nbytes)                                                                                             \
    do {                                                                                                               \
        if (size + (int)(nbytes) > DDP_MAX_DATA_SIZE) {                                                                \
            LOG(2, "NBP reply too large (%d) – refusing", size + (int)(nbytes));                                       \
            return;                                                                                                    \
        }                                                                                                              \
    } while (0)

    NBP_ENSURE(2);
    buffer[size++] = (uint8_t)(((nbp_header->function & 0x0F) << 4) | (nbp_header->tuple_count & 0x0F));
    buffer[size++] = nbp_header->nbp_id;

    for (int i = 0; i < nbp_header->tuple_count; i++) {
        NBP_ENSURE(5);
        buffer[size++] = (uint8_t)((nbp_tuple[i].net >> 8) & 0xFF);
        buffer[size++] = (uint8_t)(nbp_tuple[i].net & 0xFF);
        buffer[size++] = nbp_tuple[i].node;
        buffer[size++] = nbp_tuple[i].socket;
        buffer[size++] = nbp_tuple[i].enumerator;

        int o_len = nbp_tuple[i].object_len;
        NBP_ENSURE(1 + o_len);
        buffer[size++] = (uint8_t)o_len;
        if (o_len) {
            memcpy(&buffer[size], nbp_tuple[i].object, (size_t)o_len);
            size += o_len;
        }

        int t_len = nbp_tuple[i].type_len;
        NBP_ENSURE(1 + t_len);
        buffer[size++] = (uint8_t)t_len;
        if (t_len) {
            memcpy(&buffer[size], nbp_tuple[i].type, (size_t)t_len);
            size += t_len;
        }

        int z_len = nbp_tuple[i].zone_len;
        NBP_ENSURE(1 + z_len);
        buffer[size++] = (uint8_t)z_len;
        if (z_len) {
            memcpy(&buffer[size], nbp_tuple[i].zone, (size_t)z_len);
            size += z_len;
        }
    }

    const char *fn_name = nbp_function_name(nbp_header->function);
    if (fn_name) {
        LOG(5, "NBP -> Mac %s: tuples=%d nbpId=%u bytes=%d", fn_name, nbp_header->tuple_count,
            (unsigned)nbp_header->nbp_id, size);
    } else {
        LOG(5, "NBP -> Mac func=%d: tuples=%d nbpId=%u bytes=%d", nbp_header->function, nbp_header->tuple_count,
            (unsigned)nbp_header->nbp_id, size);
    }
    LOG_INDENT(4);
    if (ddp_send(c, ddp_header, buffer, size, NULL) == 0)
        log_nbp(c, ATALK_DIR_OUT, ATALK_HOST_NODE, ddp_header->llap.dst, buffer, (size_t)size);
    LOG_INDENT(-4);

#undef NBP_ENSURE
}

// === Outgoing lookups (object model: the PPC browse) ========================

// Hand every tuple of a matching reply to the waiting caller.  Replies to a
// broadcast trickle in one packet per responder, so the slot stays armed
// until the caller issues another lookup.
static void nbp_deliver_lookup_reply(atalk_conn_t *c, uint8_t nbp_id, const nbp_tuple_t *tuples, int count) {
    if (!c->nbp_lookup.active || c->nbp_lookup.nbp_id != nbp_id || !c->nbp_lookup.cb)
        return;
    for (int i = 0; i < count; i++) {
        atalk_nbp_info_t info;
        memset(&info, 0, sizeof(info));
        // MacRoman on the wire, UTF-8 to the caller.
        macroman_to_utf8(tuples[i].object, (size_t)tuples[i].object_len, info.object, sizeof(info.object));
        macroman_to_utf8(tuples[i].type, (size_t)tuples[i].type_len, info.type, sizeof(info.type));
        macroman_to_utf8(tuples[i].zone, (size_t)tuples[i].zone_len, info.zone, sizeof(info.zone));
        info.net = tuples[i].net;
        info.node = tuples[i].node;
        info.socket = tuples[i].socket;
        LOG(4, "NBP reply: '%s:%s@%s' at %u:%u", info.object, info.type, info.zone, info.node, info.socket);
        c->nbp_lookup.cb(c->nbp_lookup.ctx, &info);
    }
}

int atalk_nbp_lookup(atalk_conn_t *c, const char *object, const char *type, const char *zone, uint8_t reply_socket,
                     atalk_nbp_reply_fn cb, void *ctx) {
    if (!object || !type || !cb || reply_socket == 0)
        return -EINVAL;
    if (!atalk_conn_live(c))
        return -EINVAL;

    // The pattern goes out in MacRoman, as every NBP name does: a UTF-8 "≈"
    // becomes the wildcard byte $C5.
    char obj_mac[NBP_OBJECT_MAX + 1], type_mac[NBP_TYPE_MAX + 1], zone_mac[NBP_ZONE_MAX + 1];
    const char *zone_str = (zone && zone[0]) ? zone : "*";
    int obj_n = nbp_copy_field(obj_mac, sizeof(obj_mac), object, true);
    int type_n = nbp_copy_field(type_mac, sizeof(type_mac), type, true);
    int zone_n = nbp_copy_field(zone_mac, sizeof(zone_mac), zone_str, true);
    if (obj_n < 0 || type_n < 0 || zone_n < 0)
        return -EINVAL;
    size_t obj_len = (size_t)obj_n, type_len = (size_t)type_n, zone_len = (size_t)zone_n;

    // The tuple of a lookup names where the replies should go, then the
    // pattern being looked up.
    uint8_t buf[2 + 5 + 3 * 33];
    int n = 0;
    buf[n++] = (uint8_t)((NBP_LKUP << 4) | 1);
    c->nbp_next_lookup_id = (uint8_t)(c->nbp_next_lookup_id == 255 ? 1 : c->nbp_next_lookup_id + 1);
    buf[n++] = c->nbp_next_lookup_id;
    buf[n++] = 0; // net high
    buf[n++] = 0; // net low
    buf[n++] = ATALK_HOST_NODE;
    buf[n++] = reply_socket;
    buf[n++] = 0; // enumerator
    buf[n++] = (uint8_t)obj_len;
    memcpy(&buf[n], obj_mac, obj_len);
    n += (int)obj_len;
    buf[n++] = (uint8_t)type_len;
    memcpy(&buf[n], type_mac, type_len);
    n += (int)type_len;
    buf[n++] = (uint8_t)zone_len;
    memcpy(&buf[n], zone_mac, zone_len);
    n += (int)zone_len;

    c->nbp_lookup.active = true;
    c->nbp_lookup.nbp_id = c->nbp_next_lookup_id;
    c->nbp_lookup.cb = cb;
    c->nbp_lookup.ctx = ctx;

    // NBP runs on socket 2 of every node; the lookup goes to the broadcast
    // node so every machine on the segment answers.
    atalk_socket_addr_t dest = {.net = 0, .node = 0xFF, .socket = 2};
    LOG(4, "NBP lookup '%s:%s@%s' (id=%u, replies to socket %u)", object, type, zone_str,
        (unsigned)c->nbp_next_lookup_id, (unsigned)reply_socket);
    int rc = atalk_ddp_send_to(c, &dest, reply_socket, DDP_TYPE_NBP, buf, n);
    if (rc == 0)
        log_nbp(c, ATALK_DIR_OUT, ATALK_HOST_NODE, dest.node, buf, (size_t)n);
    return rc;
}

void atalk_nbp_lookup_cancel(atalk_conn_t *c) {
    if (c)
        memset(&c->nbp_lookup, 0, sizeof(c->nbp_lookup));
}

void nbp_in(atalk_conn_t *c, ddp_header_t *ddp, const uint8_t *buf, size_t len) {
    c->stats.nbp_packets++;
    uint8_t header_byte = (len >= 1) ? buf[0] : 0;
    uint8_t nbp_id = (len >= 2) ? buf[1] : 0;
    int function = (header_byte >> 4) & 0x0F;
    int tuple_count = header_byte & 0x0F;
    const char *fn_name = nbp_function_name(function);
    if (fn_name) {
        LOG(4, "NBP <- Mac %s: tuples=%d nbpId=%u len=%zu", fn_name, tuple_count, (unsigned)nbp_id, len);
    } else {
        LOG(4, "NBP <- Mac func=%d: tuples=%d nbpId=%u len=%zu", function, tuple_count, (unsigned)nbp_id, len);
    }
    log_nbp(c, ATALK_DIR_IN, ddp->llap.src, ddp->llap.dst, buf, len);
    LOG_INDENT(4);
    nbp_parse_and_dispatch(c, ddp, buf, len);
    LOG_INDENT(-4);
}
