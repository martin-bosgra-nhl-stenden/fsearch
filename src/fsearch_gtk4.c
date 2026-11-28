/* SPDX-License-Identifier: GPL-2.0-or-later */
/* FSearch GTK4 frontend */
#include <adwaita.h>
#include <glib/gstdio.h>
#include <string.h>
#include <time.h>
#include <utime.h>
#include "fsearch_database_index_store.h"
#include "fsearch_filter_manager.h"
#include "fsearch_gtk4_clipboard.h"
#include "fsearch_gtk4_result_model.h"
#include "fsearch_gtk4_database.h"

G_DEFINE_AUTOPTR_CLEANUP_FUNC(FsearchFilterManager, fsearch_filter_manager_unref)
G_DEFINE_AUTOPTR_CLEANUP_FUNC(FsearchFilter, fsearch_filter_unref)

#define N_COLUMNS 6u
#define VIEW_COMPACT N_COLUMNS
#define VIEW_SEPARATORS (N_COLUMNS + 1u)
#define CACHE_VERSION "d7a5daf3-v2"

typedef struct {
    GtkApplication *app;
    GtkWindow *window;
    GtkSearchEntry *entry;
    GtkColumnView *view;
    GtkColumnViewColumn *columns[N_COLUMNS];
    GtkSelectionModel *selection;
    ResultsModel *rows;
    GtkLabel *status, *scope;
    GtkWidget *refresh, *spinner, *stack;
    AdwStatusPage *empty;
    GtkPopover *context;
    AdwToastOverlay *toasts;
    GtkDropDown *kind;
    FsearchDatabaseIndexStore *store;
    GCancellable *cancel;
    GCancellable *clipboard_cancel;
#ifdef FSEARCH_GTK4_ENABLE_TESTS
    guint64 smoke_copy_count;
    gboolean smoke_copy_files;
#endif
    GStrv roots, excluded;
    char *cache, *displayed_term;
    gboolean one_fs, hidden, monitor, startup_refresh, visible[N_COLUMNS];
    gboolean match_case, match_path, regex, row_separators, compact;
    gboolean busy, indexing, saving, pending_index, pending_search, closing, load_cache, cached, cache_failed, results_valid;
    guint total, files, folders, poll_id, sort_column, widths[N_COLUMNS], column_order[N_COLUMNS];
    FsearchQueryFlags displayed_flags;
    guint displayed_filter;
    FsearchDatabaseIndexProperty displayed_sort;
    FsearchSortDirection displayed_direction;
    int window_width, window_height;
    gboolean maximized;
    gboolean descending;
#ifdef FSEARCH_GTK4_ENABLE_TESTS
    gboolean smoke, preview;
    guint smoke_stage;
#endif
    gint generation, saved_generation, displayed_generation;
} AppState;

static const guint default_widths[N_COLUMNS] = {220, 340, 140, 110, 200, 105};
static const char *column_titles[N_COLUMNS] = {"Name", "Path", "Type", "Size", "Date Modified", "Extension"};
static const guint default_order[N_COLUMNS] = {0, 1, 5, 2, 3, 4};

static char *config_path(void) {
    return g_build_filename(g_get_user_config_dir(), "fsearch-gtk4", "fsearch.conf", NULL);
}
static void load_settings(AppState *s) {
    s->roots = g_new0(gchar *, 2);
    s->roots[0] = g_strdup(g_get_home_dir());
    s->excluded = g_new0(gchar *, 1);
    s->compact = TRUE;
    memcpy(s->widths, default_widths, sizeof(default_widths));
    memcpy(s->column_order, default_order, sizeof(default_order));
    s->window_width = 1180; s->window_height = 720;
    s->one_fs = TRUE;
    for (guint i = 0; i < N_COLUMNS; i++) s->visible[i] = TRUE;
    s->visible[2] = FALSE; /* Extension is more useful by default in a compact file finder. */
    g_autoptr(GKeyFile) k = g_key_file_new();
    g_autofree char *path = config_path();
    if (!g_key_file_load_from_file(k, path, G_KEY_FILE_NONE, NULL)) return;
    g_auto(GStrv) roots = g_key_file_get_string_list(k, "Index", "roots", NULL, NULL);
    if (roots && roots[0]) { g_strfreev(s->roots); s->roots = g_steal_pointer(&roots); }
    if (g_key_file_has_key(k, "Index", "one-filesystem", NULL))
        s->one_fs = g_key_file_get_boolean(k, "Index", "one-filesystem", NULL);
    g_auto(GStrv) excluded = g_key_file_get_string_list(k, "Index", "excluded", NULL, NULL);
    if (excluded) { g_strfreev(s->excluded); s->excluded = g_steal_pointer(&excluded); }
    if (g_key_file_has_key(k, "View", "compact", NULL)) s->compact = g_key_file_get_boolean(k, "View", "compact", NULL);
    s->row_separators = g_key_file_get_boolean(k, "View", "row-separators", NULL);
    s->hidden = g_key_file_get_boolean(k, "Index", "exclude-hidden", NULL);
    s->monitor = g_key_file_get_boolean(k, "Index", "monitor", NULL);
    s->startup_refresh = g_key_file_get_boolean(k, "Index", "refresh-on-startup", NULL);
    s->match_case = g_key_file_get_boolean(k, "Search", "match-case", NULL);
    s->match_path = g_key_file_get_boolean(k, "Search", "match-path", NULL);
    s->regex = g_key_file_get_boolean(k, "Search", "regex", NULL);
    s->sort_column = CLAMP(g_key_file_get_integer(k, "View", "sort-column", NULL), 0, (gint)N_COLUMNS - 1);
    s->descending = g_key_file_get_boolean(k, "View", "descending", NULL);
    gint w = g_key_file_get_integer(k, "View", "window-width", NULL), h = g_key_file_get_integer(k, "View", "window-height", NULL);
    if (w >= 480 && w <= 7680) s->window_width = w;
    if (h >= 320 && h <= 4320) s->window_height = h;
    s->maximized = g_key_file_get_boolean(k, "View", "maximized", NULL);
    gsize n = 0;
    g_autofree gint *order = g_key_file_get_integer_list(k, "View", "column-order", &n, NULL);
    if (n == N_COLUMNS) {
        guint mask = 0;
        for (guint i = 0; i < N_COLUMNS; i++) if (order[i] >= 0 && order[i] < (gint)N_COLUMNS) mask |= 1u << order[i];
        if (mask == (1u << N_COLUMNS) - 1) for (guint i = 0; i < N_COLUMNS; i++) s->column_order[i] = order[i];
    }
    for (guint i = 0; i < N_COLUMNS; i++) {
        g_autofree char *key = g_strdup_printf("width-%u", i);
        gint width = g_key_file_get_integer(k, "View", key, NULL);
        if (width >= 60 && width <= 2000) s->widths[i] = width;
    }
    for (guint i = 1; i < N_COLUMNS; i++) {
        g_autofree char *key = g_strdup_printf("column-%u", i);
        if (g_key_file_has_key(k, "View", key, NULL)) s->visible[i] = g_key_file_get_boolean(k, "View", key, NULL);
    }
}
static gboolean save_settings(AppState *s, GError **error) {
    g_autoptr(GKeyFile) k = g_key_file_new();
    g_key_file_set_string_list(k, "Index", "roots", (const gchar *const *)s->roots, g_strv_length(s->roots));
    g_key_file_set_string_list(k, "Index", "excluded", (const gchar *const *)s->excluded, g_strv_length(s->excluded));
    g_key_file_set_boolean(k, "View", "compact", s->compact);
    g_key_file_set_boolean(k, "View", "row-separators", s->row_separators);
    g_key_file_set_boolean(k, "Index", "one-filesystem", s->one_fs);
    g_key_file_set_boolean(k, "Index", "exclude-hidden", s->hidden);
    g_key_file_set_boolean(k, "Index", "monitor", s->monitor);
    g_key_file_set_boolean(k, "Index", "refresh-on-startup", s->startup_refresh);
    g_key_file_set_boolean(k, "Search", "match-case", s->match_case);
    g_key_file_set_boolean(k, "Search", "match-path", s->match_path);
    g_key_file_set_boolean(k, "Search", "regex", s->regex);
    g_key_file_set_integer(k, "View", "sort-column", s->sort_column);
    g_key_file_set_boolean(k, "View", "descending", s->descending);
    if (s->window) {
        gtk_window_get_default_size(s->window, &s->window_width, &s->window_height);
        s->maximized = gtk_window_is_maximized(s->window);
    }
    g_key_file_set_integer(k, "View", "window-width", s->window_width);
    g_key_file_set_integer(k, "View", "window-height", s->window_height);
    g_key_file_set_boolean(k, "View", "maximized", s->maximized);
    gint order[N_COLUMNS];
    for (guint i = 0; i < N_COLUMNS; i++) order[i] = s->column_order[i];
    if (s->view) {
        GListModel *columns = gtk_column_view_get_columns(s->view);
        for (guint i = 0; i < N_COLUMNS; i++) {
            g_autoptr(GObject) col = g_list_model_get_item(columns, i);
            for (guint j = 0; j < N_COLUMNS; j++) if (col == G_OBJECT(s->columns[j])) order[i] = j;
        }
    }
    g_key_file_set_integer_list(k, "View", "column-order", order, N_COLUMNS);
    for (guint i = 0; i < N_COLUMNS; i++) {
        g_autofree char *key = g_strdup_printf("width-%u", i);
        g_key_file_set_integer(k, "View", key, s->columns[i] ? gtk_column_view_column_get_fixed_width(s->columns[i]) : s->widths[i]);
    }
    for (guint i = 1; i < N_COLUMNS; i++) {
        g_autofree char *key = g_strdup_printf("column-%u", i);
        g_key_file_set_boolean(k, "View", key, s->visible[i]);
    }
    g_autofree char *path = config_path();
    g_autofree char *dir = g_path_get_dirname(path);
    if (g_mkdir_with_parents(dir, 0700) != 0) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Cannot create settings directory");
        return FALSE;
    }
    return g_key_file_save_to_file(k, path, error);
}
/* A saved index must match the indexing preferences. A failed/interrupted
 * rebuild must not cause the next launch to load a different scope. */
