/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <adwaita.h>
#include <glib/gi18n.h>
#include "fsearch_application_preferences.h"

G_DEFINE_AUTOPTR_CLEANUP_FUNC(FsearchFilterManager, fsearch_filter_manager_unref)
G_DEFINE_AUTOPTR_CLEANUP_FUNC(FsearchFilter, fsearch_filter_unref)

/* Index preferences are staged; appearance preferences apply immediately. */
typedef struct {
    GtkWindow *window;
    FsearchConfig *config;
    const FsearchPreferencesCallbacks *callbacks;
    gpointer data;
    AdwPreferencesDialog *dialog;
    AdwPreferencesGroup *locations, *exclusions, *filters;
    GPtrArray *rows, *excluded_rows, *filter_rows;
    AdwSwitchRow *hidden;
} Prefs;
static gboolean
prefs_save(Prefs *p) {
    g_autoptr(GError) error = NULL;
    if (p->callbacks->save(p->data, &error)) return TRUE;
    adw_preferences_dialog_add_toast(p->dialog, adw_toast_new(error->message));
    return FALSE;
}

static const char *
include_path_from_row(GObject *row) {
    FsearchDatabaseInclude *include = g_object_get_data(row, "include");
    const char *original = fsearch_database_include_get_path(include);
    const char *text = gtk_editable_get_text(g_object_get_data(row, "include-path"));
    g_autofree char *display = g_filename_display_name(original);
    return g_str_equal(text, display) ? original : text;
}

static const char *
exclude_pattern_from_row(GObject *row) {
    FsearchDatabaseExclude *exclude = g_object_get_data(row, "exclude");
    const char *original = fsearch_database_exclude_get_pattern(exclude);
    const char *text = gtk_editable_get_text(g_object_get_data(row, "pattern"));
    g_autofree char *display = g_utf8_make_valid(original, -1);
    return g_str_equal(text, display) ? original : text;
}

