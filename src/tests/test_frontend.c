/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <glib/gstdio.h>
#include <glib-unix.h>
#include <gio/gunixoutputstream.h>
#include <string.h>
#include <utime.h>
#include <unistd.h>

#include "fsearch_config.h"
#include "fsearch_clipboard_content.h"
#include "fsearch_database_job.h"
#include "fsearch_result_model.h"
#include "fsearch_database_search_view.h"
#include "fsearch_desktop_integration.h"

G_DEFINE_AUTOPTR_CLEANUP_FUNC(FsearchFilterManager, fsearch_filter_manager_unref)
G_DEFINE_AUTOPTR_CLEANUP_FUNC(FsearchFilter, fsearch_filter_unref)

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
    g_autoptr(GtkBitset) mixed = gtk_bitset_new_range(1, 4);
    g_assert_cmpuint(fsearch_result_model_count_selected_folders(mixed, 6, 4, FSEARCH_SORT_DIRECTION_ASCENDING), ==, 3);
    g_assert_cmpuint(fsearch_result_model_count_selected_folders(mixed, 6, 4, FSEARCH_SORT_DIRECTION_DESCENDING), ==, 0);
    g_assert_cmpuint(fsearch_result_model_count_selected_folders(mixed, 10, 0, FSEARCH_SORT_DIRECTION_ASCENDING), ==, 0);
    gtk_bitset_add(mixed, 9);
    g_assert_cmpuint(fsearch_result_model_count_selected_folders(mixed, 6, 4, FSEARCH_SORT_DIRECTION_DESCENDING), ==, 1);
    g_assert_cmpuint(results_model_get_requests(m), ==, 0);
    g_assert_cmpuint(results_model_get_materialized(m), ==, 0);
    g_test_message("Million-item selection: %.2f ms",
            (g_get_monotonic_time() - start) / 1000.0);
    g_object_unref(m);
}
typedef struct {
    GMainLoop *loop;
    FsearchClipboardContent *clipboard;
    GError *error;
} ClipboardTest;

static void
test_clipboard_ready(GObject *source, GAsyncResult *result, gpointer data) {
    (void)source;
    ClipboardTest *test = data;
    test->clipboard = fsearch_clipboard_content_collect_finish(result, &test->error);
    g_main_loop_quit(test->loop);
}

typedef struct {
    GMainLoop *loop;
    GBytes *snapshot;
    GError *error;
} SnapshotTest;

static void
test_snapshot_ready(GObject *source, GAsyncResult *result, gpointer data) {
    (void)source;
    SnapshotTest *test = data;
    test->snapshot = fsearch_clipboard_content_snapshot_finish(result, &test->error);
    g_main_loop_quit(test->loop);
}

static GBytes *
test_snapshot(FsearchDatabaseIndexStore *store, gint *generation, GtkBitset *selection) {
    g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
    SnapshotTest test = {.loop = loop};
    fsearch_clipboard_content_snapshot_async(store, VIEW_ID, selection, *generation, generation,
                                          NULL, test_snapshot_ready, &test);
    g_main_loop_run(loop);
    g_assert_no_error(test.error);
    g_assert_nonnull(test.snapshot);
    return test.snapshot;
}

static void
test_snapshot_copy(GBytes *snapshot, FsearchClipboardFormat format, const char *expected) {
    g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
    ClipboardTest test = {.loop = loop};
    fsearch_clipboard_content_copy_snapshot_async(snapshot, format, NULL, test_clipboard_ready, &test);
    g_main_loop_run(loop);
    g_assert_no_error(test.error);
    g_assert_nonnull(test.clipboard);
    g_assert_cmpuint(fsearch_clipboard_content_get_count(test.clipboard), ==, 2);
    const char *mime = format == FSEARCH_CLIPBOARD_FILES ? "text/uri-list" : "text/plain;charset=utf-8";
    gsize length;
    const void *bytes = g_bytes_get_data((GBytes *)fsearch_clipboard_content_get_data(test.clipboard, mime), &length);
    g_assert_cmpmem(bytes, length, expected, strlen(expected));
    fsearch_clipboard_content_free(test.clipboard);
}

typedef struct {
    GMainLoop *loop;
    GByteArray *received;
    gsize expected_size;
    int read_fd;
    gboolean finished;
} ClipboardTransferTest;