static char *cache_path(AppState *s) {
    g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
    const guchar separator = 0;
    for (guint i = 0; s->roots[i]; i++) {
        g_checksum_update(sum, (const guchar *)s->roots[i], strlen(s->roots[i]) + 1);
    }
    g_checksum_update(sum, &separator, 1);
    for (guint i = 0; s->excluded[i]; i++) {
        g_checksum_update(sum, (const guchar *)s->excluded[i], strlen(s->excluded[i]) + 1);
    }
    guchar flags[] = {s->one_fs != FALSE, s->hidden != FALSE};
    g_checksum_update(sum, flags, sizeof(flags));
    g_autofree char *name = g_strdup_printf("index-" CACHE_VERSION "-%.24s.db", g_checksum_get_string(sum));
    return g_build_filename(g_get_user_cache_dir(), "fsearch-gtk4", name, NULL);
}
static void start_pending(AppState *s);
static void request_index(AppState *s);
static void update_actions(AppState *s);
static void toast(AppState *s, const char *message) {
    adw_toast_overlay_add_toast(s->toasts, adw_toast_new(message));
}
static void update_buttons(AppState *s) {
    gtk_widget_set_sensitive(s->refresh, !s->indexing && !s->closing);
    gtk_widget_set_visible(s->spinner, s->busy);
    if (s->busy) gtk_spinner_start(GTK_SPINNER(s->spinner)); else gtk_spinner_stop(GTK_SPINNER(s->spinner));
    update_actions(s);
}
static void update_status(AppState *s) {
    if (s->busy || s->closing || s->clipboard_cancel) return;
    g_autoptr(GtkBitset) selected = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(s->selection));
    guint64 n = gtk_bitset_get_size(selected);
    g_autofree char *message = g_strdup_printf("%u results · %u files · %u folders%s%s", s->total, s->files, s->folders,
        s->cached ? " · Cached index" : "", s->cache_failed ? " · Index not saved" : "");
    g_autofree char *status = n ? g_strdup_printf("%s · %" G_GUINT64_FORMAT " selected", message, n) : g_strdup(message);
    gtk_label_set_text(s->status, status);
}
static void clear_results(AppState *s) {
    if (s->context) gtk_popover_popdown(s->context);
    s->results_valid = FALSE;
    results_model_reset(s->rows, NULL, 0, 0);
    s->total = s->files = s->folders = 0;
}
static void start_job(AppState *s, Job *j);
static void finish_close(AppState *s) {
    if (!s->saving && s->store && s->monitor && s->saved_generation != g_atomic_int_get(&s->generation)) {
        Job *j = g_new0(Job, 1);
        j->save_only = TRUE; j->store = fsearch_database_index_store_ref(s->store);
        j->cache = g_strdup(s->cache); j->generation = &s->generation;
        s->saving = TRUE; start_job(s, j); return;
    }
    g_application_quit(G_APPLICATION(s->app));
}
static void job_done(GObject *source, GAsyncResult *async, gpointer data) {
    (void)source;
    AppState *s = data;
    gboolean was_index = s->indexing, was_save = s->saving;
    g_autoptr(GError) error = NULL;
    Result *r = g_task_propagate_pointer(G_TASK(async), &error);
    s->busy = s->indexing = FALSE;
    g_clear_object(&s->cancel);
    if (s->closing) {
        if (r && was_save && r->cache_failed) g_printerr("Could not save monitored index on exit.\n");
        if (r) result_free(r);
        if (was_save) g_application_quit(G_APPLICATION(s->app)); else finish_close(s);
        g_application_release(G_APPLICATION(s->app)); return;
    }
    if (r && was_index && !s->pending_index) {
        g_clear_pointer(&s->store, fsearch_database_index_store_unref);
        s->store = r->store; r->store = NULL;
        s->cached = r->loaded; s->cache_failed = r->cache_failed;
        s->saved_generation = r->generation;
        s->pending_search = TRUE;
        if (r->cache_failed) toast(s, "The index could not be saved. Search still works.");
    } else if (r && !was_index && !s->pending_index && !s->pending_search) {
        if (r->generation != g_atomic_int_get(&s->generation)) s->pending_search = TRUE;
        else {
            s->results_valid = TRUE;
            s->total = r->total; s->files = r->files; s->folders = r->folders;
            s->displayed_generation = r->generation;
            Job *completed = g_task_get_task_data(G_TASK(async));
            g_free(s->displayed_term); s->displayed_term = g_strdup(completed->term);
            s->displayed_flags = completed->flags;
            s->displayed_filter = completed->filter_index;
            s->displayed_sort = completed->sort;
            s->displayed_direction = completed->direction;
            results_model_reset(s->rows, s->store, r->total, r->generation);
            if (r->selection && !gtk_bitset_is_empty(r->selection)) {
                g_autoptr(GtkBitset) mask = gtk_bitset_new_range(0, r->total);
                gtk_selection_model_set_selection(s->selection, r->selection, mask);
            }
            if (r->total) {
                gtk_stack_set_visible_child_name(GTK_STACK(s->stack), "results");
                /* Search results are not selected until the user navigates or clicks. */
                gtk_column_view_scroll_to(s->view, 0, NULL, GTK_LIST_SCROLL_NONE, NULL);
            } else {
                adw_status_page_set_icon_name(s->empty, "system-search-symbolic");
                adw_status_page_set_title(s->empty, "No Results");
                adw_status_page_set_description(s->empty, "Try another search or change the search options.");
                gtk_stack_set_visible_child_name(GTK_STACK(s->stack), "empty");
            }
            update_status(s);
        }
    } else if (error && !s->pending_index && (was_index || !s->pending_search)) {
        if (was_index) s->pending_search = FALSE;
        gtk_label_set_text(s->status, error->message);
        adw_status_page_set_icon_name(s->empty, "dialog-error-symbolic");
        adw_status_page_set_title(s->empty, was_index ? "Index Unavailable" : "Search Failed");
        adw_status_page_set_description(s->empty, error->message);
        gtk_stack_set_visible_child_name(GTK_STACK(s->stack), "empty");
        s->displayed_generation = g_atomic_int_get(&s->generation);
    }
    if (r) result_free(r);
    update_buttons(s); start_pending(s);
    g_application_release(G_APPLICATION(s->app));
}
static void start_job(AppState *s, Job *j) {
    s->busy = TRUE; s->indexing = j->index;
    s->cancel = g_cancellable_new();
    g_application_hold(G_APPLICATION(s->app));
    GTask *task = g_task_new(NULL, s->cancel, job_done, s);
    /* Completion must follow the actual worker return, not just cancellation. */
    g_task_set_return_on_cancel(task, FALSE);
    g_task_set_task_data(task, j, job_free);
    if (!s->closing) update_buttons(s);
    g_task_run_in_thread(task, job_worker); g_object_unref(task);
}
static void start_pending(AppState *s) {
    if (s->busy || s->closing || s->clipboard_cancel) return;
    if (!s->pending_index && (!s->pending_search || !s->store)) return;
    Job *j = g_new0(Job, 1);
    j->index = s->pending_index; j->generation = &s->generation;
    s->busy = TRUE; /* Suppress selection/status updates while resetting the model. */
    if (j->index) {
        clear_results(s);
        s->pending_index = FALSE; s->pending_search = FALSE;
        j->roots = g_strdupv(s->roots); j->excluded = g_strdupv(s->excluded); j->one_fs = s->one_fs; j->hidden = s->hidden;
        j->monitor = s->monitor; j->load_cache = s->load_cache; s->load_cache = FALSE;
        g_free(s->cache);
        s->cache = cache_path(s);
        j->cache = g_strdup(s->cache);
        g_clear_pointer(&s->store, fsearch_database_index_store_unref);
        gtk_label_set_text(s->status, j->load_cache ? "Loading index…" : "Indexing folders…");
        g_autofree char *scope = g_strjoinv(" · ", s->roots);
        gtk_label_set_text(s->scope, scope);
        gtk_widget_set_tooltip_text(GTK_WIDGET(s->scope), scope);
        adw_status_page_set_icon_name(s->empty, "folder-symbolic");
        adw_status_page_set_title(s->empty, j->load_cache ? "Loading Index" : "Indexing Folders");
        adw_status_page_set_description(s->empty, "Search will be available when the index is ready.");
        gtk_stack_set_visible_child_name(GTK_STACK(s->stack), "empty");
    } else {
        s->pending_search = FALSE;
        j->store = fsearch_database_index_store_ref(s->store);
        j->term = g_strdup(gtk_editable_get_text(GTK_EDITABLE(s->entry)));
        j->flags = QUERY_FLAG_AUTO_SEARCH_IN_PATH;
        if (s->match_case) j->flags |= QUERY_FLAG_MATCH_CASE;
        if (s->match_path) j->flags |= QUERY_FLAG_SEARCH_IN_PATH;
        if (s->regex) j->flags |= QUERY_FLAG_REGEX;
        j->filter_index = gtk_drop_down_get_selected(s->kind);
        static const FsearchDatabaseIndexProperty order[] = {DATABASE_INDEX_PROPERTY_NAME, DATABASE_INDEX_PROPERTY_PATH,
            DATABASE_INDEX_PROPERTY_FILETYPE, DATABASE_INDEX_PROPERTY_SIZE, DATABASE_INDEX_PROPERTY_MODIFICATION_TIME, DATABASE_INDEX_PROPERTY_EXTENSION};
        j->sort = order[s->sort_column];
        j->direction = s->descending ? FSEARCH_SORT_DIRECTION_DESCENDING : FSEARCH_SORT_DIRECTION_ASCENDING;
        gboolean same_query = s->results_valid && s->displayed_term &&
            s->displayed_generation == g_atomic_int_get(&s->generation) &&
            g_str_equal(j->term, s->displayed_term) && j->flags == s->displayed_flags &&
            j->filter_index == s->displayed_filter;
        if (same_query && j->sort == s->displayed_sort && j->direction == s->displayed_direction) {
            s->busy = FALSE;
            job_free(j);
            update_buttons(s);
            update_status(s);
            return;
        }
        j->sort_only = same_query;
        if (j->sort_only) {
            g_autoptr(GtkBitset) bits = gtk_selection_model_get_selection(s->selection);
            j->selection = gtk_bitset_copy(bits);
            j->previous_count = s->total;
            j->previous_generation = s->displayed_generation;
        }
        clear_results(s);
        gtk_label_set_text(s->status, j->sort_only ? "Sorting…" : "Searching…");
    }
    start_job(s, j);
}
static void request_search(AppState *s, gboolean reset) {
    (void)reset;
    if (s->closing) return;
    s->pending_search = TRUE;
    if (s->busy && !s->indexing) g_cancellable_cancel(s->cancel);
    start_pending(s);
}
static void request_index(AppState *s) {
    if (s->closing) return;
    s->load_cache = FALSE; s->pending_index = TRUE;
    if (s->busy) g_cancellable_cancel(s->cancel);
    start_pending(s);
}
static gboolean focus_first_result(AppState *s);
static gboolean monitor_tick(gpointer data) {
    AppState *s = data;
    if (!s->busy && !s->closing && s->store && s->displayed_generation != g_atomic_int_get(&s->generation)) request_search(s, TRUE);
#ifdef FSEARCH_GTK4_ENABLE_TESTS
    if (s->smoke && !s->busy && !s->closing && s->store && !s->pending_search && !s->pending_index) {
        if (s->smoke_stage == 0) {
            g_assert_cmpuint(s->total, ==, 2);
            g_assert_true(gtk_widget_has_css_class(GTK_WIDGET(s->view), "data-table"));
            g_assert_true(gtk_widget_has_css_class(GTK_WIDGET(s->view), "fsearch-results"));
            g_assert_cmpstr(gtk_window_get_title(s->window), ==, "FSearch");
            g_assert_cmpstr(gtk_column_view_column_get_title(s->columns[5]), ==, "Extension");
            g_autoptr(GtkBitset) initial = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(s->selection));
            g_assert_cmpuint(gtk_bitset_get_size(initial), ==, 0);
            g_assert_true(focus_first_result(s));
            g_assert_cmpuint(g_list_model_get_n_items(gtk_column_view_get_columns(s->view)), ==, N_COLUMNS);
            s->smoke_stage++;
        } else if (s->smoke_stage == 1) {
            g_autoptr(GtkBitset) selected = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(s->selection));
            g_assert_cmpuint(gtk_bitset_get_size(selected), ==, 1);
            g_assert_true(gtk_bitset_contains(selected, 0));
            GtkWidget *focus = gtk_window_get_focus(s->window);
            g_assert_nonnull(focus);
            g_assert_true(focus == GTK_WIDGET(s->view) || gtk_widget_is_ancestor(focus, GTK_WIDGET(s->view)));
            s->smoke_stage++;
            gtk_column_view_sort_by_column(s->view, s->columns[3], GTK_SORT_DESCENDING);
            g_assert_cmpuint(s->sort_column, ==, 3);
            g_assert_true(s->descending);
        } else if (s->smoke_stage == 2) {
            g_autoptr(GObject) obj = g_list_model_get_item(G_LIST_MODEL(s->rows), 0);
            Row *row = obj ? g_object_get_data(obj, "row") : NULL;
            g_assert_nonnull(row);
            g_assert_cmpstr(row->name, ==, "gtk4-smoke-b.md");
            g_assert_true(gtk_selection_model_is_selected(s->selection, 1));
            g_assert_false(gtk_selection_model_is_selected(s->selection, 0));
            s->smoke_stage++;
            gtk_column_view_sort_by_column(s->view, s->columns[5], GTK_SORT_DESCENDING);
            g_assert_cmpuint(s->sort_column, ==, 5);
            g_assert_true(s->descending);
        } else if (s->smoke_stage == 3) {
            g_autoptr(GObject) obj = g_list_model_get_item(G_LIST_MODEL(s->rows), 0);
            Row *row = obj ? g_object_get_data(obj, "row") : NULL;
            g_assert_nonnull(row);
            g_assert_cmpstr(row->name, ==, "gtk4-smoke-a.txt");
            g_assert_cmpstr(row->extension, ==, "txt");
            g_assert_true(gtk_selection_model_is_selected(s->selection, 0));
            g_assert_false(gtk_selection_model_is_selected(s->selection, 1));
            gtk_selection_model_select_all(GTK_SELECTION_MODEL(s->selection));
            g_autoptr(GtkBitset) selected = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(s->selection));
            g_assert_cmpuint(gtk_bitset_get_size(selected), ==, 2);
            g_action_group_activate_action(G_ACTION_GROUP(s->app), "copy-path", NULL);
            g_assert_nonnull(s->clipboard_cancel);
            gtk_selection_model_unselect_all(s->selection);
            g_assert_cmpuint(gtk_bitset_get_size(selected), ==, 2);
            s->smoke_stage = 9;
        } else if (s->smoke_stage == 9 && !s->clipboard_cancel) {
            s->smoke_stage = 4;
            g_action_group_activate_action(G_ACTION_GROUP(s->app), "preferences", NULL);
        } else if (s->smoke_stage == 4) {
            AdwDialog *dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(s->window));
            g_assert_nonnull(dialog);
            g_assert_true(ADW_IS_PREFERENCES_DIALOG(dialog));
            adw_preferences_dialog_set_visible_page_name(ADW_PREFERENCES_DIALOG(dialog), "results");
            g_assert_cmpstr(adw_preferences_dialog_get_visible_page_name(ADW_PREFERENCES_DIALOG(dialog)), ==, "results");
            AdwSwitchRow *compact = g_object_get_data(G_OBJECT(dialog), "compact-row");
            g_assert_nonnull(compact);
            adw_switch_row_set_active(compact, FALSE);
            g_assert_false(gtk_widget_has_css_class(GTK_WIDGET(s->view), "data-table"));
            adw_switch_row_set_active(compact, TRUE);
            g_assert_true(gtk_widget_has_css_class(GTK_WIDGET(s->view), "data-table"));
            s->smoke_stage++;
            adw_dialog_close(dialog);
        } else if (s->smoke_stage == 5 && !adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(s->window))) {
            g_print("PASS: FSearch title, native table, scoped selection CSS, Extension column, keyboard focus, sorting, multi-selection and preferences pages\n");
            if (g_getenv("FSEARCH_SMOKE_BULK_COUNT")) {
                s->smoke_stage++;
                gtk_editable_set_text(GTK_EDITABLE(s->entry), "bulk-");
                return G_SOURCE_CONTINUE;
            }
            s->smoke_stage = 8;
        } else if (s->smoke_stage == 6 && g_strcmp0(s->displayed_term, "bulk-") == 0) {
            guint expected = (guint)g_ascii_strtoull(g_getenv("FSEARCH_SMOKE_BULK_COUNT"), NULL, 10);
            g_assert_cmpuint(s->total, ==, expected);
            g_assert_true(focus_first_result(s));
            s->smoke_stage++;
        } else if (s->smoke_stage == 7) {
            guint64 requests = results_model_get_requests(s->rows);
            gint64 start = g_get_monotonic_time();
            GtkWidget *focus = gtk_window_get_focus(s->window);
            g_assert_nonnull(focus);
            g_assert_true(gtk_widget_activate_action(focus, "list.select-all", NULL));
            g_autoptr(GtkBitset) all = gtk_selection_model_get_selection(s->selection);
            g_assert_cmpuint(gtk_bitset_get_size(all), ==, s->total);
            g_assert_true(gtk_widget_activate_action(focus, "list.unselect-all", NULL));
            g_autoptr(GtkBitset) none = gtk_selection_model_get_selection(s->selection);
            g_assert_true(gtk_bitset_is_empty(none));
            gint64 elapsed = g_get_monotonic_time() - start;
            g_assert_cmpuint(results_model_get_requests(s->rows) - requests, <, 512);
            g_assert_cmpint(elapsed, <, G_USEC_PER_SEC);
            g_print("PASS: native select-all and clear on %u indexed rows (%.2f ms; %" G_GUINT64_FORMAT " row requests)\n",
                    s->total, elapsed / 1000.0, results_model_get_requests(s->rows) - requests);
            g_assert_true(gtk_selection_model_select_all(s->selection));
            g_action_group_activate_action(G_ACTION_GROUP(s->app), "copy-files", NULL);
            g_assert_nonnull(s->clipboard_cancel);
            s->smoke_stage = 10;
        } else if (s->smoke_stage == 10 && !s->clipboard_cancel) {
            g_action_group_activate_action(G_ACTION_GROUP(s->app), "copy-path", NULL);
            g_assert_nonnull(s->clipboard_cancel);
            gtk_selection_model_unselect_all(s->selection);
            gtk_editable_set_text(GTK_EDITABLE(s->entry), "gtk4-smoke");
            request_search(s, TRUE);
            g_assert_true(s->pending_search);
            g_assert_false(s->busy);
            s->smoke_stage = 11;
        } else if (s->smoke_stage == 11 && !s->clipboard_cancel && g_strcmp0(s->displayed_term, "gtk4-smoke") == 0) {
            g_assert_cmpuint(s->total, ==, 2);
            g_print("PASS: search queued during clipboard collection, then completed\n");
            s->smoke_stage = 8;
        } else if (s->smoke_stage == 8) {
            s->poll_id = 0;
            gtk_window_close(s->window);
            return G_SOURCE_REMOVE;
        }
    }
