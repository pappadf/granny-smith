// SPDX-License-Identifier: MIT
// Copyright (c) pappadf

// The port table of the PPC layer with more than one Mac on the network
// (docs/internals/core/network/ppc_appleevents.md §3.2.4): a port belongs to
// a machine, and a name two machines have is not dialled blindly.

#include "appletalk_ppc.h"
#include "common.h"
#include "stub_net.h"
#include "test_assert.h"

#include <string.h>

// One list-ports entry (PortInfoRec, §2.3): `name`, a port by string type.
static void port_entry(uint8_t out[PPC_PORT_INFO_SIZE], const char *name) {
    memset(out, 0, PPC_PORT_INFO_SIZE);
    uint8_t *rec = &out[2];
    rec[2] = (uint8_t)strlen(name);
    memcpy(&rec[3], name, strlen(name));
    WR_BE16(&rec[36], 2); // by string
    rec[38] = 8;
    memcpy(&rec[39], "MACSep01", 8);
}

// A machine answers the browse and lists its ports.
static void machine(const char *name, uint8_t node, const char *port1, const char *port2) {
    stub_net_machine(name, node);
    stub_net_open();
    uint8_t list[2 * PPC_PORT_INFO_SIZE];
    port_entry(list, port1);
    if (port2)
        port_entry(&list[PPC_PORT_INFO_SIZE], port2);
    stub_net_message(list, (port2 ? 2 : 1) * PPC_PORT_INFO_SIZE);
    const uint8_t trailer[PPC_LIST_TRAILER_SIZE] = {'L', 'R', 'S', 'P', 0, port2 ? 2 : 1};
    stub_net_message(trailer, sizeof trailer);
}

static void setup(void) {
    static bool up;
    if (!up) {
        atalk_ppc_init();
        g_link = atalk_ppc_link_new(NULL);
        up = true;
    }
    atalk_ppc_close_all(g_link, "the next test");
    char err[192];
    ASSERT_EQ_INT(0, atalk_ppc_browse(g_link, err, sizeof err));
    machine("north", 11, "Finder", "HyperCard");
    machine("south", 22, "Finder", NULL);
    ASSERT_EQ_INT(3, atalk_ppc_port_count(g_link));
}

static const ppc_client_t client = {0};

// Dial `port` on `mac`: the node called, or 0 with the reason in err.
static int dial(const char *mac, const char *port, char *err, size_t cap) {
    err[0] = '\0';
    stub_net_dialled = 0;
    ppc_session_t *s = atalk_ppc_open(g_link, mac, port, &client, NULL, err, cap);
    return s ? stub_net_dialled : 0;
}

TEST(a_named_machine_is_the_one_dialled) {
    setup();
    char err[192];
    ASSERT_EQ_INT(11, dial("north", "Finder", err, sizeof err));
    ASSERT_EQ_INT(22, dial("south", "Finder", err, sizeof err));
    ASSERT_EQ_INT(0, dial("south", "HyperCard", err, sizeof err));
    ASSERT_TRUE(strstr(err, "'HyperCard' has been discovered on 'south'") != NULL);
}

TEST(a_name_two_machines_have_is_refused) {
    setup();
    char err[192];
    ASSERT_EQ_INT(0, dial(NULL, "Finder", err, sizeof err));
    ASSERT_TRUE(strstr(err, "'north', 'south'") != NULL);
    ASSERT_EQ_INT(0, dial("", "Finder", err, sizeof err));
    // One machine has it: no need to say which
    ASSERT_EQ_INT(11, dial(NULL, "HyperCard", err, sizeof err));
}

TEST(find_is_by_machine_too) {
    setup();
    ppc_port_info_t info;
    ASSERT_TRUE(atalk_ppc_port_info(g_link, atalk_ppc_port_find(g_link, "south", "Finder"), &info));
    ASSERT_EQ_INT(22, info.node);
    ASSERT_TRUE(atalk_ppc_port_info(g_link, atalk_ppc_port_find(g_link, NULL, "Finder"), &info));
    ASSERT_EQ_INT(11, info.node);
    ASSERT_EQ_INT(PPC_PORT_NONE, atalk_ppc_port_find(g_link, "east", "Finder"));
}

int main(void) {
    RUN(a_named_machine_is_the_one_dialled);
    RUN(a_name_two_machines_have_is_refused);
    RUN(find_is_by_machine_too);
    printf("ppc_ports: all tests passed\n");
    return 0;
}