static void apply_preferences(GtkButton *button, gpointer data) {
    (void)button; Prefs *p = data;
    g_autoptr(FsearchDatabaseIncludeManager) includes = fsearch_database_include_manager_new();
    g_autoptr(FsearchDatabaseExcludeManager) excludes = fsearch_database_exclude_manager_new();
    g_autoptr(GPtrArray) include_rules = g_ptr_array_new_with_free_func((GDestroyNotify)fsearch_database_include_unref);
    g_autoptr(GPtrArray) exclude_rules = g_ptr_array_new_with_free_func((GDestroyNotify)fsearch_database_exclude_unref);
    for (guint i = 0; i < p->rows->len; i++) {
        GtkWidget *row = g_ptr_array_index(p->rows, i);
        FsearchDatabaseInclude *old = g_object_get_data(G_OBJECT(row), "include");
        GtkEditable *entry = g_object_get_data(G_OBJECT(row), "include-path");
        const char *path = include_path_from_row(G_OBJECT(row));
        if (!g_path_is_absolute(path)) {
            adw_preferences_dialog_add_toast(p->dialog, adw_toast_new(_("An absolute path is required.")));
            gtk_widget_grab_focus(GTK_WIDGET(entry));
            return;
        }
        g_autoptr(FsearchDatabaseInclude) include = fsearch_database_include_new(
            path,
            adw_switch_row_get_active(g_object_get_data(G_OBJECT(row), "active")),
            adw_switch_row_get_active(g_object_get_data(G_OBJECT(row), "one-fs")),
            adw_switch_row_get_active(g_object_get_data(G_OBJECT(row), "monitor")),
            adw_switch_row_get_active(g_object_get_data(G_OBJECT(row), "scan"))
                || adw_switch_row_get_active(g_object_get_data(G_OBJECT(row), "monitor")),
            fsearch_database_include_get_rescan_after(old));
        g_autoptr(GPtrArray) existing = fsearch_database_include_manager_get_includes(includes);
        if (g_ptr_array_find_with_equal_func(existing, include, (GEqualFunc)fsearch_database_include_equal_path, NULL)) {
            adw_preferences_dialog_add_toast(p->dialog, adw_toast_new(_("This path is already included.")));
            gtk_widget_grab_focus(GTK_WIDGET(entry));
            return;
        }
        fsearch_database_include_manager_add(includes, include);
        g_ptr_array_add(include_rules, g_steal_pointer(&include));
    }
    for (guint i = 0; i < p->excluded_rows->len; i++) {
        GtkWidget *row = g_ptr_array_index(p->excluded_rows, i);
        GtkEditable *entry = g_object_get_data(G_OBJECT(row), "pattern");
        const char *pattern = exclude_pattern_from_row(G_OBJECT(row));
        FsearchDatabaseExcludeType type = adw_combo_row_get_selected(g_object_get_data(G_OBJECT(row), "type"));
        FsearchDatabaseExcludeMatchScope scope = adw_combo_row_get_selected(g_object_get_data(G_OBJECT(row), "scope"));
        FsearchDatabaseExcludeTarget target = adw_combo_row_get_selected(g_object_get_data(G_OBJECT(row), "target"));
        gboolean active = adw_switch_row_get_active(g_object_get_data(G_OBJECT(row), "active"));
        if (!*pattern) {
            adw_preferences_dialog_add_toast(p->dialog, adw_toast_new(_("An exclusion pattern is required.")));
            gtk_widget_grab_focus(GTK_WIDGET(entry));
            return;
        }
        if (active && type == FSEARCH_DATABASE_EXCLUDE_TYPE_REGEX) {
            g_autoptr(GError) error = NULL;
            g_autoptr(GRegex) regex = g_regex_new(pattern, 0, 0, &error);
            if (!regex) {
                adw_preferences_dialog_add_toast(p->dialog, adw_toast_new(error->message));
                gtk_widget_grab_focus(GTK_WIDGET(entry));
                return;
            }
        }
        g_autoptr(FsearchDatabaseExclude) exclude = fsearch_database_exclude_new(pattern, active, type, scope, target);
        g_autoptr(GPtrArray) existing = fsearch_database_exclude_manager_get_excludes(excludes);
        if (g_ptr_array_find_with_equal_func(existing, exclude, (GEqualFunc)fsearch_database_exclude_equal, NULL)) {
            adw_preferences_dialog_add_toast(p->dialog, adw_toast_new(_("This exclusion already exists.")));
            gtk_widget_grab_focus(GTK_WIDGET(entry));
            return;
        }
        fsearch_database_exclude_manager_add(excludes, exclude);
        g_ptr_array_add(exclude_rules, g_steal_pointer(&exclude));
    }
    fsearch_database_exclude_manager_set_exclude_hidden(excludes, adw_switch_row_get_active(p->hidden));
    gboolean reindex = !fsearch_database_include_manager_equal(p->config->includes, includes)
        || !fsearch_database_exclude_manager_equal(p->config->excludes, excludes);
    if (reindex) {
        g_set_object(&p->config->includes, includes);
        g_set_object(&p->config->excludes, excludes);
    }
    if (reindex) {
        p->callbacks->changed(FSEARCH_PREFERENCES_INDEX, p->data);
    }
    for (guint i = 0; i < p->rows->len; i++) {
        AdwExpanderRow *row = g_ptr_array_index(p->rows, i);
        FsearchDatabaseInclude *include = g_ptr_array_index(include_rules, i);
        g_object_set_data_full(G_OBJECT(row), "include", fsearch_database_include_ref(include),
                               (GDestroyNotify)fsearch_database_include_unref);
        GtkEditable *entry = g_object_get_data(G_OBJECT(row), "include-path");
        adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), gtk_editable_get_text(entry));
    }
    for (guint i = 0; i < p->excluded_rows->len; i++) {
        AdwExpanderRow *row = g_ptr_array_index(p->excluded_rows, i);
        FsearchDatabaseExclude *exclude = g_ptr_array_index(exclude_rules, i);
        g_object_set_data_full(G_OBJECT(row), "exclude", fsearch_database_exclude_ref(exclude),
                               (GDestroyNotify)fsearch_database_exclude_unref);
        GtkEditable *entry = g_object_get_data(G_OBJECT(row), "pattern");
        adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), gtk_editable_get_text(entry));
    }
    prefs_save(p);
}
static void prefs_free(gpointer data) {
    Prefs *p = data;
    g_ptr_array_unref(p->rows);
    g_ptr_array_unref(p->excluded_rows);
    g_ptr_array_unref(p->filter_rows);
    g_free(p);
}
static void remove_location(GtkButton *button, gpointer data) {
    Prefs *p = data;
    GtkWidget *row = g_object_get_data(G_OBJECT(button), "location-row");
    gboolean exclusion = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(row), "exclusion"));
    g_ptr_array_remove(exclusion ? p->excluded_rows : p->rows, row);
    adw_preferences_group_remove(exclusion ? p->exclusions : p->locations, row);
}
static void add_rule_switch(AdwExpanderRow *row, const char *key, const char *title, gboolean active) {
    AdwSwitchRow *option = ADW_SWITCH_ROW(adw_switch_row_new());
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(option), title);
    adw_switch_row_set_active(option, active);
    adw_expander_row_add_row(row, GTK_WIDGET(option));
    g_object_set_data(G_OBJECT(row), key, option);
}