#endif
    return G_SOURCE_CONTINUE;
}
static void search_changed(GtkSearchEntry *entry, gpointer data) { (void)entry; request_search(data, TRUE); }
static void search_text_notify(GObject *obj, GParamSpec *pspec, gpointer data) {
    (void)obj; (void)pspec; AppState *s = data; update_actions(s);
}
static void dropdown_changed(GObject *obj, GParamSpec *pspec, gpointer data) { (void)obj; (void)pspec; request_search(data, TRUE); }
static gboolean close_requested(GtkWindow *window, gpointer data) {
    AppState *s = data;
    if (s->closing) return TRUE;
    if (s->poll_id) { g_source_remove(s->poll_id); s->poll_id = 0; }
    g_autoptr(GError) error = NULL;
    if (!save_settings(s, &error)) g_printerr("Settings: %s\n", error->message);
    s->closing = TRUE;
    if (s->clipboard_cancel) g_cancellable_cancel(s->clipboard_cancel);
    clear_results(s);
    if (s->context) { gtk_widget_unparent(GTK_WIDGET(s->context)); s->context = NULL; }
    if (s->busy) { g_cancellable_cancel(s->cancel); gtk_widget_set_visible(GTK_WIDGET(window), FALSE); return TRUE; }
    if (s->clipboard_cancel) { gtk_widget_set_visible(GTK_WIDGET(window), FALSE); return TRUE; }
    if (s->monitor && s->store && s->saved_generation != g_atomic_int_get(&s->generation)) {
        gtk_widget_set_visible(GTK_WIDGET(window), FALSE); finish_close(s); return TRUE;
    }
    return FALSE;
}


