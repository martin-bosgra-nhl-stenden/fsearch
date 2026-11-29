/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <gtk/gtk.h>
#include "fsearch_database_index_store.h"

G_BEGIN_DECLS

typedef struct FsearchClipboardContent FsearchClipboardContent;

/* The caller serializes changes to view_id until collection completes.
 * generation must remain alive through completion. The bitset is copied. */
void fsearch_clipboard_content_collect_async(FsearchDatabaseIndexStore *store,
                                        guint view_id,
                                        const GtkBitset *selection,
                                        gint generation,
                                        gint *live_generation,
                                        gboolean files,
                                        GCancellable *cancellable,
                                        GAsyncReadyCallback callback,
                                        gpointer user_data);
FsearchClipboardContent *fsearch_clipboard_content_collect_finish(GAsyncResult *result, GError **error);

typedef enum {
    FSEARCH_CLIPBOARD_FILES,
    FSEARCH_CLIPBOARD_FULL_PATH,
    FSEARCH_CLIPBOARD_PATH,
    FSEARCH_CLIPBOARD_NAME,
    FSEARCH_CLIPBOARD_ALL,
} FsearchClipboardFormat;

/* Capture the selected entries before enabling menu actions. The returned bytes
 * own the paths, names and metadata, not pointers into the mutable search view. */
void fsearch_clipboard_content_snapshot_async(FsearchDatabaseIndexStore *store,
                                         guint view_id,
                                         const GtkBitset *selection,
                                         gint generation,
                                         gint *live_generation,
                                         GCancellable *cancellable,
                                         GAsyncReadyCallback callback,
                                         gpointer user_data);
GBytes *fsearch_clipboard_content_snapshot_finish(GAsyncResult *result, GError **error);
void fsearch_clipboard_content_copy_snapshot_async(GBytes *snapshot,
                                              FsearchClipboardFormat format,
                                              GCancellable *cancellable,
                                              GAsyncReadyCallback callback,
                                              gpointer user_data);

void fsearch_clipboard_content_free(FsearchClipboardContent *clipboard);
GdkContentProvider *fsearch_clipboard_content_create_provider(FsearchClipboardContent *clipboard);
const GBytes *fsearch_clipboard_content_get_data(FsearchClipboardContent *clipboard, const char *mime_type);
guint64 fsearch_clipboard_content_get_count(FsearchClipboardContent *clipboard);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(FsearchClipboardContent, fsearch_clipboard_content_free)

G_END_DECLS
