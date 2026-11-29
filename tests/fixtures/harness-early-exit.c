/* SPDX-License-Identifier: GPL-3.0-only */
#include <stdlib.h>

#include "azmod-mod.h"

#define MOD_ID "early-exit"

static void draw(az_draw *ctx, az_rect area, void *user)
{
    (void)ctx;
    (void)area;
    (void)user;
}

static int init(const az_core_v1 *core)
{
    static const az_screen_v1 screen = { .size = sizeof screen, .on_draw = draw };
    return core->register_screen(MOD_ID, &screen);
}

static void tick(void)
{
    const char *status = getenv("AZ_TEST_CHILD_EXIT");
    if (status) _Exit(status[0] - '0');
}

static const char *const FW_TAGS[] = { "any", NULL };
static const az_mod_v1 MOD = {
    .abi = AZ_MOD_ABI,
    .size = sizeof MOD,
    .id = MOD_ID,
    .fw_tags = FW_TAGS,
    .init = init,
    .tick = tick,
};

const az_mod_v1 *az_mod_v1_entry(void)
{
    return &MOD;
}