static void context_pressed(GtkGestureClick *gesture, gint n, gdouble x, gdouble y, gpointer data);
static void setup_cell(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data) {
    (void)factory;
    guint col = GPOINTER_TO_UINT(data);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    /* ColumnView supplies padding; do not stack custom margins on native rows. */
    if (col == 0) {
        GtkWidget *image = gtk_image_new();
        gtk_image_set_icon_size(GTK_IMAGE(image), GTK_ICON_SIZE_NORMAL);
        gtk_box_append(GTK_BOX(box), image);
    }
    GtkWidget *label = gtk_label_new(NULL);
    gtk_label_set_xalign(GTK_LABEL(label), col == 3 ? 1 : 0);
    gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
    gtk_widget_set_hexpand(label, TRUE);

    gtk_box_append(GTK_BOX(box), label);
    gtk_list_item_set_child(item, box);
    GtkGesture *click = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), GDK_BUTTON_SECONDARY);
    gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(click), GTK_PHASE_CAPTURE);
    g_signal_connect(click, "pressed", G_CALLBACK(context_pressed), item);
    gtk_widget_add_controller(box, GTK_EVENT_CONTROLLER(click));
}
static void bind_cell(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data) {
    (void)factory;
    guint col = GPOINTER_TO_UINT(data);
    Row *r = g_object_get_data(G_OBJECT(gtk_list_item_get_item(item)), "row");
    GtkWidget *box = gtk_list_item_get_child(item);
    GtkWidget *label = gtk_widget_get_last_child(box);
    if (!r) {
        gtk_label_set_text(GTK_LABEL(label), ""); gtk_widget_set_tooltip_text(label, NULL);
        if (col == 0) gtk_image_clear(GTK_IMAGE(gtk_widget_get_first_child(box)));
        return;
    }
    const char *fields[] = {r->name, r->path, r->type, r->size, r->modified, r->extension};
    gtk_label_set_text(GTK_LABEL(label), fields[col]);
    gtk_widget_set_tooltip_text(label, col == 4 ? r->modified_detail : fields[col]);
    if (col == 0) gtk_image_set_from_gicon(GTK_IMAGE(gtk_widget_get_first_child(box)), r->icon);
}
static gint compare_rows(gconstpointer a, gconstpointer b, gpointer data) {
    /* Native header sort indicators are used; actual global ordering is done by the core. */
    Row *ra = g_object_get_data(G_OBJECT((gpointer)a), "row"), *rb = g_object_get_data(G_OBJECT((gpointer)b), "row");
    if (!ra || !rb) return 0;
    guint col = GPOINTER_TO_UINT(data);
    if (col == 3) return (ra->bytes > rb->bytes) - (ra->bytes < rb->bytes);
    if (col == 4) return (ra->mtime > rb->mtime) - (ra->mtime < rb->mtime);
    const char *aa[] = {ra->name, ra->path, ra->type, ra->size, ra->modified, ra->extension};
    const char *bb[] = {rb->name, rb->path, rb->type, rb->size, rb->modified, rb->extension};
    return g_utf8_collate(aa[col], bb[col]);
}
static void add_column(AppState *s, guint col, const char *title, int width, gboolean expand) {
    GtkListItemFactory *factory = gtk_signal_list_item_factory_new();
    g_signal_connect(factory, "setup", G_CALLBACK(setup_cell), GUINT_TO_POINTER(col));
    g_signal_connect(factory, "bind", G_CALLBACK(bind_cell), GUINT_TO_POINTER(col));
    GtkColumnViewColumn *c = gtk_column_view_column_new(title, factory);
    GtkSorter *sorter = GTK_SORTER(gtk_custom_sorter_new(compare_rows, GUINT_TO_POINTER(col), NULL));
    gtk_column_view_column_set_sorter(c, sorter); g_object_unref(sorter);
    gtk_column_view_column_set_resizable(c, TRUE);
    gtk_column_view_column_set_fixed_width(c, width);
    gtk_column_view_column_set_expand(c, expand);
    gtk_column_view_column_set_visible(c, s->visible[col]);
    gtk_column_view_append_column(s->view, c);
    s->columns[col] = c;
    g_object_unref(c);
}
static gboolean results_current(AppState *s) {
    return s->results_valid && !s->busy && !s->closing && !s->pending_search && !s->pending_index &&
        s->store && s->displayed_generation == g_atomic_int_get(&s->generation)
        && g_strcmp0(s->displayed_term, gtk_editable_get_text(GTK_EDITABLE(s->entry))) == 0;
}
static void sort_changed(GtkSorter *sorter, GtkSorterChange change, gpointer data) {
    (void)change;
    AppState *s = data;
    GtkColumnViewSorter *column_sorter = GTK_COLUMN_VIEW_SORTER(sorter);
    GtkColumnViewColumn *column = gtk_column_view_sorter_get_primary_sort_column(column_sorter);
    for (guint i = 0; i < N_COLUMNS; i++) if (s->columns[i] == column) {
        gboolean descending = gtk_column_view_sorter_get_primary_sort_order(column_sorter) == GTK_SORT_DESCENDING;
        if (s->sort_column != i || s->descending != descending) {
            s->sort_column = i; s->descending = descending; request_search(s, TRUE);
        }
        return;
    }
}
typedef struct { AdwToastOverlay *overlay; gboolean reveal; } LaunchRequest;
static void launch_done(GObject *source, GAsyncResult *result, gpointer data) {
    LaunchRequest *request = data;
    g_autoptr(GError) error = NULL;
    gboolean ok = request->reveal ? gtk_file_launcher_open_containing_folder_finish(GTK_FILE_LAUNCHER(source), result, &error)
                                  : gtk_file_launcher_launch_finish(GTK_FILE_LAUNCHER(source), result, &error);
    if (!ok && error && gtk_widget_get_root(GTK_WIDGET(request->overlay)))
        adw_toast_overlay_add_toast(request->overlay, adw_toast_new(error->message));
    g_object_unref(request->overlay); g_free(request);
}
static void launch_file(AppState *s, const char *path, gboolean reveal) {
    g_autoptr(GFile) f = g_file_new_for_path(path);
    g_autoptr(GtkFileLauncher) launcher = gtk_file_launcher_new(f);
    LaunchRequest *request = g_new0(LaunchRequest, 1);
    request->overlay = g_object_ref(s->toasts); request->reveal = reveal;
    if (reveal) gtk_file_launcher_open_containing_folder(launcher, s->window, NULL, launch_done, request);
    else gtk_file_launcher_launch(launcher, s->window, NULL, launch_done, request);
}
static void launch_path(AppState *s, const char *path) { launch_file(s, path, FALSE); }
static GObject *one_selected(AppState *s) {
    if (!results_current(s)) return NULL;
    g_autoptr(GtkBitset) selected = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(s->selection));
    if (gtk_bitset_get_size(selected) != 1) return NULL;
    return g_list_model_get_item(G_LIST_MODEL(s->rows), gtk_bitset_get_minimum(selected));
}
static void update_actions(AppState *s) {
    if (!s->app || !s->selection) return;
    g_autoptr(GtkBitset) bits = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(s->selection));
    guint64 count = gtk_bitset_get_size(bits);
    gboolean ready = results_current(s);
    const char *names[] = {"open", "folder", "copy-path", "copy-files", "select-all", "clear-selection"};
    gboolean enabled[] = {ready && count == 1, ready && count == 1,
                         ready && count > 0 && !s->clipboard_cancel, ready && count > 0 && !s->clipboard_cancel,
                         ready && s->total > 0, ready && count > 0};
    for (guint i = 0; i < G_N_ELEMENTS(names); i++) {
        GAction *a = g_action_map_lookup_action(G_ACTION_MAP(s->app), names[i]);
        if (a) g_simple_action_set_enabled(G_SIMPLE_ACTION(a), enabled[i]);
    }
}
static void selection_changed(GtkSelectionModel *model, guint position, guint n, gpointer data) {
    (void)model; (void)position; (void)n;
    AppState *s = data; update_actions(s); update_status(s);
}
static void row_activated(GtkColumnView *view, guint pos, gpointer data) {
    (void)view; AppState *s = data;
    if (!results_current(s)) return;
    g_autoptr(GObject) obj = g_list_model_get_item(G_LIST_MODEL(s->rows), pos);
    Row *r = obj ? g_object_get_data(obj, "row") : NULL;
    if (r && results_current(s)) launch_path(s, r->full);
}
static void context_pressed(GtkGestureClick *gesture, gint n, gdouble x, gdouble y, gpointer data) {
    (void)n; GtkListItem *item = data;
    GtkWidget *box = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
    GtkWidget *view = gtk_widget_get_ancestor(box, GTK_TYPE_COLUMN_VIEW);
    AppState *s = view ? g_object_get_data(G_OBJECT(view), "state") : NULL;
    guint pos = gtk_list_item_get_position(item);
    if (!s || !results_current(s) || pos == GTK_INVALID_LIST_POSITION || pos >= s->total) return;
    if (!gtk_selection_model_is_selected(GTK_SELECTION_MODEL(s->selection), pos))
        gtk_selection_model_select_item(GTK_SELECTION_MODEL(s->selection), pos, TRUE);
    graphene_point_t from = GRAPHENE_POINT_INIT(x, y), to;
    if (!gtk_widget_compute_point(box, view, &from, &to)) return;
    GdkRectangle rect = {(int)to.x, (int)to.y, 1, 1};
    gtk_popover_set_pointing_to(s->context, &rect);
    gtk_popover_popup(s->context);
    gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
}
static gboolean focus_first_result(AppState *s) {
    if (!results_current(s) || !s->total) return FALSE;
    gtk_widget_grab_focus(GTK_WIDGET(s->view));
    gtk_column_view_scroll_to(s->view, 0, NULL, GTK_LIST_SCROLL_FOCUS | GTK_LIST_SCROLL_SELECT, NULL);
    return TRUE;
}
static gboolean search_key(GtkEventControllerKey *controller, guint keyval, guint keycode, GdkModifierType modifiers, gpointer data) {
    (void)controller; (void)keycode;
    if (keyval == GDK_KEY_Down && !(modifiers & (GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SHIFT_MASK | GDK_SUPER_MASK)))
        return focus_first_result(data);
    return FALSE;
}
static void search_activate(GtkSearchEntry *entry, gpointer data) {
    (void)entry;
    /* Enter focuses the first match, rather than launching a possibly stale result. */
    focus_first_result(data);
}
static void
clipboard_ready(GObject *source, GAsyncResult *result, gpointer data) {
    (void)source;
    AppState *s = data;
    g_autoptr(GError) error = NULL;
    g_autoptr(FsearchGtk4Clipboard) clipboard = fsearch_gtk4_clipboard_collect_finish(result, &error);
    g_clear_object(&s->clipboard_cancel);
    if (s->closing) {
        finish_close(s);
    }
    else {
#ifdef FSEARCH_GTK4_ENABLE_TESTS
        if (s->smoke) {
            g_assert_no_error(error);
            g_assert_nonnull(clipboard);
            g_assert_cmpuint(fsearch_gtk4_clipboard_get_count(clipboard), ==, s->smoke_copy_count);
            /* Do not overwrite the user's clipboard during an automated test. */
            const char *mime = s->smoke_copy_files ? "text/uri-list" : "text/plain;charset=utf-8";
            const GBytes *bytes = fsearch_gtk4_clipboard_get_data(clipboard, mime);
            g_assert_nonnull(bytes);
            gsize len;
            const char *str = g_bytes_get_data((GBytes *)bytes, &len);
            guint64 lines = 0;
            for (gsize i = 0; i < len; i++) {
                if (str[i] == '\n') lines++;
            }
            g_assert_cmpuint(lines + (s->smoke_copy_files ? 0 : 1), ==, s->smoke_copy_count);
            g_autoptr(GdkContentProvider) provider = fsearch_gtk4_clipboard_create_provider(clipboard);
            g_autoptr(GdkContentFormats) formats = gdk_content_provider_ref_formats(provider);
            g_assert_true(gdk_content_formats_contain_mime_type(formats, mime));
            if (s->smoke_copy_files) {
                g_assert_true(gdk_content_formats_contain_mime_type(formats, "x-special/gnome-copied-files"));
            }
            g_print("PASS: complete %s payload for %" G_GUINT64_FORMAT " selected entries\n",
                    s->smoke_copy_files ? "file clipboard" : "path clipboard", s->smoke_copy_count);
        }
        else
#endif
        if (clipboard) {
            g_autoptr(GdkContentProvider) provider = fsearch_gtk4_clipboard_create_provider(clipboard);
            if (!gdk_clipboard_set_content(gtk_widget_get_clipboard(GTK_WIDGET(s->window)), provider)) {
                toast(s, "Could not copy to the clipboard.");
            }
        }
        else if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
            toast(s, error ? error->message : "Could not copy to the clipboard.");
        }
        update_actions(s);
        update_status(s);
        start_pending(s);
    }
    g_application_release(G_APPLICATION(s->app));
}

static void
start_copy(AppState *s, gboolean files) {
    if (s->clipboard_cancel || !results_current(s)) {
        return;
    }
    g_autoptr(GtkBitset) selected = gtk_selection_model_get_selection(s->selection);
    if (gtk_bitset_is_empty(selected)) {
        return;
    }
#ifdef FSEARCH_GTK4_ENABLE_TESTS
    if (s->smoke) {
        s->smoke_copy_count = gtk_bitset_get_size(selected);
        s->smoke_copy_files = files;
    }
#endif
    s->clipboard_cancel = g_cancellable_new();
    g_application_hold(G_APPLICATION(s->app));
    update_actions(s);
    gtk_label_set_text(s->status, "Copying…");
    fsearch_gtk4_clipboard_collect_async(s->store, VIEW_ID, selected,
        s->displayed_generation, &s->generation, files,
        s->clipboard_cancel, clipboard_ready, s);
}
static void action_dispatch(GSimpleAction *action, GVariant *parameter, gpointer data) {
    (void)parameter; AppState *s = data;
    const char *name = g_action_get_name(G_ACTION(action));
    if (g_str_equal(name, "refresh")) { if (!s->indexing) request_index(s); return; }
    if (g_str_equal(name, "focus-search")) { gtk_widget_grab_focus(GTK_WIDGET(s->entry)); gtk_editable_select_region(GTK_EDITABLE(s->entry), 0, -1); return; }
    if (g_str_equal(name, "quit")) { gtk_window_close(s->window); return; }
    if (g_str_equal(name, "focus-results")) { focus_first_result(s); return; }
    if (g_str_equal(name, "reset-columns")) {
        for (guint i = 0; i < N_COLUMNS; i++) gtk_column_view_column_set_fixed_width(s->columns[i], default_widths[i]);
        return;
    }
    if (!results_current(s)) { toast(s, "Results are updating. Try again in a moment."); return; }
    if (g_str_equal(name, "select-all")) { gtk_selection_model_select_all(GTK_SELECTION_MODEL(s->selection)); return; }
    if (g_str_equal(name, "clear-selection")) { gtk_selection_model_unselect_all(GTK_SELECTION_MODEL(s->selection)); return; }
    if (g_str_equal(name, "copy-path") || g_str_equal(name, "copy-files")) {
        start_copy(s, g_str_equal(name, "copy-files"));
        return;
    }
    g_autoptr(GObject) obj = one_selected(s);
    Row *r = obj ? g_object_get_data(obj, "row") : NULL;
    if (!r || !results_current(s)) return;
    if (g_str_equal(name, "open")) launch_path(s, r->full);
    else if (g_str_equal(name, "folder")) launch_file(s, r->full, TRUE);
}
static void search_option(GSimpleAction *action, GVariant *value, gpointer data) {
    AppState *s = data; gboolean enabled = g_variant_get_boolean(value);
    const char *name = g_action_get_name(G_ACTION(action));
    if (g_str_equal(name, "match-case")) s->match_case = enabled;
    else if (g_str_equal(name, "match-path")) s->match_path = enabled;
    else s->regex = enabled;
    g_simple_action_set_state(action, value); request_search(s, TRUE);
}

