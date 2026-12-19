/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <gio/gio.h>

/* GNOME 51 adds an activation token; older Sushi accepts (ssb). */
static inline GVariant *
fsearch_sushi_preview_parameters(const char *uri, const char *parent, const char *token, gboolean legacy, gboolean toggle) {
    return legacy ? g_variant_new("(ssb)", uri, parent, toggle) :
        g_variant_new("(ssbs)", uri, parent, toggle, token ? token : "");
}

/* Sushi is shared by desktop applications. Only follow a preview explicitly
 * parented to our window, and stop when it closes or changes parent. */
static inline gboolean
fsearch_sushi_preview_active(GVariant *changed, const char *parent, gboolean active) {
    const char *handle;
    gboolean visible;
    if (g_variant_lookup(changed, "ParentHandle", "&s", &handle))
        active = parent && !g_str_equal(parent, "x11:0") && g_str_equal(parent, handle);
    if (g_variant_lookup(changed, "Visible", "b", &visible) && !visible)
        active = FALSE;
    return active;
}

/* org.freedesktop.FileManager1.ShowItemProperties takes URIs and startup ID. */
static inline GVariant *
fsearch_file_manager_properties_parameters(const char *uri, const char *token) {
    const char *uris[] = {uri, NULL};
    return g_variant_new("(^ass)", uris, token ? token : "");
}
