/* SPDX-License-Identifier: GPL-2.0-or-later */
#define G_LOG_DOMAIN "fsearch-clipboard"
#include "fsearch_clipboard_content.h"
#include "fsearch_database_search_view.h"
#include "fsearch_database_entry.h"
#include <glib/gi18n.h>
#include <string.h>

#define MIME_URI_LIST "text/uri-list"
#define MIME_COPIED_FILES "x-special/gnome-copied-files"
#define MIME_TEXT "text/plain;charset=utf-8"

struct FsearchClipboardContent {
    GBytes *uris;
    GBytes *copied;
    GBytes *text;
    guint64 count;
};

typedef struct {
    FsearchDatabaseIndexStore *store;
    GtkBitset *selection;
    guint view_id;
    gint generation;
    gint *live_generation;
    gboolean files;
    GBytes *snapshot;
} ClipboardRequest;

static void
request_free(gpointer data) {
    ClipboardRequest *request = data;
    g_clear_pointer(&request->snapshot, g_bytes_unref);
    gtk_bitset_unref(request->selection);
    fsearch_database_index_store_unref(request->store);
    g_free(request);
}

void
fsearch_clipboard_content_free(FsearchClipboardContent *clipboard) {
    if (!clipboard) {
        return;
    }
    g_clear_pointer(&clipboard->uris, g_bytes_unref);
    g_clear_pointer(&clipboard->copied, g_bytes_unref);
    g_clear_pointer(&clipboard->text, g_bytes_unref);
    g_free(clipboard);
}

typedef struct {
    const GtkBitset *selection;
    GString *snapshot;
    GString *path;
    GCancellable *cancellable;
    GError **error;
    guint64 count;
} SnapshotCollector;

static bool
append_snapshot_entry(FsearchDatabaseEntry *entry, uint32_t position, gpointer data) {
    SnapshotCollector *collector = data;
    if (!gtk_bitset_contains(collector->selection, position)) return true;
    if (g_cancellable_set_error_if_cancelled(collector->cancellable, collector->error)) return false;
    if (!entry) {
        g_set_error_literal(collector->error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                            _("A selected item is no longer available."));
        return false;
    }
    GString *snapshot = collector->snapshot;
    db_entry_append_full_path(entry, snapshot);
    g_string_append_c(snapshot, '\0');
    if (collector->path) {
        GString *path = collector->path;
        g_string_truncate(path, 0);
        db_entry_append_path(entry, path);
        g_string_append_len(snapshot, path->str, path->len + 1);
        const char *name = db_entry_get_name_raw_for_display(entry);
        gsize name_len = db_entry_get_name_len(entry);
        g_string_append_len(snapshot, name, name_len ? name_len : 1);
        g_string_append_c(snapshot, '\0');
        g_string_append_printf(snapshot, "%" G_GINT64_FORMAT, (gint64)db_entry_get_size(entry));
        g_string_append_c(snapshot, '\0');
        g_string_append_printf(snapshot, "%" G_GINT64_FORMAT, (gint64)db_entry_get_mtime(entry));
        g_string_append_c(snapshot, '\0');
    }
    collector->count++;
    return true;
}

/* Capture a consistent selection under the store lock. For large, dense
 * selections walk the sorted chunks once instead of looking up each row
 * from the beginning of the chunk array. */
