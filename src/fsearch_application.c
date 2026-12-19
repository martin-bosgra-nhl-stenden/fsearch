/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <config.h>
#include <adwaita.h>
#ifdef GDK_WINDOWING_WAYLAND
#include <gdk/wayland/gdkwayland.h>
#endif
#ifdef GDK_WINDOWING_X11
#include <gdk/x11/gdkx.h>
#endif
#include <glib/gstdio.h>
#include <glib/gi18n.h>
#include <locale.h>
#include <string.h>
#include "fsearch_database_index_store.h"
#include "fsearch_filter_manager.h"
#include "fsearch_config.h"
#include "fsearch_file_utils.h"
#include "fsearch_clipboard_content.h"
#include "fsearch_result_model.h"
#include "fsearch_database_job.h"
#include "fsearch_application_preferences.h"
#include "fsearch_desktop_integration.h"

G_DEFINE_AUTOPTR_CLEANUP_FUNC(FsearchFilterManager, fsearch_filter_manager_unref)
G_DEFINE_AUTOPTR_CLEANUP_FUNC(FsearchFilter, fsearch_filter_unref)

#define N_COLUMNS 6u

typedef struct {
    GtkApplication *app;
    GtkWindow *window;
    GtkSearchEntry *entry;
    GtkColumnView *view;
    GtkColumnViewColumn *columns[N_COLUMNS];
    GtkSelectionModel *selection;
    ResultsModel *rows;
    GtkLabel *status, *selected_folders, *selected_files, *database_status;
    GtkWidget *selection_status, *search_icon, *database_icon, *database_spinner;
    GtkLabel *scan_status;
    GtkWidget *spinner, *stack, *search_button, *statusbar;
    AdwStatusPage *empty;
    GtkPopover *context;
    GSimpleActionGroup *context_actions;
    GBytes *context_snapshot;
    guint64 context_count;
    guint context_cleanup_id;
    gboolean context_open, context_capturing;
    AdwToastOverlay *toasts;
    GtkDropDown *kind;
    FsearchDatabaseIndexStore *store;
    GCancellable *cancel;
    GCancellable *clipboard_cancel;
    FsearchConfig *config;
    GStrv roots;
    char *cache, *displayed_term;
    gboolean monitor, startup_refresh, visible[N_COLUMNS];
    gboolean match_case, match_path, regex, row_separators, compact;
    gboolean busy, indexing, saving, pending_index, pending_search, pending_sort, closing, load_cache, results_valid;
    guint total, files, folders, database_total, poll_id, sort_column, widths[N_COLUMNS], column_order[N_COLUMNS];
    FsearchQueryFlags displayed_flags;
    guint displayed_filter;
    FsearchDatabaseIndexProperty displayed_sort;
    FsearchSortDirection displayed_direction;
    int window_width, window_height;
    gboolean maximized;
    gboolean descending;
    FsearchDatabaseJobEvents events;
    gint saved_generation, displayed_generation;
    guint activation_source, activation_position, activation_column;
    GDBusConnection *sushi_bus;
    guint sushi_subscriptions[3];
} AppState;

static const guint default_widths[N_COLUMNS] = {220, 340, 140, 110, 200, 105};
static const char *column_titles[N_COLUMNS] = {N_("Name"), N_("Path"), N_("Type"), N_("Size"), N_("Date Modified"), N_("Extension")};
static const guint default_order[N_COLUMNS] = {0, 1, 5, 2, 3, 4};
static const char *sort_keys[N_COLUMNS] = {
    DATABASE_INDEX_PROPERTY_NAME_STRING, DATABASE_INDEX_PROPERTY_PATH_STRING,
    DATABASE_INDEX_PROPERTY_FILETYPE_STRING, DATABASE_INDEX_PROPERTY_SIZE_STRING,
    DATABASE_INDEX_PROPERTY_MODIFICATION_TIME_STRING, DATABASE_INDEX_PROPERTY_EXTENSION_STRING,
};

static char *config_path(void) {
    return g_build_filename(g_get_user_config_dir(), "fsearch", "fsearch.conf", NULL);
}

static void update_index_scope(AppState *s) {
    g_strfreev(s->roots);
    g_autoptr(GPtrArray) roots = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GPtrArray) includes = fsearch_database_include_manager_get_includes(s->config->includes);
    s->monitor = s->startup_refresh = FALSE;
    for (guint i = 0; i < includes->len; i++) {
        FsearchDatabaseInclude *include = g_ptr_array_index(includes, i);
        if (!fsearch_database_include_get_active(include)) {
            continue;
        }
        g_ptr_array_add(roots, g_strdup(fsearch_database_include_get_path(include)));
        s->monitor |= fsearch_database_include_get_monitored(include);
        s->startup_refresh |= fsearch_database_include_get_monitored(include)
            || fsearch_database_include_get_scan_after_launch(include);
    }
    g_ptr_array_add(roots, NULL);
    s->roots = (GStrv)g_ptr_array_free(g_steal_pointer(&roots), FALSE);
}

static gboolean load_settings(AppState *s, GError **error) {
    s->config = g_new0(FsearchConfig, 1);
    g_autofree char *path = config_path();
    if (g_file_test(path, G_FILE_TEST_EXISTS)) {
        if (!config_load(s->config)) {
            g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Cannot load configuration: %s", path);
            return FALSE;
        }
    }
    else {
        config_load_default(s->config);
    }
    FsearchConfig *c = s->config;
    update_index_scope(s);
    s->compact = c->compact_rows;
    s->row_separators = c->show_row_separators;
    s->match_case = c->match_case;
    s->match_path = c->search_in_path;
    s->regex = c->enable_regex;
    memcpy(s->widths, default_widths, sizeof(default_widths));
    memcpy(s->column_order, default_order, sizeof(default_order));
    s->window_width = c->restore_window_size ? MAX(c->window_width, 480) : 850;
    s->window_height = c->restore_window_size ? MAX(c->window_height, 320) : 600;
    s->maximized = c->restore_window_size && c->window_maximized;
    s->visible[0] = TRUE;
    s->visible[1] = !c->restore_column_config || c->show_path_column;
    s->visible[2] = c->restore_column_config && c->show_type_column;
    s->visible[3] = !c->restore_column_config || c->show_size_column;
    s->visible[4] = !c->restore_column_config || c->show_modified_column;
    s->visible[5] = !c->restore_column_config || c->show_extension_column;
    c->show_path_column = s->visible[1];
    c->show_type_column = s->visible[2];
    c->show_size_column = s->visible[3];
    c->show_modified_column = s->visible[4];
    c->show_extension_column = s->visible[5];
    const guint widths[] = {c->name_column_width, c->path_column_width, c->type_column_width,
                            c->size_column_width, c->modified_column_width, c->extension_column_width};
    const guint positions[] = {c->name_column_pos, c->path_column_pos, c->type_column_pos,
                               c->size_column_pos, c->modified_column_pos, c->extension_column_pos};
    if (c->restore_column_config) {
        guint seen = 0;
        for (guint i = 0; i < N_COLUMNS; i++) {
            if (widths[i] > 0 && widths[i] <= G_MAXINT) s->widths[i] = widths[i];
            if (positions[i] < N_COLUMNS) seen |= 1u << positions[i];
        }
        if (seen == (1u << N_COLUMNS) - 1) {
            for (guint i = 0; i < N_COLUMNS; i++) s->column_order[positions[i]] = i;
        }
    }
    if (c->restore_sort_order) {
        for (guint i = 0; i < N_COLUMNS; i++) {
            if (g_strcmp0(c->sort_by, sort_keys[i]) == 0) s->sort_column = i;
        }
        s->descending = !c->sort_ascending;
    }
    return TRUE;
}

static gboolean save_settings(AppState *s, GError **error) {
    FsearchConfig *c = s->config;
    c->compact_rows = s->compact;
    c->show_row_separators = s->row_separators;
    c->match_case = s->match_case;
    c->search_in_path = s->match_path;
    c->enable_regex = s->regex;
    c->show_path_column = s->visible[1];
    c->show_type_column = s->visible[2];
    c->show_size_column = s->visible[3];
    c->show_modified_column = s->visible[4];
    c->show_extension_column = s->visible[5];
    if (c->restore_sort_order) {
        g_free(c->sort_by);
        c->sort_by = g_strdup(sort_keys[s->sort_column]);
        c->sort_ascending = !s->descending;
    }
    if (s->window && c->restore_window_size) {
        int width, height;
        gtk_window_get_default_size(s->window, &width, &height);
        c->window_width = width;
        c->window_height = height;
        c->window_maximized = gtk_window_is_maximized(s->window);
    }
    uint32_t *widths[] = {&c->name_column_width, &c->path_column_width, &c->type_column_width,
                          &c->size_column_width, &c->modified_column_width, &c->extension_column_width};
    uint32_t *positions[] = {&c->name_column_pos, &c->path_column_pos, &c->type_column_pos,
                             &c->size_column_pos, &c->modified_column_pos, &c->extension_column_pos};
    if (s->view && c->restore_column_config) {
        GListModel *columns = gtk_column_view_get_columns(s->view);
        for (guint i = 0; i < N_COLUMNS; i++) {
            g_autoptr(GObject) col = g_list_model_get_item(columns, i);
            for (guint j = 0; j < N_COLUMNS; j++) {
                if (col == G_OBJECT(s->columns[j])) *positions[j] = i;
            }
            int width = gtk_column_view_column_get_fixed_width(s->columns[i]);
            if (width > 0) *widths[i] = width;
        }
    }
    g_autofree char *path = config_path();
    if (!config_make_dir() || !config_save(c)) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Cannot save configuration: %s", path);
        return FALSE;
    }
    return TRUE;
}