static void
add_rule_entry(AdwExpanderRow *row, const char *key, const char *title, const char *text) {
    AdwEntryRow *entry = ADW_ENTRY_ROW(adw_entry_row_new());
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(entry), title);
    gtk_editable_set_text(GTK_EDITABLE(entry), text);
    adw_expander_row_add_row(row, GTK_WIDGET(entry));
    g_object_set_data(G_OBJECT(row), key, entry);
}

static void
add_rule_combo(AdwExpanderRow *row, const char *key, const char *title,
               const char * const *choices, guint selected) {
    AdwComboRow *combo = ADW_COMBO_ROW(adw_combo_row_new());
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(combo), title);
    g_autoptr(GtkStringList) model = gtk_string_list_new(choices);
    adw_combo_row_set_model(combo, G_LIST_MODEL(model));
    adw_combo_row_set_selected(combo, selected);
    adw_expander_row_add_row(row, GTK_WIDGET(combo));
    g_object_set_data(G_OBJECT(row), key, combo);
}

static AdwExpanderRow *append_rule(Prefs *p, const char *label, gboolean exclusion) {
    AdwExpanderRow *row = ADW_EXPANDER_ROW(adw_expander_row_new());
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), label);
    GtkWidget *remove = gtk_button_new_from_icon_name("list-remove-symbolic");
    gtk_widget_set_valign(remove, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(remove, "flat");
    gtk_widget_set_tooltip_text(remove, exclusion ? _("Remove exclusion") : _("Remove search location"));
    adw_expander_row_add_suffix(row, remove);
    g_object_set_data(G_OBJECT(remove), "location-row", row);
    g_signal_connect(remove, "clicked", G_CALLBACK(remove_location), p);
    g_object_set_data(G_OBJECT(row), "exclusion", GINT_TO_POINTER(exclusion));
    g_ptr_array_add(exclusion ? p->excluded_rows : p->rows, row);
    adw_preferences_group_add(exclusion ? p->exclusions : p->locations, GTK_WIDGET(row));
    return row;
}

static void
monitor_changed(AdwSwitchRow *monitor, GParamSpec *pspec, gpointer data) {
    (void)pspec;
    AdwSwitchRow *scan = data;
    gboolean active = adw_switch_row_get_active(monitor);
    if (active) adw_switch_row_set_active(scan, TRUE);
    gtk_widget_set_sensitive(GTK_WIDGET(scan), !active);
}

static void append_include(Prefs *p, FsearchDatabaseInclude *include) {
    g_autofree char *label = g_filename_display_name(fsearch_database_include_get_path(include));
    AdwExpanderRow *row = append_rule(p, label, FALSE);
    g_object_set_data_full(G_OBJECT(row), "include", fsearch_database_include_ref(include),
                           (GDestroyNotify)fsearch_database_include_unref);
    add_rule_entry(row, "include-path", _("Path"), label);
    add_rule_switch(row, "active", _("Enabled"), fsearch_database_include_get_active(include));
    add_rule_switch(row, "one-fs", _("Stay on this filesystem"), fsearch_database_include_get_one_file_system(include));
    add_rule_switch(row, "monitor", _("Watch for changes"), fsearch_database_include_get_monitored(include));
    add_rule_switch(row, "scan", _("Scan after launch"), fsearch_database_include_get_scan_after_launch(include)
                    || fsearch_database_include_get_monitored(include));
    AdwSwitchRow *monitor = g_object_get_data(G_OBJECT(row), "monitor");
    AdwSwitchRow *scan = g_object_get_data(G_OBJECT(row), "scan");
    monitor_changed(monitor, NULL, scan);
    g_signal_connect_object(monitor, "notify::active", G_CALLBACK(monitor_changed), scan, 0);
}

static void
add_include_path(GtkButton *button, gpointer data) {
    (void)button;
    Prefs *p = data;
    g_autoptr(FsearchDatabaseInclude) include = fsearch_database_include_new("", TRUE, TRUE, FALSE, FALSE, 0);
    append_include(p, include);
    AdwExpanderRow *row = g_ptr_array_index(p->rows, p->rows->len - 1);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), _("New Location"));
    adw_expander_row_set_expanded(row, TRUE);
    gtk_widget_grab_focus(g_object_get_data(G_OBJECT(row), "include-path"));
}

