/* SPDX-License-Identifier: GPL-2.0-or-later */
#define G_LOG_DOMAIN "fsearch-clipboard"
#include "fsearch_gtk4_clipboard.h"

#define MIME_URI_LIST "text/uri-list"
#define MIME_COPIED_FILES "x-special/gnome-copied-files"
#define MIME_TEXT "text/plain;charset=utf-8"

struct FsearchGtk4Clipboard {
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
} ClipboardRequest;

static void
request_free(gpointer data) {
    ClipboardRequest *request = data;
    gtk_bitset_unref(request->selection);
    fsearch_database_index_store_unref(request->store);
    g_free(request);
}

void
fsearch_gtk4_clipboard_free(FsearchGtk4Clipboard *clipboard) {
    if (!clipboard) {
        return;
    }
    g_clear_pointer(&clipboard->uris, g_bytes_unref);
    g_clear_pointer(&clipboard->copied, g_bytes_unref);
    g_clear_pointer(&clipboard->text, g_bytes_unref);
    g_free(clipboard);
}

/* This code is also exercised by the clipboard serialization tests. It uses
 * raw filesystem bytes for file URIs; display conversion is only for text. */
static gboolean
append_path(GString *uris, GString *copied, GString *text,
            const char *path, GError **error) {
    if (uris) {
        g_autofree char *uri = g_filename_to_uri(path, NULL, error);
        if (!uri) {
            return FALSE;
        }
        g_string_append(uris, uri);
        g_string_append(uris, "\r\n");
        g_string_append_c(copied, '\n');
        g_string_append(copied, uri);
    }
    else {
        g_autofree char *display = g_filename_display_name(path);
        if (text->len) {
            g_string_append_c(text, '\n');
        }
        g_string_append(text, display);
    }
    return TRUE;
}

static void
collect_worker(GTask *task, gpointer source, gpointer task_data, GCancellable *cancellable) {
    (void)source;
    ClipboardRequest *request = task_data;
    g_autoptr(GString) uris = request->files ? g_string_new(NULL) : NULL;
    g_autoptr(GString) copied = request->files ? g_string_new("copy") : NULL;
    g_autoptr(GString) text = request->files ? NULL : g_string_new(NULL);
    g_autoptr(GError) error = NULL;
    GtkBitsetIter iter;
    guint position;
    gboolean more = gtk_bitset_iter_init_first(&iter, request->selection, &position);
    guint64 count = 0;

    while (more) {
        if (g_task_return_error_if_cancelled(task)) {
            return;
        }
        /* Limit the lock hold, not the selection size. Encoding is done after
         * unlocking so that the monitor and GTK row reads can make progress. */
        g_autoptr(GPtrArray) paths = g_ptr_array_new_with_free_func(g_free);
        {
            g_autoptr(GMutexLocker) lock = fsearch_database_index_store_get_locker(request->store);
            if (request->generation != g_atomic_int_get(request->live_generation)) {
                g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_BUSY,
                                        "The index changed while copying. Select the files again.");
                return;
            }
            for (guint i = 0; i < 128 && more; i++) {
                if (g_cancellable_is_cancelled(cancellable)) {
                    g_task_return_error_if_cancelled(task);
                    return;
                }
                g_autoptr(FsearchDatabaseEntryInfo) info =
                    fsearch_database_index_store_get_entry_info(request->store, position,
                        request->view_id, FSEARCH_DATABASE_ENTRY_INFO_FLAG_PATH_FULL);
                GString *path = info ? fsearch_database_entry_info_get_path_full(info) : NULL;
                if (!path) {
                    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                                            "A selected item is no longer available.");
                    return;
                }
                g_ptr_array_add(paths, g_strdup(path->str));
                more = gtk_bitset_iter_next(&iter, &position);
            }
        }
        for (guint i = 0; i < paths->len; i++) {
            if (!append_path(uris, copied, text, g_ptr_array_index(paths, i), &error)) {
                g_task_return_error(task, g_steal_pointer(&error));
                return;
            }
            count++;
        }
    }
    if (g_task_return_error_if_cancelled(task)) {
        return;
    }
    FsearchGtk4Clipboard *result = g_new0(FsearchGtk4Clipboard, 1);
    result->count = count;
    if (uris) {
        result->uris = g_string_free_to_bytes(g_steal_pointer(&uris));
        result->copied = g_string_free_to_bytes(g_steal_pointer(&copied));
    }
    else {
        result->text = g_string_free_to_bytes(g_steal_pointer(&text));
    }
    g_task_return_pointer(task, result, (GDestroyNotify)fsearch_gtk4_clipboard_free);
}

void
fsearch_gtk4_clipboard_collect_async(FsearchDatabaseIndexStore *store,
                                    guint view_id,
                                    const GtkBitset *selection,
                                    gint generation,
                                    gint *live_generation,
                                    gboolean files,
                                    GCancellable *cancellable,
                                    GAsyncReadyCallback callback,
                                    gpointer user_data) {
    g_autoptr(GTask) task = g_task_new(NULL, cancellable, callback, user_data);
    ClipboardRequest *request = g_new0(ClipboardRequest, 1);
    request->store = fsearch_database_index_store_ref(store);
    /* GtkBitset has a non-atomic reference count. Do not share one with GTK. */
    request->selection = gtk_bitset_copy(selection);
    request->view_id = view_id;
    request->generation = generation;
    request->live_generation = live_generation;
    request->files = files;
    g_task_set_task_data(task, request, request_free);
    g_task_set_return_on_cancel(task, FALSE);
    g_task_run_in_thread(task, collect_worker);
}

FsearchGtk4Clipboard *
fsearch_gtk4_clipboard_collect_finish(GAsyncResult *result, GError **error) {
    return g_task_propagate_pointer(G_TASK(result), error);
}

const GBytes *
fsearch_gtk4_clipboard_get_data(FsearchGtk4Clipboard *clipboard, const char *mime_type) {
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
fsearch_gtk4_clipboard_get_count(FsearchGtk4Clipboard *clipboard) {
    return clipboard->count;
}

GdkContentProvider *
fsearch_gtk4_clipboard_create_provider(FsearchGtk4Clipboard *clipboard) {
    if (clipboard->text) {
        return gdk_content_provider_new_for_bytes(MIME_TEXT, clipboard->text);
    }
    GdkContentProvider *providers[] = {
        gdk_content_provider_new_for_bytes(MIME_URI_LIST, clipboard->uris),
        gdk_content_provider_new_for_bytes(MIME_COPIED_FILES, clipboard->copied),
    };
    return gdk_content_provider_new_union(providers, G_N_ELEMENTS(providers));
}