static void start_pending(AppState *s);
static gboolean refresh_results(AppState *s);
static void context_popup(AppState *s, const GdkRectangle *rect);
static void request_index(AppState *s);
static void update_actions(AppState *s);
static void desktop_integration_close(AppState *s);
static void toast(AppState *s, const char *message) {
    adw_toast_overlay_add_toast(s->toasts, adw_toast_new(message));
}
static void update_buttons(AppState *s) {
    gboolean searching = s->busy && !s->indexing;
    gtk_widget_set_visible(s->spinner, searching);
    gtk_widget_set_visible(s->search_icon, !searching);
    gtk_spinner_set_spinning(GTK_SPINNER(s->spinner), searching);
    gtk_widget_set_visible(s->database_spinner, s->indexing);
    gtk_widget_set_visible(s->database_icon, !s->indexing);
    gtk_spinner_set_spinning(GTK_SPINNER(s->database_spinner), s->indexing);
    if (!s->indexing) gtk_label_set_text(s->scan_status, "");
    gtk_widget_set_visible(GTK_WIDGET(s->scan_status), s->indexing && s->config->show_indexing_status);
    if (!s->indexing) {
        char text[100];
        g_snprintf(text, sizeof(text), ngettext("%'u Item", "%'u Items", s->database_total), s->database_total);
        gtk_label_set_text(s->database_status, text);
    }
    update_actions(s);
}
static void
update_status(AppState *s) {
    if (s->busy || s->closing || s->clipboard_cancel) {
        return;
    }
    char text[100];
    g_snprintf(text, sizeof(text), ngettext("%'u Item", "%'u Items", s->total), s->total);
    gtk_label_set_text(s->status, text);
    g_snprintf(text, sizeof(text), ngettext("%'u Item", "%'u Items", s->database_total), s->database_total);
    gtk_label_set_text(s->database_status, text);

    g_autoptr(GtkBitset) selected = gtk_selection_model_get_selection(s->selection);
    guint64 count = gtk_bitset_get_size(selected);
    gtk_widget_set_visible(s->selection_status, count > 0);
    if (count) {
        guint64 folders = fsearch_result_model_count_selected_folders(selected, s->files, s->folders, s->displayed_direction);
        g_snprintf(text, sizeof(text), "%'" G_GUINT64_FORMAT "/%'u", folders, s->folders);
        gtk_label_set_text(s->selected_folders, text);
        g_snprintf(text, sizeof(text), "%'" G_GUINT64_FORMAT "/%'u", count - folders, s->files);
        gtk_label_set_text(s->selected_files, text);
    }
}

static gboolean
publish_results(AppState *s, guint total, guint files, guint folders, gint generation,
                GtkBitset *selection, gboolean scroll_to_first) {
    gboolean refresh = !scroll_to_first && g_list_model_get_n_items(G_LIST_MODEL(s->rows));
    gboolean was_valid = s->results_valid;
    s->results_valid = FALSE;
    if (refresh && !results_model_refresh(s->rows, total, generation)) {
        s->results_valid = was_valid;
        return FALSE;
    }
    s->total = total;
    s->files = files;
    s->folders = folders;
    s->displayed_generation = generation;
    if (s->context) {
        gtk_popover_popdown(s->context);
    }
    if (!refresh) {
        gboolean replace = g_list_model_get_n_items(G_LIST_MODEL(s->rows)) > 0;
        if (replace) {
            gtk_column_view_set_model(s->view, NULL);
        }
        results_model_reset(s->rows, s->store, total, generation);
        if (replace) {
            gtk_column_view_set_model(s->view, s->selection);
        }
    }
    s->results_valid = TRUE;
    if (selection && !gtk_bitset_is_empty(selection)) {
        g_autoptr(GtkBitset) mask = gtk_bitset_new_range(0, total);
        gtk_selection_model_set_selection(s->selection, selection, mask);
    }
    if (total) {
        gtk_stack_set_visible_child_name(GTK_STACK(s->stack), "results");
        if (scroll_to_first) {
            gtk_column_view_scroll_to(s->view, 0, NULL, GTK_LIST_SCROLL_NONE, NULL);
        }
    }
    else {
        adw_status_page_set_icon_name(s->empty, "system-search-symbolic");
        adw_status_page_set_title(s->empty, _("No Results Found"));
        adw_status_page_set_description(s->empty, NULL);
        gtk_stack_set_visible_child_name(GTK_STACK(s->stack), "empty");
    }
    update_status(s);
    update_actions(s);
    return TRUE;
}

static void clear_results(AppState *s) {
    if (s->context) gtk_popover_popdown(s->context);
    s->results_valid = FALSE;
    results_model_reset(s->rows, NULL, 0, 0);
    s->total = s->files = s->folders = 0;
    gtk_widget_set_visible(s->selection_status, FALSE);
}
static void start_job(AppState *s, Job *j);
static void finish_close(AppState *s) {
    if (!s->saving && s->store && s->monitor && s->saved_generation != g_atomic_int_get(&s->events.generation)) {
        Job *j = g_new0(Job, 1);
        j->save_only = TRUE; j->store = fsearch_database_index_store_ref(s->store);
        j->cache = g_strdup(s->cache); j->events = &s->events;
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
        s->database_total = r->database_total;
        s->saved_generation = r->generation;
        s->pending_search = s->store != NULL;
        if (!s->store) {
            s->displayed_generation = r->generation;
            adw_status_page_set_icon_name(s->empty, "folder-symbolic");
            adw_status_page_set_title(s->empty, _("No Search Locations"));
            adw_status_page_set_description(s->empty, _("Add a search location in Preferences."));
            gtk_stack_set_visible_child_name(GTK_STACK(s->stack), "empty");
            update_status(s);
        }
        if (r->cache_failed) toast(s, _("Could not save the database."));
    } else if (r && !was_index && !s->pending_index && !s->pending_search) {
        s->database_total = r->database_total;
        Job *completed = g_task_get_task_data(G_TASK(async));
        g_free(s->displayed_term);
        s->displayed_term = g_strdup(completed->term);
        s->displayed_flags = completed->flags;
        s->displayed_filter = completed->filter_index;
        s->displayed_sort = completed->sort;
        s->displayed_direction = completed->direction;
        if (r->generation == g_atomic_int_get(&s->events.generation)) {
            publish_results(s, r->total, r->files, r->folders, r->generation, r->selection, TRUE);
        }
        else {
            /* The completed view is maintained by the index store. The old
             * positional selection cannot be applied to a newer generation. */
            s->results_valid = TRUE;
            s->displayed_generation = r->generation;
            refresh_results(s);
        }
    } else if (error && !s->pending_index && (was_index || !s->pending_search)) {
        if (was_index) s->pending_search = FALSE;
        gtk_label_set_text(s->status, error->message);
        adw_status_page_set_icon_name(s->empty, "dialog-error-symbolic");
        adw_status_page_set_title(s->empty, was_index ? _("Index Unavailable") : _("Search Failed"));
        adw_status_page_set_description(s->empty, error->message);
        gtk_stack_set_visible_child_name(GTK_STACK(s->stack), "empty");
        s->displayed_generation = g_atomic_int_get(&s->events.generation);
    }
    if (r) result_free(r);
    update_buttons(s); start_pending(s);
    g_application_release(G_APPLICATION(s->app));
}
static void start_job(AppState *s, Job *j) {
    s->busy = TRUE; s->indexing = j->index;
    if (j->index) {
        g_free(g_atomic_pointer_exchange(&s->events.progress, NULL));
        gtk_label_set_text(s->scan_status, "");
    }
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
    if (s->context_open || s->context_snapshot) {
        gtk_popover_popdown(s->context);
        return;
    }
    const char *term = s->pending_sort && !s->config->search_as_you_type && s->displayed_term
        ? s->displayed_term : gtk_editable_get_text(GTK_EDITABLE(s->entry));
    if (!s->pending_index && s->config->hide_results_on_empty_search && !*term) {
        s->pending_search = FALSE;
        clear_results(s);
        s->displayed_generation = g_atomic_int_get(&s->events.generation);
        adw_status_page_set_icon_name(s->empty, "system-search-symbolic");
        adw_status_page_set_title(s->empty, _("Search Files and Folders"));
        adw_status_page_set_description(s->empty, NULL);
        gtk_stack_set_visible_child_name(GTK_STACK(s->stack), "empty");
        update_buttons(s);
        update_status(s);
        return;
    }
    Job *j = g_new0(Job, 1);
    j->index = s->pending_index; j->events = &s->events;
    s->busy = TRUE; /* Suppress selection/status updates while resetting the model. */
    if (j->index) {
        clear_results(s);
        s->pending_index = FALSE; s->pending_search = FALSE;
        j->empty_index = !s->roots[0];
        if (!j->empty_index) {
            j->includes = fsearch_database_include_manager_copy(s->config->includes);
            j->excludes = fsearch_database_exclude_manager_copy(s->config->excludes);
            j->monitor = s->monitor;
            j->load_cache = s->load_cache;
            g_free(s->cache);
            s->cache = fsearch_database_job_cache_path(s->config);
            j->cache = g_strdup(s->cache);
        }
        s->load_cache = FALSE;
        j->store = g_steal_pointer(&s->store);
        gtk_label_set_text(s->status, _("0 Items"));
        gtk_label_set_text(s->database_status, j->load_cache ? _("Loading…") : _("Scanning…"));
        adw_status_page_set_icon_name(s->empty, "folder-symbolic");
        adw_status_page_set_title(s->empty, j->load_cache ? _("Loading Database…") : _("Updating Database…"));
        adw_status_page_set_description(s->empty, NULL);
        gtk_stack_set_visible_child_name(GTK_STACK(s->stack), "empty");
    } else {
        s->pending_search = FALSE;
        j->store = fsearch_database_index_store_ref(s->store);
        j->term = g_strdup(term);
        s->pending_sort = FALSE;
        j->flags = 0;
        if (s->config->auto_search_in_path) j->flags |= QUERY_FLAG_AUTO_SEARCH_IN_PATH;
        if (s->config->auto_match_case) j->flags |= QUERY_FLAG_AUTO_MATCH_CASE;
        if (s->match_case) j->flags |= QUERY_FLAG_MATCH_CASE;
        if (s->match_path) j->flags |= QUERY_FLAG_SEARCH_IN_PATH;
        if (s->regex) j->flags |= QUERY_FLAG_REGEX;
        j->filter_index = gtk_drop_down_get_selected(s->kind);
        j->filters = fsearch_filter_manager_ref(s->config->filters);
        static const FsearchDatabaseIndexProperty order[] = {DATABASE_INDEX_PROPERTY_NAME, DATABASE_INDEX_PROPERTY_PATH,
            DATABASE_INDEX_PROPERTY_FILETYPE, DATABASE_INDEX_PROPERTY_SIZE, DATABASE_INDEX_PROPERTY_MODIFICATION_TIME, DATABASE_INDEX_PROPERTY_EXTENSION};
        j->sort = order[s->sort_column];
        j->direction = s->descending ? FSEARCH_SORT_DIRECTION_DESCENDING : FSEARCH_SORT_DIRECTION_ASCENDING;
        gboolean same_query = s->results_valid && s->displayed_term &&
            s->displayed_generation == g_atomic_int_get(&s->events.generation) &&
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
        gtk_label_set_text(s->status, j->sort_only ? _("Sorting…") : _("Querying…"));
    }
    start_job(s, j);
}
static void request_search(AppState *s, gboolean reset) {
    if (s->closing) return;
    if (reset) s->pending_sort = FALSE;
    else if (!s->pending_search) s->pending_sort = TRUE;
    s->pending_search = TRUE;
    update_actions(s);
    if (s->busy && !s->indexing) g_cancellable_cancel(s->cancel);
    start_pending(s);
}
static void request_index(AppState *s) {
    if (s->closing) return;
    s->load_cache = FALSE; s->pending_index = TRUE; s->pending_sort = FALSE;
    update_actions(s);
    if (s->busy) g_cancellable_cancel(s->cancel);
    start_pending(s);
}
/* Index-store events update all registered search views before notifying us.
 * Read the existing view instead of issuing another search. Never clear the
 * model before publishing a monitored update. */
