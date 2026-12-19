/* SPDX-License-Identifier: GPL-2.0-or-later */
#define G_LOG_DOMAIN "fsearch-result-model"
#include <glib/gi18n.h>
#include "fsearch_result_model.h"
#include "fsearch_database_search_view.h"
#include "fsearch_database_entry.h"

static void row_free(gpointer p) {
    Row *r = p;
    if (!r) return;
    g_free(r->full); g_free(r->name); g_free(r->path); g_free(r->type);
    g_free(r->extension); g_free(r->size); g_free(r->modified); g_free(r->modified_detail); g_clear_object(&r->icon); g_clear_pointer(&r->highlights, g_hash_table_unref); g_free(r);
}
/* All model mutations happen on the GTK thread. The index store owns the entries;
 * model items own only copied display data. Never retain a core entry pointer. */
static Row *row_from_info(FsearchDatabaseEntryInfo *e) {
    if (!e) return NULL;
    GString *full = fsearch_database_entry_info_get_path_full(e);
    if (!full) return NULL;
    Row *row = g_new0(Row, 1);
    row->full = g_strdup(full->str);
    GString *name = fsearch_database_entry_info_get_name(e);
    GString *path = fsearch_database_entry_info_get_path(e);
    row->name = g_filename_display_name(name ? name->str : "");
    row->path = g_filename_display_name(path ? path->str : "");
    gboolean folder = fsearch_database_entry_info_get_entry_type(e) == DATABASE_ENTRY_TYPE_FOLDER;
    row->folder = folder;
    GString *ext = fsearch_database_entry_info_get_extension(e);
    row->extension = !folder && ext ? g_filename_display_name(ext->str) : g_strdup("");
    GHashTable *highlights = fsearch_database_entry_info_get_highlights(e);
    if (highlights) {
        row->highlights = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL,
                                               (GDestroyNotify)pango_attr_list_unref);
        const struct { FsearchDatabaseIndexProperty property; const GString *raw; const char *display; } fields[] = {
            {DATABASE_INDEX_PROPERTY_NAME, name, row->name},
            {DATABASE_INDEX_PROPERTY_PATH, path, row->path},
            {DATABASE_INDEX_PROPERTY_EXTENSION, ext, row->extension},
        };
        for (guint i = 0; i < G_N_ELEMENTS(fields); i++) {
            if (fields[i].raw && g_str_equal(fields[i].raw->str, fields[i].display)) {
                gpointer key = GUINT_TO_POINTER(fields[i].property);
                PangoAttrList *attrs = g_hash_table_lookup(highlights, key);
                if (attrs) g_hash_table_insert(row->highlights, key, pango_attr_list_ref(attrs));
            }
        }
        gpointer key = GUINT_TO_POINTER(DATABASE_INDEX_PROPERTY_SIZE);
        PangoAttrList *attrs = g_hash_table_lookup(highlights, key);
        if (attrs) g_hash_table_insert(row->highlights, key, pango_attr_list_ref(attrs));
    }

    gboolean uncertain = FALSE;
    g_autofree char *mime = folder ? g_strdup("inode/directory") : g_content_type_guess(row->full, NULL, 0, &uncertain);
    row->type = folder ? g_strdup(_("Folder")) : (mime ? g_content_type_get_description(mime) : g_strdup(_("File")));
    if (!row->type) row->type = g_strdup(_("File"));
    row->icon = mime ? g_content_type_get_icon(mime) : NULL;
    if (!row->icon) row->icon = g_themed_icon_new(folder ? "folder" : "text-x-generic");
    off_t bytes = fsearch_database_entry_info_get_size(e);
    row->bytes = bytes;
    row->size = (bytes >= 0) ? g_format_size((guint64)bytes) : g_strdup("—");
    time_t mtime = fsearch_database_entry_info_get_mtime(e);
    row->mtime = mtime;
    g_autoptr(GDateTime) dt = g_date_time_new_from_unix_local(mtime);
    row->modified = dt ? g_date_time_format(dt, "%Y-%m-%d, %H:%M") : g_strdup("—");
    row->modified_detail = dt ? g_date_time_format(dt, "%x %X %Z") : g_strdup("—");
    return row;
}