/* Index preferences are staged; appearance preferences apply immediately. */
typedef struct {
    AppState *s;
    AdwPreferencesDialog *dialog;
    AdwPreferencesGroup *locations, *exclusions;
    GPtrArray *rows, *excluded_rows;
    AdwSwitchRow *one_fs, *hidden, *monitor, *startup_refresh, *columns[N_COLUMNS];
} Prefs;
static void apply_preferences(GtkButton *button, gpointer data) {
    (void)button; Prefs *p = data; AppState *s = p->s;
    g_autoptr(GPtrArray) roots = g_ptr_array_new_with_free_func(g_free);
    for (guint i = 0; i < p->rows->len; i++) {
        GtkWidget *row = g_ptr_array_index(p->rows, i);
        const char *path = g_object_get_data(G_OBJECT(row), "path");
        if (!safe_root(path)) {
            adw_preferences_dialog_add_toast(p->dialog, adw_toast_new("Choose existing local folders.")); return;
        }
        g_ptr_array_add(roots, g_strdup(path));
    }
    if (!roots->len) { adw_preferences_dialog_add_toast(p->dialog, adw_toast_new("Add at least one folder.")); return; }
    g_autoptr(GPtrArray) excluded = g_ptr_array_new_with_free_func(g_free);
    for (guint i = 0; i < p->excluded_rows->len; i++) {
        GtkWidget *row = g_ptr_array_index(p->excluded_rows, i);
        const char *path = g_object_get_data(G_OBJECT(row), "path");
        for (guint j = 0; j < p->rows->len; j++) {
            const char *root = g_object_get_data(G_OBJECT(g_ptr_array_index(p->rows, j)), "path");
            g_autofree char *prefix = g_str_equal(path, "/") ? g_strdup("/") : g_strconcat(path, "/", NULL);
            if (g_str_equal(root, path) || g_str_has_prefix(root, prefix)) {
                adw_preferences_dialog_add_toast(p->dialog, adw_toast_new("An exclusion would hide an entire search location.")); return;
            }
        }
        g_ptr_array_add(excluded, g_strdup(path));
    }
    g_ptr_array_add(roots, NULL);
    g_ptr_array_add(excluded, NULL);
    g_auto(GStrv) new_roots = (GStrv)g_ptr_array_free(g_steal_pointer(&roots), FALSE);
    g_auto(GStrv) new_excluded = (GStrv)g_ptr_array_free(g_steal_pointer(&excluded), FALSE);
    gboolean one_fs = adw_switch_row_get_active(p->one_fs), hidden = adw_switch_row_get_active(p->hidden);
    gboolean monitor = adw_switch_row_get_active(p->monitor);
    gboolean reindex = !s->store || !g_strv_equal((const gchar *const *)s->roots, (const gchar *const *)new_roots) || !g_strv_equal((const gchar *const *)s->excluded, (const gchar *const *)new_excluded) || one_fs != s->one_fs || hidden != s->hidden || monitor != s->monitor;
    s->monitor = monitor; s->startup_refresh = adw_switch_row_get_active(p->startup_refresh);
    g_strfreev(s->roots); s->roots = g_steal_pointer(&new_roots); s->one_fs = one_fs; s->hidden = hidden;
    g_strfreev(s->excluded); s->excluded = g_steal_pointer(&new_excluded);
    g_autoptr(GError) error = NULL;
    if (!save_settings(s, &error)) { adw_preferences_dialog_add_toast(p->dialog, adw_toast_new(error->message)); if (reindex) request_index(s); return; }
    if (reindex) request_index(s);
    adw_preferences_dialog_add_toast(p->dialog, adw_toast_new(reindex ? "Index settings saved. Updating index…" : "Index settings saved."));
}
static AdwSwitchRow *switch_row(AdwPreferencesGroup *group, const char *title, const char *subtitle, gboolean active) {
    AdwSwitchRow *row = ADW_SWITCH_ROW(adw_switch_row_new());
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
    if (subtitle) adw_action_row_set_subtitle(ADW_ACTION_ROW(row), subtitle);
    adw_switch_row_set_active(row, active);
    adw_preferences_group_add(group, GTK_WIDGET(row));
    return row;
}
static void prefs_free(gpointer data) {
    Prefs *p = data; g_ptr_array_unref(p->rows); g_ptr_array_unref(p->excluded_rows); g_free(p);
}
static void remove_location(GtkButton *button, gpointer data) {
    Prefs *p = data;
    GtkWidget *row = g_object_get_data(G_OBJECT(button), "location-row");
    gboolean exclusion = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(row), "exclusion"));
    g_ptr_array_remove(exclusion ? p->excluded_rows : p->rows, row);
    adw_preferences_group_remove(exclusion ? p->exclusions : p->locations, row);
}
static void append_location(Prefs *p, const char *path, gboolean exclusion) {
    if (!path || !*path) return;
    g_autofree char *canonical = g_canonicalize_filename(path, NULL);
    GPtrArray *rows = exclusion ? p->excluded_rows : p->rows;
    for (guint i = 0; i < rows->len; i++) {
        GtkWidget *row = g_ptr_array_index(rows, i);
        if (g_str_equal(canonical, g_object_get_data(G_OBJECT(row), "path"))) return;
    }
    AdwActionRow *row = ADW_ACTION_ROW(adw_action_row_new());
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
    g_autofree char *display = g_filename_display_name(canonical);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), display);
    adw_action_row_add_prefix(row, gtk_image_new_from_icon_name("folder-symbolic"));
    GtkWidget *remove = gtk_button_new_from_icon_name("list-remove-symbolic");
    gtk_widget_set_valign(remove, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(remove, "flat");
    gtk_widget_set_tooltip_text(remove, exclusion ? "Remove exclusion" : "Remove search location");
    adw_action_row_add_suffix(row, remove);
    g_object_set_data_full(G_OBJECT(row), "path", g_strdup(canonical), g_free);
    g_object_set_data(G_OBJECT(remove), "location-row", row);
    g_signal_connect(remove, "clicked", G_CALLBACK(remove_location), p);
    g_object_set_data(G_OBJECT(row), "exclusion", GINT_TO_POINTER(exclusion));
    g_ptr_array_add(rows, row);
    adw_preferences_group_add(exclusion ? p->exclusions : p->locations, GTK_WIDGET(row));
}
static void folder_chosen(GObject *source, GAsyncResult *result, gpointer data) {
    AdwPreferencesDialog *dialog = data;
    Prefs *p = g_object_get_data(G_OBJECT(dialog), "prefs");
    gboolean exclusion = GPOINTER_TO_INT(g_object_get_data(source, "exclusion"));
    g_autoptr(GError) error = NULL;
    g_autoptr(GFile) f = gtk_file_dialog_select_folder_finish(GTK_FILE_DIALOG(source), result, &error);
    if (f && gtk_widget_get_root(GTK_WIDGET(dialog))) {
        g_autofree char *path = g_file_get_path(f);
        if (path && safe_root(path)) append_location(p, path, exclusion);
        else adw_preferences_dialog_add_toast(dialog, adw_toast_new("Choose an existing local folder."));
    }
    g_object_unref(dialog);
}
static void choose_folder(GtkButton *button, gpointer data) {
    Prefs *p = data;
    gboolean exclusion = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "exclusion"));
    g_autoptr(GtkFileDialog) dialog = gtk_file_dialog_new();
    g_object_set_data(G_OBJECT(dialog), "exclusion", GINT_TO_POINTER(exclusion));
    gtk_file_dialog_set_title(dialog, exclusion ? "Exclude Folder" : "Add Search Location");
    gtk_file_dialog_select_folder(dialog, p->s->window, NULL, folder_chosen, g_object_ref(p->dialog));
}
/* File selection is a content state, not an accent-colored navigation state.
 * Only this results view is styled; keep native GTK focus rings, text selection,
 * theme foregrounds, icons, transitions, switches and navigation intact. */
static const char results_css[] =
    "columnview.fsearch-results > listview > row { border-radius: 6px; margin: 0 6px; }\n"
    "columnview.fsearch-results > header { margin: 0 6px; }\n"
    "columnview.fsearch-results > listview > row:selected { background-color: color-mix(in srgb, currentColor 18%, transparent); }\n"
    "columnview.fsearch-results > listview > row:selected:hover { background-color: color-mix(in srgb, currentColor 22%, transparent); }\n"
    "columnview.fsearch-results > listview > row:selected:active { background-color: color-mix(in srgb, currentColor 26%, transparent); }\n"
    "@media (prefers-contrast: more) {\n"
    "  columnview.fsearch-results > listview > row:selected { background-color: color-mix(in srgb, currentColor 30%, transparent); }\n"
    "  columnview.fsearch-results > listview > row:selected:hover { background-color: color-mix(in srgb, currentColor 35%, transparent); }\n"
    "  columnview.fsearch-results > listview > row:selected:active { background-color: color-mix(in srgb, currentColor 40%, transparent); }\n"
    "}\n";
