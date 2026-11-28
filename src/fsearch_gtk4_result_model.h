/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <gtk/gtk.h>
#include "fsearch_database_index_store.h"

G_BEGIN_DECLS

typedef struct {
    char *full, *name, *path, *type, *size, *modified, *modified_detail, *extension;
    GIcon *icon;
    gint64 bytes, mtime;
} Row;
typedef struct _ResultsModel ResultsModel;
GType results_model_get_type(void);
ResultsModel *results_model_new(guint view_id, gint *live_generation);
void results_model_reset(ResultsModel *model, FsearchDatabaseIndexStore *store, guint count, gint generation);
guint64 results_model_get_requests(ResultsModel *model);
guint64 results_model_get_materialized(ResultsModel *model);

G_END_DECLS