/* The query, locale and column configuration stay fixed during a live refresh.
 * Everything rendered by row_from_info is derived from these raw fields. */
static gboolean
row_matches_info(const Row *row, FsearchDatabaseEntryInfo *info) {
    if (!row || !info) return FALSE;
    GString *path = fsearch_database_entry_info_get_path_full(info);
    return path && g_str_equal(row->full, path->str)
        && row->bytes == fsearch_database_entry_info_get_size(info)
        && row->mtime == fsearch_database_entry_info_get_mtime(info)
        && row->folder ==
            (fsearch_database_entry_info_get_entry_type(info) == DATABASE_ENTRY_TYPE_FOLDER);
}

struct _FsearchResultItem {
    GObject parent_instance;
    Row *row;
};

G_DEFINE_TYPE(FsearchResultItem, fsearch_result_item, G_TYPE_OBJECT)

static guint item_ready_signal;

static void
fsearch_result_item_finalize(GObject *object) {
    FsearchResultItem *item = FSEARCH_RESULT_ITEM(object);
    g_clear_pointer(&item->row, row_free);
    G_OBJECT_CLASS(fsearch_result_item_parent_class)->finalize(object);
}

static void
fsearch_result_item_class_init(FsearchResultItemClass *klass) {
    G_OBJECT_CLASS(klass)->finalize = fsearch_result_item_finalize;
    item_ready_signal = g_signal_new("ready", G_TYPE_FROM_CLASS(klass),
                                     G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
                                     G_TYPE_NONE, 0);
}

static void
fsearch_result_item_init(FsearchResultItem *item) {
    (void)item;
}

const Row *
fsearch_result_item_get_row(FsearchResultItem *item) {
    return item ? item->row : NULL;
}

struct _ResultsModel {
    GObject parent;
    FsearchDatabaseIndexStore *store;
    guint count, view_id;
    guint64 requests, materialized;
    GtkBitset *selected;
    gboolean selection_synced;
    gint generation;
    gint *live_generation; /* AppState outlives the model and every store. */
    GHashTable *items;
    GHashTable *pending;
    guint retry_id;
};
typedef struct { GObjectClass parent_class; } ResultsModelClass;
static void results_model_iface_init(GListModelInterface *iface);
static void results_selection_iface_init(GtkSelectionModelInterface *iface);
G_DEFINE_TYPE_WITH_CODE(ResultsModel, results_model, G_TYPE_OBJECT,
                       G_IMPLEMENT_INTERFACE(G_TYPE_LIST_MODEL, results_model_iface_init)
                       G_IMPLEMENT_INTERFACE(GTK_TYPE_SELECTION_MODEL, results_selection_iface_init))
static void weak_ref_free(gpointer p) {
    GWeakRef *ref = p; g_weak_ref_clear(ref); g_free(ref);
}
static gboolean remove_dead(gpointer key, gpointer value, gpointer data) {
    (void)key; (void)data;
    g_autoptr(GObject) obj = g_weak_ref_get(value);
    return obj == NULL;
}
static GType results_item_type(GListModel *model) { (void)model; return fsearch_result_item_get_type(); }
static guint results_count(GListModel *model) { return ((ResultsModel *)model)->count; }
static FsearchDatabaseEntryInfo *
get_item_info(ResultsModel *m, guint pos) {
    return fsearch_database_index_store_get_entry_info(m->store, pos, m->view_id,
        FSEARCH_DATABASE_ENTRY_INFO_FLAG_PATH_FULL | FSEARCH_DATABASE_ENTRY_INFO_FLAG_NAME |
        FSEARCH_DATABASE_ENTRY_INFO_FLAG_PATH | FSEARCH_DATABASE_ENTRY_INFO_FLAG_SIZE |
        FSEARCH_DATABASE_ENTRY_INFO_FLAG_MODIFICATION_TIME | FSEARCH_DATABASE_ENTRY_INFO_FLAG_EXTENSION |
        FSEARCH_DATABASE_ENTRY_INFO_FLAG_HIGHLIGHTS);
}