static void style_parse_error(GtkCssProvider *provider, GtkCssSection *section, const GError *error, gpointer data) {
    (void)provider; (void)section; (void)data;
    g_error("FSearch results CSS: %s", error->message);
}
static void install_results_style(GtkWidget *widget) {
    g_autoptr(GtkCssProvider) provider = gtk_css_provider_new();
    g_signal_connect(provider, "parsing-error", G_CALLBACK(style_parse_error), NULL);
    gtk_css_provider_load_from_string(provider, results_css);
    gtk_style_context_add_provider_for_display(gtk_widget_get_display(widget), GTK_STYLE_PROVIDER(provider), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    gtk_widget_add_css_class(widget, "fsearch-results");
}
static void apply_view_style(AppState *s) {
    if (s->compact) gtk_widget_add_css_class(GTK_WIDGET(s->view), "data-table");
    else gtk_widget_remove_css_class(GTK_WIDGET(s->view), "data-table");
    gtk_column_view_set_show_row_separators(s->view, s->row_separators);
}
static void appearance_changed(GObject *obj, GParamSpec *pspec, gpointer data) {
    (void)pspec; Prefs *p = data; AppState *s = p->s;
    guint option = GPOINTER_TO_UINT(g_object_get_data(obj, "view-option"));
    gboolean active = adw_switch_row_get_active(ADW_SWITCH_ROW(obj));
    if (option == VIEW_COMPACT) s->compact = active;
    else if (option == VIEW_SEPARATORS) s->row_separators = active;
    else if (option > 0 && option < N_COLUMNS) {
        s->visible[option] = active;
        gtk_column_view_column_set_visible(s->columns[option], active);
    }
    apply_view_style(s);
    g_autoptr(GError) error = NULL;
    if (!save_settings(s, &error)) adw_preferences_dialog_add_toast(p->dialog, adw_toast_new(error->message));
}
static void connect_appearance(AdwSwitchRow *row, guint option, Prefs *p) {
    g_object_set_data(G_OBJECT(row), "view-option", GUINT_TO_POINTER(option));
    g_signal_connect(row, "notify::active", G_CALLBACK(appearance_changed), p);
}
static void preferences_clicked(GtkButton *button, gpointer data) {
    (void)button; AppState *s = data;
    Prefs *p = g_new0(Prefs, 1); p->s = s; p->rows = g_ptr_array_new(); p->excluded_rows = g_ptr_array_new();
    p->dialog = ADW_PREFERENCES_DIALOG(adw_preferences_dialog_new());
    g_object_set_data_full(G_OBJECT(p->dialog), "prefs", p, prefs_free);
    AdwPreferencesPage *page = ADW_PREFERENCES_PAGE(adw_preferences_page_new());
    adw_preferences_page_set_title(page, "Index");
    adw_preferences_page_set_name(page, "index");
    adw_preferences_page_set_icon_name(page, "folder-symbolic");
    adw_preferences_dialog_add(p->dialog, page);
    AdwPreferencesGroup *apply_group = ADW_PREFERENCES_GROUP(adw_preferences_group_new());
    adw_preferences_group_set_title(apply_group, "Index Settings");
    adw_preferences_group_set_description(apply_group, "Changes on this page take effect when you apply them.");
    adw_preferences_page_add(page, apply_group);
    GtkWidget *apply = gtk_button_new_with_label("Apply");
    gtk_widget_add_css_class(apply, "suggested-action");
    gtk_widget_set_valign(apply, GTK_ALIGN_CENTER);
    adw_preferences_group_set_header_suffix(apply_group, apply);
    g_signal_connect(apply, "clicked", G_CALLBACK(apply_preferences), p);
    p->locations = ADW_PREFERENCES_GROUP(adw_preferences_group_new());
    adw_preferences_group_set_title(p->locations, "Search Locations");
    adw_preferences_group_set_description(p->locations, "Choose folders to index. Avoid overlapping locations. Changing locations rebuilds the index.");
    adw_preferences_page_add(page, p->locations);
    GtkWidget *add = gtk_button_new_from_icon_name("list-add-symbolic");
    gtk_widget_set_tooltip_text(add, "Add folder…");
    gtk_widget_set_valign(add, GTK_ALIGN_CENTER);
    adw_preferences_group_set_header_suffix(p->locations, add);
    g_signal_connect(add, "clicked", G_CALLBACK(choose_folder), p);
    for (guint i = 0; s->roots[i]; i++) append_location(p, s->roots[i], FALSE);
    p->exclusions = ADW_PREFERENCES_GROUP(adw_preferences_group_new());
    adw_preferences_group_set_title(p->exclusions, "Excluded Folders");
    adw_preferences_group_set_description(p->exclusions, "These folders and their contents are omitted from the index.");
    adw_preferences_page_add(page, p->exclusions);
    GtkWidget *exclude = gtk_button_new_from_icon_name("list-add-symbolic");
    gtk_widget_set_tooltip_text(exclude, "Exclude folder…");
    gtk_widget_set_valign(exclude, GTK_ALIGN_CENTER);
    g_object_set_data(G_OBJECT(exclude), "exclusion", GINT_TO_POINTER(TRUE));
    adw_preferences_group_set_header_suffix(p->exclusions, exclude);
    g_signal_connect(exclude, "clicked", G_CALLBACK(choose_folder), p);
    for (guint i = 0; s->excluded[i]; i++) append_location(p, s->excluded[i], TRUE);
    AdwPreferencesGroup *index = ADW_PREFERENCES_GROUP(adw_preferences_group_new());
    adw_preferences_group_set_title(index, "Indexing");
    adw_preferences_page_add(page, index);
    p->one_fs = switch_row(index, "Stay on each filesystem", "Disable to include mounted filesystems beneath a root.", s->one_fs);
    p->hidden = switch_row(index, "Exclude hidden files and folders", NULL, s->hidden);
    p->monitor = switch_row(index, "Watch for filesystem changes", "Update the index when files change while FSearch is running.", s->monitor);
    p->startup_refresh = switch_row(index, "Rebuild index on startup", "Find changes made while FSearch was closed. Turn off for faster startup from the saved index.", s->startup_refresh);
    AdwPreferencesPage *view_page = ADW_PREFERENCES_PAGE(adw_preferences_page_new());
    adw_preferences_page_set_title(view_page, "Results");
    adw_preferences_page_set_name(view_page, "results");
    adw_preferences_page_set_icon_name(view_page, "view-list-symbolic");
    adw_preferences_dialog_add(p->dialog, view_page);
    AdwPreferencesGroup *layout = ADW_PREFERENCES_GROUP(adw_preferences_group_new());
    adw_preferences_group_set_title(layout, "List Appearance");

    adw_preferences_page_add(view_page, layout);
    AdwSwitchRow *compact = switch_row(layout, "Compact rows", "Show more results using the native table style.", s->compact);
    connect_appearance(compact, VIEW_COMPACT, p);
    g_object_set_data(G_OBJECT(p->dialog), "compact-row", compact);
    connect_appearance(switch_row(layout, "Row separators", NULL, s->row_separators), VIEW_SEPARATORS, p);
    AdwPreferencesGroup *appearance = ADW_PREFERENCES_GROUP(adw_preferences_group_new());
    adw_preferences_group_set_title(appearance, "Visible Columns");
    adw_preferences_page_add(view_page, appearance);
    for (guint i = 1; i < N_COLUMNS; i++) {
        p->columns[i] = switch_row(appearance, column_titles[i], NULL, s->visible[i]);
        connect_appearance(p->columns[i], i, p);
    }
    GtkWidget *reset = gtk_button_new_with_label("Reset Column Widths");
    gtk_actionable_set_action_name(GTK_ACTIONABLE(reset), "app.reset-columns");
    gtk_widget_set_valign(reset, GTK_ALIGN_CENTER);
    adw_preferences_group_set_header_suffix(appearance, reset);
    adw_dialog_present(ADW_DIALOG(p->dialog), GTK_WIDGET(s->window));
}
static void preferences_action(GSimpleAction *action, GVariant *param, gpointer data) {
    (void)action; (void)param; preferences_clicked(NULL, data);
}
static void add_action(AppState *s, const char *name, GCallback cb, const char *accel) {
    g_autoptr(GSimpleAction) a = g_simple_action_new(name, NULL);
    g_signal_connect(a, "activate", cb, s); g_action_map_add_action(G_ACTION_MAP(s->app), G_ACTION(a));
    if (accel) { g_autofree char *full = g_strconcat("app.", name, NULL); const char *keys[] = {accel, NULL}; gtk_application_set_accels_for_action(s->app, full, keys); }
}
static void add_option(AppState *s, const char *name, gboolean active) {
    g_autoptr(GSimpleAction) a = g_simple_action_new_stateful(name, NULL, g_variant_new_boolean(active));
    g_signal_connect(a, "change-state", G_CALLBACK(search_option), s);
    g_action_map_add_action(G_ACTION_MAP(s->app), G_ACTION(a));
}
static GtkWidget *action_button(const char *icon, const char *tooltip, const char *action) {
    GtkWidget *b = gtk_button_new_from_icon_name(icon);
    gtk_widget_set_tooltip_text(b, tooltip);
    gtk_accessible_update_property(GTK_ACCESSIBLE(b), GTK_ACCESSIBLE_PROPERTY_LABEL, tooltip, -1);
    gtk_actionable_set_action_name(GTK_ACTIONABLE(b), action); return b;
}
#ifdef FSEARCH_GTK4_ENABLE_TESTS
static void print_style_info(GtkWindow *window) {
    AdwStyleManager *style = adw_style_manager_get_for_display(gtk_widget_get_display(GTK_WIDGET(window)));
    g_autofree char *theme = NULL;
    g_object_get(gtk_widget_get_settings(GTK_WIDGET(window)), "gtk-theme-name", &theme, NULL);
    g_autofree char *css = g_build_filename(g_get_user_config_dir(), "gtk-4.0", "gtk.css", NULL);
    g_autoptr(GdkRGBA) rgba = adw_style_manager_get_accent_color_rgba(style);
    g_autofree char *accent = rgba ? gdk_rgba_to_string(rgba) : g_strdup("unknown");
    g_print("STYLE: GTK %u.%u.%u; gtk-theme=%s; accent=%s; dark=%d; high-contrast=%d; system-accent-supported=%d\n",
        gtk_get_major_version(), gtk_get_minor_version(), gtk_get_micro_version(), theme ? theme : "unknown", accent,
        adw_style_manager_get_dark(style), adw_style_manager_get_high_contrast(style), adw_style_manager_get_system_supports_accent_colors(style));
    g_print("STYLE: user gtk.css=%s; GTK_THEME=%s\n", g_file_test(css, G_FILE_TEST_EXISTS) ? "present" : "absent",
        g_getenv("GTK_THEME") ? g_getenv("GTK_THEME") : "unset");
}
#endif
static void activate(GtkApplication *app, gpointer data) {
    AppState *s = data;
    if (s->window) { if (!s->closing) gtk_window_present(s->window); return; }
    s->app = app;
    add_action(s, "refresh", G_CALLBACK(action_dispatch), "F5");
    add_action(s, "focus-search", G_CALLBACK(action_dispatch), "<Primary>f");
    add_action(s, "quit", G_CALLBACK(action_dispatch), "<Primary>q");
    add_action(s, "preferences", G_CALLBACK(preferences_action), "<Primary>comma");
    add_action(s, "focus-results", G_CALLBACK(action_dispatch), "F6");
    add_action(s, "reset-columns", G_CALLBACK(action_dispatch), NULL);
    add_action(s, "open", G_CALLBACK(action_dispatch), NULL);
    add_action(s, "folder", G_CALLBACK(action_dispatch), "<Primary>Return");
    add_action(s, "copy-path", G_CALLBACK(action_dispatch), "<Primary><Shift>c");
    add_action(s, "copy-files", G_CALLBACK(action_dispatch), NULL);
    /* Ctrl+A remains native to GtkColumnView and GtkSearchEntry depending on focus. */
    add_action(s, "select-all", G_CALLBACK(action_dispatch), NULL);
    add_action(s, "clear-selection", G_CALLBACK(action_dispatch), NULL);
    add_option(s, "match-case", s->match_case); add_option(s, "match-path", s->match_path); add_option(s, "regex", s->regex);
    s->window = GTK_WINDOW(adw_application_window_new(app));
    gtk_window_set_title(s->window, "FSearch");
#ifdef FSEARCH_GTK4_ENABLE_TESTS
    if (s->smoke || s->preview) print_style_info(s->window);
#endif
    gtk_window_set_default_size(s->window, s->window_width, s->window_height);
    if (s->maximized) gtk_window_maximize(s->window);
    g_signal_connect(s->window, "close-request", G_CALLBACK(close_requested), s);
    GtkWidget *toolbar = adw_toolbar_view_new();
    s->toasts = ADW_TOAST_OVERLAY(adw_toast_overlay_new());
    adw_toast_overlay_set_child(s->toasts, toolbar);
    adw_application_window_set_content(ADW_APPLICATION_WINDOW(s->window), GTK_WIDGET(s->toasts));
    GtkWidget *header = adw_header_bar_new();
    adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), header);
    s->refresh = action_button("view-refresh-symbolic", "Update index (F5)", "app.refresh");
    adw_header_bar_pack_start(ADW_HEADER_BAR(header), s->refresh);
    g_autoptr(GMenu) main_menu = g_menu_new();
    g_menu_append(main_menu, "_Update Index", "app.refresh");
    g_menu_append(main_menu, "_Preferences", "app.preferences");
    g_menu_append(main_menu, "_Quit", "app.quit");
    GtkWidget *menu = gtk_menu_button_new();
    gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(menu), "open-menu-symbolic");
    gtk_widget_add_css_class(menu, "flat");
    gtk_menu_button_set_menu_model(GTK_MENU_BUTTON(menu), G_MENU_MODEL(main_menu));
    gtk_widget_set_tooltip_text(menu, "Main menu");
    gtk_accessible_update_property(GTK_ACCESSIBLE(menu), GTK_ACCESSIBLE_PROPERTY_LABEL, "Main menu", -1);
    adw_header_bar_pack_end(ADW_HEADER_BAR(header), menu);
    GtkWidget *body = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), body);
    GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_hexpand(top, TRUE);
    adw_header_bar_set_centering_policy(ADW_HEADER_BAR(header), ADW_CENTERING_POLICY_LOOSE);
    adw_header_bar_set_title_widget(ADW_HEADER_BAR(header), top);
    s->entry = GTK_SEARCH_ENTRY(gtk_search_entry_new());
    gtk_widget_set_hexpand(GTK_WIDGET(s->entry), TRUE);
    gtk_widget_set_size_request(GTK_WIDGET(s->entry), 180, -1);
    gtk_accessible_update_property(GTK_ACCESSIBLE(s->entry), GTK_ACCESSIBLE_PROPERTY_LABEL, "Search files and folders", -1);
    g_object_set(s->entry, "placeholder-text", "Search files and folders…", "search-delay", 100u, NULL);
    gtk_box_append(GTK_BOX(top), GTK_WIDGET(s->entry));
    g_autoptr(FsearchFilterManager) filters = fsearch_filter_manager_new_with_defaults();
    GtkStringList *kinds = gtk_string_list_new(NULL);
    for (guint i = 0; i < fsearch_filter_manager_get_num_filters(filters); i++) {
        g_autoptr(FsearchFilter) filter = fsearch_filter_manager_get_filter(filters, i);
        gtk_string_list_append(kinds, filter->name);
    }
    s->kind = GTK_DROP_DOWN(gtk_drop_down_new(G_LIST_MODEL(kinds), NULL));
    gtk_widget_set_tooltip_text(GTK_WIDGET(s->kind), "Filter results");
    gtk_accessible_update_property(GTK_ACCESSIBLE(s->kind), GTK_ACCESSIBLE_PROPERTY_LABEL, "File type filter", -1);
    gtk_box_append(GTK_BOX(top), GTK_WIDGET(s->kind));
    g_autoptr(GMenu) search_menu = g_menu_new();
    g_menu_append(search_menu, "Match Case", "app.match-case");
    g_menu_append(search_menu, "Search Full Paths", "app.match-path");
    g_menu_append(search_menu, "Regular Expression", "app.regex");
    GtkWidget *options = gtk_menu_button_new();
    gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(options), "view-filter-symbolic");
    gtk_widget_set_tooltip_text(options, "Search options");
    gtk_accessible_update_property(GTK_ACCESSIBLE(options), GTK_ACCESSIBLE_PROPERTY_LABEL, "Search options", -1);
    gtk_menu_button_set_menu_model(GTK_MENU_BUTTON(options), G_MENU_MODEL(search_menu));
    gtk_box_append(GTK_BOX(top), options);
    s->rows = results_model_new(VIEW_ID, &s->generation);
    s->selection = GTK_SELECTION_MODEL(s->rows);
    s->view = GTK_COLUMN_VIEW(gtk_column_view_new(GTK_SELECTION_MODEL(g_object_ref(s->rows))));
    g_object_set_data(G_OBJECT(s->view), "state", s);
    gtk_column_view_set_reorderable(s->view, TRUE);
    gtk_column_view_set_enable_rubberband(s->view, TRUE);
    gtk_column_view_set_single_click_activate(s->view, FALSE);
    gtk_column_view_set_show_column_separators(s->view, FALSE);
    /* Native data-table density; scoped neutral content selection. */
    install_results_style(GTK_WIDGET(s->view));
    gtk_column_view_set_tab_behavior(s->view, GTK_LIST_TAB_ITEM);
    apply_view_style(s);
    for (guint i = 0; i < N_COLUMNS; i++) { guint c = s->column_order[i]; add_column(s, c, column_titles[c], s->widths[c], c == 1); }
    gtk_column_view_sort_by_column(s->view, s->columns[s->sort_column], s->descending ? GTK_SORT_DESCENDING : GTK_SORT_ASCENDING);
    g_signal_connect(gtk_column_view_get_sorter(s->view), "changed", G_CALLBACK(sort_changed), s);
    g_autoptr(GMenu) context = g_menu_new();
    g_menu_append(context, "_Open", "app.open");
    g_menu_append(context, "Open Containing _Folder", "app.folder");
    g_menu_append(context, "_Copy Files", "app.copy-files");
    g_menu_append(context, "Copy Full _Path", "app.copy-path");
    g_autoptr(GMenu) selection = g_menu_new();
    g_menu_append(selection, "Select All", "app.select-all"); g_menu_append(selection, "Clear Selection", "app.clear-selection");
    g_menu_append_section(context, NULL, G_MENU_MODEL(selection));
    s->context = GTK_POPOVER(gtk_popover_menu_new_from_model(G_MENU_MODEL(context)));
    gtk_widget_set_parent(GTK_WIDGET(s->context), GTK_WIDGET(s->view));
    GtkShortcutController *shortcuts = GTK_SHORTCUT_CONTROLLER(gtk_shortcut_controller_new());
    gtk_shortcut_controller_add_shortcut(shortcuts, gtk_shortcut_new(
        gtk_keyval_trigger_new(GDK_KEY_c, GDK_CONTROL_MASK), gtk_named_action_new("app.copy-files")));
    gtk_widget_add_controller(GTK_WIDGET(s->view), GTK_EVENT_CONTROLLER(shortcuts));
    gtk_popover_set_has_arrow(s->context, FALSE);
    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), GTK_WIDGET(s->view));
    s->stack = gtk_stack_new();
    gtk_widget_set_vexpand(s->stack, TRUE);
    gtk_stack_add_named(GTK_STACK(s->stack), scroll, "results");
    s->empty = ADW_STATUS_PAGE(adw_status_page_new());
    gtk_stack_add_named(GTK_STACK(s->stack), GTK_WIDGET(s->empty), "empty");
    gtk_box_append(GTK_BOX(body), s->stack);
    GtkWidget *bottom = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_margin_start(bottom, 12); gtk_widget_set_margin_end(bottom, 12);
    gtk_widget_set_margin_top(bottom, 6); gtk_widget_set_margin_bottom(bottom, 6);
    adw_toolbar_view_add_bottom_bar(ADW_TOOLBAR_VIEW(toolbar), bottom);
    s->spinner = gtk_spinner_new(); gtk_box_append(GTK_BOX(bottom), s->spinner);
    s->status = GTK_LABEL(gtk_label_new("Ready"));
    gtk_label_set_xalign(s->status, 0); gtk_label_set_ellipsize(s->status, PANGO_ELLIPSIZE_END);
    gtk_widget_set_hexpand(GTK_WIDGET(s->status), TRUE);
    gtk_box_append(GTK_BOX(bottom), GTK_WIDGET(s->status));
    g_autofree char *scope = g_strjoinv(" · ", s->roots);
    s->scope = GTK_LABEL(gtk_label_new(scope));
    gtk_label_set_ellipsize(s->scope, PANGO_ELLIPSIZE_MIDDLE); gtk_label_set_max_width_chars(s->scope, 30);
    gtk_widget_set_tooltip_text(GTK_WIDGET(s->scope), scope);
    gtk_widget_add_css_class(GTK_WIDGET(s->scope), "dim-label");
    gtk_box_append(GTK_BOX(bottom), GTK_WIDGET(s->scope));
    g_signal_connect(s->entry, "search-changed", G_CALLBACK(search_changed), s);
    g_signal_connect(s->entry, "notify::text", G_CALLBACK(search_text_notify), s);
    g_signal_connect(s->entry, "activate", G_CALLBACK(search_activate), s);
    GtkEventController *keys = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
    g_signal_connect(keys, "key-pressed", G_CALLBACK(search_key), s);
    gtk_widget_add_controller(GTK_WIDGET(s->entry), keys);
    g_signal_connect(s->kind, "notify::selected", G_CALLBACK(dropdown_changed), s);
    g_signal_connect(s->view, "activate", G_CALLBACK(row_activated), s);
    g_signal_connect(s->selection, "selection-changed", G_CALLBACK(selection_changed), s);
