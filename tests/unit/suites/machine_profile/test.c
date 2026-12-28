// SPDX-License-Identifier: MIT
// Copyright (c) pappadf
// Machine profile unit tests: machine_profile_configure puts the tables an
// option's chosen value brings (hw_profile_t.option_tables) in place of the
// profile's own, and leaves the profile alone otherwise.  Modelled on the
// Centris 660AV, whose NuBus adapter card is an option that adds a slot and
// MUNI on the board.

#include "machine_profile.h"
#include "nubus.h"
#include "test_assert.h"

#include <stdio.h>
#include <string.h>

// Two stand-in boards: their identity is all the test reads.
static const int s_board_bare = 1, s_board_muni = 2;

static const nubus_slot_decl_t s_adapter_slots[] = {
    {.slot = 0xE, .kind = NUBUS_SLOT_SOCKET, .label = "NuBus slot (adapter card)", .fill_order = 1},
    {0},
};

static const config_value_decl_t s_adapter_values[] = {
    {.id = "none", .label = "None"},
    {.id = "installed", .label = "Installed"},
    {.id = NULL},
};

static const config_value_decl_t s_onoff[] = {
    {.id = "off", .label = "Off"},
    {.id = "on", .label = "On"},
    {.id = NULL},
};

static const config_option_decl_t s_options[] = {
    {.id = "nubus_adapter", .label = "NuBus adapter card", .values = s_adapter_values, .default_value = "none"},
    {.id = "other", .label = "Other", .values = s_onoff, .default_value = "off"},
    {.id = NULL},
};

static const profile_option_tables_t s_tables[] = {
    {.option = "nubus_adapter", .value = "installed", .nubus_slots = s_adapter_slots, .board = &s_board_muni},
    {.option = NULL},
};

static const hw_profile_t s_660 = {
    .name = "Test 660AV",
    .id = "t660",
    .nubus_slots = NULL,
    .options = s_options,
    .option_tables = s_tables,
    .board = &s_board_bare,
};

// A configuration: option ids and values, as a document or a description
// carries them.
typedef struct {
    const char *id[4], *value[4];
} conf_t;

static const char *conf_option(const void *ctx, const char *id) {
    const conf_t *c = ctx;
    for (int i = 0; i < 4 && c->id[i]; i++)
        if (strcmp(c->id[i], id) == 0)
            return c->value[i];
    return NULL;
}

// No configuration, or one that leaves the option at its default: the
// profile itself, untouched.
TEST(test_default_is_the_profile) {
    hw_profile_t buf;
    ASSERT_TRUE(machine_profile_configure(&s_660, NULL, NULL, &buf) == &s_660);
    conf_t none = {{"nubus_adapter"}, {"none"}};
    ASSERT_TRUE(machine_profile_configure(&s_660, conf_option, &none, &buf) == &s_660);
    conf_t other = {{"other"}, {"on"}};
    ASSERT_TRUE(machine_profile_configure(&s_660, conf_option, &other, &buf) == &s_660);
    ASSERT_TRUE(s_660.nubus_slots == NULL && s_660.board == &s_board_bare);
}

// The value that brings tables: a copy with its slots and board, the rest
// the profile's.
TEST(test_value_brings_its_tables) {
    hw_profile_t buf;
    conf_t on = {
        {"other", "nubus_adapter"},
        {"on",    "installed"    }
    };
    const hw_profile_t *p = machine_profile_configure(&s_660, conf_option, &on, &buf);
    ASSERT_TRUE(p == &buf);
    ASSERT_TRUE(p->nubus_slots == s_adapter_slots && p->nubus_slots[0].slot == 0xE);
    ASSERT_TRUE(p->board == &s_board_muni);
    ASSERT_TRUE(strcmp(p->id, "t660") == 0 && p->options == s_options);
    ASSERT_TRUE(s_660.nubus_slots == NULL && s_660.board == &s_board_bare);
}

// A table whose value is the option's default applies with no configuration.
TEST(test_default_value_brings_its_tables) {
    hw_profile_t prof = s_660;
    static const profile_option_tables_t by_default[] = {
        {.option = "other", .value = "off", .nubus_slots = s_adapter_slots},
        {.option = NULL},
    };
    prof.option_tables = by_default;
    hw_profile_t buf;
    const hw_profile_t *p = machine_profile_configure(&prof, NULL, NULL, &buf);
    ASSERT_TRUE(p == &buf && p->nubus_slots == s_adapter_slots && p->board == &s_board_bare);
    conf_t on = {{"other"}, {"on"}};
    ASSERT_TRUE(machine_profile_configure(&prof, conf_option, &on, &buf) == &prof);
}

// A profile with no option tables, and no profile at all.
TEST(test_no_tables) {
    hw_profile_t plain = {.id = "plain"}, buf;
    ASSERT_TRUE(machine_profile_configure(&plain, NULL, NULL, &buf) == &plain);
    ASSERT_TRUE(machine_profile_configure(NULL, NULL, NULL, &buf) == NULL);
}

int main(void) {
    RUN(test_default_is_the_profile);
    RUN(test_value_brings_its_tables);
    RUN(test_default_value_brings_its_tables);
    RUN(test_no_tables);
    printf("[PASS] All machine profile tests passed\n");
    return 0;
}