static GBytes *
collect_snapshot_locked(ClipboardRequest *request, gboolean include_details,
                        GCancellable *cancellable, GError **error) {
    if (g_cancellable_set_error_if_cancelled(cancellable, error)) return NULL;
    if (request->generation != g_atomic_int_get(request->live_generation)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY, _("The selection has changed."));
        return NULL;
    }
    g_autoptr(GString) snapshot = g_string_new(NULL);
    g_autoptr(GString) path = include_details ? g_string_new(NULL) : NULL;
    FsearchDatabaseSearchView *view = fsearch_database_index_store_get_search_view(request->store, request->view_id);
    guint64 count = gtk_bitset_get_size(request->selection);
    if (!view) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, _("A selected item is no longer available."));
        return NULL;
    }
    g_autoptr(FsearchDatabaseSearchInfo) info = fsearch_database_search_view_get_info(view);
    guint total = fsearch_database_search_info_get_num_entries(info);
    if (count && gtk_bitset_get_maximum(request->selection) >= total) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, _("A selected item is no longer available."));
        return NULL;
    }
    SnapshotCollector collector = {request->selection, snapshot, path, cancellable, error, 0};
    if (count > 1024 && count >= total / 64) {
        if (!fsearch_database_search_view_foreach_entry(view, append_snapshot_entry, &collector)) return NULL;
    }
    else {
        GtkBitsetIter iter;
        guint position;
        for (gboolean more = gtk_bitset_iter_init_first(&iter, request->selection, &position);
             more; more = gtk_bitset_iter_next(&iter, &position)) {
            FsearchDatabaseEntry *entry = fsearch_database_search_view_get_entry_for_idx(view, position);
            if (!append_snapshot_entry(entry, position, &collector)) return NULL;
        }
    }
    if (collector.count != count) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, _("A selected item is no longer available."));
        return NULL;
    }
    return g_string_free_to_bytes(g_steal_pointer(&snapshot));
}

static GBytes *
collect_snapshot(ClipboardRequest *request, gboolean include_details,
                 GCancellable *cancellable, GError **error) {
    if (request->snapshot) return g_bytes_ref(request->snapshot);
    g_autoptr(GMutexLocker) lock = fsearch_database_index_store_get_locker(request->store);
    return collect_snapshot_locked(request, include_details, cancellable, error);
}

/* Encode after releasing the store lock, so live updates cannot invalidate
 * a copy that has already captured its selection. */
static FsearchClipboardContent *
serialize_snapshot(GBytes *snapshot,
                   gboolean include_details,
                   FsearchClipboardFormat format,
                   GCancellable *cancellable,
                   GError **error) {
    gboolean files = format == FSEARCH_CLIPBOARD_FILES;
    g_autoptr(GString) uris = files ? g_string_new(NULL) : NULL;
    g_autoptr(GString) copied = files ? g_string_new("copy") : NULL;
    g_autoptr(GString) text = files ? NULL : g_string_new(NULL);
    gsize length;
    const char *cursor = g_bytes_get_data(snapshot, &length);
    guint64 count = 0;
    guint fields_per_entry = include_details ? 5 : 1;
    guint field = format == FSEARCH_CLIPBOARD_PATH ? 1 : format == FSEARCH_CLIPBOARD_NAME ? 2 : 0;
    g_assert(field < fields_per_entry);
    g_assert(format != FSEARCH_CLIPBOARD_ALL || include_details);

    while (length) {
        if (g_cancellable_set_error_if_cancelled(cancellable, error)) {
            return NULL;
        }
        const char *fields[5];
        for (guint i = 0; i < fields_per_entry; i++) {
            const char *end = memchr(cursor, '\0', length);
            if (!end) {
                g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, _("Invalid clipboard selection."));
                return NULL;
            }
            fields[i] = cursor;
            length -= end - cursor + 1;
            cursor = end + 1;
        }
        if (files) {
            g_autofree char *uri = g_filename_to_uri(fields[0], NULL, error);
            if (!uri) {
                return NULL;
            }
            g_string_append(uris, uri);
            g_string_append(uris, "\r\n");
            g_string_append_c(copied, '\n');
            g_string_append(copied, uri);
        }
        else {
            if (count) {
                g_string_append_c(text, '\n');
            }
            if (format == FSEARCH_CLIPBOARD_ALL) {
                g_autofree char *name = g_filename_display_name(fields[2]);
                g_autofree char *path = g_filename_display_name(fields[1]);
                gint64 bytes = g_ascii_strtoll(fields[3], NULL, 10);
                g_autofree char *size = (bytes >= 0) ? g_format_size((guint64)bytes) : g_strdup("—");
                g_autoptr(GDateTime) dt = g_date_time_new_from_unix_local(g_ascii_strtoll(fields[4], NULL, 10));
                g_autofree char *modified = dt ? g_date_time_format(dt, "%Y-%m-%d, %H:%M") : g_strdup("—");
                g_string_append_printf(text, "%s\t%s\t%s\t%s", name, path, size, modified);
            }
            else {
                g_autofree char *display = g_filename_display_name(fields[field]);
                g_string_append(text, display);
            }
        }
        count++;
    }
    if (g_cancellable_set_error_if_cancelled(cancellable, error)) {
        return NULL;
    }

    FsearchClipboardContent *result = g_new0(FsearchClipboardContent, 1);
    result->count = count;
    if (files) {
        result->uris = g_string_free_to_bytes(g_steal_pointer(&uris));
        result->copied = g_string_free_to_bytes(g_steal_pointer(&copied));
    }
    else {
        result->text = g_string_free_to_bytes(g_steal_pointer(&text));
    }
    return result;
}