static void append_exclude(Prefs *p, FsearchDatabaseExclude *exclude) {
    g_autofree char *label = g_utf8_make_valid(fsearch_database_exclude_get_pattern(exclude), -1);
    AdwExpanderRow *row = append_rule(p, label, TRUE);
    g_object_set_data_full(G_OBJECT(row), "exclude", fsearch_database_exclude_ref(exclude),
                           (GDestroyNotify)fsearch_database_exclude_unref);
    const char *types[] = {_("Fixed"), _("Wildcard"), _("Regular Expression"), NULL};
    const char *scopes[] = {_("Full Path"), _("Name"), NULL};
    const char *targets[] = {_("Files and Folders"), _("Files"), _("Folders"), NULL};
    add_rule_entry(row, "pattern", _("Pattern"), label);
    add_rule_combo(row, "type", _("Type"), types, fsearch_database_exclude_get_exclude_type(exclude));
    add_rule_combo(row, "scope", _("Match"), scopes, fsearch_database_exclude_get_match_scope(exclude));
    add_rule_combo(row, "target", _("Target"), targets, fsearch_database_exclude_get_target(exclude));
    add_rule_switch(row, "active", _("Enabled"), fsearch_database_exclude_get_active(exclude));
}

static void
add_exclusion_rule(GtkButton *button, gpointer data) {
    (void)button;
    Prefs *p = data;
    g_autoptr(FsearchDatabaseExclude) rule = fsearch_database_exclude_new("", TRUE,
        FSEARCH_DATABASE_EXCLUDE_TYPE_WILDCARD, FSEARCH_DATABASE_EXCLUDE_MATCH_SCOPE_BASENAME,
        FSEARCH_DATABASE_EXCLUDE_TARGET_BOTH);
    append_exclude(p, rule);
    AdwExpanderRow *row = g_ptr_array_index(p->excluded_rows, p->excluded_rows->len - 1);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), _("New Rule"));
    adw_expander_row_set_expanded(row, TRUE);
    gtk_widget_grab_focus(g_object_get_data(G_OBJECT(row), "pattern"));
}

static void
reset_exclusions(GtkButton *button, gpointer data) {
    (void)button;
    Prefs *p = data;
    while (p->excluded_rows->len) {
        GtkWidget *row = g_ptr_array_index(p->excluded_rows, p->excluded_rows->len - 1);
        g_ptr_array_remove_index(p->excluded_rows, p->excluded_rows->len - 1);
        adw_preferences_group_remove(p->exclusions, row);
    }
    g_autoptr(FsearchDatabaseExcludeManager) defaults = fsearch_database_exclude_manager_new_with_defaults();
    g_autoptr(GPtrArray) excludes = fsearch_database_exclude_manager_get_excludes(defaults);
    for (guint i = 0; i < excludes->len; i++) append_exclude(p, g_ptr_array_index(excludes, i));
    adw_switch_row_set_active(p->hidden, fsearch_database_exclude_manager_get_exclude_hidden(defaults));
}