static gboolean
refresh_results(AppState *s) {
    if (s->busy || s->closing || s->pending_index || s->pending_search || s->clipboard_cancel || s->context_open
        || s->context_snapshot || !s->store || s->displayed_generation == g_atomic_int_get(&s->events.generation)) {
        return FALSE;
    }
    if (!fsearch_database_index_store_trylock(s->store)) {
        return FALSE;
    }
    gint generation = g_atomic_int_get(&s->events.generation);
    g_autoptr(FsearchDatabaseSearchInfo) info = s->results_valid
        ? fsearch_database_index_store_get_search_info(s->store, VIEW_ID) : NULL;
    s->database_total = fsearch_database_index_store_get_num_files(s->store)
        + fsearch_database_index_store_get_num_folders(s->store);
    fsearch_database_index_store_unlock(s->store);
    if (generation != g_atomic_int_get(&s->events.generation)) {
        return FALSE;
    }

    if (info) {
        return publish_results(s, fsearch_database_search_info_get_num_entries(info),
                        fsearch_database_search_info_get_num_files(info),
                        fsearch_database_search_info_get_num_folders(info), generation, NULL, FALSE);
    }
    else {
        s->displayed_generation = generation;
        if (s->results_valid) {
            /* An unavailable view must not leave actionable stale positions. */
            clear_results(s);
            request_search(s, TRUE);
        }
        else {
            update_status(s);
        }
    }
    return TRUE;
}

static gboolean monitor_tick(gpointer data) {
    AppState *s = data;
    g_autofree char *progress = g_atomic_pointer_exchange(&s->events.progress, NULL);
    if (progress && s->indexing && s->config->show_indexing_status) {
        g_autofree char *text = g_filename_display_name(progress);
        gtk_label_set_text(s->scan_status, text);
    }
    if (!refresh_results(s)) {
        if (s->results_valid && !s->busy && !s->pending_search && !s->pending_index)
            results_model_sync_selection(s->rows);
        update_actions(s);
    }
    return G_SOURCE_CONTINUE;
}
static void search_changed(GtkSearchEntry *entry, gpointer data) {
    (void)entry;
    AppState *s = data;
    if (s->config->search_as_you_type) request_search(s, TRUE);
}
static void search_text_notify(GObject *obj, GParamSpec *pspec, gpointer data) {
    (void)obj; (void)pspec; AppState *s = data; update_actions(s);
}
static void dropdown_changed(GObject *obj, GParamSpec *pspec, gpointer data) { (void)obj; (void)pspec; request_search(data, TRUE); }
static gboolean close_requested(GtkWindow *window, gpointer data) {
    AppState *s = data;
    if (s->closing) return TRUE;
    if (s->poll_id) { g_source_remove(s->poll_id); s->poll_id = 0; }
    g_clear_handle_id(&s->activation_source, g_source_remove);
    g_autoptr(GError) error = NULL;
    if (!save_settings(s, &error)) g_printerr("Settings: %s\n", error->message);
    s->closing = TRUE;
    desktop_integration_close(s);
    g_clear_handle_id(&s->context_cleanup_id, g_source_remove);
    g_clear_pointer(&s->context_snapshot, g_bytes_unref);
    if (s->clipboard_cancel) g_cancellable_cancel(s->clipboard_cancel);
    clear_results(s);
    if (s->context) { gtk_widget_unparent(GTK_WIDGET(s->context)); s->context = NULL; }
    if (s->busy) { g_cancellable_cancel(s->cancel); gtk_widget_set_visible(GTK_WIDGET(window), FALSE); return TRUE; }
    if (s->clipboard_cancel) { gtk_widget_set_visible(GTK_WIDGET(window), FALSE); return TRUE; }
    if (s->monitor && s->store && s->saved_generation != g_atomic_int_get(&s->events.generation)) {
        gtk_widget_set_visible(GTK_WIDGET(window), FALSE); finish_close(s); return TRUE;
    }
    return FALSE;
}


static void context_pressed(GtkGestureClick *gesture, gint n, gdouble x, gdouble y, gpointer data);

static gboolean
clear_activation(gpointer data) {
    AppState *s = data;
    s->activation_source = 0;
    return G_SOURCE_REMOVE;
}

static gboolean
cell_event(GtkEventControllerLegacy *controller, GdkEvent *event, gpointer data) {
    (void)controller;
    GdkEventType type = gdk_event_get_event_type(event);
    if ((type != GDK_BUTTON_PRESS && type != GDK_BUTTON_RELEASE)
        || gdk_button_event_get_button(event) != GDK_BUTTON_PRIMARY) {
        return GDK_EVENT_PROPAGATE;
    }
    GtkListItem *item = data;
    AppState *s = g_object_get_data(G_OBJECT(item), "state");
    g_clear_handle_id(&s->activation_source, g_source_remove);
    s->activation_position = gtk_list_item_get_position(item);
    s->activation_column = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(item), "column"));
    s->activation_source = g_idle_add_full(G_PRIORITY_HIGH_IDLE, clear_activation, s, NULL);
    return GDK_EVENT_PROPAGATE;
}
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
    g_object_set_data(G_OBJECT(item), "column", data);
    g_object_set_data(G_OBJECT(item), "state", g_object_get_data(G_OBJECT(factory), "state"));
    GtkGesture *click = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), GDK_BUTTON_SECONDARY);
    gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(click), GTK_PHASE_CAPTURE);
    g_signal_connect(click, "pressed", G_CALLBACK(context_pressed), item);
    gtk_widget_add_controller(box, GTK_EVENT_CONTROLLER(click));
    GtkEventController *events = gtk_event_controller_legacy_new();
    gtk_event_controller_set_propagation_phase(events, GTK_PHASE_CAPTURE);
    g_signal_connect(events, "event", G_CALLBACK(cell_event), item);
    gtk_widget_add_controller(box, events);
}
static void
render_cell(FsearchResultItem *result, GtkListItem *item) {
    guint col = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(item), "column"));
    const Row *r = fsearch_result_item_get_row(result);
    GtkWidget *box = gtk_list_item_get_child(item);
    GtkWidget *label = gtk_widget_get_last_child(box);
    gtk_label_set_attributes(GTK_LABEL(label), NULL);
    if (!r) {
        gtk_label_set_text(GTK_LABEL(label), ""); gtk_widget_set_tooltip_text(label, NULL);
        if (col == 0) gtk_image_clear(GTK_IMAGE(gtk_widget_get_first_child(box)));
        return;
    }
    const char *fields[] = {r->name, r->path, r->type, r->size, r->modified, r->extension};
    AppState *s = g_object_get_data(G_OBJECT(item), "state");
    g_autofree char *size = NULL;
    if (col == 3 && r->bytes >= 0 && s && s->config->show_base_2_units) {
        size = fsearch_file_utils_get_size_formatted(r->bytes, true);
    }
    const char *text = size ? size : fields[col];
    gtk_label_set_text(GTK_LABEL(label), text);
    if (s && s->config->highlight_search_terms && r->highlights) {
        static const FsearchDatabaseIndexProperty properties[N_COLUMNS] = {
            DATABASE_INDEX_PROPERTY_NAME, DATABASE_INDEX_PROPERTY_PATH,
            DATABASE_INDEX_PROPERTY_FILETYPE, DATABASE_INDEX_PROPERTY_SIZE,
            DATABASE_INDEX_PROPERTY_MODIFICATION_TIME, DATABASE_INDEX_PROPERTY_EXTENSION,
        };
        gtk_label_set_attributes(GTK_LABEL(label),
            g_hash_table_lookup(r->highlights, GUINT_TO_POINTER(properties[col])));
    }
    gtk_widget_set_tooltip_text(label, s && s->config->enable_list_tooltips ? (col == 4 ? r->modified_detail : text) : NULL);
    if (col == 0) {
        GtkWidget *image = gtk_widget_get_first_child(box);
        gtk_widget_set_visible(image, !s || s->config->show_listview_icons);
        gtk_image_set_from_gicon(GTK_IMAGE(image), r->icon);
    }
}
static void
bind_cell(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data) {
    (void)factory;
    (void)data;
    FsearchResultItem *result = FSEARCH_RESULT_ITEM(gtk_list_item_get_item(item));
    g_signal_connect_object(result, "ready", G_CALLBACK(render_cell), item, 0);
    render_cell(result, item);
}

