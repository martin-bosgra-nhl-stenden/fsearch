/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <gtk/gtk.h>
#include "fsearch_config.h"

typedef enum {
    FSEARCH_PREFERENCES_INTERFACE,
    FSEARCH_PREFERENCES_SEARCH,
    FSEARCH_PREFERENCES_ROWS,
    FSEARCH_PREFERENCES_COLUMNS,
    FSEARCH_PREFERENCES_INDEX,
    FSEARCH_PREFERENCES_SAVE_ONLY,
} FsearchPreferencesChange;

typedef struct {
    void (*changed)(FsearchPreferencesChange change, gpointer data);
    void (*apply_filters)(FsearchFilterManager *filters, gpointer data);
    gboolean (*save)(gpointer data, GError **error);
} FsearchPreferencesCallbacks;

void fsearch_application_preferences_present(GtkWindow *window,
                                             FsearchConfig *config,
                                             const FsearchPreferencesCallbacks *callbacks,
                                             gpointer data);