static void append_location(Prefs *p, const char *path, gboolean exclusion) {
    g_autofree char *canonical = g_canonicalize_filename(path, NULL);
    if (exclusion) {
        g_autoptr(FsearchDatabaseExclude) rule = fsearch_database_exclude_new(canonical, TRUE,
            FSEARCH_DATABASE_EXCLUDE_TYPE_FIXED, FSEARCH_DATABASE_EXCLUDE_MATCH_SCOPE_FULL_PATH,
            FSEARCH_DATABASE_EXCLUDE_TARGET_FOLDERS);
        for (guint i = 0; i < p->excluded_rows->len; i++) {
            GObject *row = g_ptr_array_index(p->excluded_rows, i);
            if (g_str_equal(exclude_pattern_from_row(row), canonical)
                && adw_switch_row_get_active(g_object_get_data(row, "active"))
                && adw_combo_row_get_selected(g_object_get_data(row, "type")) == FSEARCH_DATABASE_EXCLUDE_TYPE_FIXED
                && adw_combo_row_get_selected(g_object_get_data(row, "scope")) == FSEARCH_DATABASE_EXCLUDE_MATCH_SCOPE_FULL_PATH
                && adw_combo_row_get_selected(g_object_get_data(row, "target")) == FSEARCH_DATABASE_EXCLUDE_TARGET_FOLDERS) {
                return;
            }
        }
        append_exclude(p, rule);
    }
    else {
        g_autoptr(FsearchDatabaseInclude) include = fsearch_database_include_new(canonical, TRUE, TRUE, FALSE, FALSE, 0);
        for (guint i = 0; i < p->rows->len; i++) {
            GObject *row = g_ptr_array_index(p->rows, i);
            if (g_str_equal(include_path_from_row(row), canonical)) {
                return;
            }
        }
        append_include(p, include);
    }
}
static void folder_chosen(GObject *source, GAsyncResult *result, gpointer data) {
    AdwPreferencesDialog *dialog = data;
    Prefs *p = g_object_get_data(G_OBJECT(dialog), "prefs");
    gboolean exclusion = GPOINTER_TO_INT(g_object_get_data(source, "exclusion"));
    g_autoptr(GError) error = NULL;
    g_autoptr(GFile) f = gtk_file_dialog_select_folder_finish(GTK_FILE_DIALOG(source), result, &error);
    if (f && gtk_widget_get_root(GTK_WIDGET(dialog))) {
        g_autofree char *path = g_file_get_path(f);
        if (path && g_path_is_absolute(path) && g_file_test(path, G_FILE_TEST_IS_DIR)) append_location(p, path, exclusion);
        else adw_preferences_dialog_add_toast(dialog, adw_toast_new(_("Choose an existing local folder.")));
    }
    g_object_unref(dialog);
}
static void choose_folder(GtkButton *button, gpointer data) {
    Prefs *p = data;
    gboolean exclusion = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "exclusion"));
    g_autoptr(GtkFileDialog) dialog = gtk_file_dialog_new();
    g_object_set_data(G_OBJECT(dialog), "exclusion", GINT_TO_POINTER(exclusion));
    gtk_file_dialog_set_title(dialog, exclusion ? _("Exclude Folder") : _("Add Search Location"));
    gtk_file_dialog_select_folder(dialog, p->window, NULL, folder_chosen, g_object_ref(p->dialog));
}
static void
remove_filter_row(GtkButton *button, gpointer data) {
    Prefs *p = data;
    GtkWidget *row = g_object_get_data(G_OBJECT(button), "filter-row");
    g_ptr_array_remove(p->filter_rows, row);
    adw_preferences_group_remove(p->filters, row);
}

static void
move_filter_row(GtkButton *button, gpointer data) {
    Prefs *p = data;
    GtkWidget *row = g_object_get_data(G_OBJECT(button), "filter-row");
    int direction = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "direction"));
    guint pos;
    if (!g_ptr_array_find(p->filter_rows, row, &pos)) return;
    gint next = (gint)pos + direction;
    if (next < 0 || (guint)next >= p->filter_rows->len) return;
    p->filter_rows->pdata[pos] = p->filter_rows->pdata[next];
    p->filter_rows->pdata[next] = row;
    for (guint i = 0; i < p->filter_rows->len; i++) {
        GtkWidget *item = g_ptr_array_index(p->filter_rows, i);
        g_object_ref(item);
        adw_preferences_group_remove(p->filters, item);
    }
    for (guint i = 0; i < p->filter_rows->len; i++) {
        GtkWidget *item = g_ptr_array_index(p->filter_rows, i);
        adw_preferences_group_add(p->filters, item);
        g_object_unref(item);
    }
}

static void
append_filter_row(Prefs *p, FsearchFilter *filter) {
    AdwExpanderRow *row = ADW_EXPANDER_ROW(adw_expander_row_new());
    adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
    adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), filter->name);
    const char *icons[] = {"go-up-symbolic", "go-down-symbolic", "list-remove-symbolic"};
    const char *labels[] = {_("Move Up"), _("Move Down"), _("Remove Filter")};
    for (guint i = 0; i < G_N_ELEMENTS(icons); i++) {
        GtkWidget *button = gtk_button_new_from_icon_name(icons[i]);
        gtk_widget_add_css_class(button, "flat");
        gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
        gtk_widget_set_tooltip_text(button, labels[i]);
        g_object_set_data(G_OBJECT(button), "filter-row", row);
        if (i < 2) {
            g_object_set_data(G_OBJECT(button), "direction", GINT_TO_POINTER(i == 0 ? -1 : 1));
            g_signal_connect(button, "clicked", G_CALLBACK(move_filter_row), p);
        }
        else g_signal_connect(button, "clicked", G_CALLBACK(remove_filter_row), p);
        adw_expander_row_add_suffix(row, button);
    }
    add_rule_entry(row, "name", _("Name"), filter->name);
    add_rule_entry(row, "macro", _("Macro"), filter->macro);
    add_rule_entry(row, "query", _("Search"), filter->query);
    add_rule_switch(row, "case", _("Match Case"), filter->flags & QUERY_FLAG_MATCH_CASE);
    add_rule_switch(row, "path", _("Search in Path"), filter->flags & QUERY_FLAG_SEARCH_IN_PATH);
    add_rule_switch(row, "regex", _("Enable RegEx"), filter->flags & QUERY_FLAG_REGEX);
    g_ptr_array_add(p->filter_rows, row);
    adw_preferences_group_add(p->filters, GTK_WIDGET(row));
}

