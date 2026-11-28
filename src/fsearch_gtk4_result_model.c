/* SPDX-License-Identifier: GPL-2.0-or-later */
#define G_LOG_DOMAIN "fsearch-result-model"
#include "fsearch_gtk4_result_model.h"

static void row_free(gpointer p) {
    Row *r = p;
    if (!r) return;
    g_free(r->full); g_free(r->name); g_free(r->path); g_free(r->type);
    g_free(r->extension); g_free(r->size); g_free(r->modified); g_free(r->modified_detail); g_clear_object(&r->icon); g_free(r);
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
    GString *ext = fsearch_database_entry_info_get_extension(e);
    row->extension = !folder && ext ? g_filename_display_name(ext->str) : g_strdup("");
    gboolean uncertain = FALSE;
    g_autofree char *mime = folder ? g_strdup("inode/directory") : g_content_type_guess(row->full, NULL, 0, &uncertain);
    row->type = folder ? g_strdup("Folder") : (mime ? g_content_type_get_description(mime) : g_strdup("File"));
    if (!row->type) row->type = g_strdup("File");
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

struct _ResultsModel {
    GObject parent;
    FsearchDatabaseIndexStore *store;
    guint count, view_id;
    guint64 requests, materialized;
    GtkBitset *selected;
    gint generation;
    gint *live_generation; /* AppState outlives the model and every store. */
    GHashTable *items;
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
static GType results_item_type(GListModel *model) { (void)model; return G_TYPE_OBJECT; }
static guint results_count(GListModel *model) { return ((ResultsModel *)model)->count; }
static gpointer results_item(GListModel *model, guint pos) {
    ResultsModel *m = (ResultsModel *)model;
    m->requests++;
    if (pos >= m->count || !m->store) return NULL;
    GWeakRef *ref = g_hash_table_lookup(m->items, GUINT_TO_POINTER(pos));
    GObject *obj = ref ? g_weak_ref_get(ref) : NULL;
    if (obj) return obj;
    if (++m->materialized % 256 == 0) g_hash_table_foreach_remove(m->items, remove_dead, NULL);
    g_autoptr(FsearchDatabaseEntryInfo) info = NULL;
    {
        g_autoptr(GMutexLocker) lock = fsearch_database_index_store_get_locker(m->store);
        if (m->generation == g_atomic_int_get(m->live_generation)) {
            info = fsearch_database_index_store_get_entry_info(m->store, pos, m->view_id,
                FSEARCH_DATABASE_ENTRY_INFO_FLAG_PATH_FULL | FSEARCH_DATABASE_ENTRY_INFO_FLAG_NAME |
                FSEARCH_DATABASE_ENTRY_INFO_FLAG_PATH | FSEARCH_DATABASE_ENTRY_INFO_FLAG_SIZE |
                FSEARCH_DATABASE_ENTRY_INFO_FLAG_MODIFICATION_TIME | FSEARCH_DATABASE_ENTRY_INFO_FLAG_EXTENSION);
        }
    }
    Row *row = row_from_info(info);
    /* If monitoring changed this view, never resolve an old position to a new file.
     * A main-loop tick replaces the entire invalidated model shortly afterward. */
    obj = g_object_new(G_TYPE_OBJECT, NULL);
    if (row) g_object_set_data_full(obj, "row", row, row_free);
    ref = g_new0(GWeakRef, 1); g_weak_ref_init(ref, obj);
    g_hash_table_replace(m->items, GUINT_TO_POINTER(pos), ref);
    return obj;
}
static void results_model_iface_init(GListModelInterface *iface) {
    iface->get_item_type = results_item_type; iface->get_n_items = results_count; iface->get_item = results_item;
}
/* The index is replaced as a unit. Selection belongs to that result set, not
 * to row objects. GtkMultiSelection retains one object per selected item. */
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
    gtk_bitset_unref(m->selected);
    m->selected = g_steal_pointer(&next);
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
    case PROP_ITEM_TYPE: g_value_set_gtype(value, G_TYPE_OBJECT); break;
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
    results_properties[PROP_ITEM_TYPE] = g_param_spec_gtype("item-type", NULL, NULL, G_TYPE_OBJECT,
        G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
    g_object_class_install_properties(object_class, N_PROPERTIES, results_properties);
}
static void results_model_init(ResultsModel *m) {
    m->items = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, weak_ref_free);
    m->selected = gtk_bitset_new_empty();
}
void
results_model_reset(ResultsModel *m, FsearchDatabaseIndexStore *store, guint count, gint generation) {
    guint old = m->count;
    gtk_bitset_unref(m->selected);
    m->selected = gtk_bitset_new_empty();
    if (store) fsearch_database_index_store_ref(store);
    g_clear_pointer(&m->store, fsearch_database_index_store_unref);
    m->store = store; m->count = count; m->generation = generation;
    g_hash_table_remove_all(m->items);
    if (old || count) g_list_model_items_changed(G_LIST_MODEL(m), 0, old, count);
    if (old != count) g_object_notify_by_pspec(G_OBJECT(m), results_properties[PROP_N_ITEMS]);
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