static void
collect_worker(GTask *task, gpointer source, gpointer task_data, GCancellable *cancellable) {
    (void)source;
    ClipboardRequest *request = task_data;
    g_autoptr(GError) error = NULL;
    g_autoptr(GBytes) snapshot = collect_snapshot(request, FALSE, cancellable, &error);
    if (!snapshot) {
        g_task_return_error(task, g_steal_pointer(&error));
        return;
    }
    FsearchClipboardFormat format = request->files ? FSEARCH_CLIPBOARD_FILES : FSEARCH_CLIPBOARD_FULL_PATH;
    FsearchClipboardContent *result = serialize_snapshot(snapshot, FALSE, format, cancellable, &error);
    if (result) {
        g_task_return_pointer(task, result, (GDestroyNotify)fsearch_clipboard_content_free);
    }
    else {
        g_task_return_error(task, g_steal_pointer(&error));
    }
}

static void
snapshot_worker(GTask *task, gpointer source, gpointer task_data, GCancellable *cancellable) {
    (void)source;
    g_autoptr(GError) error = NULL;
    GBytes *snapshot = collect_snapshot(task_data, TRUE, cancellable, &error);
    if (snapshot) {
        g_task_return_pointer(task, snapshot, (GDestroyNotify)g_bytes_unref);
    }
    else {
        g_task_return_error(task, g_steal_pointer(&error));
    }
}

static void
clipboard_request_async(FsearchDatabaseIndexStore *store,
                        guint view_id,
                        const GtkBitset *selection,
                        gint generation,
                        gint *live_generation,
                        gboolean files,
                        GCancellable *cancellable,
                        GAsyncReadyCallback callback,
                        gpointer user_data,
                        GTaskThreadFunc worker) {
    g_autoptr(GTask) task = g_task_new(NULL, cancellable, callback, user_data);
    ClipboardRequest *request = g_new0(ClipboardRequest, 1);
    request->store = fsearch_database_index_store_ref(store);
    request->selection = gtk_bitset_copy(selection);
    request->view_id = view_id;
    request->generation = generation;
    request->live_generation = live_generation;
    request->files = files;
    g_task_set_task_data(task, request, request_free);
    g_task_set_return_on_cancel(task, FALSE);
    /* For ordinary single/multi-file copies, capture paths immediately if
     * the mutex is free. A later monitor event cannot invalidate that copy.
     * Never wait on the GTK thread; large collections stay on the worker. */
    if (gtk_bitset_get_size(selection) <= 128 && fsearch_database_index_store_trylock(store)) {
        g_autoptr(GError) error = NULL;
        request->snapshot = collect_snapshot_locked(request, worker == snapshot_worker, cancellable, &error);
        fsearch_database_index_store_unlock(store);
        if (!request->snapshot) {
            g_task_return_error(task, g_steal_pointer(&error));
            return;
        }
    }
    g_task_run_in_thread(task, worker);
}