#ifdef FSEARCH_GTK4_ENABLE_TESTS
    if (s->smoke) gtk_editable_set_text(GTK_EDITABLE(s->entry), "gtk4-smoke");
#endif
    gtk_window_present(s->window); gtk_widget_grab_focus(GTK_WIDGET(s->entry));
    s->poll_id = g_timeout_add(250, monitor_tick, s);
    s->load_cache = !s->startup_refresh; s->pending_index = TRUE; start_pending(s);
}

#ifdef FSEARCH_GTK4_ENABLE_TESTS
/* Integration test for the actual linked upstream core, not a mock backend.
 * Runs headlessly, never reads or writes normal application settings/cache. */
static Result *test_job(Job *job) {
    g_autoptr(GCancellable) cancel = g_cancellable_new();
    g_autoptr(GTask) task = g_task_new(NULL, cancel, NULL, NULL);
    g_task_set_task_data(task, job, job_free);
    g_task_run_in_thread_sync(task, job_worker);
    g_autoptr(GError) error = NULL;
    Result *r = g_task_propagate_pointer(task, &error);
    if (!r) g_error("Integration test: %s", error ? error->message : "no result");
    return r;
}
static void
test_selection_changed(GtkSelectionModel *model, guint position, guint n_items, gpointer data) {
    guint *signals = data;
    g_assert_cmpuint(n_items, >, 0);
    g_assert_cmpuint(position + n_items, <=, g_list_model_get_n_items(G_LIST_MODEL(model)));
    (*signals)++;
}
static void
test_selection(void) {
    enum { COUNT = 1000000 };
    ResultsModel *m = results_model_new(VIEW_ID, NULL);
    GtkSelectionModel *selection = GTK_SELECTION_MODEL(m);
    guint signals = 0;
    g_signal_connect(m, "selection-changed", G_CALLBACK(test_selection_changed), &signals);
    results_model_reset(m, NULL, COUNT, 0);
    guint n_items = 0;
    g_object_get(m, "n-items", &n_items, NULL);
    g_assert_cmpuint(n_items, ==, COUNT);
    gint64 start = g_get_monotonic_time();
    g_assert_true(gtk_selection_model_select_all(selection));
    g_autoptr(GtkBitset) all = gtk_selection_model_get_selection(selection);
    g_assert_cmpuint(gtk_bitset_get_size(all), ==, COUNT);
    g_assert_cmpuint(signals, ==, 1);
    g_assert_true(gtk_selection_model_select_all(selection));
    g_assert_cmpuint(signals, ==, 1);
    g_assert_true(gtk_selection_model_unselect_item(selection, 42));
    g_assert_false(gtk_selection_model_is_selected(selection, 42));
    g_assert_true(gtk_bitset_contains(all, 42));
    g_assert_true(gtk_selection_model_select_range(selection, 20, 50, TRUE));
    g_autoptr(GtkBitset) range = gtk_selection_model_get_selection(selection);
    g_assert_cmpuint(gtk_bitset_get_size(range), ==, 50);
    g_assert_cmpuint(gtk_bitset_get_minimum(range), ==, 20);
    g_assert_cmpuint(gtk_bitset_get_maximum(range), ==, 69);
    g_autoptr(GtkBitset) mask = gtk_bitset_new_range(60, 20);
    g_autoptr(GtkBitset) values = gtk_bitset_new_range(70, 5);
    gtk_bitset_add(mask, COUNT);
    gtk_bitset_add(values, COUNT);
    g_assert_true(gtk_selection_model_set_selection(selection, values, mask));
    g_autoptr(GtkBitset) changed = gtk_selection_model_get_selection(selection);
    g_assert_cmpuint(gtk_bitset_get_size(changed), ==, 45);
    g_assert_false(gtk_selection_model_is_selected(selection, COUNT));
    g_assert_true(gtk_selection_model_unselect_all(selection));
    g_autoptr(GtkBitset) none = gtk_selection_model_get_selection(selection);
    g_assert_true(gtk_bitset_is_empty(none));
    g_assert_true(gtk_selection_model_select_all(selection));
    results_model_reset(m, NULL, 10, 0);
    g_autoptr(GtkBitset) reset = gtk_selection_model_get_selection(selection);
    g_assert_true(gtk_bitset_is_empty(reset));
    g_assert_cmpuint(results_model_get_requests(m), ==, 0);
    g_assert_cmpuint(results_model_get_materialized(m), ==, 0);
    g_print("PASS: million-item selection, ranges, masks, reset; no row requests (%.2f ms)\n",
            (g_get_monotonic_time() - start) / 1000.0);
    g_object_unref(m);
}
typedef struct {
    GMainLoop *loop;
    FsearchGtk4Clipboard *clipboard;
    GError *error;
} ClipboardTest;

static void
test_clipboard_ready(GObject *source, GAsyncResult *result, gpointer data) {
    (void)source;
    ClipboardTest *test = data;
    test->clipboard = fsearch_gtk4_clipboard_collect_finish(result, &test->error);
    g_main_loop_quit(test->loop);
}