static void
add_filter_row(GtkButton *button, gpointer data) {
    (void)button;
    Prefs *p = data;
    g_autoptr(FsearchFilter) filter = fsearch_filter_new(_("New Filter"), NULL, NULL, 0);
    append_filter_row(p, filter);
    AdwExpanderRow *row = g_ptr_array_index(p->filter_rows, p->filter_rows->len - 1);
    adw_expander_row_set_expanded(row, TRUE);
    gtk_widget_grab_focus(g_object_get_data(G_OBJECT(row), "name"));
}

static void
reset_filters(GtkButton *button, gpointer data) {
    (void)button;
    Prefs *p = data;
    while (p->filter_rows->len) {
        GtkWidget *row = g_ptr_array_index(p->filter_rows, p->filter_rows->len - 1);
        g_ptr_array_remove_index(p->filter_rows, p->filter_rows->len - 1);
        adw_preferences_group_remove(p->filters, row);
    }
    g_autoptr(FsearchFilterManager) defaults = fsearch_filter_manager_new_with_defaults();
    for (guint i = 0; i < fsearch_filter_manager_get_num_filters(defaults); i++) {
        g_autoptr(FsearchFilter) filter = fsearch_filter_manager_get_filter(defaults, i);
        append_filter_row(p, filter);
    }
}

static void
apply_filters(GtkButton *button, gpointer data) {
    (void)button;
    Prefs *p = data;
    g_autoptr(FsearchFilterManager) filters = fsearch_filter_manager_new();
    for (guint i = 0; i < p->filter_rows->len; i++) {
        AdwExpanderRow *row = g_ptr_array_index(p->filter_rows, i);
        GtkEditable *entry = g_object_get_data(G_OBJECT(row), "name");
        const char *name = gtk_editable_get_text(entry);
        if (!*name) {
            adw_preferences_dialog_add_toast(p->dialog, adw_toast_new(_("A filter name is required.")));
            gtk_widget_grab_focus(GTK_WIDGET(entry));
            return;
        }
        FsearchQueryFlags flags = 0;
        if (adw_switch_row_get_active(g_object_get_data(G_OBJECT(row), "case"))) flags |= QUERY_FLAG_MATCH_CASE;
        if (adw_switch_row_get_active(g_object_get_data(G_OBJECT(row), "path"))) flags |= QUERY_FLAG_SEARCH_IN_PATH;
        if (adw_switch_row_get_active(g_object_get_data(G_OBJECT(row), "regex"))) flags |= QUERY_FLAG_REGEX;
        g_autoptr(FsearchFilter) filter = fsearch_filter_new(name,
            gtk_editable_get_text(g_object_get_data(G_OBJECT(row), "macro")),
            gtk_editable_get_text(g_object_get_data(G_OBJECT(row), "query")), flags);
        fsearch_filter_manager_append_filter(filters, filter);
    }
    if (fsearch_filter_manager_cmp(p->config->filters, filters)) return;
    p->callbacks->apply_filters(filters, p->data);
    for (guint i = 0; i < p->filter_rows->len; i++) {
        AdwExpanderRow *row = g_ptr_array_index(p->filter_rows, i);
        g_autoptr(FsearchFilter) filter = fsearch_filter_manager_get_filter(p->config->filters, i);
        gtk_editable_set_text(g_object_get_data(G_OBJECT(row), "name"), filter->name);
        adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), filter->name);
    }
    prefs_save(p);
}