void
fsearch_clipboard_content_snapshot_async(FsearchDatabaseIndexStore *store,
                                     guint view_id,
                                     const GtkBitset *selection,
                                     gint generation,
                                     gint *live_generation,
                                     GCancellable *cancellable,
                                     GAsyncReadyCallback callback,
                                     gpointer user_data) {
    clipboard_request_async(store, view_id, selection, generation, live_generation,
                            FALSE, cancellable, callback, user_data, snapshot_worker);
}

GBytes *
fsearch_clipboard_content_snapshot_finish(GAsyncResult *result, GError **error) {
    return g_task_propagate_pointer(G_TASK(result), error);
}

typedef struct {
    GBytes *snapshot;
    FsearchClipboardFormat format;
} SnapshotRequest;

static void
snapshot_request_free(gpointer data) {
    SnapshotRequest *request = data;
    g_bytes_unref(request->snapshot);
    g_free(request);
}

static void
copy_snapshot_worker(GTask *task, gpointer source, gpointer task_data, GCancellable *cancellable) {
    (void)source;
    SnapshotRequest *request = task_data;
    g_autoptr(GError) error = NULL;
    FsearchClipboardContent *result = serialize_snapshot(request->snapshot, TRUE, request->format,
                                                        cancellable, &error);
    if (result) {
        g_task_return_pointer(task, result, (GDestroyNotify)fsearch_clipboard_content_free);
    }
    else {
        g_task_return_error(task, g_steal_pointer(&error));
    }
}

void
fsearch_clipboard_content_copy_snapshot_async(GBytes *snapshot,
                                          FsearchClipboardFormat format,
                                          GCancellable *cancellable,
                                          GAsyncReadyCallback callback,
                                          gpointer user_data) {
    g_autoptr(GTask) task = g_task_new(NULL, cancellable, callback, user_data);
    SnapshotRequest *request = g_new0(SnapshotRequest, 1);
    request->snapshot = g_bytes_ref(snapshot);
    request->format = format;
    g_task_set_task_data(task, request, snapshot_request_free);
    g_task_set_return_on_cancel(task, FALSE);
    g_task_run_in_thread(task, copy_snapshot_worker);
}

void
fsearch_clipboard_content_collect_async(FsearchDatabaseIndexStore *store,
                                    guint view_id,
                                    const GtkBitset *selection,
                                    gint generation,
                                    gint *live_generation,
                                    gboolean files,
                                    GCancellable *cancellable,
                                    GAsyncReadyCallback callback,
                                    gpointer user_data) {
    clipboard_request_async(store, view_id, selection, generation, live_generation,
                            files, cancellable, callback, user_data, collect_worker);
}

FsearchClipboardContent *
fsearch_clipboard_content_collect_finish(GAsyncResult *result, GError **error) {
    return g_task_propagate_pointer(G_TASK(result), error);
}

const GBytes *
fsearch_clipboard_content_get_data(FsearchClipboardContent *clipboard, const char *mime_type) {
    if (g_str_equal(mime_type, MIME_URI_LIST)) {
        return clipboard->uris;
    }
    if (g_str_equal(mime_type, MIME_COPIED_FILES)) {
        return clipboard->copied;
    }
    if (g_str_equal(mime_type, MIME_TEXT)) {
        return clipboard->text;
    }
    return NULL;
}

guint64
fsearch_clipboard_content_get_count(FsearchClipboardContent *clipboard) {
    return clipboard->count;
}

typedef struct {
    GdkContentProvider parent_instance;
    const char *mime_type;
    GBytes *bytes;
} FsearchClipboardProvider;

typedef struct {
    GdkContentProviderClass parent_class;
} FsearchClipboardProviderClass;

G_DEFINE_TYPE(FsearchClipboardProvider, fsearch_clipboard_provider, GDK_TYPE_CONTENT_PROVIDER)

static GdkContentFormats *
clipboard_provider_ref_formats(GdkContentProvider *provider) {
    FsearchClipboardProvider *self = (FsearchClipboardProvider *)provider;
    return gdk_content_formats_new(&self->mime_type, 1);
}

