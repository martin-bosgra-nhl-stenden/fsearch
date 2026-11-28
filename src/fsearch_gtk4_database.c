/* SPDX-License-Identifier: GPL-2.0-or-later */
#define G_LOG_DOMAIN "fsearch-database"
#include <glib/gstdio.h>
#include "fsearch_gtk4_database.h"
#include "fsearch_database_file.h"
#include "fsearch_database_search_view.h"
#include "fsearch_filter_manager.h"

G_DEFINE_AUTOPTR_CLEANUP_FUNC(FsearchFilterManager, fsearch_filter_manager_unref)
G_DEFINE_AUTOPTR_CLEANUP_FUNC(FsearchFilter, fsearch_filter_unref)

void
result_free(gpointer p) {
    Result *r = p;
    g_clear_pointer(&r->store, fsearch_database_index_store_unref);
    g_clear_pointer(&r->selection, gtk_bitset_unref);
    g_free(r);
}
void
job_free(gpointer p) {
    Job *j = p;
    g_strfreev(j->roots); g_strfreev(j->excluded); g_free(j->term); g_free(j->cache);
    g_clear_pointer(&j->store, fsearch_database_index_store_unref);
    g_clear_pointer(&j->selection, gtk_bitset_unref);
    g_free(j);
}
gboolean
safe_root(const char *path) {
    if (!g_path_is_absolute(path) || !g_file_test(path, G_FILE_TEST_IS_DIR)) return FALSE;
    return TRUE;
}
static void store_event(FsearchDatabaseIndexStore *store, FsearchDatabaseIndexStoreEventKind kind,
                        gpointer data, gpointer user_data) {
    (void)store;
    /* Core invokes this from worker threads, often under its store mutex. */
    if (kind == FSEARCH_DATABASE_INDEX_STORE_EVENT_CONTENT_CHANGED) g_atomic_int_inc((gint *)user_data);
    else if (kind == FSEARCH_DATABASE_INDEX_STORE_EVENT_PROGRESS) g_free(data);
    else if (kind == FSEARCH_DATABASE_INDEX_STORE_EVENT_VIEW_CHANGED && data) fsearch_database_search_info_unref(data);
}
static gboolean save_index(FsearchDatabaseIndexStore *store, const char *path) {
    g_autofree char *dir = g_path_get_dirname(path);
    if (g_mkdir_with_parents(dir, 0700) != 0) return FALSE;
    /* Upstream temporarily repurposes parent pointers during serialization. */
    g_autoptr(GMutexLocker) lock = fsearch_database_index_store_get_locker(store);
    return fsearch_database_file_save(store, path);
}
/* Entries remain owned by the index store. Identity is used only while its
 * mutex is held, and never retained after this function returns. */
static GtkBitset *
sort_view(Job *job, GCancellable *cancel) {
    FsearchDatabaseSearchView *view = fsearch_database_index_store_get_search_view(job->store, VIEW_ID);
    g_autoptr(GHashTable) selected = NULL;
    gboolean all = job->selection && gtk_bitset_get_size(job->selection) == job->previous_count;
    if (!all && job->selection && !gtk_bitset_is_empty(job->selection)) {
        selected = g_hash_table_new(g_direct_hash, g_direct_equal);
        GtkBitsetIter iter;
        guint position;
        for (gboolean more = gtk_bitset_iter_init_first(&iter, job->selection, &position);
             more; more = gtk_bitset_iter_next(&iter, &position)) {
            if (g_cancellable_is_cancelled(cancel)) {
                return NULL;
            }
            FsearchDatabaseEntry *entry = fsearch_database_search_view_get_entry_for_idx(view, position);
            if (entry) {
                g_hash_table_add(selected, entry);
            }
        }
    }
    fsearch_database_index_store_sort_results(job->store, VIEW_ID, job->sort, job->direction, cancel);
    if (g_cancellable_is_cancelled(cancel)) {
        return NULL;
    }
    if (all) {
        return gtk_bitset_new_range(0, job->previous_count);
    }
    GtkBitset *positions = gtk_bitset_new_empty();
    if (selected) {
        for (guint i = 0; i < job->previous_count; i++) {
            if (g_cancellable_is_cancelled(cancel)) {
                gtk_bitset_unref(positions);
                return NULL;
            }
            FsearchDatabaseEntry *entry = fsearch_database_search_view_get_entry_for_idx(view, i);
            if (entry && g_hash_table_contains(selected, entry)) {
                gtk_bitset_add(positions, i);
            }
        }
    }
    return positions;
}