static void
unbind_cell(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data) {
    (void)factory;
    (void)data;
    GObject *obj = gtk_list_item_get_item(item);
    if (obj) {
        g_signal_handlers_disconnect_by_func(obj, render_cell, item);
    }
}

static gint compare_rows(gconstpointer a, gconstpointer b, gpointer data) {
    /* Native header sort indicators are used; actual global ordering is done by the core. */
    const Row *ra = fsearch_result_item_get_row(FSEARCH_RESULT_ITEM((gpointer)a));
    const Row *rb = fsearch_result_item_get_row(FSEARCH_RESULT_ITEM((gpointer)b));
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
    g_object_set_data(G_OBJECT(factory), "state", s);
    g_signal_connect(factory, "setup", G_CALLBACK(setup_cell), GUINT_TO_POINTER(col));
    g_signal_connect(factory, "bind", G_CALLBACK(bind_cell), GUINT_TO_POINTER(col));
    g_signal_connect(factory, "unbind", G_CALLBACK(unbind_cell), NULL);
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
        s->store && s->displayed_generation == g_atomic_int_get(&s->events.generation)
        && (!s->config->search_as_you_type ||
            g_strcmp0(s->displayed_term, gtk_editable_get_text(GTK_EDITABLE(s->entry))) == 0);
}
static void sort_changed(GtkSorter *sorter, GtkSorterChange change, gpointer data) {
    (void)change;
    AppState *s = data;
    GtkColumnViewSorter *column_sorter = GTK_COLUMN_VIEW_SORTER(sorter);
    GtkColumnViewColumn *column = gtk_column_view_sorter_get_primary_sort_column(column_sorter);
    for (guint i = 0; i < N_COLUMNS; i++) if (s->columns[i] == column) {
        gboolean descending = gtk_column_view_sorter_get_primary_sort_order(column_sorter) == GTK_SORT_DESCENDING;
        if (s->sort_column != i || s->descending != descending) {
            s->sort_column = i; s->descending = descending; request_search(s, FALSE);
        }
        return;
    }
}
typedef struct {
    GWeakRef window;
    bool show_error;
    FsearchConfigActionAfterOpen after_open;
} LaunchRequest;

static void
launch_complete(gboolean ok, const char *message, gpointer data) {
    LaunchRequest *request = data;
    g_autoptr(GtkWindow) window = g_weak_ref_get(&request->window);
    if (window && gtk_window_get_application(window)) {
        if (ok) {
            if (request->after_open == ACTION_AFTER_OPEN_MINIMIZE) gtk_window_minimize(window);
            else if (request->after_open == ACTION_AFTER_OPEN_CLOSE) gtk_window_close(window);
        }
        else if (message && request->show_error) {
            AdwAlertDialog *dialog = ADW_ALERT_DIALOG(adw_alert_dialog_new(_("Error when opening file"), message));
            adw_alert_dialog_add_response(dialog, "close", _("Close"));
            adw_alert_dialog_set_close_response(dialog, "close");
            adw_dialog_present(ADW_DIALOG(dialog), GTK_WIDGET(window));
        }
    }
    g_weak_ref_clear(&request->window);
    g_free(request);
}

static void
reveal_done(GObject *source, GAsyncResult *result, gpointer data) {
    g_autoptr(GError) error = NULL;
    gboolean ok = gtk_file_launcher_open_containing_folder_finish(GTK_FILE_LAUNCHER(source), result, &error);
    launch_complete(ok, error ? error->message : NULL, data);
}

static void
launch_file(AppState *s, const char *path, gboolean reveal, gboolean mouse) {
    LaunchRequest *request = g_new0(LaunchRequest, 1);
    g_weak_ref_init(&request->window, s->window);
    request->show_error = s->config->show_dialog_failed_opening;
    if (mouse ? s->config->action_after_file_open_mouse : s->config->action_after_file_open_keyboard) {
        request->after_open = s->config->action_after_file_open;
    }
    GList paths = {.data = (gpointer)path};
    if (reveal && s->config->folder_open_cmd && *s->config->folder_open_cmd) {
        g_autoptr(GString) errors = g_string_new(NULL);
        gboolean ok = fsearch_file_utils_open_path_list_with_command(&paths, s->config->folder_open_cmd, errors);
        launch_complete(ok && errors->len == 0, errors->len ? errors->str : NULL, request);
    }
    else if (reveal) {
        g_autoptr(GFile) file = g_file_new_for_path(path);
        g_autoptr(GtkFileLauncher) launcher = gtk_file_launcher_new(file);
        gtk_file_launcher_open_containing_folder(launcher, s->window, NULL, reveal_done, request);
    }
    else {
        g_autoptr(GdkAppLaunchContext) context = gdk_display_get_app_launch_context(gtk_widget_get_display(GTK_WIDGET(s->window)));
        fsearch_file_utils_open_path_list(&paths, s->config->launch_desktop_files,
                                        G_APP_LAUNCH_CONTEXT(context), launch_complete, request);
    }
}
/* The desktop services own their own preview/properties windows. Do not
 * block GTK, change the index, or apply the configured after-open action. */
#define SUSHI_BUS "org.gnome.NautilusPreviewer"
#define SUSHI_PATH "/org/gnome/NautilusPreviewer"
#define SUSHI_INTERFACE "org.gnome.NautilusPreviewer2"
#define SUSHI_HANDLE_KEY "fsearch-sushi-handle"
#define SUSHI_PENDING_KEY "fsearch-sushi-pending"
#define SUSHI_PARENT_KEY "fsearch-sushi-parent"
#define SUSHI_ACTIVE_KEY "fsearch-sushi-active"
#define SUSHI_LEGACY_KEY "fsearch-sushi-legacy"
#define DESKTOP_CLOSING_KEY "fsearch-desktop-closing"

typedef struct {
    guint refs;
    GWeakRef window;
    GDBusConnection *bus;
    GdkAppLaunchContext *launch_context;
    char *uri, *parent, *token;
    gboolean preview, legacy, toggle;
} DesktopRequest;

static DesktopRequest *
desktop_request_ref(DesktopRequest *request) {
    request->refs++;
    return request;
}

static void
desktop_request_unref(gpointer data) {
    DesktopRequest *request = data;
    if (--request->refs) return;
    g_autoptr(GtkWindow) window = g_weak_ref_get(&request->window);
    if (window && request->toggle)
        g_object_set_data(G_OBJECT(window), SUSHI_PENDING_KEY, NULL);
    g_weak_ref_clear(&request->window);
    g_clear_object(&request->bus);
    g_clear_object(&request->launch_context);
    g_free(request->uri);
    g_free(request->parent);
    g_free(request->token);
    g_free(request);
}

static void desktop_request_send(DesktopRequest *request);

static void
desktop_request_done(GObject *source, GAsyncResult *result, gpointer data) {
    DesktopRequest *request = data;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    /* GNOME 51 accepts a fourth activation-token argument. Older Sushi
     * implements the same interface with three arguments. Retry only
     * on an argument mismatch, not on a general service failure. */
    if (request->preview && !request->legacy &&
        g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS)) {
        request->legacy = TRUE;
        if (request->token) {
            g_app_launch_context_launch_failed(G_APP_LAUNCH_CONTEXT(request->launch_context), request->token);
            g_clear_pointer(&request->token, g_free);
        }
        desktop_request_send(request);
    }
    else if (reply && request->toggle) {
        /* Reuse the negotiated signature for rapid selection updates. */
        g_autoptr(GtkWindow) window = g_weak_ref_get(&request->window);
        if (window)
            g_object_set_data(G_OBJECT(window), SUSHI_LEGACY_KEY, GINT_TO_POINTER(request->legacy));
    }
    else if (!reply) {
        if (request->token)
            g_app_launch_context_launch_failed(G_APP_LAUNCH_CONTEXT(request->launch_context), request->token);
        g_autoptr(GtkWindow) window = g_weak_ref_get(&request->window);
        if (window && gtk_window_get_application(window) &&
            !g_object_get_data(G_OBJECT(window), DESKTOP_CLOSING_KEY)) {
            GtkWidget *content = adw_application_window_get_content(ADW_APPLICATION_WINDOW(window));
            if (ADW_IS_TOAST_OVERLAY(content)) {
                const char *message;
                g_autofree char *detail = NULL;
                if (request->preview &&
                    (g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_SERVICE_UNKNOWN) ||
                     g_error_matches(error, G_DBUS_ERROR, G_DBUS_ERROR_NAME_HAS_NO_OWNER))) {
                    message = _("Sushi is unavailable. Install the sushi package to preview files.");
                }
                else {
                    detail = g_strdup_printf(request->preview ? _("Could not preview file: %s") :
                                             _("Could not show file properties: %s"),
                                             error ? error->message : _("Unknown error"));
                    message = detail;
                }
                adw_toast_overlay_add_toast(ADW_TOAST_OVERLAY(content), adw_toast_new(message));
            }
        }
    }
    desktop_request_unref(request);
}

static void
desktop_request_send(DesktopRequest *request) {
    g_autoptr(GtkWindow) window = g_weak_ref_get(&request->window);
    if (!window || !gtk_window_get_application(window) ||
        g_object_get_data(G_OBJECT(window), DESKTOP_CLOSING_KEY)) return;
    if (request->preview) {
        const char *parent = request->parent ? request->parent : "x11:0";
        if (request->toggle) {
            if (g_strcmp0(parent, g_object_get_data(G_OBJECT(window), SUSHI_PARENT_KEY))) {
                g_object_set_data_full(G_OBJECT(window), SUSHI_PARENT_KEY, g_strdup(parent), g_free);
                g_object_set_data(G_OBJECT(window), SUSHI_ACTIVE_KEY, NULL);
            }
        }
        else if (!g_object_get_data(G_OBJECT(window), SUSHI_ACTIVE_KEY)) return;
        GVariant *args = fsearch_sushi_preview_parameters(request->uri, parent, request->token,
                                                          request->legacy, request->toggle);
        g_dbus_connection_call(request->bus, SUSHI_BUS, SUSHI_PATH, SUSHI_INTERFACE,
                               "ShowFile", args, NULL,
                               request->toggle ? G_DBUS_CALL_FLAGS_NONE : G_DBUS_CALL_FLAGS_NO_AUTO_START, 10000,
                               NULL, desktop_request_done, desktop_request_ref(request));
    }
    else {
        g_dbus_connection_call(request->bus, "org.freedesktop.FileManager1",
                               "/org/freedesktop/FileManager1", "org.freedesktop.FileManager1",
                               "ShowItemProperties", fsearch_file_manager_properties_parameters(request->uri, request->token),
                               NULL, G_DBUS_CALL_FLAGS_NONE, 10000,
                               NULL, desktop_request_done, desktop_request_ref(request));
    }
}

