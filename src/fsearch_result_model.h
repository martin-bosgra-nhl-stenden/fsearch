/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <gtk/gtk.h>
#include "fsearch_database_index_store.h"

G_BEGIN_DECLS

typedef struct {
    char *full, *name, *path, *type, *size, *modified, *modified_detail, *extension;
    GIcon *icon;
    GHashTable *highlights;
    gint64 bytes, mtime;
    gboolean folder;
} Row;
#define FSEARCH_TYPE_RESULT_ITEM (fsearch_result_item_get_type())
G_DECLARE_FINAL_TYPE(FsearchResultItem, fsearch_result_item, FSEARCH, RESULT_ITEM, GObject)

const Row *fsearch_result_item_get_row(FsearchResultItem *item);

typedef struct _ResultsModel ResultsModel;
GType results_model_get_type(void);
ResultsModel *results_model_new(guint view_id, gint *live_generation);
void results_model_reset(ResultsModel *model, FsearchDatabaseIndexStore *store, guint count, gint generation);
gboolean results_model_refresh(ResultsModel *model, guint count, gint generation);
void results_model_sync_selection(ResultsModel *model);
void results_model_notify_items(ResultsModel *model);
guint64 results_model_get_requests(ResultsModel *model);
guint64 results_model_get_materialized(ResultsModel *model);

guint64 fsearch_result_model_count_selected_folders(const GtkBitset *selected, guint files, guint folders, FsearchSortDirection direction);

G_END_DECLS
