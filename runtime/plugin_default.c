/*
 * plugin_default.c -- empty default plugin.
 *
 * Defines u4_plugin_impl as a WEAK symbol so `make generic` links a
 * universal loader with zero game code. A game plugin provides a strong
 * definition (same name) which the linker prefers — see
 * examples/xkfyz/plugin_xkfyz.c.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "u4_plugin.h"

__attribute__((weak)) const u4_plugin_t u4_plugin_impl = {
    .name = NULL,
};
