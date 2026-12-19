/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <gio/gio.h>

/* GNOME 51 adds an activation token; older Sushi accepts (ssb). */
static inline GVariant *
fsearch_sushi_preview_parameters(const char *uri, const char *parent, const char *token, gboolean legacy) {
    return legacy ? g_variant_new("(ssb)", uri, parent, TRUE) :
        g_variant_new("(ssbs)", uri, parent, TRUE, token ? token : "");
}

/* org.freedesktop.FileManager1.ShowItemProperties takes URIs and startup ID. */
static inline GVariant *
fsearch_file_manager_properties_parameters(const char *uri, const char *token) {
    const char *uris[] = {uri, NULL};
    return g_variant_new("(^ass)", uris, token ? token : "");
}