static void
test_clipboard(FsearchDatabaseIndexStore *store, gint *generation,
               GtkBitset *selected, guint count, const char *first_path) {
    g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
    g_autoptr(GCancellable) cancel = g_cancellable_new();
    ClipboardTest test = {.loop = loop};
    for (guint files = 0; files <= 1; files++) {
        fsearch_gtk4_clipboard_collect_async(store, VIEW_ID, selected,
            *generation, generation, files, cancel, test_clipboard_ready, &test);
        g_main_loop_run(loop);
        g_assert_no_error(test.error);
        g_assert_nonnull(test.clipboard);
        g_assert_cmpuint(fsearch_gtk4_clipboard_get_count(test.clipboard), ==, count);
        if (files) {
            const GBytes *bytes = fsearch_gtk4_clipboard_get_data(test.clipboard, "text/uri-list");
            gsize len;
            const char *data = g_bytes_get_data((GBytes *)bytes, &len);
            g_autofree char *terminated = g_strndup(data, len);
            g_auto(GStrv) uris = g_uri_list_extract_uris(terminated);
            g_assert_cmpuint(g_strv_length(uris), ==, count);
            g_autofree char *path = g_filename_from_uri(uris[0], NULL, NULL);
            g_assert_cmpstr(path, ==, first_path);
            bytes = fsearch_gtk4_clipboard_get_data(test.clipboard, "x-special/gnome-copied-files");
            data = g_bytes_get_data((GBytes *)bytes, &len);
            g_autofree char *expected = g_strconcat("copy\n", uris[0], "\n", NULL);
            g_assert_true(len >= strlen(expected));
            g_assert_true(memcmp(data, expected, strlen(expected)) == 0);
        }
        else {
            const GBytes *bytes = fsearch_gtk4_clipboard_get_data(test.clipboard, "text/plain;charset=utf-8");
            gsize len;
            const char *data = g_bytes_get_data((GBytes *)bytes, &len);
            g_autofree char *expected = g_strconcat(first_path, "\n", NULL);
            g_assert_true(len >= strlen(expected));
            g_assert_true(memcmp(data, expected, strlen(expected)) == 0);
        }
        g_clear_pointer(&test.clipboard, fsearch_gtk4_clipboard_free);
    }
    fsearch_gtk4_clipboard_collect_async(store, VIEW_ID, selected,
        *generation - 1, generation, TRUE, cancel, test_clipboard_ready, &test);
    g_main_loop_run(loop);
    g_assert_null(test.clipboard);
    g_assert_error(test.error, G_IO_ERROR, G_IO_ERROR_BUSY);
    g_clear_error(&test.error);
    g_cancellable_cancel(cancel);
    fsearch_gtk4_clipboard_collect_async(store, VIEW_ID, selected,
        *generation, generation, TRUE, cancel, test_clipboard_ready, &test);
    g_main_loop_run(loop);
    g_assert_null(test.clipboard);
    g_assert_error(test.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_clear_error(&test.error);
    g_print("PASS: clipboard formats, count, order, cancellation and stale-view rejection\n");
}

static int self_test(void) {
    test_selection();
    enum { COUNT = 1205 };
    gint generation = 0;
    g_autoptr(GError) error = NULL;
    g_autofree char *tmp = g_dir_make_tmp("fsearch-gtk4-test-XXXXXX", &error);
    if (!tmp) { g_printerr("%s\n", error->message); return 1; }
    g_autofree char *root = g_build_filename(tmp, "indexed; space ", NULL);
    g_autofree char *cache = g_build_filename(tmp, "test.db", NULL);
    g_assert_cmpint(g_mkdir(root, 0700), ==, 0);
    g_autofree char *excluded = g_build_filename(root, "excluded", NULL);
    g_assert_cmpint(g_mkdir(excluded, 0700), ==, 0);
    g_autofree char *excluded_file = g_build_filename(excluded, "needle-excluded.txt", NULL);
    g_assert_true(g_file_set_contents(excluded_file, "excluded", -1, NULL));
    char payload[COUNT]; memset(payload, 'x', sizeof(payload));
    for (guint i = 0; i < COUNT; i++) {
        g_autofree char *name = g_strdup_printf("needle-%04u.txt", i);
        g_autofree char *path = g_build_filename(root, name, NULL);
        g_assert_true(g_file_set_contents(path, payload, i + 1, NULL));
        if (i == 0) { struct utimbuf epoch = {0, 0}; g_assert_cmpint(utime(path, &epoch), ==, 0); }
    }
    Job *j = g_new0(Job, 1); j->index = TRUE; j->roots = g_strdupv((char *[]){root, NULL}); j->excluded = g_strdupv((char *[]){excluded, NULL});
    j->cache = g_strdup(cache); j->one_fs = TRUE; j->generation = &generation;
    Result *idx = test_job(j);
    g_assert_nonnull(idx->store); g_assert_false(idx->cache_failed);
    g_assert_true(g_file_test(cache, G_FILE_TEST_IS_REGULAR));
    g_print("PASS: native index build and save\n");
    FsearchDatabaseIndexStore *store = fsearch_database_index_store_ref(idx->store);
    result_free(idx);
    j = g_new0(Job, 1); j->store = fsearch_database_index_store_ref(store);
    j->term = g_strdup("needle-"); j->filter_index = 2; j->generation = &generation;
    j->sort = DATABASE_INDEX_PROPERTY_SIZE; j->direction = FSEARCH_SORT_DIRECTION_DESCENDING;
    Result *search = test_job(j);
    g_assert_cmpuint(search->total, ==, COUNT); g_assert_cmpuint(search->files, ==, COUNT);
    ResultsModel *model = results_model_new(VIEW_ID, &generation);
    results_model_reset(model, store, search->total, search->generation);
    result_free(search);
    g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(model)), ==, COUNT);
    g_autoptr(GObject) first = g_list_model_get_item(G_LIST_MODEL(model), 0);
    g_autoptr(GObject) first_again = g_list_model_get_item(G_LIST_MODEL(model), 0);
    g_assert_true(first == first_again);
    g_autoptr(GObject) last = g_list_model_get_item(G_LIST_MODEL(model), COUNT - 1);
    Row *a = g_object_get_data(first, "row"), *b = g_object_get_data(last, "row");
    g_assert_nonnull(a); g_assert_nonnull(b);
    g_assert_cmpint(a->bytes, ==, COUNT); g_assert_cmpint(b->bytes, ==, 1);
    g_assert_cmpstr(a->name, ==, "needle-1204.txt"); g_assert_cmpint(a->mtime, >, 0);
    g_assert_cmpint(b->mtime, ==, 0);
    g_assert_cmpstr(b->modified, !=, "—");
    g_assert_cmpstr(a->extension, ==, "txt");
    guint64 requests = results_model_get_requests(model);
    g_assert_true(gtk_selection_model_select_all(GTK_SELECTION_MODEL(model)));
    g_autoptr(GtkBitset) all_results = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(model));
    g_assert_cmpuint(gtk_bitset_get_size(all_results), ==, COUNT);
    g_assert_cmpuint(results_model_get_requests(model), ==, requests);
    g_assert_true(gtk_selection_model_unselect_all(GTK_SELECTION_MODEL(model)));
    g_assert_cmpuint(results_model_get_requests(model), ==, requests);
    test_clipboard(store, &generation, all_results, COUNT, a->full);
    g_assert_cmpuint(results_model_get_requests(model), ==, requests);
    j = g_new0(Job, 1);
    j->store = fsearch_database_index_store_ref(store);
    j->term = g_strdup("needle-"); j->filter_index = 2; j->generation = &generation;
    j->sort_only = TRUE; j->previous_count = COUNT; j->previous_generation = generation;
    j->sort = DATABASE_INDEX_PROPERTY_SIZE; j->direction = FSEARCH_SORT_DIRECTION_ASCENDING;
    j->selection = gtk_bitset_new_empty();
    gtk_bitset_add(j->selection, 0); gtk_bitset_add(j->selection, COUNT - 2);
    Result *sorted = test_job(j);
    g_assert_nonnull(sorted->selection);
    g_assert_cmpuint(gtk_bitset_get_size(sorted->selection), ==, 2);
    g_assert_true(gtk_bitset_contains(sorted->selection, COUNT - 1));
    g_assert_true(gtk_bitset_contains(sorted->selection, 1));
    result_free(sorted);
    g_print("PASS: native sort-only operation preserves selected file identities\n");
    g_print("PASS: extension and Unix epoch modification time\n");
    g_print("PASS: 1205 results, global numeric sorting, metadata, model identity\n");
    g_atomic_int_inc(&generation);
    g_autoptr(GObject) invalid = g_list_model_get_item(G_LIST_MODEL(model), 1);
    g_assert_nonnull(invalid); g_assert_null(g_object_get_data(invalid, "row"));
    g_assert_cmpstr(a->name, ==, "needle-1204.txt");
    results_model_reset(model, NULL, 0, 0);
    g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(model)), ==, 0);
    g_assert_null(g_list_model_get_item(G_LIST_MODEL(model), 0));
    g_object_unref(model); fsearch_database_index_store_unref(store);
    g_print("PASS: generation invalidation and model reset\n");
    j = g_new0(Job, 1); j->index = TRUE; j->roots = g_strdupv((char *[]){root, NULL}); j->excluded = g_strdupv((char *[]){excluded, NULL}); j->cache = g_strdup(cache);
    j->one_fs = TRUE; j->load_cache = TRUE; j->generation = &generation;
    idx = test_job(j); g_assert_true(idx->loaded); g_assert_nonnull(idx->store);
    j = g_new0(Job, 1); j->store = fsearch_database_index_store_ref(idx->store);
    j->term = g_strdup("needle-"); j->filter_index = 6; j->generation = &generation;
    j->sort = DATABASE_INDEX_PROPERTY_NAME; j->direction = FSEARCH_SORT_DIRECTION_ASCENDING;
    search = test_job(j); g_assert_cmpuint(search->total, ==, COUNT); result_free(search);
    result_free(idx);
    g_print("PASS: native cache reload and built-in Documents filter\n");
    for (guint i = 0; i < COUNT; i++) {
        g_autofree char *name = g_strdup_printf("needle-%04u.txt", i);
        g_autofree char *path = g_build_filename(root, name, NULL); g_remove(path);
    }
    g_remove(excluded_file); g_rmdir(excluded);
    AppState identity = {0}; identity.roots = (char *[]){root, NULL}; identity.excluded = (char *[]){NULL}; identity.one_fs = TRUE;
    g_autofree char *old_cache = cache_path(&identity);
    identity.excluded = (char *[]){excluded, NULL};
    g_autofree char *new_cache = cache_path(&identity);
    g_assert_cmpint(g_strcmp0(old_cache, new_cache), !=, 0);
    g_print("PASS: excluded folder omitted; index cache scoped to preferences\n");
    g_remove(cache); g_rmdir(root); g_rmdir(tmp);
    g_print("ALL GTK4 FRONTEND INTEGRATION CHECKS PASSED\n"); return 0;
}
#endif
int main(int argc, char **argv) {
#ifdef FSEARCH_GTK4_ENABLE_TESTS
    if (argc == 2 && g_str_equal(argv[1], "--self-test")) return self_test();
#endif
    g_set_application_name("FSearch");
    AppState state = {0};
    load_settings(&state);
    GApplicationFlags flags = G_APPLICATION_DEFAULT_FLAGS;
#ifdef FSEARCH_GTK4_ENABLE_TESTS
    if (argc == 2 && (g_str_equal(argv[1], "--ui-smoke-test") || g_str_equal(argv[1], "--style-preview"))) {
        const char *root = g_getenv("FSEARCH_GTK4_SMOKE_ROOT");
        const char *config = g_getenv("XDG_CONFIG_HOME");
        const char *cache = g_getenv("XDG_CACHE_HOME");
        if (!root || !config || !cache || !g_path_is_absolute(root) || !g_file_test(root, G_FILE_TEST_IS_DIR)) {
            g_printerr("UI smoke test requires isolated root, XDG_CONFIG_HOME and XDG_CACHE_HOME. Use the validation script.\n");
            g_strfreev(state.roots); g_strfreev(state.excluded); return 1;
        }
        state.smoke = g_str_equal(argv[1], "--ui-smoke-test");
        state.preview = !state.smoke; state.monitor = FALSE; state.startup_refresh = TRUE;
        g_strfreev(state.roots); state.roots = g_strdupv((char *[]){(char *)root, NULL});
        argc = 1; argv[1] = NULL;
        flags = G_APPLICATION_NON_UNIQUE;
    }
#endif
    state.cache = cache_path(&state);
    AdwApplication *app = adw_application_new("io.github.cboxdoerfer.FSearch.Gtk4", flags);
    g_signal_connect(app, "activate", G_CALLBACK(activate), &state);
    int result = g_application_run(G_APPLICATION(app), argc, argv);
    if (state.poll_id) g_source_remove(state.poll_id);
    g_assert_null(state.clipboard_cancel);
    g_object_unref(app);
    g_clear_object(&state.rows);
    g_clear_object(&state.cancel);
    if (state.store) fsearch_database_index_store_unref(state.store);
    g_strfreev(state.roots); g_strfreev(state.excluded); g_free(state.displayed_term); g_free(state.cache);
    return result;
}