#ifdef GDK_WINDOWING_WAYLAND
static void
desktop_handle_exported(GdkToplevel *toplevel, const char *handle, gpointer data) {
    DesktopRequest *request = data;
    g_autoptr(GtkWindow) window = g_weak_ref_get(&request->window);
    if (!window || g_object_get_data(G_OBJECT(window), DESKTOP_CLOSING_KEY)) {
        if (handle && !gdk_surface_is_destroyed(GDK_SURFACE(toplevel)))
            gdk_wayland_toplevel_drop_exported_handle(toplevel, handle);
        return;
    }
    if (handle) {
        /* Reuse this handle while the FSearch surface is alive so Sushi
         * stays transient for it, including after the D-Bus reply. */
        g_object_set_data_full(G_OBJECT(toplevel), SUSHI_HANDLE_KEY, g_strdup(handle), g_free);
        request->parent = g_strdup_printf("wayland:%s", handle);
    }
    desktop_request_send(request);
}
#endif

static void sushi_selection_event(GDBusConnection *connection, const gchar *sender,
                                 const gchar *path, const gchar *interface, const gchar *signal,
                                 GVariant *parameters, gpointer data);

static void
sushi_properties_changed(GDBusConnection *connection, const gchar *sender,
                         const gchar *path, const gchar *interface, const gchar *signal,
                         GVariant *parameters, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)interface; (void)signal;
    AppState *s = data;
    if (s->closing) return;
    g_autoptr(GVariant) changed = g_variant_get_child_value(parameters, 1);
    const char *parent = g_object_get_data(G_OBJECT(s->window), SUSHI_PARENT_KEY);
    gboolean active = g_object_get_data(G_OBJECT(s->window), SUSHI_ACTIVE_KEY) != NULL;
    active = fsearch_sushi_preview_active(changed, parent, active);
    g_object_set_data(G_OBJECT(s->window), SUSHI_ACTIVE_KEY, GINT_TO_POINTER(active));
}

static void
sushi_owner_changed(GDBusConnection *connection, const gchar *sender,
                    const gchar *path, const gchar *interface, const gchar *signal,
                    GVariant *parameters, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)interface; (void)signal;
    AppState *s = data;
    const char *name, *old_owner, *new_owner;
    g_variant_get(parameters, "(&s&s&s)", &name, &old_owner, &new_owner);
    if (!s->closing && *old_owner) {
        g_object_set_data(G_OBJECT(s->window), SUSHI_ACTIVE_KEY, NULL);
        g_object_set_data(G_OBJECT(s->window), SUSHI_LEGACY_KEY, NULL);
    }
}

static void
sushi_subscribe(AppState *s, GDBusConnection *bus) {
    if (s->sushi_bus) return;
    s->sushi_bus = g_object_ref(bus);
    s->sushi_subscriptions[0] = g_dbus_connection_signal_subscribe(bus, SUSHI_BUS, SUSHI_INTERFACE,
        "SelectionEvent", SUSHI_PATH, NULL, G_DBUS_SIGNAL_FLAGS_NONE, sushi_selection_event, s, NULL);
    s->sushi_subscriptions[1] = g_dbus_connection_signal_subscribe(bus, SUSHI_BUS, "org.freedesktop.DBus.Properties",
        "PropertiesChanged", SUSHI_PATH, SUSHI_INTERFACE, G_DBUS_SIGNAL_FLAGS_NONE, sushi_properties_changed, s, NULL);
    s->sushi_subscriptions[2] = g_dbus_connection_signal_subscribe(bus, "org.freedesktop.DBus", "org.freedesktop.DBus",
        "NameOwnerChanged", "/org/freedesktop/DBus", SUSHI_BUS, G_DBUS_SIGNAL_FLAGS_NONE, sushi_owner_changed, s, NULL);
}

static void
sushi_unsubscribe(AppState *s) {
    if (!s->sushi_bus) return;
    for (guint i = 0; i < G_N_ELEMENTS(s->sushi_subscriptions); i++)
        g_dbus_connection_signal_unsubscribe(s->sushi_bus, s->sushi_subscriptions[i]);
    g_clear_object(&s->sushi_bus);
}

static void
desktop_integration_close(AppState *s) {
    GtkWindow *window = s->window;
    sushi_unsubscribe(s);
    g_object_set_data(G_OBJECT(window), DESKTOP_CLOSING_KEY, GINT_TO_POINTER(1));
#ifdef GDK_WINDOWING_WAYLAND
    GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(window));
    if (surface && GDK_IS_WAYLAND_TOPLEVEL(surface)) {
        const char *handle = g_object_get_data(G_OBJECT(surface), SUSHI_HANDLE_KEY);
        if (handle) {
            gdk_wayland_toplevel_drop_exported_handle(GDK_TOPLEVEL(surface), handle);
            g_object_set_data(G_OBJECT(surface), SUSHI_HANDLE_KEY, NULL);
        }
    }
#endif
}

static void
desktop_file_action(AppState *s, const char *path, gboolean preview, gboolean toggle) {
    if (preview && g_object_get_data(G_OBJECT(s->window), SUSHI_PENDING_KEY)) return;
    if (preview && !toggle && !g_object_get_data(G_OBJECT(s->window), SUSHI_ACTIVE_KEY)) return;
    GDBusConnection *bus = g_application_get_dbus_connection(G_APPLICATION(s->app));
    if (!bus) {
        toast(s, _("No desktop session bus is available."));
        return;
    }
    DesktopRequest *request = g_new0(DesktopRequest, 1);
    request->refs = 1;
    g_weak_ref_init(&request->window, s->window);
    request->bus = g_object_ref(bus);
    request->preview = preview;
    request->toggle = preview && toggle;
    if (!preview || toggle) {
        request->launch_context = gdk_display_get_app_launch_context(gtk_widget_get_display(GTK_WIDGET(s->window)));
        request->token = g_app_launch_context_get_startup_notify_id(G_APP_LAUNCH_CONTEXT(request->launch_context), NULL, NULL);
    }
    g_autoptr(GFile) file = g_file_new_for_path(path);
    request->uri = g_file_get_uri(file);
    if (preview) {
        sushi_subscribe(s, bus);
        if (!toggle) {
            request->legacy = g_object_get_data(G_OBJECT(s->window), SUSHI_LEGACY_KEY) != NULL;
            request->parent = g_strdup(g_object_get_data(G_OBJECT(s->window), SUSHI_PARENT_KEY));
            desktop_request_send(request);
            desktop_request_unref(request);
            return;
        }
        g_object_set_data(G_OBJECT(s->window), SUSHI_PENDING_KEY, GINT_TO_POINTER(1));
        GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(s->window));
        (void)surface;
#ifdef GDK_WINDOWING_WAYLAND
        if (surface && GDK_IS_WAYLAND_TOPLEVEL(surface)) {
            const char *handle = g_object_get_data(G_OBJECT(surface), SUSHI_HANDLE_KEY);
            if (handle) {
                request->parent = g_strdup_printf("wayland:%s", handle);
            }
            else if (gdk_wayland_toplevel_export_handle(GDK_TOPLEVEL(surface),
                                                        desktop_handle_exported, request, desktop_request_unref)) {
                return; /* The export callback now owns this reference. */
            }
        }
#endif
#ifdef GDK_WINDOWING_X11
        if (surface && GDK_IS_X11_SURFACE(surface))
            request->parent = g_strdup_printf("x11:%lx", (unsigned long)gdk_x11_surface_get_xid(surface));
#endif
    }
    desktop_request_send(request);
    desktop_request_unref(request);
}

static GObject *one_selected(AppState *s) {
    if (!results_current(s)) return NULL;
    g_autoptr(GtkBitset) selected = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(s->selection));
    if (gtk_bitset_get_size(selected) != 1) return NULL;
    return g_list_model_get_item(G_LIST_MODEL(s->rows), gtk_bitset_get_minimum(selected));
}
static void update_actions(AppState *s) {
    if (!s->app || !s->selection) return;
    GAction *refresh = g_action_map_lookup_action(G_ACTION_MAP(s->app), "refresh");
    g_simple_action_set_enabled(G_SIMPLE_ACTION(refresh), !s->indexing && !s->closing && !s->pending_index);
    g_autoptr(GtkBitset) bits = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(s->selection));
    guint64 count = gtk_bitset_get_size(bits);
    gboolean ready = results_current(s);
    const char *names[] = {"open", "folder", "preview", "properties", "copy-path", "copy-files",
                           "select-all", "clear-selection", "invert-selection"};
    gboolean enabled[] = {ready && count == 1, ready && count == 1,
                         ready && count == 1, ready && count == 1,
                         ready && count > 0 && !s->clipboard_cancel, ready && count > 0 && !s->clipboard_cancel,
                         ready && s->total > 0, ready && count > 0, ready && s->total > 0};
    for (guint i = 0; i < G_N_ELEMENTS(names); i++) {
        GAction *a = g_action_map_lookup_action(G_ACTION_MAP(s->app), names[i]);
        if (a) g_simple_action_set_enabled(G_SIMPLE_ACTION(a), enabled[i]);
    }
}
static void selection_changed(GtkSelectionModel *model, guint position, guint n, gpointer data) {
    (void)model; (void)position; (void)n;
    AppState *s = data; update_actions(s); update_status(s);
    if (!g_object_get_data(G_OBJECT(s->window), SUSHI_ACTIVE_KEY)) return;
    g_autoptr(GObject) obj = one_selected(s);
    const Row *row = obj ? fsearch_result_item_get_row(FSEARCH_RESULT_ITEM(obj)) : NULL;
    if (row && results_current(s)) desktop_file_action(s, row->full, TRUE, FALSE);
}