static void
clipboard_provider_write_worker(GTask *task, gpointer source_object,
                                gpointer task_data, GCancellable *cancellable) {
    FsearchClipboardProvider *self = source_object;
    GOutputStream *stream = task_data;
    gsize size;
    const guint8 *data = g_bytes_get_data(self->bytes, &size);
    g_autoptr(GError) error = NULL;

    /* A Wayland clipboard stream can wrap a blocking pipe. Keep writes off
     * the GTK thread and check cancellation between pipe-sized chunks. */
    while (size > 0) {
        gsize count = MIN(size, (gsize)4096);
        if (!g_output_stream_write_all(stream, data, count, NULL, cancellable, &error)) {
            g_task_return_error(task, g_steal_pointer(&error));
            return;
        }
        data += count;
        size -= count;
    }
    g_task_return_boolean(task, TRUE);
}

static void
clipboard_provider_write_mime_type_async(GdkContentProvider *provider,
                                         const char *mime_type,
                                         GOutputStream *stream,
                                         int io_priority,
                                         GCancellable *cancellable,
                                         GAsyncReadyCallback callback,
                                         gpointer user_data) {
    FsearchClipboardProvider *self = (FsearchClipboardProvider *)provider;
    g_autoptr(GTask) task = g_task_new(provider, cancellable, callback, user_data);
    g_task_set_priority(task, io_priority);
    if (!g_str_equal(self->mime_type, mime_type)) {
        g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                                "Unsupported clipboard format: %s", mime_type);
        return;
    }
    g_task_set_task_data(task, g_object_ref(stream), g_object_unref);
    g_task_run_in_thread(task, clipboard_provider_write_worker);
}

static gboolean
clipboard_provider_write_mime_type_finish(GdkContentProvider *provider,
                                          GAsyncResult *result, GError **error) {
    g_return_val_if_fail(g_task_is_valid(result, provider), FALSE);
    return g_task_propagate_boolean(G_TASK(result), error);
}

static void
clipboard_provider_finalize(GObject *object) {
    FsearchClipboardProvider *self = (FsearchClipboardProvider *)object;
    g_clear_pointer(&self->bytes, g_bytes_unref);
    G_OBJECT_CLASS(fsearch_clipboard_provider_parent_class)->finalize(object);
}

static void
fsearch_clipboard_provider_class_init(FsearchClipboardProviderClass *klass) {
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    GdkContentProviderClass *provider_class = GDK_CONTENT_PROVIDER_CLASS(klass);
    object_class->finalize = clipboard_provider_finalize;
    provider_class->ref_formats = clipboard_provider_ref_formats;
    provider_class->ref_storable_formats = clipboard_provider_ref_formats;
    provider_class->write_mime_type_async = clipboard_provider_write_mime_type_async;
    provider_class->write_mime_type_finish = clipboard_provider_write_mime_type_finish;
}

static void
fsearch_clipboard_provider_init(FsearchClipboardProvider *self) {
    (void)self;
}

static GdkContentProvider *
clipboard_provider_new(const char *mime_type, GBytes *bytes) {
    FsearchClipboardProvider *self = g_object_new(fsearch_clipboard_provider_get_type(), NULL);
    self->mime_type = mime_type;
    self->bytes = g_bytes_ref(bytes);
    return GDK_CONTENT_PROVIDER(self);
}

GdkContentProvider *
fsearch_clipboard_content_create_provider(FsearchClipboardContent *clipboard) {
    if (clipboard->text) {
        return clipboard_provider_new(MIME_TEXT, clipboard->text);
    }
    GdkContentProvider *providers[] = {
        clipboard_provider_new(MIME_URI_LIST, clipboard->uris),
        clipboard_provider_new(MIME_COPIED_FILES, clipboard->copied),
    };
    return gdk_content_provider_new_union(providers, G_N_ELEMENTS(providers));
}
