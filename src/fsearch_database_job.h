/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <gtk/gtk.h>
#include "fsearch_database_index_store.h"
#include "fsearch_filter_manager.h"
#include "fsearch_config.h"

#define VIEW_ID 1u

typedef struct {
    FsearchDatabaseIndexStore *store;
    guint total, files, folders, database_total;
    gint generation;
    gboolean loaded, cache_failed;
    GtkBitset *selection;
} Result;
typedef struct {
    gint generation;
    gpointer progress;
} FsearchDatabaseJobEvents;

typedef struct {
    gboolean index, empty_index, monitor, load_cache, save_only, sort_only;
    FsearchDatabaseIncludeManager *includes;
    FsearchDatabaseExcludeManager *excludes;
    FsearchFilterManager *filters;
    char *term, *cache;
    FsearchDatabaseIndexStore *store;
    FsearchQueryFlags flags;
    guint filter_index;
    FsearchDatabaseIndexProperty sort;
    FsearchSortDirection direction;
    FsearchDatabaseJobEvents *events;
    gint previous_generation;
    guint previous_count;
    GtkBitset *selection;
} Job;
void result_free(gpointer result);
void job_free(gpointer job);
void job_worker(GTask *task, gpointer source, gpointer data, GCancellable *cancel);
char *fsearch_database_job_cache_path(FsearchConfig *config);