/* A failed trylock is not a missing entry. Keep the item and complete it
 * when the index becomes available. Never wait for the index on the GTK thread. */
static gboolean
load_item(ResultsModel *m, FsearchResultItem *item, guint pos) {
    if (m->generation != g_atomic_int_get(m->live_generation)) {
        return TRUE;
    }
    if (!fsearch_database_index_store_trylock(m->store)) {
        return FALSE;
    }
    g_autoptr(FsearchDatabaseEntryInfo) info = NULL;
    if (m->generation == g_atomic_int_get(m->live_generation)) {
        info = get_item_info(m, pos);
    }
    fsearch_database_index_store_unlock(m->store);
    g_assert_null(item->row);
    item->row = row_from_info(info);
    return TRUE;
}

static gboolean
retry_items(gpointer data) {
    ResultsModel *m = data;
    m->retry_id = 0;
    if (m->generation != g_atomic_int_get(m->live_generation)) {
        g_hash_table_remove_all(m->pending);
        return G_SOURCE_REMOVE;
    }
    g_autoptr(GPtrArray) ready = g_ptr_array_new_with_free_func(g_object_unref);
    GHashTableIter iter;
    gpointer key;
    g_hash_table_iter_init(&iter, m->pending);
    gint64 deadline = g_get_monotonic_time() + 8 * G_TIME_SPAN_MILLISECOND;
    while (g_get_monotonic_time() < deadline && g_hash_table_iter_next(&iter, &key, NULL)) {
        GWeakRef *ref = g_hash_table_lookup(m->items, key);
        g_autoptr(GObject) obj = ref ? g_weak_ref_get(ref) : NULL;
        if (!obj) {
            g_hash_table_iter_remove(&iter);
        }
        else if (load_item(m, FSEARCH_RESULT_ITEM(obj), GPOINTER_TO_UINT(key))) {
            g_hash_table_iter_remove(&iter);
            if (fsearch_result_item_get_row(FSEARCH_RESULT_ITEM(obj))) {
                g_ptr_array_add(ready, g_steal_pointer(&obj));
            }
        }
        else {
            break;
        }
    }
    if (g_hash_table_size(m->pending)) {
        m->retry_id = g_timeout_add(50, retry_items, m);
    }
    /* Signal outside hash-table iteration; GTK may rebind cells synchronously. */
    for (guint i = 0; i < ready->len; i++) {
        g_signal_emit(g_ptr_array_index(ready, i), item_ready_signal, 0);
    }
    return G_SOURCE_REMOVE;
}

static gpointer
results_item(GListModel *model, guint pos) {
    ResultsModel *m = (ResultsModel *)model;
    m->requests++;
    if (pos >= m->count || !m->store) return NULL;
    gpointer key = GUINT_TO_POINTER(pos);
    GWeakRef *ref = g_hash_table_lookup(m->items, key);
    GObject *obj = ref ? g_weak_ref_get(ref) : NULL;
    if (obj) return obj;
    if (++m->materialized % 256 == 0) g_hash_table_foreach_remove(m->items, remove_dead, NULL);
    obj = g_object_new(fsearch_result_item_get_type(), NULL);
    ref = g_new0(GWeakRef, 1);
    g_weak_ref_init(ref, obj);
    g_hash_table_replace(m->items, key, ref);
    if (!load_item(m, FSEARCH_RESULT_ITEM(obj), pos)) {
        g_hash_table_add(m->pending, key);
        if (!m->retry_id) {
            m->retry_id = g_timeout_add(50, retry_items, m);
        }
    }
    else {
        g_hash_table_remove(m->pending, key);
    }
    return obj;
}