/* Sushi normally owns keyboard focus. Its arrow keys ask the parent to
 * change selection; use the displayed order and let selection_changed update
 * the existing preview (without toggling it or activating FSearch). */
static void
sushi_selection_event(GDBusConnection *connection, const gchar *sender,
                     const gchar *path, const gchar *interface, const gchar *signal,
                     GVariant *parameters, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)interface; (void)signal;
    AppState *s = data;
    if (s->closing || s->context_open || !g_object_get_data(G_OBJECT(s->window), SUSHI_ACTIVE_KEY) ||
        g_object_get_data(G_OBJECT(s->window), SUSHI_PENDING_KEY)) return;
    if (!results_current(s)) refresh_results(s);
    if (!results_current(s)) return;
    g_autoptr(GtkBitset) selected = gtk_selection_model_get_selection(s->selection);
    if (gtk_bitset_get_size(selected) != 1) return;
    guint pos = gtk_bitset_get_minimum(selected), direction;
    g_variant_get(parameters, "(u)", &direction);
    if (direction == GTK_DIR_UP && pos > 0) pos--;
    else if (direction == GTK_DIR_DOWN && pos + 1 < s->total) pos++;
    else return;
    g_autoptr(GObject) obj = g_list_model_get_item(G_LIST_MODEL(s->rows), pos);
    if (!obj || !fsearch_result_item_get_row(FSEARCH_RESULT_ITEM(obj)) || !results_current(s)) return;
    gtk_selection_model_select_item(s->selection, pos, TRUE);
    gtk_column_view_scroll_to(s->view, pos, NULL, GTK_LIST_SCROLL_FOCUS, NULL);
}
static void row_activated(GtkColumnView *view, guint pos, gpointer data) {
    (void)view; AppState *s = data;
    if (!results_current(s)) return;
    g_autoptr(GObject) obj = g_list_model_get_item(G_LIST_MODEL(s->rows), pos);
    const Row *r = obj ? fsearch_result_item_get_row(FSEARCH_RESULT_ITEM(obj)) : NULL;
    if (r && results_current(s)) {
        gboolean mouse = s->activation_source && s->activation_position == pos;
        gboolean reveal = mouse && s->activation_column == 1 && s->config->double_click_path;
        launch_file(s, r->full, reveal, mouse);
    }
}
static gboolean
context_cleanup(gpointer data) {
    AppState *s = data;
    s->context_cleanup_id = 0;
    g_clear_pointer(&s->context_snapshot, g_bytes_unref);
    if (!s->closing) {
        start_pending(s);
        refresh_results(s);
    }
    return G_SOURCE_REMOVE;
}

static void
context_closed(GtkPopover *popover, gpointer data) {
    (void)popover;
    AppState *s = data;
    if (!s->context_open) {
        return;
    }
    s->context_open = FALSE;
    if (s->context_capturing && s->clipboard_cancel) {
        g_cancellable_cancel(s->clipboard_cancel);
    }
    /* The menu may close before its action is emitted. Retain the snapshot
     * until that event has finished dispatching. */
    if (!s->closing && !s->context_cleanup_id) {
        s->context_cleanup_id = g_idle_add(context_cleanup, s);
    }
}

static void
context_snapshot_ready(GObject *source, GAsyncResult *result, gpointer data) {
    (void)source;
    AppState *s = data;
    g_autoptr(GError) error = NULL;
    g_autoptr(GBytes) snapshot = fsearch_clipboard_content_snapshot_finish(result, &error);
    s->context_capturing = FALSE;
    g_clear_object(&s->clipboard_cancel);
    if (s->closing) {
        finish_close(s);
    }
    else if (snapshot && s->context_open && !s->pending_index && !s->pending_search) {
        s->context_snapshot = g_steal_pointer(&snapshot);
        const char *names[] = {"open", "folder", "preview", "properties", "copy", "copy-name", "copy-path", "copy-full-path", "copy-all"};
        for (guint i = 0; i < G_N_ELEMENTS(names); i++) {
            GAction *action = g_action_map_lookup_action(G_ACTION_MAP(s->context_actions), names[i]);
            g_simple_action_set_enabled(G_SIMPLE_ACTION(action), i >= 4 || s->context_count == 1);
        }
        update_actions(s);
    }
    else {
        if (s->context_open) {
            gtk_popover_popdown(s->context);
        }
        if (error && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
            toast(s, error->message);
        }
        update_actions(s);
        start_pending(s);
        refresh_results(s);
    }
    g_application_release(G_APPLICATION(s->app));
}

static void
context_pressed(GtkGestureClick *gesture, gint n, gdouble x, gdouble y, gpointer data) {
    (void)n;
    GtkListItem *item = data;
    GtkWidget *box = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
    GtkWidget *view = gtk_widget_get_ancestor(box, GTK_TYPE_COLUMN_VIEW);
    AppState *s = view ? g_object_get_data(G_OBJECT(view), "state") : NULL;
    guint pos = gtk_list_item_get_position(item);
    if (!s || s->clipboard_cancel || s->context_open || s->context_snapshot || !results_current(s)
        || pos == GTK_INVALID_LIST_POSITION || pos >= s->total) {
        return;
    }
    graphene_point_t from = GRAPHENE_POINT_INIT(x, y), to;
    if (!gtk_widget_compute_point(box, view, &from, &to)) {
        return;
    }
    if (!gtk_selection_model_is_selected(s->selection, pos)) {
        gtk_selection_model_select_item(s->selection, pos, TRUE);
    }
    GdkRectangle rect = {(int)to.x, (int)to.y, 1, 1};
    context_popup(s, &rect);
    gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
}