static gboolean
test_clipboard_read(gint fd, GIOCondition condition, gpointer data) {
    ClipboardTransferTest *test = data;
    guint8 buffer[4096];
    g_assert_true(condition & G_IO_IN);
    ssize_t count = read(fd, buffer, sizeof(buffer));
    g_assert_cmpint(count, >, 0);
    g_byte_array_append(test->received, buffer, count);
    g_assert_cmpuint(test->received->len, <=, test->expected_size);
    if (test->received->len == test->expected_size) {
        if (test->finished) {
            g_main_loop_quit(test->loop);
        }
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

static gboolean
test_clipboard_start_reader(gpointer data) {
    ClipboardTransferTest *test = data;
    g_unix_fd_add(test->read_fd, G_IO_IN, test_clipboard_read, test);
    return G_SOURCE_REMOVE;
}

static void
test_clipboard_write_ready(GObject *source, GAsyncResult *result, gpointer data) {
    ClipboardTransferTest *test = data;
    g_autoptr(GError) error = NULL;
    gboolean success = gdk_content_provider_write_mime_type_finish(GDK_CONTENT_PROVIDER(source), result, &error);
    g_assert_no_error(error);
    g_assert_true(success);
    test->finished = TRUE;
    if (test->received->len == test->expected_size) {
        g_main_loop_quit(test->loop);
    }
}

static void
test_clipboard_transfer(FsearchClipboardContent *clipboard, const char *mime_type) {
    g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
    g_autoptr(GByteArray) received = g_byte_array_new();
    g_autoptr(GdkContentProvider) provider = fsearch_clipboard_content_create_provider(clipboard);
    gsize size;
    const void *expected = g_bytes_get_data((GBytes *)fsearch_clipboard_content_get_data(clipboard, mime_type), &size);
    int fds[2];
    g_assert_cmpint(pipe(fds), ==, 0);
    g_autoptr(GOutputStream) stream = g_unix_output_stream_new(fds[1], TRUE);
    ClipboardTransferTest test = {loop, received, size, fds[0], FALSE};

    /* The receiver deliberately starts later on the same main context. A
     * blocking clipboard write prevents the receiver from ever running. */
    gdk_content_provider_write_mime_type_async(provider, mime_type, stream,
        G_PRIORITY_DEFAULT, NULL, test_clipboard_write_ready, &test);
    g_timeout_add(20, test_clipboard_start_reader, &test);
    g_main_loop_run(loop);
    g_assert_cmpmem(received->data, received->len, expected, size);
    close(fds[0]);
}

static void
test_clipboard(FsearchDatabaseIndexStore *store, gint *generation,
               GtkBitset *selected, guint count, const char *first_path) {
    g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
    g_autoptr(GCancellable) cancel = g_cancellable_new();
    ClipboardTest test = {.loop = loop};
    g_autoptr(GBytes) snapshot = test_snapshot(store, generation, selected);
    for (guint files = 0; files <= 1; files++) {
        fsearch_clipboard_content_collect_async(store, VIEW_ID, selected,
            *generation, generation, files, cancel, test_clipboard_ready, &test);
        g_main_loop_run(loop);
        g_assert_no_error(test.error);
        g_assert_nonnull(test.clipboard);
        g_assert_cmpuint(fsearch_clipboard_content_get_count(test.clipboard), ==, count);
        if (files) {
            const GBytes *bytes = fsearch_clipboard_content_get_data(test.clipboard, "text/uri-list");
            gsize len;
            const char *data = g_bytes_get_data((GBytes *)bytes, &len);
            g_autofree char *terminated = g_strndup(data, len);
            g_auto(GStrv) uris = g_uri_list_extract_uris(terminated);
            g_assert_cmpuint(g_strv_length(uris), ==, count);
            g_autofree char *path = g_filename_from_uri(uris[0], NULL, NULL);
            g_assert_cmpstr(path, ==, first_path);
            bytes = fsearch_clipboard_content_get_data(test.clipboard, "x-special/gnome-copied-files");
            data = g_bytes_get_data((GBytes *)bytes, &len);
            g_autofree char *expected = g_strconcat("copy\n", uris[0], "\n", NULL);
            g_assert_true(len >= strlen(expected));
            g_assert_true(memcmp(data, expected, strlen(expected)) == 0);
        }
        else {
            const GBytes *bytes = fsearch_clipboard_content_get_data(test.clipboard, "text/plain;charset=utf-8");
            gsize len;
            const char *data = g_bytes_get_data((GBytes *)bytes, &len);
            g_autofree char *expected = g_strconcat(first_path, "\n", NULL);
            g_assert_true(len >= strlen(expected));
            g_assert_true(memcmp(data, expected, strlen(expected)) == 0);
        }
        if (files) {
            test_clipboard_transfer(test.clipboard, "text/uri-list");
            test_clipboard_transfer(test.clipboard, "x-special/gnome-copied-files");
        }
        else {
            test_clipboard_transfer(test.clipboard, "text/plain;charset=utf-8");
        }
        ClipboardTest from_snapshot = {.loop = loop};
        fsearch_clipboard_content_copy_snapshot_async(snapshot,
            files ? FSEARCH_CLIPBOARD_FILES : FSEARCH_CLIPBOARD_FULL_PATH,
            NULL, test_clipboard_ready, &from_snapshot);
        g_main_loop_run(loop);
        g_assert_no_error(from_snapshot.error);
        g_assert_nonnull(from_snapshot.clipboard);
        g_assert_cmpuint(fsearch_clipboard_content_get_count(from_snapshot.clipboard), ==, count);
        const char *formats[] = {"text/uri-list", "x-special/gnome-copied-files", "text/plain;charset=utf-8"};
        for (guint i = 0; i < G_N_ELEMENTS(formats); i++) {
            const GBytes *direct = fsearch_clipboard_content_get_data(test.clipboard, formats[i]);
            const GBytes *menu = fsearch_clipboard_content_get_data(from_snapshot.clipboard, formats[i]);
            if (direct) {
                g_assert_nonnull(menu);
                g_assert_true(g_bytes_equal(direct, menu));
            }
            else {
                g_assert_null(menu);
            }
        }
        fsearch_clipboard_content_free(from_snapshot.clipboard);
        g_clear_pointer(&test.clipboard, fsearch_clipboard_content_free);
    }
    fsearch_clipboard_content_collect_async(store, VIEW_ID, selected,
        *generation - 1, generation, TRUE, cancel, test_clipboard_ready, &test);
    g_main_loop_run(loop);
    g_assert_null(test.clipboard);
    g_assert_error(test.error, G_IO_ERROR, G_IO_ERROR_BUSY);
    g_clear_error(&test.error);
    g_cancellable_cancel(cancel);
    fsearch_clipboard_content_collect_async(store, VIEW_ID, selected,
        *generation, generation, TRUE, cancel, test_clipboard_ready, &test);
    g_main_loop_run(loop);
    g_assert_null(test.clipboard);
    g_assert_error(test.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    g_clear_error(&test.error);
}

typedef struct {
    FsearchDatabaseIndexStore *store;
    GAsyncQueue *locked;
    GAsyncQueue *release;
} ModelLockTest;

static gpointer
hold_index_lock(gpointer data) {
    ModelLockTest *test = data;
    fsearch_database_index_store_lock(test->store);
    g_async_queue_push(test->locked, GINT_TO_POINTER(1));
    g_async_queue_timeout_pop(test->release, 5 * G_USEC_PER_SEC);
    fsearch_database_index_store_unlock(test->store);
    return NULL;
}

static void
on_result_item_ready(FsearchResultItem *item, gpointer data) {
    guint *notifications = data;
    g_assert_nonnull(fsearch_result_item_get_row(item));
    (*notifications)++;
}

static void
test_index_and_clipboard(void) {
    enum { COUNT = 4105 };
    FsearchDatabaseJobEvents events = {0};
    g_autoptr(GError) error = NULL;
    g_autofree char *tmp = g_dir_make_tmp("fsearch-test-XXXXXX", &error);
    g_assert_no_error(error);
    g_assert_nonnull(tmp);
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
    g_autoptr(FsearchDatabaseIncludeManager) includes = fsearch_database_include_manager_new();
    g_autoptr(FsearchDatabaseExcludeManager) excludes = fsearch_database_exclude_manager_new();
    g_autoptr(FsearchDatabaseInclude) include = fsearch_database_include_new(root, TRUE, TRUE, FALSE, FALSE, 0);
    g_autoptr(FsearchDatabaseExclude) exclusion = fsearch_database_exclude_new(excluded, TRUE,
        FSEARCH_DATABASE_EXCLUDE_TYPE_FIXED, FSEARCH_DATABASE_EXCLUDE_MATCH_SCOPE_FULL_PATH,
        FSEARCH_DATABASE_EXCLUDE_TARGET_FOLDERS);
    fsearch_database_include_manager_add(includes, include);
    fsearch_database_exclude_manager_add(excludes, exclusion);
    g_autoptr(FsearchFilterManager) filters = fsearch_filter_manager_new_with_defaults();
    Job *j = g_new0(Job, 1); j->index = TRUE;
    j->includes = fsearch_database_include_manager_copy(includes);
    j->excludes = fsearch_database_exclude_manager_copy(excludes);
    j->cache = g_strdup(cache); j->events = &events;
    Result *idx = test_job(j);
    g_assert_nonnull(idx->store); g_assert_false(idx->cache_failed);
    g_assert_true(g_file_test(cache, G_FILE_TEST_IS_REGULAR));
    FsearchDatabaseIndexStore *store = fsearch_database_index_store_ref(idx->store);
    result_free(idx);
    j = g_new0(Job, 1); j->store = fsearch_database_index_store_ref(store);
    j->term = g_strdup("needle-"); j->filter_index = 2; j->events = &events;
    j->filters = fsearch_filter_manager_ref(filters);
    j->sort = DATABASE_INDEX_PROPERTY_SIZE; j->direction = FSEARCH_SORT_DIRECTION_DESCENDING;
    Result *search = test_job(j);
    g_assert_cmpuint(search->total, ==, COUNT); g_assert_cmpuint(search->files, ==, COUNT);
    ResultsModel *model = results_model_new(VIEW_ID, &events.generation);
    results_model_reset(model, store, search->total, search->generation);
    result_free(search);
    g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(model)), ==, COUNT);
    g_autoptr(GObject) first = g_list_model_get_item(G_LIST_MODEL(model), 0);
    g_autoptr(GObject) first_again = g_list_model_get_item(G_LIST_MODEL(model), 0);
    g_assert_true(first == first_again);
    g_autoptr(GObject) last = g_list_model_get_item(G_LIST_MODEL(model), COUNT - 1);
    const Row *a = fsearch_result_item_get_row(FSEARCH_RESULT_ITEM(first));
    const Row *b = fsearch_result_item_get_row(FSEARCH_RESULT_ITEM(last));
    g_assert_nonnull(a); g_assert_nonnull(b);
    g_assert_cmpint(a->bytes, ==, COUNT); g_assert_cmpint(b->bytes, ==, 1);
    g_assert_cmpstr(a->name, ==, "needle-4104.txt"); g_assert_cmpint(a->mtime, >, 0);
    g_assert_cmpint(b->mtime, ==, 0);
    g_assert_cmpstr(b->modified, !=, "—");
    g_assert_cmpstr(a->extension, ==, "txt");
    g_assert_nonnull(a->highlights);
    g_assert_nonnull(g_hash_table_lookup(a->highlights, GUINT_TO_POINTER(DATABASE_INDEX_PROPERTY_NAME)));
    gtk_selection_model_select_item(GTK_SELECTION_MODEL(model), 0, TRUE);
    results_model_notify_items(model);
    g_assert_true(gtk_selection_model_is_selected(GTK_SELECTION_MODEL(model), 0));
    guint unchanged_notifications = 0;
    g_signal_connect(first, "ready", G_CALLBACK(on_result_item_ready), &unchanged_notifications);
    /* A monitor event that doesn't change the displayed row or selection
     * must not emit a repaint or invalidate the selection. */
    g_atomic_int_inc(&events.generation);
    g_assert_true(results_model_refresh(model, COUNT, events.generation));
    g_assert_true(a == fsearch_result_item_get_row(FSEARCH_RESULT_ITEM(first)));
    g_assert_cmpuint(unchanged_notifications, ==, 0);
    g_assert_true(gtk_selection_model_is_selected(GTK_SELECTION_MODEL(model), 0));
    gtk_selection_model_unselect_all(GTK_SELECTION_MODEL(model));
    g_autoptr(GAsyncQueue) locked = g_async_queue_new();
    g_autoptr(GAsyncQueue) release = g_async_queue_new();
    ModelLockTest lock_test = {store, locked, release};
    GThread *thread = g_thread_new("index-lock", hold_index_lock, &lock_test);
    g_async_queue_pop(locked);
    g_atomic_int_inc(&events.generation);
    g_assert_false(results_model_refresh(model, COUNT, events.generation));
    g_assert_true(a == fsearch_result_item_get_row(FSEARCH_RESULT_ITEM(first)));
    g_assert_cmpuint(unchanged_notifications, ==, 0);
    /* Restore the synthetic generation so the existing deferred-load test
     * can exercise lock contention without a real change to the view. */
    g_atomic_int_add(&events.generation, -1);
    g_signal_handlers_disconnect_by_func(first, on_result_item_ready, &unchanged_notifications);
    g_autoptr(GObject) deferred = g_list_model_get_item(G_LIST_MODEL(model), 1);
    g_assert_nonnull(deferred);
    g_assert_null(fsearch_result_item_get_row(FSEARCH_RESULT_ITEM(deferred)));
    guint notifications = 0;
    g_signal_connect(deferred, "ready", G_CALLBACK(on_result_item_ready), &notifications);
    g_assert_true(gtk_selection_model_select_item(GTK_SELECTION_MODEL(model), 1, TRUE));
    g_async_queue_push(release, GINT_TO_POINTER(1));
    g_thread_join(thread);
    gint64 deadline = g_get_monotonic_time() + G_USEC_PER_SEC;
    while (!fsearch_result_item_get_row(FSEARCH_RESULT_ITEM(deferred)) && g_get_monotonic_time() < deadline) {
        g_main_context_iteration(NULL, FALSE);
        g_usleep(1000);
    }
    const Row *deferred_row = fsearch_result_item_get_row(FSEARCH_RESULT_ITEM(deferred));
    g_assert_nonnull(deferred_row);
    g_assert_cmpstr(deferred_row->name, ==, "needle-4103.txt");
    g_autoptr(GObject) deferred_again = g_list_model_get_item(G_LIST_MODEL(model), 1);
    g_assert_true(deferred == deferred_again);
    g_assert_cmpuint(notifications, ==, 1);
    g_assert_true(gtk_selection_model_is_selected(GTK_SELECTION_MODEL(model), 1));
    results_model_sync_selection(model);
    g_signal_handlers_disconnect_by_func(deferred, on_result_item_ready, &notifications);
    guint64 requests = results_model_get_requests(model);
    g_assert_true(gtk_selection_model_select_all(GTK_SELECTION_MODEL(model)));
    g_autoptr(GtkBitset) all_results = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(model));
    g_assert_cmpuint(gtk_bitset_get_size(all_results), ==, COUNT);
    g_assert_cmpuint(results_model_get_requests(model), ==, requests);
    g_assert_true(gtk_selection_model_unselect_all(GTK_SELECTION_MODEL(model)));
    g_assert_cmpuint(results_model_get_requests(model), ==, requests);
    test_clipboard(store, &events.generation, all_results, COUNT, a->full);
    g_autoptr(GtkBitset) menu_selection = gtk_bitset_new_empty();
    gtk_bitset_add(menu_selection, 0);
    gtk_bitset_add(menu_selection, COUNT - 1);
    g_autoptr(GBytes) menu_snapshot = test_snapshot(store, &events.generation, menu_selection);
    g_assert_cmpuint(results_model_get_requests(model), ==, requests);
    /* Capture two files immediately, then advance the live generation
     * before the worker completes: the clipboard must still be exact. */
    g_autoptr(GMainLoop) copy_loop = g_main_loop_new(NULL, FALSE);
    ClipboardTest immediate_copy = {.loop = copy_loop};
    fsearch_clipboard_content_collect_async(store, VIEW_ID, menu_selection,
        events.generation, &events.generation, TRUE, NULL, test_clipboard_ready, &immediate_copy);
    g_atomic_int_inc(&events.generation);
    g_main_loop_run(copy_loop);
    g_assert_no_error(immediate_copy.error);
    g_assert_nonnull(immediate_copy.clipboard);
    g_assert_cmpuint(fsearch_clipboard_content_get_count(immediate_copy.clipboard), ==, 2);
    g_autofree char *first_uri = g_filename_to_uri(a->full, NULL, NULL);
    g_autofree char *last_uri = g_filename_to_uri(b->full, NULL, NULL);
    g_autofree char *expected_uris = g_strconcat(first_uri, "\r\n", last_uri, "\r\n", NULL);
    gsize uri_size;
    const char *actual_uris = g_bytes_get_data((GBytes *)fsearch_clipboard_content_get_data(immediate_copy.clipboard, "text/uri-list"), &uri_size);
    g_assert_cmpmem(actual_uris, uri_size, expected_uris, strlen(expected_uris));
    fsearch_clipboard_content_free(immediate_copy.clipboard);
    g_assert_true(results_model_refresh(model, COUNT, events.generation));
    g_assert_true(gtk_selection_model_select_range(GTK_SELECTION_MODEL(model), 0, 2, TRUE));
    j = g_new0(Job, 1);
    j->store = fsearch_database_index_store_ref(store);
    j->term = g_strdup("needle-"); j->filter_index = 2; j->events = &events;
    j->filters = fsearch_filter_manager_ref(filters);
    j->sort_only = TRUE; j->previous_count = COUNT; j->previous_generation = events.generation;
    j->sort = DATABASE_INDEX_PROPERTY_SIZE; j->direction = FSEARCH_SORT_DIRECTION_ASCENDING;
    j->selection = gtk_bitset_new_empty();
    gtk_bitset_add(j->selection, 0); gtk_bitset_add(j->selection, COUNT - 2);
    Result *sorted = test_job(j);
    g_assert_nonnull(sorted->selection);
    g_assert_cmpuint(gtk_bitset_get_size(sorted->selection), ==, 2);
    g_assert_true(gtk_bitset_contains(sorted->selection, COUNT - 1));
    g_assert_true(gtk_bitset_contains(sorted->selection, 1));
    result_free(sorted);
    g_atomic_int_inc(&events.generation);
    /* The menu refers to the original entries even after the view is sorted. */
    g_autofree char *full_paths = g_strjoin("\n", a->full, b->full, NULL);
    g_autofree char *parent_a = g_path_get_dirname(a->full);
    g_autofree char *parent_b = g_path_get_dirname(b->full);
    g_autofree char *parents = g_strjoin("\n", parent_a, parent_b, NULL);
    g_autofree char *uri_a = g_filename_to_uri(a->full, NULL, NULL);
    g_autofree char *uri_b = g_filename_to_uri(b->full, NULL, NULL);
    g_autofree char *uris = g_strconcat(uri_a, "\r\n", uri_b, "\r\n", NULL);
    test_snapshot_copy(menu_snapshot, FSEARCH_CLIPBOARD_FULL_PATH, full_paths);
    test_snapshot_copy(menu_snapshot, FSEARCH_CLIPBOARD_PATH, parents);
    test_snapshot_copy(menu_snapshot, FSEARCH_CLIPBOARD_NAME, "needle-4104.txt\nneedle-0000.txt");
    g_autofree char *all = g_strdup_printf("%s\t%s\t%s\t%s\n%s\t%s\t%s\t%s",
        a->name, a->path, a->size, a->modified, b->name, b->path, b->size, b->modified);
    test_snapshot_copy(menu_snapshot, FSEARCH_CLIPBOARD_ALL, all);
    test_snapshot_copy(menu_snapshot, FSEARCH_CLIPBOARD_FILES, uris);
    g_autoptr(GObject) invalid = g_list_model_get_item(G_LIST_MODEL(model), 2);
    g_assert_nonnull(invalid); g_assert_null(fsearch_result_item_get_row(FSEARCH_RESULT_ITEM(invalid)));
    g_assert_cmpstr(a->name, ==, "needle-4104.txt");
    /* The core now contains the ascending view. Refresh the existing position
     * objects and check that their data changes without a new row identity. */
    g_assert_true(results_model_refresh(model, COUNT, events.generation));
    g_autoptr(GObject) refreshed = g_list_model_get_item(G_LIST_MODEL(model), 0);
    g_assert_true(refreshed == first);
    const Row *new_row = fsearch_result_item_get_row(FSEARCH_RESULT_ITEM(refreshed));
    g_assert_nonnull(new_row);
    g_assert_cmpstr(new_row->name, ==, "needle-0000.txt");
    g_autoptr(GtkBitset) remaining = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(model));
    g_assert_cmpuint(gtk_bitset_get_size(remaining), ==, 2);
    g_assert_true(gtk_bitset_contains(remaining, COUNT - 1));
    g_assert_true(gtk_bitset_contains(remaining, COUNT - 2));

    /* Removing an unselected earlier result shifts the selected positions;
     * putting it back must not add it to the selection. */
    g_autoptr(DynamicArray) removed = darray_new(1);
    fsearch_database_index_store_lock(store);
    FsearchDatabaseSearchView *view = fsearch_database_index_store_get_search_view(store, VIEW_ID);
    darray_add_item(removed, fsearch_database_search_view_get_entry_for_idx(view, 0));
    fsearch_database_search_view_remove(view, removed, NULL, DATABASE_INDEX_PROPERTY_FLAG_ALL, FALSE);
    g_atomic_int_inc(&events.generation);
    fsearch_database_index_store_unlock(store);
    g_assert_true(results_model_refresh(model, COUNT - 1, events.generation));
    g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(model)), ==, COUNT - 1);
    g_assert_null(g_list_model_get_item(G_LIST_MODEL(model), COUNT - 1));
    g_autoptr(GtkBitset) shifted = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(model));
    g_assert_cmpuint(gtk_bitset_get_size(shifted), ==, 2);
    g_assert_true(gtk_bitset_contains(shifted, COUNT - 2));
    g_assert_true(gtk_bitset_contains(shifted, COUNT - 3));
    fsearch_database_index_store_lock(store);
    fsearch_database_search_view_add(view, removed, NULL, DATABASE_INDEX_PROPERTY_FLAG_ALL);
    g_atomic_int_inc(&events.generation);
    fsearch_database_index_store_unlock(store);
    g_assert_true(results_model_refresh(model, COUNT, events.generation));
    g_autoptr(GtkBitset) restored = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(model));
    g_assert_cmpuint(gtk_bitset_get_size(restored), ==, 2);
    g_assert_true(gtk_bitset_contains(restored, COUNT - 1));
    g_assert_true(gtk_bitset_contains(restored, COUNT - 2));
    /* Metadata reordering removes/reinserts the same selected identity. */
    g_autoptr(DynamicArray) updated = darray_new(1);
    fsearch_database_index_store_lock(store);
    darray_add_item(updated, fsearch_database_search_view_get_entry_for_idx(view, COUNT - 1));
    fsearch_database_search_view_remove(view, updated, NULL, DATABASE_INDEX_PROPERTY_FLAG_SIZE, FALSE);
    fsearch_database_search_view_add(view, updated, NULL, DATABASE_INDEX_PROPERTY_FLAG_SIZE);
    g_atomic_int_inc(&events.generation);
    fsearch_database_index_store_unlock(store);
    g_assert_true(results_model_refresh(model, COUNT, events.generation));
    g_assert_true(gtk_selection_model_is_selected(GTK_SELECTION_MODEL(model), COUNT - 1));
    g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(model)), ==, COUNT);
    g_autoptr(GObject) grown = g_list_model_get_item(G_LIST_MODEL(model), COUNT - 1);
    g_assert_nonnull(grown);
    g_assert_true(grown != last);
    results_model_reset(model, NULL, 0, 0);
    g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(model)), ==, 0);
    g_assert_null(g_list_model_get_item(G_LIST_MODEL(model), 0));
    g_object_unref(model); fsearch_database_index_store_unref(store);
    j = g_new0(Job, 1); j->index = TRUE;
    j->includes = fsearch_database_include_manager_copy(includes);
    j->excludes = fsearch_database_exclude_manager_copy(excludes);
    j->cache = g_strdup(cache); j->load_cache = TRUE; j->events = &events;
    idx = test_job(j); g_assert_true(idx->loaded); g_assert_nonnull(idx->store);
    j = g_new0(Job, 1); j->store = fsearch_database_index_store_ref(idx->store);
    j->term = g_strdup("needle-"); j->filter_index = 6; j->events = &events;
    j->filters = fsearch_filter_manager_ref(filters);
    j->sort = DATABASE_INDEX_PROPERTY_NAME; j->direction = FSEARCH_SORT_DIRECTION_ASCENDING;
    search = test_job(j); g_assert_cmpuint(search->total, ==, COUNT); result_free(search);
    j = g_new0(Job, 1);
    j->index = TRUE;
    j->empty_index = TRUE;
    j->store = g_steal_pointer(&idx->store);
    j->events = &events;
    result_free(idx);
    idx = test_job(j);
    g_assert_null(idx->store);
    g_assert_cmpuint(idx->database_total, ==, 0);
    result_free(idx);
    g_free(g_atomic_pointer_exchange(&events.progress, NULL));
    for (guint i = 0; i < COUNT; i++) {
        g_autofree char *name = g_strdup_printf("needle-%04u.txt", i);
        g_autofree char *path = g_build_filename(root, name, NULL); g_remove(path);
    }
    g_remove(excluded_file); g_rmdir(excluded);
    FsearchConfig *config = g_new0(FsearchConfig, 1);
    config_load_default(config);
    g_set_object(&config->includes, includes);
    g_set_object(&config->excludes, excludes);
    g_autofree char *old_cache = fsearch_database_job_cache_path(config);
    fsearch_database_exclude_manager_remove(excludes, exclusion);
    g_autofree char *new_cache = fsearch_database_job_cache_path(config);
    g_assert_cmpint(g_strcmp0(old_cache, new_cache), !=, 0);
    g_autofree char *conf_path = g_build_filename(tmp, "fsearch.conf", NULL);
    fsearch_database_exclude_manager_add(excludes, exclusion);
    g_autoptr(FsearchDatabaseInclude) offline = fsearch_database_include_new("/not-mounted", FALSE, FALSE, TRUE, TRUE, G_GINT64_CONSTANT(4294967297));
    fsearch_database_include_manager_add(includes, offline);
    g_autoptr(FsearchDatabaseExclude) wildcard = fsearch_database_exclude_new("*.tmp", TRUE,
        FSEARCH_DATABASE_EXCLUDE_TYPE_WILDCARD, FSEARCH_DATABASE_EXCLUDE_MATCH_SCOPE_BASENAME,
        FSEARCH_DATABASE_EXCLUDE_TARGET_FILES);
    fsearch_database_exclude_manager_add(excludes, wildcard);
    config->auto_match_case = FALSE;
    g_assert_true(config_save_to_file(config, conf_path));
    FsearchConfig *loaded = g_new0(FsearchConfig, 1);
    g_assert_true(config_load_from_file(loaded, conf_path));
    g_assert_true(fsearch_database_include_manager_equal(config->includes, loaded->includes));
    g_assert_true(fsearch_database_exclude_manager_equal(config->excludes, loaded->excludes));
    g_assert_false(loaded->auto_match_case);
    config_free(loaded);
    fsearch_filter_manager_unref(config->filters);
    config->filters = fsearch_filter_manager_new();
    g_assert_true(config_save_to_file(config, conf_path));
    loaded = g_new0(FsearchConfig, 1);
    g_assert_true(config_load_from_file(loaded, conf_path));
    g_assert_cmpuint(fsearch_filter_manager_get_num_filters(loaded->filters), ==, 0);
    config_free(loaded);
    config_free(config);
    g_remove(conf_path);
    g_remove(cache); g_rmdir(root); g_rmdir(tmp);

}