void
job_worker(GTask *task, gpointer source, gpointer data, GCancellable *cancel) {
    (void)source;
    Job *j = data;
    Result *r = g_new0(Result, 1);
    if (j->save_only) {
        /* Capture the generation before saving: a later change remains dirty. */
        r->generation = g_atomic_int_get(j->generation);
        r->cache_failed = !save_index(j->store, j->cache);
    } else if (j->index) {
        g_autoptr(FsearchDatabaseIncludeManager) includes = fsearch_database_include_manager_new();
        g_autoptr(FsearchDatabaseExcludeManager) excludes = fsearch_database_exclude_manager_new_with_defaults();
        fsearch_database_exclude_manager_set_exclude_hidden(excludes, j->hidden);
        char **excluded = j->excluded;
        for (guint i = 0; excluded && excluded[i]; i++) {
            const char *path = excluded[i];
            if (!*path) continue;
            if (!g_path_is_absolute(path)) {
                result_free(r);
                g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Invalid excluded folder: %s", path);
                return;
            }
            g_autofree char *canonical = g_canonicalize_filename(path, NULL);
            g_autoptr(FsearchDatabaseExclude) ex = fsearch_database_exclude_new(canonical, TRUE,
                FSEARCH_DATABASE_EXCLUDE_TYPE_FIXED, FSEARCH_DATABASE_EXCLUDE_MATCH_SCOPE_FULL_PATH,
                FSEARCH_DATABASE_EXCLUDE_TARGET_FOLDERS);
            fsearch_database_exclude_manager_add(excludes, ex);
        }
        char **roots = j->roots;
        guint count = 0;
        g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
        for (guint i = 0; roots && roots[i]; i++) {
            const char *path = roots[i];
            if (!*path) continue;
            if (!safe_root(path)) {
                result_free(r);
                g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Invalid index folder: %s", path);
                return;
            }
            g_autofree char *canonical = g_canonicalize_filename(path, NULL);
            if (!g_hash_table_add(seen, g_strdup(canonical))) continue;
            g_autoptr(FsearchDatabaseInclude) inc = fsearch_database_include_new(canonical, TRUE, j->one_fs, j->monitor, FALSE, 0);
            fsearch_database_include_manager_add(includes, inc);
            count++;
        }
        if (!count) {
            result_free(r);
            g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Choose at least one folder");
            return;
        }
        if (j->load_cache) {
            r->loaded = fsearch_database_file_load(j->cache, NULL, &r->store, includes, excludes, store_event, j->generation);
        }
        if (!r->loaded) {
            r->store = fsearch_database_index_store_new(includes, excludes, DATABASE_INDEX_PROPERTY_FLAG_DEFAULT, store_event, j->generation);
            fsearch_database_index_store_start(r->store, cancel);
            if (!fsearch_database_index_store_is_running(r->store)) {
                result_free(r);
                g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED, "Indexing did not complete");
                return;
            }
            if (!g_cancellable_is_cancelled(cancel)) r->cache_failed = !save_index(r->store, j->cache);
        }
        r->generation = g_atomic_int_get(j->generation);
        if (j->monitor && !g_cancellable_is_cancelled(cancel)) {
            g_autoptr(GMutexLocker) lock = fsearch_database_index_store_get_locker(r->store);
            fsearch_database_index_store_start_monitoring(r->store);
        }
    } else {
        g_autoptr(FsearchFilterManager) filters = fsearch_filter_manager_new_with_defaults();
        g_autoptr(FsearchFilter) filter = fsearch_filter_manager_get_filter(filters, j->filter_index);
        g_autoptr(FsearchQuery) q = fsearch_query_new(j->term, filter, filters, j->flags, "main");
        gboolean ok;
        {
            g_autoptr(GMutexLocker) lock = fsearch_database_index_store_get_locker(j->store);
            if (j->sort_only && j->previous_generation == g_atomic_int_get(j->generation) &&
                fsearch_database_index_store_get_search_view(j->store, VIEW_ID)) {
                r->selection = sort_view(j, cancel);
                ok = r->selection != NULL;
            }
            else {
                ok = fsearch_database_index_store_search(j->store, VIEW_ID, q, j->sort, j->direction, cancel);
                if (ok && j->sort != DATABASE_INDEX_PROPERTY_NAME && !g_cancellable_is_cancelled(cancel)) {
                    fsearch_database_index_store_sort_results(j->store, VIEW_ID, j->sort, j->direction, cancel);
                }
            }
            if (ok) {
                g_autoptr(FsearchDatabaseSearchInfo) info = fsearch_database_index_store_get_search_info(j->store, VIEW_ID);
                if (info) {
                    r->total = fsearch_database_search_info_get_num_entries(info);
                    r->files = fsearch_database_search_info_get_num_files(info);
                    r->folders = fsearch_database_search_info_get_num_folders(info);
                }
                r->generation = g_atomic_int_get(j->generation);
            }
        }
        if (!ok) {
            result_free(r);
            if (g_task_return_error_if_cancelled(task)) return;
            g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED, "Search did not complete");
            return;
        }
    }
    if (g_task_return_error_if_cancelled(task)) { result_free(r); return; }
    g_task_return_pointer(task, r, result_free);
}