static void
context_popup(AppState *s, const GdkRectangle *rect) {
    gtk_popover_set_pointing_to(s->context, rect);
    g_autoptr(GtkBitset) selected = gtk_selection_model_get_selection(s->selection);
    g_clear_handle_id(&s->context_cleanup_id, g_source_remove);
    s->context_count = gtk_bitset_get_size(selected);
    s->clipboard_cancel = g_cancellable_new();
    s->context_capturing = TRUE;
    g_application_hold(G_APPLICATION(s->app));
    update_actions(s);
    g_auto(GStrv) actions = g_action_group_list_actions(G_ACTION_GROUP(s->context_actions));
    for (guint i = 0; actions[i]; i++) {
        GAction *action = g_action_map_lookup_action(G_ACTION_MAP(s->context_actions), actions[i]);
        g_simple_action_set_enabled(G_SIMPLE_ACTION(action), FALSE);
    }
    s->context_open = TRUE;
    gtk_popover_popup(s->context);
    fsearch_clipboard_content_snapshot_async(s->store, VIEW_ID, selected,
        s->displayed_generation, &s->events.generation, s->clipboard_cancel, context_snapshot_ready, s);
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
    AppState *s = data;
    if (!s->config->search_as_you_type) request_search(s, TRUE);
    else focus_first_result(s);
}
static void
clipboard_ready(GObject *source, GAsyncResult *result, gpointer data) {
    (void)source;
    AppState *s = data;
    g_autoptr(GError) error = NULL;
    g_autoptr(FsearchClipboardContent) clipboard = fsearch_clipboard_content_collect_finish(result, &error);
    g_clear_object(&s->clipboard_cancel);
    if (s->closing) {
        finish_close(s);
    }
    else {
        if (clipboard) {
            g_autoptr(GdkContentProvider) provider = fsearch_clipboard_content_create_provider(clipboard);
            if (!gdk_clipboard_set_content(gtk_widget_get_clipboard(GTK_WIDGET(s->window)), provider)) {
                toast(s, _("Could not copy to the clipboard."));
            }
        }
        else if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
            toast(s, error ? error->message : _("Could not copy to the clipboard."));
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
    s->clipboard_cancel = g_cancellable_new();
    g_application_hold(G_APPLICATION(s->app));
    update_actions(s);
    gtk_label_set_text(s->status, _("Copying…"));
    fsearch_clipboard_content_collect_async(s->store, VIEW_ID, selected,
        s->displayed_generation, &s->events.generation, files,
        s->clipboard_cancel, clipboard_ready, s);
}
static void
context_action(GSimpleAction *action, GVariant *parameter, gpointer data) {
    (void)parameter;
    AppState *s = data;
    if (!s->context_snapshot || s->closing || s->clipboard_cancel) {
        return;
    }
    const char *name = g_action_get_name(G_ACTION(action));
    if (g_str_equal(name, "open") || g_str_equal(name, "folder") ||
        g_str_equal(name, "preview") || g_str_equal(name, "properties")) {
        if (s->context_count == 1) {
            const char *path = g_bytes_get_data(s->context_snapshot, NULL);
            if (g_str_equal(name, "preview") || g_str_equal(name, "properties"))
                desktop_file_action(s, path, g_str_equal(name, "preview"), TRUE);
            else
                launch_file(s, path, g_str_equal(name, "folder"), FALSE);
        }
        return;
    }
    FsearchClipboardFormat format = FSEARCH_CLIPBOARD_FULL_PATH;
    if (g_str_equal(name, "copy")) {
        format = FSEARCH_CLIPBOARD_FILES;
    }
    else if (g_str_equal(name, "copy-name")) {
        format = FSEARCH_CLIPBOARD_NAME;
    }
    else if (g_str_equal(name, "copy-path")) {
        format = FSEARCH_CLIPBOARD_PATH;
    }
    else if (g_str_equal(name, "copy-all")) {
        format = FSEARCH_CLIPBOARD_ALL;
    }
    s->clipboard_cancel = g_cancellable_new();
    g_application_hold(G_APPLICATION(s->app));
    update_actions(s);
    gtk_label_set_text(s->status, _("Copying…"));
    fsearch_clipboard_content_copy_snapshot_async(s->context_snapshot, format,
        s->clipboard_cancel, clipboard_ready, s);
}

static void action_dispatch(GSimpleAction *action, GVariant *parameter, gpointer data) {
    (void)parameter; AppState *s = data;
    const char *name = g_action_get_name(G_ACTION(action));
    if (g_str_equal(name, "refresh")) { if (!s->indexing) request_index(s); return; }
    if (g_str_equal(name, "focus-search")) { gtk_widget_grab_focus(GTK_WIDGET(s->entry)); gtk_editable_select_region(GTK_EDITABLE(s->entry), 0, -1); return; }
    if (g_str_equal(name, "quit")) { gtk_window_close(s->window); return; }
    if (g_str_equal(name, "focus-results")) { focus_first_result(s); return; }
    if (g_str_equal(name, "search")) { request_search(s, TRUE); return; }
    if (g_str_equal(name, "about")) {
        adw_show_about_dialog(GTK_WIDGET(s->window),
            "application-name", _("FSearch"),
            "application-icon", APP_ID,
            "developer-name", "Christian Boxdörfer",
            "version", PACKAGE_VERSION,
            "website", "https://github.com/cboxdoerfer/fsearch",
            "license-type", GTK_LICENSE_GPL_2_0,
            NULL);
        return;
    }
    if (g_str_equal(name, "reset-columns")) {
        for (guint i = 0; i < N_COLUMNS; i++) gtk_column_view_column_set_fixed_width(s->columns[i], default_widths[i]);
        return;
    }
    if (!results_current(s)) {
        update_actions(s);
        return;
    }
    if (g_str_equal(name, "select-all")) { gtk_selection_model_select_all(GTK_SELECTION_MODEL(s->selection)); return; }
    if (g_str_equal(name, "clear-selection")) { gtk_selection_model_unselect_all(GTK_SELECTION_MODEL(s->selection)); return; }
    if (g_str_equal(name, "invert-selection")) {
        g_autoptr(GtkBitset) selected = gtk_selection_model_get_selection(s->selection);
        g_autoptr(GtkBitset) mask = gtk_bitset_new_range(0, s->total);
        g_autoptr(GtkBitset) inverted = gtk_bitset_copy(mask);
        gtk_bitset_subtract(inverted, selected);
        gtk_selection_model_set_selection(s->selection, inverted, mask);
        return;
    }
    if (g_str_equal(name, "copy-path") || g_str_equal(name, "copy-files")) {
        start_copy(s, g_str_equal(name, "copy-files"));
        return;
    }
    g_autoptr(GObject) obj = one_selected(s);
    const Row *r = obj ? fsearch_result_item_get_row(FSEARCH_RESULT_ITEM(obj)) : NULL;
    if (!r || !results_current(s)) return;
    if (g_str_equal(name, "open")) launch_file(s, r->full, FALSE, FALSE);
    else if (g_str_equal(name, "folder")) launch_file(s, r->full, TRUE, FALSE);
    else if (g_str_equal(name, "preview") || g_str_equal(name, "properties"))
        desktop_file_action(s, r->full, g_str_equal(name, "preview"), TRUE);
}

/* Capture Space before GtkColumnView's native selection binding, only
 * within the result view. Search entry typing and menu keys are unchanged. */
static gboolean
result_desktop_key(GtkEventControllerKey *controller, guint keyval, guint keycode,
                   GdkModifierType modifiers, gpointer data) {
    (void)controller; (void)keycode;
    AppState *s = data;
    if (s->context_open || s->closing) return FALSE;
    modifiers &= gtk_accelerator_get_default_mod_mask();
    const char *name = NULL;
    if (keyval == GDK_KEY_space && modifiers == 0) name = "preview";
    else if ((keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter) && modifiers == GDK_ALT_MASK) name = "properties";
    if (!name) return FALSE;
    /* Don't let Space toggle away a single selection during a pending
     * monitored refresh. Attempt a non-blocking refresh first. */
    g_autoptr(GtkBitset) selected = gtk_selection_model_get_selection(s->selection);
    if (gtk_bitset_get_size(selected) != 1) return FALSE;
    if (!results_current(s)) refresh_results(s);
    if (g_action_group_get_action_enabled(G_ACTION_GROUP(s->app), name))
        g_action_group_activate_action(G_ACTION_GROUP(s->app), name, NULL);
    return TRUE;
}

static void search_option(GSimpleAction *action, GVariant *value, gpointer data) {
    AppState *s = data; gboolean enabled = g_variant_get_boolean(value);
    const char *name = g_action_get_name(G_ACTION(action));
    if (g_str_equal(name, "match-case")) s->match_case = enabled;
    else if (g_str_equal(name, "match-path")) s->match_path = enabled;
    else s->regex = enabled;
    g_simple_action_set_state(action, value); request_search(s, TRUE);
}

static void
apply_interface_config(AppState *s) {
    FsearchConfig *c = s->config;
    adw_style_manager_set_color_scheme(adw_style_manager_get_default(),
        c->enable_dark_theme ? ADW_COLOR_SCHEME_PREFER_DARK : ADW_COLOR_SCHEME_DEFAULT);
    gtk_column_view_set_single_click_activate(s->view, c->single_click_open);
    gtk_widget_set_visible(s->statusbar, c->show_statusbar);
    gtk_widget_set_visible(GTK_WIDGET(s->kind), c->show_filter);
    gtk_widget_set_visible(s->search_button, c->show_search_button);
    gtk_widget_set_visible(GTK_WIDGET(s->scan_status), s->indexing && c->show_indexing_status);
    const char *quit_keys[] = {"<Primary>q", c->exit_on_escape ? "Escape" : NULL, NULL};
    gtk_application_set_accels_for_action(s->app, "app.quit", quit_keys);
}

static void
view_option(GSimpleAction *action, GVariant *value, gpointer data) {
    AppState *s = data;
    const char *name = g_action_get_name(G_ACTION(action));
    bool active = g_variant_get_boolean(value);
    if (g_str_equal(name, "show-statusbar")) s->config->show_statusbar = active;
    else if (g_str_equal(name, "show-filter")) s->config->show_filter = active;
    else if (g_str_equal(name, "show-search-button")) s->config->show_search_button = active;
    g_simple_action_set_state(action, value);
    apply_interface_config(s);
}

static void
populate_filter_dropdown(AppState *s, const char *selected_name) {
    FsearchFilterManager *filters = s->config->filters;
    g_autoptr(GtkStringList) kinds = gtk_string_list_new(NULL);
    guint selected = 0;
    for (guint i = 0; i < fsearch_filter_manager_get_num_filters(filters); i++) {
        g_autoptr(FsearchFilter) filter = fsearch_filter_manager_get_filter(filters, i);
        gtk_string_list_append(kinds, filter->name);
        if (selected_name && g_str_equal(filter->name, selected_name)) selected = i;
    }
    g_signal_handlers_block_by_func(s->kind, dropdown_changed, s);
    gtk_drop_down_set_model(s->kind, G_LIST_MODEL(kinds));
    gtk_drop_down_set_selected(s->kind, g_list_model_get_n_items(G_LIST_MODEL(kinds)) ? selected : GTK_INVALID_LIST_POSITION);
    g_signal_handlers_unblock_by_func(s->kind, dropdown_changed, s);
}

static void install_results_style(GtkWidget *widget) {
    g_autoptr(GtkCssProvider) provider = gtk_css_provider_new();
    gtk_css_provider_load_from_resource(provider, "/io/github/cboxdoerfer/FSearch/fsearch_results.css");
    gtk_style_context_add_provider_for_display(gtk_widget_get_display(widget), GTK_STYLE_PROVIDER(provider), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    gtk_widget_add_css_class(widget, "fsearch-results");
}
static void apply_view_style(AppState *s) {
    if (s->compact) gtk_widget_add_css_class(GTK_WIDGET(s->view), "data-table");
    else gtk_widget_remove_css_class(GTK_WIDGET(s->view), "data-table");
    gtk_column_view_set_show_row_separators(s->view, s->row_separators);
}
static void
preferences_changed(FsearchPreferencesChange change, gpointer data) {
    AppState *s = data;
    FsearchConfig *c = s->config;
    switch (change) {
        case FSEARCH_PREFERENCES_INTERFACE:
            apply_interface_config(s);
            update_actions(s);
            break;
        case FSEARCH_PREFERENCES_SEARCH:
            request_search(s, TRUE);
            break;
        case FSEARCH_PREFERENCES_ROWS:
            results_model_notify_items(s->rows);
            break;
        case FSEARCH_PREFERENCES_COLUMNS:
            s->compact = c->compact_rows;
            s->row_separators = c->show_row_separators;
            s->visible[1] = c->show_path_column;
            s->visible[2] = c->show_type_column;
            s->visible[3] = c->show_size_column;
            s->visible[4] = c->show_modified_column;
            s->visible[5] = c->show_extension_column;
            for (guint i = 1; i < N_COLUMNS; i++) gtk_column_view_column_set_visible(s->columns[i], s->visible[i]);
            apply_view_style(s);
            break;
        case FSEARCH_PREFERENCES_INDEX:
            update_index_scope(s);
            request_index(s);
            break;
        case FSEARCH_PREFERENCES_SAVE_ONLY:
            break;
    }
}

static void
preferences_filters_changed(FsearchFilterManager *filters, gpointer data) {
    AppState *s = data;
    g_autoptr(FsearchFilter) selected = fsearch_filter_manager_get_filter(s->config->filters,
                                                                        gtk_drop_down_get_selected(s->kind));
    fsearch_filter_manager_unref(s->config->filters);
    s->config->filters = fsearch_filter_manager_ref(filters);
    populate_filter_dropdown(s, selected ? selected->name : NULL);
    s->results_valid = FALSE;
    request_search(s, TRUE);
}

static gboolean
preferences_save(gpointer data, GError **error) {
    return save_settings(data, error);
}

static void
preferences_action(GSimpleAction *action, GVariant *param, gpointer data) {
    (void)action; (void)param;
    AppState *s = data;
    static const FsearchPreferencesCallbacks callbacks = {
        .changed = preferences_changed,
        .apply_filters = preferences_filters_changed,
        .save = preferences_save,
    };
    fsearch_application_preferences_present(s->window, s->config, &callbacks, s);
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
static void
add_view_option(AppState *s, const char *name, gboolean active) {
    g_autoptr(GSimpleAction) action = g_simple_action_new_stateful(name, NULL, g_variant_new_boolean(active));
    g_signal_connect(action, "change-state", G_CALLBACK(view_option), s);
    g_action_map_add_action(G_ACTION_MAP(s->app), G_ACTION(action));
}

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
    add_action(s, "search", G_CALLBACK(action_dispatch), NULL);
    add_action(s, "about", G_CALLBACK(action_dispatch), NULL);
    add_action(s, "open", G_CALLBACK(action_dispatch), NULL);
    add_action(s, "folder", G_CALLBACK(action_dispatch), "<Primary>Return");
    add_action(s, "preview", G_CALLBACK(action_dispatch), NULL);
    add_action(s, "properties", G_CALLBACK(action_dispatch), NULL);
    add_action(s, "copy-path", G_CALLBACK(action_dispatch), "<Primary><Shift>c");
    add_action(s, "copy-files", G_CALLBACK(action_dispatch), NULL);
    /* Ctrl+A remains native to GtkColumnView and GtkSearchEntry depending on focus. */
    add_action(s, "select-all", G_CALLBACK(action_dispatch), NULL);
    add_action(s, "clear-selection", G_CALLBACK(action_dispatch), NULL);
    add_action(s, "invert-selection", G_CALLBACK(action_dispatch), NULL);
    add_view_option(s, "show-statusbar", s->config->show_statusbar);
    add_view_option(s, "show-filter", s->config->show_filter);
    add_view_option(s, "show-search-button", s->config->show_search_button);
    add_option(s, "match-case", s->match_case); add_option(s, "match-path", s->match_path); add_option(s, "regex", s->regex);
    s->window = GTK_WINDOW(adw_application_window_new(app));
    gtk_window_set_title(s->window, "FSearch");
    gtk_icon_theme_add_resource_path(gtk_icon_theme_get_for_display(gtk_widget_get_display(GTK_WIDGET(s->window))),
                                     "/io/github/cboxdoerfer/FSearch/icons");
    gtk_window_set_icon_name(s->window, "io.github.cboxdoerfer.FSearch");
    gtk_window_set_default_size(s->window, s->window_width, s->window_height);
    if (s->maximized) gtk_window_maximize(s->window);
    g_signal_connect(s->window, "close-request", G_CALLBACK(close_requested), s);
    g_autoptr(GtkBuilder) builder = gtk_builder_new_from_resource("/io/github/cboxdoerfer/FSearch/fsearch_application_window.ui");
    s->toasts = ADW_TOAST_OVERLAY(gtk_builder_get_object(builder, "toasts"));
    s->search_button = GTK_WIDGET(gtk_builder_get_object(builder, "search_button"));
    s->statusbar = GTK_WIDGET(gtk_builder_get_object(builder, "statusbar"));
    s->entry = GTK_SEARCH_ENTRY(gtk_builder_get_object(builder, "search_entry"));
    s->kind = GTK_DROP_DOWN(gtk_builder_get_object(builder, "filter"));
    s->spinner = GTK_WIDGET(gtk_builder_get_object(builder, "spinner"));
    s->status = GTK_LABEL(gtk_builder_get_object(builder, "status"));
    s->search_icon = GTK_WIDGET(gtk_builder_get_object(builder, "search_icon"));
    s->selection_status = GTK_WIDGET(gtk_builder_get_object(builder, "selection_status"));
    s->selected_folders = GTK_LABEL(gtk_builder_get_object(builder, "selected_folders"));
    s->selected_files = GTK_LABEL(gtk_builder_get_object(builder, "selected_files"));
    s->database_status = GTK_LABEL(gtk_builder_get_object(builder, "database_status"));
    s->database_icon = GTK_WIDGET(gtk_builder_get_object(builder, "database_icon"));
    s->database_spinner = GTK_WIDGET(gtk_builder_get_object(builder, "database_spinner"));
    s->scan_status = GTK_LABEL(gtk_builder_get_object(builder, "scan_status"));
    s->stack = GTK_WIDGET(gtk_builder_get_object(builder, "stack"));
    s->empty = ADW_STATUS_PAGE(gtk_builder_get_object(builder, "empty"));
    GtkWidget *scroll = GTK_WIDGET(gtk_builder_get_object(builder, "scroll"));
    adw_application_window_set_content(ADW_APPLICATION_WINDOW(s->window), GTK_WIDGET(s->toasts));
    populate_filter_dropdown(s, NULL);
    gtk_widget_set_visible(GTK_WIDGET(s->kind), s->config->show_filter);
    s->rows = results_model_new(VIEW_ID, &s->events.generation);
    s->selection = GTK_SELECTION_MODEL(s->rows);
    s->view = GTK_COLUMN_VIEW(gtk_column_view_new(GTK_SELECTION_MODEL(g_object_ref(s->rows))));
    g_object_set_data(G_OBJECT(s->view), "state", s);
    gtk_column_view_set_reorderable(s->view, TRUE);
    gtk_column_view_set_enable_rubberband(s->view, TRUE);
    gtk_column_view_set_single_click_activate(s->view, s->config->single_click_open);
    gtk_column_view_set_show_column_separators(s->view, FALSE);
    /* Native data-table density; scoped neutral content selection. */
    install_results_style(GTK_WIDGET(s->view));
    gtk_column_view_set_tab_behavior(s->view, GTK_LIST_TAB_ITEM);
    apply_view_style(s);
    for (guint i = 0; i < N_COLUMNS; i++) { guint c = s->column_order[i]; add_column(s, c, _(column_titles[c]), s->widths[c], c == 1); }
    gtk_column_view_sort_by_column(s->view, s->columns[s->sort_column], s->descending ? GTK_SORT_DESCENDING : GTK_SORT_ASCENDING);
    g_signal_connect(gtk_column_view_get_sorter(s->view), "changed", G_CALLBACK(sort_changed), s);
    static const GActionEntry context_entries[] = {
        {.name = "open", .activate = context_action},
        {.name = "folder", .activate = context_action},
        {.name = "preview", .activate = context_action},
        {.name = "properties", .activate = context_action},
        {.name = "copy", .activate = context_action},
        {.name = "copy-name", .activate = context_action},
        {.name = "copy-path", .activate = context_action},
        {.name = "copy-full-path", .activate = context_action},
        {.name = "copy-all", .activate = context_action},
    };
    s->context_actions = g_simple_action_group_new();
    g_action_map_add_action_entries(G_ACTION_MAP(s->context_actions), context_entries,
                                    G_N_ELEMENTS(context_entries), s);
    s->context = GTK_POPOVER(gtk_popover_menu_new_from_model(
        G_MENU_MODEL(gtk_builder_get_object(builder, "result_menu"))));
    gtk_widget_insert_action_group(GTK_WIDGET(s->context), "result", G_ACTION_GROUP(s->context_actions));
    gtk_widget_set_parent(GTK_WIDGET(s->context), GTK_WIDGET(s->view));
    g_signal_connect(s->context, "closed", G_CALLBACK(context_closed), s);
    GtkShortcutController *shortcuts = GTK_SHORTCUT_CONTROLLER(gtk_shortcut_controller_new());
    gtk_shortcut_controller_add_shortcut(shortcuts, gtk_shortcut_new(
        gtk_keyval_trigger_new(GDK_KEY_c, GDK_CONTROL_MASK), gtk_named_action_new("app.copy-files")));
    gtk_widget_add_controller(GTK_WIDGET(s->view), GTK_EVENT_CONTROLLER(shortcuts));
    GtkEventController *result_keys = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(result_keys, GTK_PHASE_CAPTURE);
    g_signal_connect(result_keys, "key-pressed", G_CALLBACK(result_desktop_key), s);
    gtk_widget_add_controller(GTK_WIDGET(s->view), result_keys);
    gtk_popover_set_has_arrow(s->context, FALSE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), GTK_WIDGET(s->view));
    gtk_stack_add_named(GTK_STACK(s->stack), scroll, "results");
    gtk_stack_add_named(GTK_STACK(s->stack), GTK_WIDGET(s->empty), "empty");
    apply_interface_config(s);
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
    gtk_window_present(s->window); gtk_widget_grab_focus(GTK_WIDGET(s->entry));
    s->poll_id = g_timeout_add(250, monitor_tick, s);
    s->load_cache = !s->startup_refresh; s->pending_index = TRUE; start_pending(s);
}

int main(int argc, char **argv) {
    setlocale(LC_ALL, "");
    bindtextdomain(GETTEXT_PACKAGE, LOCALEDIR);
    bind_textdomain_codeset(GETTEXT_PACKAGE, "UTF-8");
    textdomain(GETTEXT_PACKAGE);

    g_set_application_name(_("FSearch"));
    g_set_prgname(APP_ID);
    AppState state = {0};
    g_autoptr(GError) settings_error = NULL;
    if (!load_settings(&state, &settings_error)) {
        g_printerr("%s\n", settings_error->message);
        config_free(state.config);
        return 1;
    }
    state.cache = fsearch_database_job_cache_path(state.config);
    AdwApplication *app = adw_application_new(APP_ID, G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(app, "activate", G_CALLBACK(activate), &state);
    int result = g_application_run(G_APPLICATION(app), argc, argv);
    if (state.poll_id) g_source_remove(state.poll_id);
    g_clear_handle_id(&state.activation_source, g_source_remove);
    g_clear_handle_id(&state.context_cleanup_id, g_source_remove);
    g_clear_pointer(&state.context_snapshot, g_bytes_unref);
    g_clear_object(&state.context_actions);
    g_assert_null(state.clipboard_cancel);
    sushi_unsubscribe(&state);
    g_object_unref(app);
    g_clear_object(&state.rows);
    g_clear_object(&state.cancel);
    if (state.store) fsearch_database_index_store_unref(state.store);
    g_free(g_atomic_pointer_exchange(&state.events.progress, NULL));
    g_strfreev(state.roots); config_free(state.config); g_free(state.displayed_term); g_free(state.cache);
    return result;
}