static void
test_desktop_integration(void) {
    const char *path = "/tmp/Sushi preview #1 – é.png";
    g_autoptr(GFile) file = g_file_new_for_path(path);
    g_autofree char *uri = g_file_get_uri(file);
    g_assert_nonnull(strstr(uri, "%20"));
    g_assert_nonnull(strstr(uri, "%23"));
    g_autoptr(GFile) from_uri = g_file_new_for_uri(uri);
    g_assert_true(g_file_equal(file, from_uri));

    g_autoptr(GVariant) modern = fsearch_sushi_preview_parameters(uri, "wayland:handle", "token", FALSE, TRUE);
    g_autoptr(GVariant) legacy = fsearch_sushi_preview_parameters(uri, "x11:123", NULL, TRUE, TRUE);
    g_autoptr(GVariant) properties = fsearch_file_manager_properties_parameters(uri, NULL);
    const char *preview_uri, *parent, *token;
    gboolean toggle = FALSE;
    g_assert_true(g_variant_is_of_type(modern, G_VARIANT_TYPE("(ssbs)")));
    g_variant_get(modern, "(&s&sb&s)", &preview_uri, &parent, &toggle, &token);
    g_assert_cmpstr(preview_uri, ==, uri);
    g_assert_cmpstr(parent, ==, "wayland:handle");
    g_assert_cmpstr(token, ==, "token");
    g_assert_true(toggle);
    g_assert_true(g_variant_is_of_type(legacy, G_VARIANT_TYPE("(ssb)")));
    g_variant_get(legacy, "(&s&sb)", &preview_uri, &parent, &toggle);
    g_assert_cmpstr(preview_uri, ==, uri);
    g_assert_cmpstr(parent, ==, "x11:123");
    g_assert_true(toggle);
    g_autoptr(GVariant) modern_update = fsearch_sushi_preview_parameters(uri, "wayland:handle", NULL, FALSE, FALSE);
    g_autoptr(GVariant) legacy_update = fsearch_sushi_preview_parameters(uri, "x11:123", NULL, TRUE, FALSE);
    g_variant_get(modern_update, "(&s&sb&s)", &preview_uri, &parent, &toggle, &token);
    g_assert_cmpstr(preview_uri, ==, uri);
    g_assert_cmpstr(parent, ==, "wayland:handle");
    g_assert_cmpstr(token, ==, "");
    g_assert_false(toggle);
    g_variant_get(legacy_update, "(&s&sb)", &preview_uri, &parent, &toggle);
    g_assert_cmpstr(preview_uri, ==, uri);
    g_assert_cmpstr(parent, ==, "x11:123");
    g_assert_false(toggle);

    g_autoptr(GVariant) ours = g_variant_new_parsed("{'ParentHandle': <'wayland:handle'>, 'Visible': <true>}");
    g_autoptr(GVariant) other = g_variant_new_parsed("{'ParentHandle': <'wayland:other'>}");
    g_autoptr(GVariant) closed = g_variant_new_parsed("{'Visible': <false>}");
    g_autoptr(GVariant) generic = g_variant_new_parsed("{'ParentHandle': <'x11:0'>}");
    g_autoptr(GVariant) visible = g_variant_new_parsed("{'Visible': <true>}");
    g_assert_true(fsearch_sushi_preview_active(ours, "wayland:handle", FALSE));
    g_assert_false(fsearch_sushi_preview_active(ours, NULL, FALSE));
    g_assert_false(fsearch_sushi_preview_active(other, "wayland:handle", TRUE));
    g_assert_false(fsearch_sushi_preview_active(closed, "wayland:handle", TRUE));
    g_assert_false(fsearch_sushi_preview_active(generic, "x11:0", FALSE));
    g_assert_true(fsearch_sushi_preview_active(visible, "wayland:handle", TRUE));
    g_assert_false(fsearch_sushi_preview_active(visible, "wayland:handle", FALSE));
    g_assert_true(g_variant_is_of_type(properties, G_VARIANT_TYPE("(ass)")));
    g_auto(GStrv) property_uris = NULL;
    g_variant_get(properties, "(^as&s)", &property_uris, &token);
    g_assert_cmpuint(g_strv_length(property_uris), ==, 1);
    g_assert_cmpstr(property_uris[0], ==, uri);
    g_assert_cmpstr(token, ==, "");
}

int
main(int argc, char **argv) {
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/frontend/selection", test_selection);
    g_test_add_func("/frontend/desktop-integration", test_desktop_integration);
    g_test_add_func("/frontend/index-and-clipboard", test_index_and_clipboard);
    return g_test_run();
}
