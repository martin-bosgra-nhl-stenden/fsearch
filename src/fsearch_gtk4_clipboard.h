/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <gtk/gtk.h>
#include "fsearch_database_index_store.h"

G_BEGIN_DECLS

typedef struct FsearchGtk4Clipboard FsearchGtk4Clipboard;

/* The caller serializes changes to view_id until collection completes.
 * generation must remain alive through completion. The bitset is copied. */
void fsearch_gtk4_clipboard_collect_async(FsearchDatabaseIndexStore *store,
                                        guint view_id,
                                        const GtkBitset *selection,
                                        gint generation,
                                        gint *live_generation,
                                        gboolean files,
                                        GCancellable *cancellable,
                                        GAsyncReadyCallback callback,
                                        gpointer user_data);
FsearchGtk4Clipboard *fsearch_gtk4_clipboard_collect_finish(GAsyncResult *result, GError **error);
void fsearch_gtk4_clipboard_free(FsearchGtk4Clipboard *clipboard);
GdkContentProvider *fsearch_gtk4_clipboard_create_provider(FsearchGtk4Clipboard *clipboard);
const GBytes *fsearch_gtk4_clipboard_get_data(FsearchGtk4Clipboard *clipboard, const char *mime_type);
guint64 fsearch_gtk4_clipboard_get_count(FsearchGtk4Clipboard *clipboard);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(FsearchGtk4Clipboard, fsearch_gtk4_clipboard_free)

G_END_DECLS
