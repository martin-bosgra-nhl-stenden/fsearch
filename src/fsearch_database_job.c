/* SPDX-License-Identifier: GPL-2.0-or-later */
#define G_LOG_DOMAIN "fsearch-database"
#include <glib/gstdio.h>
#include <glib/gi18n.h>
#include <string.h>
#include "fsearch_database_job.h"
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
    g_clear_object(&j->includes);
    g_clear_object(&j->excludes);
    g_clear_pointer(&j->filters, fsearch_filter_manager_unref);
    g_free(j->term); g_free(j->cache);
    g_clear_pointer(&j->store, fsearch_database_index_store_unref);
    g_clear_pointer(&j->selection, gtk_bitset_unref);
    g_free(j);
}
static void store_event(FsearchDatabaseIndexStore *store, FsearchDatabaseIndexStoreEventKind kind,
                        gpointer data, gpointer user_data) {
    (void)store;
    /* Core invokes this from worker threads, often under its store mutex. */
    FsearchDatabaseJobEvents *events = user_data;
    if (kind == FSEARCH_DATABASE_INDEX_STORE_EVENT_CONTENT_CHANGED) g_atomic_int_inc(&events->generation);
    else if (kind == FSEARCH_DATABASE_INDEX_STORE_EVENT_PROGRESS) g_free(g_atomic_pointer_exchange(&events->progress, data));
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
        r->generation = g_atomic_int_get(&j->events->generation);
        r->cache_failed = !save_index(j->store, j->cache);
    } else if (j->index) {
        /* Destroy the previous store here: its final unref joins monitor threads. */
        g_clear_pointer(&j->store, fsearch_database_index_store_unref);
        if (j->empty_index) {
            r->generation = g_atomic_int_get(&j->events->generation);
            if (g_task_return_error_if_cancelled(task)) {
                result_free(r);
            }
            else {
                g_task_return_pointer(task, r, result_free);
            }
            return;
        }
        FsearchDatabaseIncludeManager *includes = j->includes;
        FsearchDatabaseExcludeManager *excludes = j->excludes;
        if (j->load_cache) {
            r->loaded = fsearch_database_file_load(j->cache, NULL, &r->store, includes, excludes, store_event, j->events);
        }
        if (!r->loaded) {
            r->store = fsearch_database_index_store_new(includes, excludes, DATABASE_INDEX_PROPERTY_FLAG_DEFAULT, store_event, j->events);
            fsearch_database_index_store_start(r->store, cancel);
            if (!fsearch_database_index_store_is_running(r->store)) {
                result_free(r);
                g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED, "%s", _("Indexing did not complete"));
                return;
            }
            if (!g_cancellable_is_cancelled(cancel)) r->cache_failed = !save_index(r->store, j->cache);
        }
        r->generation = g_atomic_int_get(&j->events->generation);
        {
            g_autoptr(GMutexLocker) lock = fsearch_database_index_store_get_locker(r->store);
            r->database_total = fsearch_database_index_store_get_num_files(r->store)
                + fsearch_database_index_store_get_num_folders(r->store);
            if (j->monitor && !g_cancellable_is_cancelled(cancel)) {
                fsearch_database_index_store_start_monitoring(r->store);
            }
        }
    } else {
        FsearchFilterManager *filters = j->filters;
        g_autoptr(FsearchFilter) filter = j->filter_index < fsearch_filter_manager_get_num_filters(filters)
            ? fsearch_filter_manager_get_filter(filters, j->filter_index) : NULL;
        g_autoptr(FsearchQuery) q = fsearch_query_new(j->term, filter, filters, j->flags, "main");
        gboolean ok;
        {
            g_autoptr(GMutexLocker) lock = fsearch_database_index_store_get_locker(j->store);
            if (j->sort_only && j->previous_generation == g_atomic_int_get(&j->events->generation) &&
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
                r->database_total = fsearch_database_index_store_get_num_files(j->store)
                    + fsearch_database_index_store_get_num_folders(j->store);
                r->generation = g_atomic_int_get(&j->events->generation);
            }
        }
        if (!ok) {
            result_free(r);
            if (g_task_return_error_if_cancelled(task)) return;
            g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED, "%s", _("Search did not complete"));
            return;
        }
    }
    if (g_task_return_error_if_cancelled(task)) { result_free(r); return; }
    g_task_return_pointer(task, r, result_free);
}

/* Index files must not be reused for a different set of indexing rules. */
static void checksum_string(GChecksum *sum, const char *str) {
    g_checksum_update(sum, (const guchar *)str, strlen(str) + 1);
}

char *
fsearch_database_job_cache_path(FsearchConfig *config) {
    g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
    g_autoptr(GPtrArray) includes = fsearch_database_include_manager_get_includes(config->includes);
    g_autoptr(GPtrArray) excludes = fsearch_database_exclude_manager_get_excludes(config->excludes);
    for (guint i = 0; i < includes->len; i++) {
        FsearchDatabaseInclude *include = g_ptr_array_index(includes, i);
        checksum_string(sum, "include");
        checksum_string(sum, fsearch_database_include_get_path(include));
        const guchar flags[] = {fsearch_database_include_get_active(include) != FALSE,
                                fsearch_database_include_get_one_file_system(include) != FALSE};
        g_checksum_update(sum, flags, sizeof(flags));
    }
    for (guint i = 0; i < excludes->len; i++) {
        FsearchDatabaseExclude *exclude = g_ptr_array_index(excludes, i);
        checksum_string(sum, "exclude");
        checksum_string(sum, fsearch_database_exclude_get_pattern(exclude));
        const guchar flags[] = {fsearch_database_exclude_get_active(exclude) != FALSE,
                                fsearch_database_exclude_get_exclude_type(exclude),
                                fsearch_database_exclude_get_match_scope(exclude),
                                fsearch_database_exclude_get_target(exclude)};
        g_checksum_update(sum, flags, sizeof(flags));
    }
    const guchar hidden = fsearch_database_exclude_manager_get_exclude_hidden(config->excludes) != FALSE;
    g_checksum_update(sum, &hidden, 1);
    g_autofree char *name = g_strdup_printf("index-%s.db", g_checksum_get_string(sum));
    return g_build_filename(g_get_user_cache_dir(), "fsearch", name, NULL);
}