static void results_model_iface_init(GListModelInterface *iface) {
    iface->get_item_type = results_item_type; iface->get_n_items = results_count; iface->get_item = results_item;
}
/* Selection uses a compact bitset of displayed positions rather than
 * retaining one GTK object per selected file. */
static gboolean
results_is_selected(GtkSelectionModel *model, guint position) {
    ResultsModel *m = (ResultsModel *)model;
    return position < m->count && gtk_bitset_contains(m->selected, position);
}
static GtkBitset *
results_get_selection(GtkSelectionModel *model, guint position, guint n_items) {
    (void)position; (void)n_items;
    /* The interface permits a superset outside the requested range. Published
     * bitsets are immutable: updates replace the bitset instead of editing it. */
    return gtk_bitset_ref(((ResultsModel *)model)->selected);
}
/* Mirror the GTK bitset in the core's existing identity-based selection.
 * The core removes deleted entries from that selection before freeing them.
 * The GTK bitset remains compact and no row objects are created for selection. */
typedef struct {
    FsearchDatabaseSearchView *view;
    const GtkBitset *changed;
} SelectionUpdate;

static bool
toggle_changed_entry(FsearchDatabaseEntry *entry, uint32_t position, gpointer data) {
    SelectionUpdate *update = data;
    if (gtk_bitset_contains(update->changed, position)) {
        fsearch_database_search_view_toggle_entry(update->view, entry);
    }
    return true;
}

static void
sync_selection_locked(ResultsModel *m, FsearchDatabaseSearchView *view, const GtkBitset *previous) {
    if (!view) return;
    if (gtk_bitset_is_empty(m->selected)) {
        fsearch_database_search_view_clear_selection(view);
    }
    else if (gtk_bitset_get_size(m->selected) == m->count
             && m->generation == g_atomic_int_get(m->live_generation)) {
        fsearch_database_search_view_select_all(view);
    }
    else {
        g_autoptr(GtkBitset) changed = gtk_bitset_copy(m->selected);
        if (previous) {
            gtk_bitset_difference(changed, previous);
        }
        else {
            fsearch_database_search_view_clear_selection(view);
        }
        if (gtk_bitset_get_size(changed) > 1024 && gtk_bitset_get_size(changed) >= m->count / 64) {
            SelectionUpdate update = {view, changed};
            fsearch_database_search_view_foreach_entry(view, toggle_changed_entry, &update);
        }
        else {
            GtkBitsetIter iter;
            guint pos;
            for (gboolean more = gtk_bitset_iter_init_first(&iter, changed, &pos);
                 more; more = gtk_bitset_iter_next(&iter, &pos)) {
                FsearchDatabaseEntry *entry = fsearch_database_search_view_get_entry_for_idx(view, pos);
                if (entry) fsearch_database_search_view_toggle_entry(view, entry);
            }
        }
    }
    m->selection_synced = TRUE;
}

static void
try_sync_selection(ResultsModel *m, const GtkBitset *previous) {
    gboolean was_synced = m->selection_synced;
    m->selection_synced = FALSE;
    if (!m->store || !fsearch_database_index_store_trylock(m->store)) return;
    if (m->generation == g_atomic_int_get(m->live_generation)) {
        FsearchDatabaseSearchView *view = fsearch_database_index_store_get_search_view(m->store, m->view_id);
        sync_selection_locked(m, view, was_synced ? previous : NULL);
    }
    fsearch_database_index_store_unlock(m->store);
}

void
results_model_sync_selection(ResultsModel *m) {
    if (!m->selection_synced) try_sync_selection(m, NULL);
}

