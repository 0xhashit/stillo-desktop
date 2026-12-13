/* Search results from plugins. A plugin that lists `search` in Provides= owns its plugin ID on the session
 * bus and exports org.stillo.SearchProvider1 at /org/stillo/SearchProvider (or the org.fagran names, see
 * src/plugins/api.c):
 *   GetResults(as terms) -> a(ssss)  result ID, title, description, icon name
 *   Activate(s result, as terms, u timestamp)
 * Each provider gets a short deadline so a slow or broken plugin cannot hold up the library. */
#include "shell.h"
#include "../plugins/plugins.h"

#define DEADLINE_MS 450
#define MAX_PER_PROVIDER 5

typedef struct {
    GtkWidget *list;
    char *provider;
    char **terms;
    void (*done)(void);
    GCancellable *cancel;
} Query;

static GCancellable *current;
static int outstanding;
static GDBusConnection *bus;

static void query_free(Query *q) {
    g_object_unref(q->list);
    g_free(q->provider);
    g_strfreev(q->terms);
    g_object_unref(q->cancel);
    g_free(q);
}

static void style(GtkWidget *widget, const char *name) {
    gtk_style_context_add_class(gtk_widget_get_style_context(widget), name);
}

static void add_row(Query *q, const char *id, const char *title, const char *description, const char *icon) {
    GtkWidget *row = gtk_list_box_row_new();
    g_object_set_data_full(G_OBJECT(row), "fg-plugin", g_strdup(q->provider), g_free);
    g_object_set_data_full(G_OBJECT(row), "fg-result", g_strdup(id), g_free);
    g_object_set_data_full(G_OBJECT(row), "fg-terms", g_strdupv(q->terms), (GDestroyNotify)g_strfreev);
    GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 9);
    GtkWidget *image = gtk_image_new_from_icon_name(icon && *icon ? icon : "system-search-symbolic",
                                                    GTK_ICON_SIZE_BUTTON);
    gtk_image_set_pixel_size(GTK_IMAGE(image), 22);
    gtk_box_pack_start(GTK_BOX(line), image, FALSE, FALSE, 0);
    GtkWidget *text = gtk_label_new(title);
    gtk_label_set_xalign(GTK_LABEL(text), 0);
    gtk_label_set_ellipsize(GTK_LABEL(text), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(line), text, TRUE, TRUE, 0);
    if (description && *description) {
        GtkWidget *detail = gtk_label_new(description);
        gtk_label_set_max_width_chars(GTK_LABEL(detail), 22);
        gtk_label_set_ellipsize(GTK_LABEL(detail), PANGO_ELLIPSIZE_END);
        style(detail, "fg-secondary");
        gtk_box_pack_end(GTK_BOX(line), detail, FALSE, FALSE, 0);
        gtk_widget_set_tooltip_text(row, description);
    }
    gtk_container_add(GTK_CONTAINER(row), line);
    gtk_container_add(GTK_CONTAINER(q->list), row);
    gtk_widget_show_all(row);
}

static void results_ready(GObject *source, GAsyncResult *result, gpointer data) {
    (void)source;
    Query *q = data;
    GError *error = NULL;
    GVariant *reply = fg_plugin_call_finish(result, &error);
    gboolean live = !g_cancellable_is_cancelled(q->cancel);
    if (live) outstanding--;
    if (reply) {
        fg_plugins_report(q->provider, "search", NULL);
        if (live) {
            GVariantIter *iter;
            const char *id, *title, *description, *icon;
            g_variant_get(reply, "(a(ssss))", &iter);
            for (int n = 0; n < MAX_PER_PROVIDER &&
                 g_variant_iter_next(iter, "(&s&s&s&s)", &id, &title, &description, &icon); n++)
                if (*title) add_row(q, id, title, description, icon);
            g_variant_iter_free(iter);
        }
        g_variant_unref(reply);
    } else if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        fg_plugins_report(q->provider, "search", g_error_matches(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT)
                          ? "did not answer within half a second" : error->message);
    }
    if (error) g_error_free(error);
    if (live && q->done) q->done();
    query_free(q);
}

void fg_plugin_search_cancel(void) {
    if (current) g_cancellable_cancel(current);
    g_clear_object(&current);
    outstanding = 0;
}

gboolean fg_plugin_search_pending(void) {
    return outstanding > 0;
}

void fg_plugin_search_start(const char *text, GtkWidget *list, void (*done)(void)) {
    fg_plugin_search_cancel();
    if (!text || !*text) return;
    if (!bus) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    if (!bus) return;
    char **providers = fg_plugins_providers("search");
    if (!providers[0]) { g_strfreev(providers); return; }
    current = g_cancellable_new();
    /* The user's words in lower case, punctuation kept: sums and ":smile" prefixes need it. */
    g_autofree char *lower = g_utf8_strdown(text, -1);
    char **terms = g_strsplit_set(g_strstrip(lower), " \t\n", -1);
    guint kept = 0;
    for (guint n = 0; terms[n]; n++) {
        if (*terms[n]) terms[kept++] = terms[n];
        else g_free(terms[n]);
    }
    terms[kept] = NULL;
    for (guint n = 0; providers[n]; n++) {
        Query *q = g_new0(Query, 1);
        q->list = g_object_ref(list);
        q->provider = g_strdup(providers[n]);
        q->terms = g_strdupv(terms);
        q->done = done;
        q->cancel = g_object_ref(current);
        outstanding++;
        fg_plugin_call(bus, q->provider, FG_PLUGIN_SEARCH, "GetResults",
            g_variant_new("(^as)", terms), G_VARIANT_TYPE("(a(ssss))"), G_DBUS_CALL_FLAGS_NO_AUTO_START,
            DEADLINE_MS, q->cancel, results_ready, q);
    }
    g_strfreev(terms);
    g_strfreev(providers);
}

static void activated(GObject *source, GAsyncResult *result, gpointer data) {
    (void)source;
    char *provider = data;
    GError *error = NULL;
    GVariant *reply = fg_plugin_call_finish(result, &error);
    if (reply) g_variant_unref(reply);
    else {
        fg_plugins_report(provider, "search", error->message);
        g_error_free(error);
    }
    g_free(provider);
}

gboolean fg_plugin_search_activate(GtkListBoxRow *row) {
    const char *provider = g_object_get_data(G_OBJECT(row), "fg-plugin");
    const char *id = g_object_get_data(G_OBJECT(row), "fg-result");
    char **terms = g_object_get_data(G_OBJECT(row), "fg-terms");
    if (!provider || !id || !bus) return FALSE;
    fg_plugin_call(bus, provider, FG_PLUGIN_SEARCH, "Activate",
        g_variant_new("(s^asu)", id, terms, gtk_get_current_event_time()), NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START,
        2000, NULL, activated, g_strdup(provider));
    return TRUE;
}
