/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <gtk/gtk.h>
#include "fsearch_database_index_store.h"

#define VIEW_ID 1u

typedef struct {
    FsearchDatabaseIndexStore *store;
    guint total, files, folders;
    gint generation;
    gboolean loaded, cache_failed;
    GtkBitset *selection;
} Result;
typedef struct {
    gboolean index, one_fs, hidden, monitor, load_cache, save_only, sort_only;
    GStrv roots, excluded;
    char *term, *cache;
    FsearchDatabaseIndexStore *store;
    FsearchQueryFlags flags;
    guint filter_index;
    FsearchDatabaseIndexProperty sort;
    FsearchSortDirection direction;
    gint *generation;
    gint previous_generation;
    guint previous_count;
    GtkBitset *selection;
} Job;
void result_free(gpointer result);
void job_free(gpointer job);
gboolean safe_root(const char *path);
void job_worker(GTask *task, gpointer source, gpointer data, GCancellable *cancel);