static gboolean
results_set_selection(GtkSelectionModel *model, GtkBitset *selected, GtkBitset *mask) {
    ResultsModel *m = (ResultsModel *)model;
    g_autoptr(GtkBitset) next = gtk_bitset_copy(m->selected);
    g_autoptr(GtkBitset) added = gtk_bitset_copy(selected);
    g_autoptr(GtkBitset) valid = gtk_bitset_new_range(0, m->count);
    gtk_bitset_subtract(next, mask);
    gtk_bitset_intersect(added, mask);
    gtk_bitset_intersect(added, valid);
    gtk_bitset_union(next, added);
    g_autoptr(GtkBitset) changed = gtk_bitset_copy(next);
    gtk_bitset_difference(changed, m->selected);
    if (gtk_bitset_is_empty(changed)) return TRUE;
    guint first = gtk_bitset_get_minimum(changed);
    guint last = gtk_bitset_get_maximum(changed);
    g_autoptr(GtkBitset) previous = m->selected;
    m->selected = g_steal_pointer(&next);
    try_sync_selection(m, previous);
    gtk_selection_model_selection_changed(model, first, last - first + 1);
    return TRUE;
}
static void
results_selection_iface_init(GtkSelectionModelInterface *iface) {
    iface->is_selected = results_is_selected;
    iface->get_selection_in_range = results_get_selection;
    iface->set_selection = results_set_selection;
}
static void results_model_finalize(GObject *obj) {
    ResultsModel *m = (ResultsModel *)obj;
    g_clear_handle_id(&m->retry_id, g_source_remove);
    g_clear_pointer(&m->pending, g_hash_table_unref);
    g_clear_pointer(&m->items, g_hash_table_unref);
    g_clear_pointer(&m->selected, gtk_bitset_unref);
    g_clear_pointer(&m->store, fsearch_database_index_store_unref);
    G_OBJECT_CLASS(results_model_parent_class)->finalize(obj);
}
enum { PROP_0, PROP_N_ITEMS, PROP_ITEM_TYPE, N_PROPERTIES };
static GParamSpec *results_properties[N_PROPERTIES];
static void
results_model_get_property(GObject *obj, guint id, GValue *value, GParamSpec *pspec) {
    ResultsModel *m = (ResultsModel *)obj;
    switch (id) {
    case PROP_N_ITEMS: g_value_set_uint(value, m->count); break;
    case PROP_ITEM_TYPE: g_value_set_gtype(value, fsearch_result_item_get_type()); break;
    default: G_OBJECT_WARN_INVALID_PROPERTY_ID(obj, id, pspec);
    }
}
static void
results_model_class_init(ResultsModelClass *klass) {
    GObjectClass *object_class = G_OBJECT_CLASS(klass);
    object_class->finalize = results_model_finalize;
    object_class->get_property = results_model_get_property;
    results_properties[PROP_N_ITEMS] = g_param_spec_uint("n-items", NULL, NULL, 0, G_MAXUINT, 0,
        G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
    results_properties[PROP_ITEM_TYPE] = g_param_spec_gtype("item-type", NULL, NULL, fsearch_result_item_get_type(),
        G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
    g_object_class_install_properties(object_class, N_PROPERTIES, results_properties);
}
static void results_model_init(ResultsModel *m) {
    m->items = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, weak_ref_free);
    m->pending = g_hash_table_new(g_direct_hash, g_direct_equal);
    m->selected = gtk_bitset_new_empty();
}
void
results_model_reset(ResultsModel *m, FsearchDatabaseIndexStore *store, guint count, gint generation) {
    g_clear_handle_id(&m->retry_id, g_source_remove);
    g_hash_table_remove_all(m->pending);
    guint old = m->count;
    gtk_bitset_unref(m->selected);
    m->selected = gtk_bitset_new_empty();
    m->selection_synced = FALSE;
    if (store) fsearch_database_index_store_ref(store);
    g_clear_pointer(&m->store, fsearch_database_index_store_unref);
    m->store = store; m->count = count; m->generation = generation;
    g_hash_table_remove_all(m->items);
    if (old || count) g_list_model_items_changed(G_LIST_MODEL(m), 0, old, count);
    if (old != count) g_object_notify_by_pspec(G_OBJECT(m), results_properties[PROP_N_ITEMS]);
}


typedef struct {
    FsearchDatabaseSearchView *view;
    GtkBitset *positions;
} SelectionPositions;

static void
add_selected_position(gpointer key, gpointer value, gpointer data) {
    (void)value;
    SelectionPositions *result = data;
    guint pos;
    if (fsearch_database_search_view_get_entry_index(result->view, key, &pos)) {
        gtk_bitset_add(result->positions, pos);
    }
}

static bool
add_selected_entry(FsearchDatabaseEntry *entry, uint32_t pos, gpointer data) {
    SelectionPositions *result = data;
    if (fsearch_database_search_view_is_selected(result->view, entry)) {
        gtk_bitset_add(result->positions, pos);
    }
    return true;
}

/* A click may arrive while the index mutex is busy. If it couldn't be mirrored
 * before the generation changed, only recover positions whose visible path
 * can be verified; never reinterpret an old bitset as a new set of files. */
static gboolean
verify_selection_locked(ResultsModel *m, FsearchDatabaseSearchView *view, guint count) {
    GtkBitsetIter iter;
    guint pos;
    g_autoptr(GString) path = g_string_new(NULL);
    for (gboolean more = gtk_bitset_iter_init_first(&iter, m->selected, &pos);
         more; more = gtk_bitset_iter_next(&iter, &pos)) {
        GWeakRef *ref = g_hash_table_lookup(m->items, GUINT_TO_POINTER(pos));
        g_autoptr(GObject) object = ref ? g_weak_ref_get(ref) : NULL;
        const Row *row = object ? fsearch_result_item_get_row(FSEARCH_RESULT_ITEM(object)) : NULL;
        FsearchDatabaseEntry *entry = pos < count ? fsearch_database_search_view_get_entry_for_idx(view, pos) : NULL;
        if (!row || !entry) return FALSE;
        g_string_truncate(path, 0);
        db_entry_append_full_path(entry, path);
        if (!g_str_equal(path->str, row->full)) return FALSE;
    }
    return TRUE;
}

typedef struct {
    GObject *object;
    FsearchDatabaseEntryInfo *info;
} PendingRow;

static void
pending_row_free(gpointer data) {
    PendingRow *row = data;
    g_object_unref(row->object);
    if (row->info) fsearch_database_entry_info_unref(row->info);
    g_free(row);
}

/* Read one coherent generation with a single trylock. If the index is busy,
 * leave the old visible rows alone and let the next monitor tick try again. */
gboolean
results_model_refresh(ResultsModel *m, guint count, gint generation) {
    if (!m->store || !fsearch_database_index_store_trylock(m->store)) return FALSE;
    if (generation != g_atomic_int_get(m->live_generation)) {
        fsearch_database_index_store_unlock(m->store);
        return FALSE;
    }
    FsearchDatabaseSearchView *view = fsearch_database_index_store_get_search_view(m->store, m->view_id);
    if (!view) {
        fsearch_database_index_store_unlock(m->store);
        return FALSE;
    }
    g_autoptr(GtkBitset) next = gtk_bitset_new_empty();
    if (!m->selection_synced) {
        if (m->generation == generation || verify_selection_locked(m, view, count)) {
            sync_selection_locked(m, view, NULL);
        }
        else {
            fsearch_database_search_view_clear_selection(view);
            m->selection_synced = TRUE;
        }
    }
    g_autoptr(FsearchDatabaseSearchInfo) info = fsearch_database_search_view_get_info(view);
    guint n_selected = fsearch_database_search_info_get_num_entries_selected(info);
    SelectionPositions positions = {view, next};
    if (count && n_selected == count && count == fsearch_database_search_info_get_num_entries(info)) {
        gtk_bitset_add_range(next, 0, count);
    }
    else if (n_selected > 1024 && n_selected >= count / 64) {
        fsearch_database_search_view_foreach_entry(view, add_selected_entry, &positions);
    }
    else if (n_selected) {
        fsearch_database_search_view_selection_foreach(view, add_selected_position, &positions);
    }
    g_autoptr(GtkBitset) valid = gtk_bitset_new_range(0, count);
    gtk_bitset_intersect(next, valid);

    g_autoptr(GPtrArray) rows = g_ptr_array_new_with_free_func(pending_row_free);
    GHashTableIter iter;
    gpointer key, value;
    g_hash_table_iter_init(&iter, m->items);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        g_autoptr(GObject) object = g_weak_ref_get(value);
        guint position = GPOINTER_TO_UINT(key);
        if (!object || position >= count) {
            g_hash_table_iter_remove(&iter);
            continue;
        }
        PendingRow *row = g_new0(PendingRow, 1);
        row->object = g_steal_pointer(&object);
        row->info = get_item_info(m, position);
        g_ptr_array_add(rows, row);
    }
    fsearch_database_index_store_unlock(m->store);

    guint old = m->count, common = MIN(old, count);
    g_autoptr(GtkBitset) changed = gtk_bitset_copy(m->selected);
    gtk_bitset_difference(changed, next);
    gtk_bitset_intersect(changed, valid);
    gtk_bitset_unref(m->selected);
    m->selected = g_steal_pointer(&next);
    g_clear_handle_id(&m->retry_id, g_source_remove);
    g_hash_table_remove_all(m->pending);
    m->count = count;
    m->generation = generation;

    g_autoptr(GPtrArray) ready = g_ptr_array_new();
    for (guint i = 0; i < rows->len; i++) {
        PendingRow *row = g_ptr_array_index(rows, i);
        FsearchResultItem *item = FSEARCH_RESULT_ITEM(row->object);
        if (row_matches_info(item->row, row->info)) continue;
        Row *replacement = row_from_info(row->info);
        g_clear_pointer(&item->row, row_free);
        item->row = replacement;
        g_ptr_array_add(ready, item);
    }
    if (old != count) {
        g_list_model_items_changed(G_LIST_MODEL(m), common, old - common, count - common);
        g_object_notify_by_pspec(G_OBJECT(m), results_properties[PROP_N_ITEMS]);
    }
    if (!gtk_bitset_is_empty(changed)) {
        guint first = gtk_bitset_get_minimum(changed);
        guint last = gtk_bitset_get_maximum(changed);
        gtk_selection_model_selection_changed(GTK_SELECTION_MODEL(m), first, last - first + 1);
    }
    for (guint i = 0; i < ready->len; i++) {
        g_signal_emit(g_ptr_array_index(ready, i), item_ready_signal, 0);
    }
    return TRUE;
}

void
results_model_notify_items(ResultsModel *m) {
    g_autoptr(GPtrArray) items = g_ptr_array_new_with_free_func(g_object_unref);
    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, m->items);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
        GObject *item = g_weak_ref_get(value);
        if (item) g_ptr_array_add(items, item);
    }
    for (guint i = 0; i < items->len; i++) {
        g_signal_emit(g_ptr_array_index(items, i), item_ready_signal, 0);
    }
}

ResultsModel *
results_model_new(guint view_id, gint *live_generation) {
    ResultsModel *model = g_object_new(results_model_get_type(), NULL);
    model->view_id = view_id;
    model->live_generation = live_generation;
    return model;
}

guint64
results_model_get_requests(ResultsModel *model) {
    return model->requests;
}

guint64
results_model_get_materialized(ResultsModel *model) {
    return model->materialized;
}

guint64
fsearch_result_model_count_selected_folders(const GtkBitset *selected, guint files, guint folders, FsearchSortDirection direction) {
    if (!folders) {
        return 0;
    }
    /* The core reverses the entire result order for descending sorts. */
    guint first = direction == FSEARCH_SORT_DIRECTION_DESCENDING ? files : 0;
    return gtk_bitset_get_size_in_range(selected, first, first + folders - 1);
}