static void
config_switch_changed(AdwSwitchRow *row, GParamSpec *pspec, gpointer data) {
    (void)pspec;
    Prefs *p = data;
    bool *field = g_object_get_data(G_OBJECT(row), "config-field");
    FsearchPreferencesChange change = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(row), "config-change"));
    *field = adw_switch_row_get_active(row);
    if (field == &p->config->search_as_you_type && !*field) change = FSEARCH_PREFERENCES_INTERFACE;
    p->callbacks->changed(change, p->data);
    prefs_save(p);
}

static void
after_open_changed(AdwComboRow *row, GParamSpec *pspec, gpointer data) {
    (void)pspec;
    Prefs *p = data;
    guint selected = adw_combo_row_get_selected(row);
    if (selected >= N_ACTIONS_AFTER_OPEN) return;
    p->config->action_after_file_open = selected;
    prefs_save(p);
}

void
fsearch_application_preferences_present(GtkWindow *window,
                                        FsearchConfig *config,
                                        const FsearchPreferencesCallbacks *callbacks,
                                        gpointer data) {
    g_autoptr(GtkBuilder) builder = gtk_builder_new_from_resource(
        "/io/github/cboxdoerfer/FSearch/fsearch_application_preferences.ui");
    Prefs *p = g_new0(Prefs, 1);
    p->window = window;
    p->config = config;
    p->callbacks = callbacks;
    p->data = data;
    p->rows = g_ptr_array_new();
    p->excluded_rows = g_ptr_array_new();
    p->filter_rows = g_ptr_array_new();
    p->dialog = ADW_PREFERENCES_DIALOG(gtk_builder_get_object(builder, "preferences"));
    p->locations = ADW_PREFERENCES_GROUP(gtk_builder_get_object(builder, "locations"));
    p->exclusions = ADW_PREFERENCES_GROUP(gtk_builder_get_object(builder, "exclusions"));
    p->filters = ADW_PREFERENCES_GROUP(gtk_builder_get_object(builder, "filters"));
    p->hidden = ADW_SWITCH_ROW(gtk_builder_get_object(builder, "exclude_hidden"));
    g_object_set_data_full(G_OBJECT(p->dialog), "prefs", p, prefs_free);

    GObject *apply = gtk_builder_get_object(builder, "apply");
    GObject *add = gtk_builder_get_object(builder, "add_location");
    GObject *exclude = gtk_builder_get_object(builder, "add_exclusion");
    g_signal_connect(apply, "clicked", G_CALLBACK(apply_preferences), p);
    g_signal_connect(add, "clicked", G_CALLBACK(choose_folder), p);
    g_signal_connect(gtk_builder_get_object(builder, "add_include_path"), "clicked", G_CALLBACK(add_include_path), p);
    g_object_set_data(exclude, "exclusion", GINT_TO_POINTER(TRUE));
    g_signal_connect(exclude, "clicked", G_CALLBACK(choose_folder), p);
    g_signal_connect(gtk_builder_get_object(builder, "add_exclusion_rule"), "clicked", G_CALLBACK(add_exclusion_rule), p);
    g_signal_connect(gtk_builder_get_object(builder, "reset_exclusions"), "clicked", G_CALLBACK(reset_exclusions), p);
    g_signal_connect(gtk_builder_get_object(builder, "add_filter"), "clicked", G_CALLBACK(add_filter_row), p);
    g_signal_connect(gtk_builder_get_object(builder, "reset_filters"), "clicked", G_CALLBACK(reset_filters), p);
    g_signal_connect(gtk_builder_get_object(builder, "apply_filters"), "clicked", G_CALLBACK(apply_filters), p);
    for (guint i = 0; i < fsearch_filter_manager_get_num_filters(config->filters); i++) {
        g_autoptr(FsearchFilter) filter = fsearch_filter_manager_get_filter(config->filters, i);
        append_filter_row(p, filter);
    }

    g_autoptr(GPtrArray) includes = fsearch_database_include_manager_get_includes(config->includes);
    for (guint i = 0; i < includes->len; i++) {
        append_include(p, g_ptr_array_index(includes, i));
    }
    g_autoptr(GPtrArray) excludes = fsearch_database_exclude_manager_get_excludes(config->excludes);
    for (guint i = 0; i < excludes->len; i++) {
        append_exclude(p, g_ptr_array_index(excludes, i));
    }
    adw_switch_row_set_active(p->hidden, fsearch_database_exclude_manager_get_exclude_hidden(config->excludes));

    const struct {
        const char *id;
        bool *field;
        FsearchPreferencesChange change;
    } switches[] = {
        {"auto_search_in_path", &config->auto_search_in_path, FSEARCH_PREFERENCES_SEARCH},
        {"auto_match_case", &config->auto_match_case, FSEARCH_PREFERENCES_SEARCH},
        {"search_as_you_type", &config->search_as_you_type, FSEARCH_PREFERENCES_SEARCH},
        {"hide_results_on_empty_search", &config->hide_results_on_empty_search, FSEARCH_PREFERENCES_SEARCH},
        {"enable_dark_theme", &config->enable_dark_theme, FSEARCH_PREFERENCES_INTERFACE},
        {"exit_on_escape", &config->exit_on_escape, FSEARCH_PREFERENCES_INTERFACE},
        {"restore_window_size", &config->restore_window_size, FSEARCH_PREFERENCES_SAVE_ONLY},
        {"restore_column_config", &config->restore_column_config, FSEARCH_PREFERENCES_SAVE_ONLY},
        {"restore_sort_order", &config->restore_sort_order, FSEARCH_PREFERENCES_SAVE_ONLY},
        {"show_listview_icons", &config->show_listview_icons, FSEARCH_PREFERENCES_ROWS},
        {"enable_list_tooltips", &config->enable_list_tooltips, FSEARCH_PREFERENCES_ROWS},
        {"show_base_2_units", &config->show_base_2_units, FSEARCH_PREFERENCES_ROWS},
        {"highlight_search_terms", &config->highlight_search_terms, FSEARCH_PREFERENCES_ROWS},
        {"single_click_open", &config->single_click_open, FSEARCH_PREFERENCES_INTERFACE},
        {"double_click_path", &config->double_click_path, FSEARCH_PREFERENCES_SAVE_ONLY},
        {"show_indexing_status", &config->show_indexing_status, FSEARCH_PREFERENCES_INTERFACE},
        {"launch_desktop_files", &config->launch_desktop_files, FSEARCH_PREFERENCES_SAVE_ONLY},
        {"show_dialog_failed_opening", &config->show_dialog_failed_opening, FSEARCH_PREFERENCES_SAVE_ONLY},
        {"action_after_file_open_keyboard", &config->action_after_file_open_keyboard, FSEARCH_PREFERENCES_SAVE_ONLY},
        {"action_after_file_open_mouse", &config->action_after_file_open_mouse, FSEARCH_PREFERENCES_SAVE_ONLY},
        {"compact", &config->compact_rows, FSEARCH_PREFERENCES_COLUMNS},
        {"separators", &config->show_row_separators, FSEARCH_PREFERENCES_COLUMNS},
        {"path", &config->show_path_column, FSEARCH_PREFERENCES_COLUMNS},
        {"type", &config->show_type_column, FSEARCH_PREFERENCES_COLUMNS},
        {"size", &config->show_size_column, FSEARCH_PREFERENCES_COLUMNS},
        {"modified", &config->show_modified_column, FSEARCH_PREFERENCES_COLUMNS},
        {"extension", &config->show_extension_column, FSEARCH_PREFERENCES_COLUMNS},
    };
    for (guint i = 0; i < G_N_ELEMENTS(switches); i++) {
        AdwSwitchRow *row = ADW_SWITCH_ROW(gtk_builder_get_object(builder, switches[i].id));
        adw_switch_row_set_active(row, *switches[i].field);
        g_object_set_data(G_OBJECT(row), "config-field", switches[i].field);
        g_object_set_data(G_OBJECT(row), "config-change", GINT_TO_POINTER(switches[i].change));
        g_signal_connect(row, "notify::active", G_CALLBACK(config_switch_changed), p);
    }

    AdwComboRow *after_open = ADW_COMBO_ROW(gtk_builder_get_object(builder, "action_after_file_open"));
    const char *actions[] = {_("Do Nothing"), _("Minimize Window"), _("Close Window"), NULL};
    g_autoptr(GtkStringList) action_model = gtk_string_list_new(actions);
    adw_combo_row_set_model(after_open, G_LIST_MODEL(action_model));
    adw_combo_row_set_selected(after_open, config->action_after_file_open < N_ACTIONS_AFTER_OPEN
        ? config->action_after_file_open : ACTION_AFTER_OPEN_NOTHING);
    g_signal_connect(after_open, "notify::selected", G_CALLBACK(after_open_changed), p);

    adw_dialog_present(ADW_DIALOG(p->dialog), GTK_WIDGET(window));
}
