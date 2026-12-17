/* stillo-installer: the Stillo installation app.
 * Same row language as Stillo Settings (settings.css: cards, rows, icon tiles, check marks, segmented controls),
 * on a frosted window: the blurred Stillo wallpaper under a translucent sidebar and content sheet, as in the
 * notification center and the lock screen. The location list is zone.tab with every Russian zone from
 * zone1970.tab removed, so the map never has a Russian city to point at.
 *
 * The window runs as the live user and never writes a disk itself: Install starts a second copy of this program
 * as root (stillo-installer --apply, through sudo) and shows the progress it reports. Outside the installation
 * image the window is a preview and Install only plays the steps. */
#define _GNU_SOURCE /* explicit_bzero, symlink */
#include "../core/appearance.h"
#include "apps.h"
#include "disks.h"
#include "install.h"
#include "map.h"
#include "zones.h"

#include <cairo.h>
#include <gtk/gtk.h>
#ifdef GDK_WINDOWING_X11
#include <gdk/gdkx.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef STILLO_INSTALLER_CSS
#define STILLO_INSTALLER_CSS "/usr/share/stillo/installer.css"
#endif
#ifndef STILLO_SETTINGS_CSS
#define STILLO_SETTINGS_CSS "/usr/share/stillo/settings.css"
#endif
#ifndef STILLO_DCONF_PROFILE
#define STILLO_DCONF_PROFILE "/usr/share/stillo/dconf-profile"
#endif

enum { PAGE_WELCOME, PAGE_LOCATION, PAGE_KEYBOARD, PAGE_DISK, PAGE_ACCOUNT, PAGE_APPS, PAGE_REVIEW, PAGE_INSTALL, PAGE_DONE,
       PAGE_FAILED, PAGE_COUNT };
#define STEP_COUNT 8 /* the sidebar lists Welcome to Install; Done and Failed finish the Install step */

static const char *const step_title[STEP_COUNT] = {"Language", "Location", "Keyboard", "Disk", "Account", "Apps", "Review",
                                                   "Install"};
static const char *const page_icon[PAGE_COUNT] = {
    "preferences-desktop-locale-symbolic", "find-location-symbolic", "input-keyboard-symbolic", "drive-harddisk-symbolic",
    "avatar-default-symbolic", "view-app-grid-symbolic", "emblem-documents-symbolic", "system-software-install-symbolic", "object-select-symbolic",
    "dialog-warning-symbolic"};

/* ---- state ---------------------------------------------------------------- */

static int page_index, reached;
static GtkWidget *window, *titlebar, *body_box, *contents, *scroller, *back_button, *next_button, *footer_hint;
static GtkWidget *step_rows[STEP_COUNT];

static char *language, *zone_name, *layout_name, *variant_name, *layout_query, *city_query;
static char *disk_path, *filesystem_kind, *swap_kind, *boot_kind, *kernel_kind, *updates_kind;
static char *person_name, *user_name, *host_name, *secret, *secret_again, *passphrase, *passphrase_again, *confirm_text;
static gboolean user_name_edited, host_name_edited;
static GSettings *interface;
static GtkWidget *mode_buttons, *light_button, *dark_button;
static GdkPixbuf *wallpaper_preview;
static gboolean light_mode;
static gboolean autologin = TRUE, encrypt_disk, preview = TRUE, installing, bios_machine;
static double install_fraction;
static char *install_caption, *install_error;
static GPtrArray *disks;

/* Widgets on the current page that change without a rebuild. */
static GtkWidget *map_area, *clock_label, *zone_label, *city_list, *variant_list, *install_bar, *install_caption_label;
static GtkWidget *install_marks[7], *install_spinners[7];
static GtkWidget *apps_summary, *hint_extra;

/* Apps: the ids of apps.c that are chosen, more packages by name, and what the root helper warned about. */
static GHashTable *apps_chosen;
static char *extra_packages;
static gboolean online, has_nvidia;
static GPtrArray *install_notes;
static GtkWidget *hint_user, *hint_host, *hint_password, *hint_passphrase, *avatar_area;
static GtkWidget *entry_user, *entry_host;

static void go_page(int next);
static void go_page_later(int next);
static void refresh_footer(void);
static GtkWidget *list_card_with_tools(GtkWidget *list, GtkWidget *tool);

typedef struct {
    char *name, *description;
    char **variant_ids;
    char **variant_names;
    int nvariants;
} Layout;

static Layout *layouts;
static int nlayouts;

static const struct {
    const char *title, *english, *locale;
} languages[] = {
    {"Dansk", "Danish", "da_DK.UTF-8"},
    {"Deutsch", "German", "de_DE.UTF-8"},
    {"English (United Kingdom)", NULL, "en_GB.UTF-8"},
    {"English (United States)", NULL, "en_US.UTF-8"},
    {"Español", "Spanish", "es_ES.UTF-8"},
    {"Français", "French", "fr_FR.UTF-8"},
    {"Italiano", "Italian", "it_IT.UTF-8"},
    {"Nederlands", "Dutch", "nl_NL.UTF-8"},
    {"Norsk bokmål", "Norwegian", "nb_NO.UTF-8"},
    {"Polski", "Polish", "pl_PL.UTF-8"},
    {"Português", "Portuguese", "pt_PT.UTF-8"},
    {"Português (Brasil)", "Portuguese (Brazil)", "pt_BR.UTF-8"},
    {"Suomi", "Finnish", "fi_FI.UTF-8"},
    {"Svenska", "Swedish", "sv_SE.UTF-8"},
    {"Čeština", "Czech", "cs_CZ.UTF-8"},
    {"Ελληνικά", "Greek", "el_GR.UTF-8"},
    {"Русский", "Russian", "ru_RU.UTF-8"},
    {"Українська", "Ukrainian", "uk_UA.UTF-8"},
    {"العربية", "Arabic", "ar_EG.UTF-8"},
    {"中文（简体）", "Chinese (Simplified)", "zh_CN.UTF-8"},
    {"日本語", "Japanese", "ja_JP.UTF-8"},
    {"한국어", "Korean", "ko_KR.UTF-8"},
};

static void set_str(char **slot, const char *value) {
    if (*slot == value)
        return;
    char *old = *slot;
    *slot = g_strdup(value);
    g_free(old);
}

static void clear_secret(char **slot) {
    if (*slot)
        explicit_bzero(*slot, strlen(*slot));
    g_clear_pointer(slot, g_free);
}

/* ---- small widgets, in the Settings row language --------------------------- */

static void style(GtkWidget *w, const char *klass) {
    gtk_style_context_add_class(gtk_widget_get_style_context(w), klass);
}

static GtkWidget *label_new(const char *text, const char *klass) {
    GtkWidget *w = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(w), 0);
    gtk_label_set_line_wrap(GTK_LABEL(w), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(w), 70);
    if (klass)
        style(w, klass);
    return w;
}

static GtkWidget *group_new(GtkWidget *body, const char *title, GtkWidget *trailing) {
    GtkWidget *section = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_pack_start(GTK_BOX(body), section, FALSE, FALSE, 0);
    if (title || trailing) {
        GtkWidget *head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        if (title)
            gtk_box_pack_start(GTK_BOX(head), label_new(title, "fg-group-title"), TRUE, TRUE, 0);
        if (trailing)
            gtk_box_pack_end(GTK_BOX(head), trailing, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(section), head, FALSE, FALSE, 0);
    }
    GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    style(card, "fg-card");
    gtk_box_pack_start(GTK_BOX(section), card, FALSE, FALSE, 0);
    return card;
}

static void card_add(GtkWidget *card, GtkWidget *row) {
    GList *kids = gtk_container_get_children(GTK_CONTAINER(card));
    if (kids)
        gtk_box_pack_start(GTK_BOX(card), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL), FALSE, FALSE, 0);
    g_list_free(kids);
    gtk_box_pack_start(GTK_BOX(card), row, FALSE, FALSE, 0);
}

static GtkWidget *tile_new(const char *icon, const char *tint, gboolean large) {
    GtkWidget *tile = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    style(tile, "fg-icon-tile");
    if (large)
        style(tile, "fg-large");
    if (tint && g_str_equal(tint, "active")) {
        style(tile, "fg-active");
    } else if (tint) {
        g_autofree char *name = g_strdup_printf("fg-tint-%s", tint);
        style(tile, name);
        style(tile, "fg-tinted");
    }
    gtk_widget_set_valign(tile, GTK_ALIGN_CENTER);
    gtk_widget_set_halign(tile, GTK_ALIGN_CENTER);
    GtkWidget *image = gtk_image_new_from_icon_name(icon, GTK_ICON_SIZE_BUTTON);
    gtk_image_set_pixel_size(GTK_IMAGE(image), large ? 26 : 18);
    gtk_box_pack_start(GTK_BOX(tile), image, TRUE, TRUE, 0);
    return tile;
}

static GtkWidget *check_new(gboolean shown) {
    GtkWidget *w = gtk_image_new_from_icon_name("object-select-symbolic", GTK_ICON_SIZE_MENU);
    style(w, "fg-check");
    gtk_widget_set_opacity(w, shown ? 1 : 0);
    return w;
}

/* A row: optional tile, title and detail, optional trailing control. Clickable rows are buttons. */
static GtkWidget *row_new(GtkWidget *card, GtkWidget *tile, const char *title, const char *detail, GtkWidget *trailing,
                          gboolean clickable) {
    GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    if (tile)
        gtk_box_pack_start(GTK_BOX(line), tile, FALSE, FALSE, 0);
    GtkWidget *labels = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_valign(labels, GTK_ALIGN_CENTER);
    GtkWidget *name = label_new(title, NULL);
    gtk_label_set_line_wrap(GTK_LABEL(name), FALSE);
    gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(labels), name, FALSE, FALSE, 0);
    if (detail && *detail) {
        GtkWidget *more = label_new(detail, "fg-detail");
        gtk_label_set_max_width_chars(GTK_LABEL(more), trailing ? 34 : 56);
        gtk_box_pack_start(GTK_BOX(labels), more, FALSE, FALSE, 0);
    }
    gtk_box_pack_start(GTK_BOX(line), labels, TRUE, TRUE, 0);
    if (trailing) {
        gtk_widget_set_valign(trailing, GTK_ALIGN_CENTER);
        gtk_box_pack_end(GTK_BOX(line), trailing, FALSE, FALSE, 0);
    }
    GtkWidget *row = line;
    if (clickable) {
        row = gtk_button_new();
        gtk_button_set_relief(GTK_BUTTON(row), GTK_RELIEF_NONE);
        style(row, "fg-choice");
        gtk_container_add(GTK_CONTAINER(row), line);
        g_autofree char *spoken = detail && *detail ? g_strdup_printf("%s, %s", title, detail) : g_strdup(title);
        atk_object_set_name(gtk_widget_get_accessible(row), spoken);
    } else {
        style(line, "fg-row");
    }
    if (card)
        card_add(card, row);
    return row;
}

/* The eye in a password field shows what was typed, so a wrong keyboard layout is seen before it is too late. */
static void reveal_pressed(GtkEntry *entry, GtkEntryIconPosition pos, GdkEvent *event, gpointer data) {
    (void)event;
    (void)data;
    if (pos != GTK_ENTRY_ICON_SECONDARY)
        return;
    gboolean shown = !gtk_entry_get_visibility(entry);
    gtk_entry_set_visibility(entry, shown);
    gtk_entry_set_icon_from_icon_name(entry, pos, shown ? "view-conceal-symbolic" : "view-reveal-symbolic");
    gtk_entry_set_icon_tooltip_text(entry, pos, shown ? "Hide" : "Show what you typed");
}

static GtkWidget *entry_new(const char *text, gboolean hidden, const char *placeholder) {
    GtkWidget *entry = gtk_entry_new();
    if (text)
        gtk_entry_set_text(GTK_ENTRY(entry), text);
    gtk_entry_set_visibility(GTK_ENTRY(entry), !hidden);
    if (hidden) {
        gtk_entry_set_input_purpose(GTK_ENTRY(entry), GTK_INPUT_PURPOSE_PASSWORD);
        gtk_entry_set_icon_from_icon_name(GTK_ENTRY(entry), GTK_ENTRY_ICON_SECONDARY, "view-reveal-symbolic");
        gtk_entry_set_icon_tooltip_text(GTK_ENTRY(entry), GTK_ENTRY_ICON_SECONDARY, "Show what you typed");
        gtk_entry_set_icon_activatable(GTK_ENTRY(entry), GTK_ENTRY_ICON_SECONDARY, TRUE);
        g_signal_connect(entry, "icon-press", G_CALLBACK(reveal_pressed), NULL);
    }
    if (placeholder)
        gtk_entry_set_placeholder_text(GTK_ENTRY(entry), placeholder);
    gtk_entry_set_width_chars(GTK_ENTRY(entry), 24);
    gtk_entry_set_activates_default(GTK_ENTRY(entry), TRUE);
    return entry;
}

/* A field row: title on the left, the entry on the right, and a hint line under both. */
static GtkWidget *field_row(GtkWidget *card, const char *title, GtkWidget *entry, GtkWidget **hint) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    style(box, "fg-row");
    GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    GtkWidget *name = label_new(title, NULL);
    gtk_widget_set_valign(name, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(line), name, TRUE, TRUE, 0);
    gtk_box_pack_end(GTK_BOX(line), entry, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), line, FALSE, FALSE, 0);
    if (hint) {
        *hint = label_new("", "fg-field-hint");
        gtk_label_set_xalign(GTK_LABEL(*hint), 1);
        gtk_widget_set_no_show_all(*hint, TRUE);
        gtk_box_pack_start(GTK_BOX(box), *hint, FALSE, FALSE, 0);
    }
    card_add(card, box);
    return box;
}

static void set_hint(GtkWidget *hint, const char *text, gboolean problem) {
    if (!hint)
        return;
    gtk_label_set_text(GTK_LABEL(hint), text ? text : "");
    GtkStyleContext *ctx = gtk_widget_get_style_context(hint);
    if (problem)
        gtk_style_context_add_class(ctx, "fg-problem");
    else
        gtk_style_context_remove_class(ctx, "fg-problem");
    gtk_widget_set_visible(hint, text && *text);
}

/* Linked buttons that choose one value, as the Settings segmented controls. */
static void segment_toggled(GtkToggleButton *button, gpointer data) {
    if (!gtk_toggle_button_get_active(button))
        return;
    char **slot = g_object_get_data(G_OBJECT(button), "slot");
    set_str(slot, data);
}

static GtkWidget *segmented(char **slot, const char *const *ids, const char *const *labels, int count) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    style(box, "fg-segmented");
    style(box, "linked");
    GSList *group = NULL;
    for (int i = 0; i < count; i++) {
        GtkWidget *button = gtk_radio_button_new_with_label(group, labels[i]);
        group = gtk_radio_button_get_group(GTK_RADIO_BUTTON(button));
        gtk_toggle_button_set_mode(GTK_TOGGLE_BUTTON(button), FALSE);
        if (g_strcmp0(*slot, ids[i]) == 0)
            gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(button), TRUE);
        g_object_set_data(G_OBJECT(button), "slot", slot);
        g_signal_connect(button, "toggled", G_CALLBACK(segment_toggled), (gpointer)ids[i]);
        gtk_box_pack_start(GTK_BOX(box), button, FALSE, FALSE, 0);
    }
    return box;
}

static char *format_size(guint64 bytes) {
    return g_format_size_full(bytes, G_FORMAT_SIZE_DEFAULT);
}

/* The centred head of a page: an icon tile, the title and one sentence. */
static void page_head(GtkWidget *body, const char *title, const char *detail, const char *tint) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    style(box, "fg-hero-head");
    GtkWidget *tile = tile_new(page_icon[page_index], tint ? tint : "active", TRUE);
    gtk_box_pack_start(GTK_BOX(box), tile, FALSE, FALSE, 0);
    GtkWidget *name = label_new(title, "fg-page-title");
    gtk_label_set_xalign(GTK_LABEL(name), 0.5);
    gtk_label_set_justify(GTK_LABEL(name), GTK_JUSTIFY_CENTER);
    gtk_widget_set_margin_top(name, 8);
    gtk_box_pack_start(GTK_BOX(box), name, FALSE, FALSE, 0);
    GtkWidget *line = label_new(detail, "fg-hero-detail");
    gtk_label_set_xalign(GTK_LABEL(line), 0.5);
    gtk_label_set_justify(GTK_LABEL(line), GTK_JUSTIFY_CENTER);
    gtk_label_set_max_width_chars(GTK_LABEL(line), 60);
    gtk_box_pack_start(GTK_BOX(box), line, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(body), box, FALSE, FALSE, 0);
}

/* A list of choices in a card that scrolls: rows carry a check mark, and activating one moves it. */
static GtkWidget *choice_list(GtkWidget *body, const char *title, int height, GtkWidget **scroll_out) {
    GtkWidget *card = group_new(body, title, NULL);
    GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(scroll), height);
    gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroll), height);
    style(scroll, "fg-choice-scroll");
    GtkWidget *list = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_NONE);
    gtk_list_box_set_activate_on_single_click(GTK_LIST_BOX(list), TRUE);
    style(list, "fg-choice-list");
    gtk_container_add(GTK_CONTAINER(scroll), list);
    card_add(card, scroll);
    if (scroll_out)
        *scroll_out = scroll;
    return list;
}

static GtkWidget *choice_item(GtkWidget *list, const char *title, const char *detail, const char *key, const char *value,
                              gboolean chosen) {
    GtkWidget *row = gtk_list_box_row_new();
    GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    GtkWidget *name = label_new(title, NULL);
    gtk_label_set_line_wrap(GTK_LABEL(name), FALSE);
    gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(line), name, FALSE, FALSE, 0);
    if (detail && *detail) {
        GtkWidget *more = label_new(detail, "fg-value");
        gtk_label_set_line_wrap(GTK_LABEL(more), FALSE);
        gtk_box_pack_start(GTK_BOX(line), more, FALSE, FALSE, 0);
    }
    GtkWidget *mark = check_new(chosen);
    gtk_box_pack_end(GTK_BOX(line), mark, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(row), line);
    g_object_set_data_full(G_OBJECT(row), key, g_strdup(value), g_free);
    g_object_set_data(G_OBJECT(row), "mark", mark);
    g_object_set_data_full(G_OBJECT(row), "search", g_utf8_casefold(title, -1), g_free);
    gtk_container_add(GTK_CONTAINER(list), row);
    if (chosen)
        g_object_set_data(G_OBJECT(list), "chosen", row);
    return row;
}

static void choice_mark(GtkListBox *list, GtkListBoxRow *row) {
    GList *rows = gtk_container_get_children(GTK_CONTAINER(list));
    for (GList *p = rows; p; p = p->next)
        gtk_widget_set_opacity(g_object_get_data(p->data, "mark"), p->data == (gpointer)row ? 1 : 0);
    g_list_free(rows);
    g_object_set_data(G_OBJECT(list), "chosen", row);
}

/* Scroll a choice list so that its chosen row shows, once the rows have sizes. */
static gboolean reveal_chosen(gpointer data) {
    GtkWidget *list = data;
    GtkListBoxRow *row = g_object_get_data(G_OBJECT(list), "chosen");
    GtkWidget *scroll = gtk_widget_get_ancestor(list, GTK_TYPE_SCROLLED_WINDOW);
    if (row && scroll && gtk_widget_get_mapped(GTK_WIDGET(row))) {
        GtkAllocation a;
        gtk_widget_get_allocation(GTK_WIDGET(row), &a);
        GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroll));
        double page = gtk_adjustment_get_page_size(adj);
        gtk_adjustment_set_value(adj, MAX(0, a.y - (page - a.height) / 2));
    }
    g_object_unref(list);
    return G_SOURCE_REMOVE;
}

static void reveal_later(GtkWidget *list) {
    g_timeout_add(60, reveal_chosen, g_object_ref(list));
}

static gboolean filter_rows(GtkListBoxRow *row, gpointer data) {
    char **query = data;
    if (!*query || !**query)
        return TRUE;
    g_autofree char *needle = g_utf8_casefold(*query, -1);
    const char *hay = g_object_get_data(G_OBJECT(row), "search");
    return hay && strstr(hay, needle);
}

static void search_changed(GtkSearchEntry *entry, gpointer list) {
    char **query = g_object_get_data(G_OBJECT(entry), "query");
    set_str(query, gtk_entry_get_text(GTK_ENTRY(entry)));
    gtk_list_box_invalidate_filter(GTK_LIST_BOX(list));
}

static GtkWidget *search_for(GtkWidget *list, char **query, const char *placeholder) {
    GtkWidget *search = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(search), placeholder);
    if (*query)
        gtk_entry_set_text(GTK_ENTRY(search), *query);
    g_object_set_data(G_OBJECT(search), "query", query);
    gtk_list_box_set_filter_func(GTK_LIST_BOX(list), filter_rows, query, NULL);
    g_signal_connect(search, "search-changed", G_CALLBACK(search_changed), list);
    return search;
}

/* ---- Welcome: the language ------------------------------------------------ */

static void language_chosen(GtkListBox *list, GtkListBoxRow *row, gpointer data) {
    (void)data;
    set_str(&language, g_object_get_data(G_OBJECT(row), "locale"));
    choice_mark(list, row);
}

static void build_welcome(GtkWidget *body) {
    page_head(body, "Welcome to Stillo", "Choose the language Stillo uses after it is installed.", NULL);
    GtkWidget *list = choice_list(body, "Language", 330, NULL);
    for (guint i = 0; i < G_N_ELEMENTS(languages); i++)
        choice_item(list, languages[i].title, languages[i].english, "locale", languages[i].locale,
                    g_strcmp0(language, languages[i].locale) == 0);
    g_signal_connect(list, "row-activated", G_CALLBACK(language_chosen), NULL);
    reveal_later(list);
}

/* ---- Location: the map, the clock and the city ---------------------------- */

static const Zone **all_cities(guint *length) {
    GPtrArray *all = g_ptr_array_new();
    guint nareas = 0;
    char **areas = zone_areas(&nareas);
    for (guint a = 0; a < nareas; a++) {
        guint n = 0;
        const Zone **zones = zones_in_area(areas[a], &n);
        for (guint i = 0; i < n; i++)
            g_ptr_array_add(all, (gpointer)zones[i]);
        g_free(zones);
    }
    *length = all->len;
    return (const Zone **)g_ptr_array_free(all, FALSE);
}

static gboolean draw_map(GtkWidget *widget, cairo_t *cr, gpointer data) {
    (void)data;
    int width = gtk_widget_get_allocated_width(widget), height = gtk_widget_get_allocated_height(widget);
    if (width < 10 || height < 10)
        return FALSE;
    guint n = 0;
    const Zone **cities = all_cities(&n);
    map_draw(cr, width, height, cities, n, zone_find(zone_name), light_mode);
    g_free(cities);
    return FALSE;
}

static void update_clock(void) {
    const Zone *zone = zone_find(zone_name);
    if (!zone || !clock_label)
        return;
    GTimeZone *tz = g_time_zone_new_identifier(zone->name);
    if (!tz)
        return;
    GDateTime *now = g_date_time_new_now(tz);
    g_autofree char *when = g_date_time_format(now, "%H:%M");
    g_autofree char *offset = g_date_time_format(now, "%:z");
    g_autofree char *city = g_strdelimit(g_strdup(zone->city), "_", ' ');
    g_autofree char *line = g_strdup_printf("%s · UTC%s", city, offset);
    gtk_label_set_text(GTK_LABEL(clock_label), when);
    gtk_label_set_text(GTK_LABEL(zone_label), line);
    g_date_time_unref(now);
    g_time_zone_unref(tz);
}

static gboolean clock_tick(gpointer data) {
    (void)data;
    if (page_index != PAGE_LOCATION || !clock_label)
        return G_SOURCE_CONTINUE;
    update_clock();
    return G_SOURCE_CONTINUE;
}

static void fill_cities(const char *area) {
    GList *kids = gtk_container_get_children(GTK_CONTAINER(city_list));
    for (GList *p = kids; p; p = p->next)
        gtk_widget_destroy(p->data);
    g_list_free(kids);
    g_object_set_data(G_OBJECT(city_list), "chosen", NULL);
    guint n = 0;
    const Zone **zones = zones_in_area(area, &n);
    for (guint i = 0; i < n; i++) {
        g_autofree char *city = g_strdelimit(g_strdup(zones[i]->city), "_", ' ');
        choice_item(city_list, city, NULL, "zone", zones[i]->name, g_strcmp0(zone_name, zones[i]->name) == 0);
    }
    g_free(zones);
    gtk_widget_show_all(city_list);
    reveal_later(city_list);
}

static void city_chosen(GtkListBox *list, GtkListBoxRow *row, gpointer data) {
    (void)data;
    set_str(&zone_name, g_object_get_data(G_OBJECT(row), "zone"));
    choice_mark(list, row);
    update_clock();
    gtk_widget_queue_draw(map_area);
}

static void region_changed(GtkComboBox *combo, gpointer data) {
    (void)data;
    const char *area = gtk_combo_box_get_active_id(combo);
    if (area)
        fill_cities(area);
}

static gboolean map_pressed(GtkWidget *widget, GdkEventButton *event, gpointer regions) {
    guint n = 0;
    const Zone **cities = all_cities(&n);
    const Zone *hit = map_pick(gtk_widget_get_allocated_width(widget), gtk_widget_get_allocated_height(widget), event->x,
                               event->y, cities, n);
    g_free(cities);
    if (!hit)
        return FALSE;
    set_str(&zone_name, hit->name);
    g_clear_pointer(&city_query, g_free);
    if (g_strcmp0(gtk_combo_box_get_active_id(GTK_COMBO_BOX(regions)), hit->area) != 0)
        gtk_combo_box_set_active_id(GTK_COMBO_BOX(regions), hit->area); /* refills the cities */
    else
        fill_cities(hit->area);
    update_clock();
    gtk_widget_queue_draw(widget);
    return TRUE;
}

static void build_location(GtkWidget *body) {
    if (!zone_find(zone_name)) {
        const Zone *zone = zone_default();
        set_str(&zone_name, zone ? zone->name : "Europe/Stockholm");
    }
    const Zone *zone = zone_find(zone_name);
    page_head(body, "Time Zone", "Choose a city near you. The clock and the time zone follow it.", NULL);

    GtkWidget *card = group_new(body, NULL, NULL);
    style(card, "fg-map-card");
    map_area = gtk_drawing_area_new();
    gtk_widget_set_size_request(map_area, -1, 290);
    g_object_set(map_area, "margin", 6, NULL);
    gtk_widget_add_events(map_area, GDK_BUTTON_PRESS_MASK);
    g_signal_connect(map_area, "draw", G_CALLBACK(draw_map), NULL);
    card_add(card, map_area);
    GtkWidget *clock_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
    style(clock_row, "fg-row");
    clock_label = label_new("", "fg-clock");
    gtk_box_pack_start(GTK_BOX(clock_row), clock_label, FALSE, FALSE, 0);
    zone_label = label_new("", "fg-detail");
    gtk_widget_set_valign(zone_label, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(clock_row), zone_label, TRUE, TRUE, 0);
    card_add(card, clock_row);

    GtkWidget *regions = gtk_combo_box_text_new();
    guint nareas = 0;
    char **areas = zone_areas(&nareas);
    for (guint i = 0; i < nareas; i++)
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(regions), areas[i], areas[i]);
    city_list = choice_list(body, "City", 210, NULL);
    GtkWidget *tools = list_card_with_tools(city_list, search_for(city_list, &city_query, "Search cities in this region"));
    gtk_box_pack_start(GTK_BOX(tools), regions, FALSE, FALSE, 0);
    g_signal_connect(city_list, "row-activated", G_CALLBACK(city_chosen), NULL);
    g_signal_connect(map_area, "button-press-event", G_CALLBACK(map_pressed), regions);
    g_signal_connect(regions, "changed", G_CALLBACK(region_changed), NULL);
    if (zone)
        gtk_combo_box_set_active_id(GTK_COMBO_BOX(regions), zone->area); /* fills the cities */
    update_clock();
}

/* ---- Keyboard ------------------------------------------------------------- */

static const char *bounded(const char *start, const char *end, const char *needle) {
    size_t n = strlen(needle);
    for (const char *p = start; p + n <= end; p++)
        if (memcmp(p, needle, n) == 0)
            return p;
    return NULL;
}

static char *tag_value(const char *start, const char *end, const char *tag) {
    char open[32], close[32];
    snprintf(open, sizeof open, "<%s>", tag);
    snprintf(close, sizeof close, "</%s>", tag);
    const char *a = bounded(start, end, open);
    const char *b = a ? bounded(a, end, close) : NULL;
    if (!a || !b)
        return NULL;
    char *raw = g_strndup(a + strlen(open), (gsize)(b - (a + strlen(open))));
    /* evdev.xml escapes a few characters. */
    GString *text = g_string_new(NULL);
    for (const char *p = raw; *p; p++) {
        if (g_str_has_prefix(p, "&amp;")) { g_string_append_c(text, '&'); p += 4; }
        else if (g_str_has_prefix(p, "&lt;")) { g_string_append_c(text, '<'); p += 3; }
        else if (g_str_has_prefix(p, "&gt;")) { g_string_append_c(text, '>'); p += 3; }
        else g_string_append_c(text, *p);
    }
    g_free(raw);
    return g_string_free(text, FALSE);
}

static int layout_by_description(const void *a, const void *b) {
    return g_utf8_collate(((const Layout *)a)->description, ((const Layout *)b)->description);
}

static void load_layouts(void) {
    if (layouts)
        return;
    char *text = NULL;
    gsize length = 0;
    if (!g_file_get_contents("/usr/share/X11/xkb/rules/evdev.xml", &text, &length, NULL)) {
        layouts = g_new0(Layout, 1);
        layouts[0].name = g_strdup("us");
        layouts[0].description = g_strdup("English (US)");
        layouts[0].variant_ids = g_new0(char *, 2);
        layouts[0].variant_names = g_new0(char *, 2);
        layouts[0].variant_ids[0] = g_strdup("");
        layouts[0].variant_names[0] = g_strdup("English (US)");
        layouts[0].nvariants = 1;
        nlayouts = 1;
        return;
    }
    GArray *found = g_array_new(FALSE, TRUE, sizeof(Layout));
    for (char *p = text; (p = strstr(p, "<layout>"));) {
        char *end = strstr(p, "</layout>");
        if (!end)
            break;
        char *variants = strstr(p, "<variantList>");
        if (variants && variants > end)
            variants = NULL;
        Layout layout = {0};
        layout.name = tag_value(p, variants ? variants : end, "name");
        layout.description = tag_value(p, variants ? variants : end, "description");
        GPtrArray *ids = g_ptr_array_new();
        GPtrArray *names = g_ptr_array_new();
        g_ptr_array_add(ids, g_strdup(""));
        g_ptr_array_add(names, g_strdup(layout.description ? layout.description : ""));
        for (char *v = variants; v && (v = strstr(v, "<configItem>")) && v < end;) {
            char *vend = strstr(v, "</configItem>");
            if (!vend || vend > end)
                break;
            char *id = tag_value(v, vend, "name");
            char *desc = tag_value(v, vend, "description");
            if (id && *id) {
                g_ptr_array_add(ids, id);
                g_ptr_array_add(names, desc ? desc : g_strdup(id));
            } else {
                g_free(id);
                g_free(desc);
            }
            v = vend + strlen("</configItem>");
        }
        layout.nvariants = (int)ids->len;
        g_ptr_array_add(ids, NULL);
        g_ptr_array_add(names, NULL);
        layout.variant_ids = (char **)g_ptr_array_free(ids, FALSE);
        layout.variant_names = (char **)g_ptr_array_free(names, FALSE);
        if (layout.name && layout.description)
            g_array_append_val(found, layout);
        else {
            g_free(layout.name);
            g_free(layout.description);
            g_strfreev(layout.variant_ids);
            g_strfreev(layout.variant_names);
        }
        p = end + strlen("</layout>");
    }
    g_free(text);
    g_array_sort(found, layout_by_description);
    nlayouts = (int)found->len;
    layouts = (Layout *)g_array_free(found, FALSE);
}

static Layout *current_layout(void) {
    load_layouts();
    for (int i = 0; i < nlayouts; i++)
        if (g_strcmp0(layouts[i].name, layout_name) == 0)
            return &layouts[i];
    return nlayouts ? &layouts[0] : NULL;
}

static const char *variant_title(void) {
    Layout *layout = current_layout();
    if (!layout)
        return layout_name;
    for (int i = 0; i < layout->nvariants; i++)
        if (g_strcmp0(layout->variant_ids[i], variant_name ? variant_name : "") == 0)
            return layout->variant_names[i];
    return layout->description;
}

/* In the live session the chosen layout is applied at once, so the field below can try it and every password is
 * typed the way it will be typed on the installed system. Stillo's Wayland compositor reads the same setting as
 * GNOME; on Xorg the X server owns the keymap, so it is set there too. A preview leaves the running desktop
 * alone. Called again on the pages with passwords, so they never run with another layout than the one chosen. */
static void apply_layout_live(void) {
    if (preview || !layout_name)
        return;
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema =
        source ? g_settings_schema_source_lookup(source, "org.gnome.desktop.input-sources", TRUE) : NULL;
    if (schema) {
        g_autoptr(GSettings) settings = g_settings_new("org.gnome.desktop.input-sources");
        g_autofree char *id = variant_name && *variant_name ? g_strdup_printf("%s+%s", layout_name, variant_name)
                                                            : g_strdup(layout_name);
        GVariantBuilder builder;
        g_variant_builder_init(&builder, G_VARIANT_TYPE("a(ss)"));
        g_variant_builder_add(&builder, "(ss)", "xkb", id);
        g_settings_set_value(settings, "sources", g_variant_builder_end(&builder));
        g_settings_sync();
    }
#ifdef GDK_WINDOWING_X11
    if (GDK_IS_X11_DISPLAY(gdk_display_get_default())) {
        const char *argv[] = {"setxkbmap", "-layout", layout_name, "-variant", variant_name ? variant_name : "", NULL};
        g_autoptr(GError) error = NULL;
        if (!g_spawn_async(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL, NULL, NULL, NULL,
                           &error))
            g_warning("Keyboard layout could not be applied: %s", error->message);
    }
#endif
}

static void change_layout_clicked(GtkButton *button, gpointer data) {
    (void)button;
    (void)data;
    go_page_later(PAGE_KEYBOARD);
}

/* Above a password: the layout it is typed with, the one the login screen and the disk prompt will use. */
static void typing_layout_row(GtkWidget *card, const char *detail) {
    apply_layout_live();
    GtkWidget *button = gtk_button_new_with_label("Change");
    gtk_button_set_relief(GTK_BUTTON(button), GTK_RELIEF_NONE);
    style(button, "fg-link");
    gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
    g_signal_connect(button, "clicked", G_CALLBACK(change_layout_clicked), NULL);
    g_autofree char *title = g_strdup_printf("Keyboard: %s", variant_title());
    row_new(card, tile_new("input-keyboard-symbolic", "gray", FALSE), title, detail, button, FALSE);
}

static void fill_variants(void) {
    GList *kids = gtk_container_get_children(GTK_CONTAINER(variant_list));
    for (GList *p = kids; p; p = p->next)
        gtk_widget_destroy(p->data);
    g_list_free(kids);
    g_object_set_data(G_OBJECT(variant_list), "chosen", NULL);
    Layout *layout = current_layout();
    for (int i = 0; layout && i < layout->nvariants; i++)
        choice_item(variant_list, i == 0 ? "Standard" : layout->variant_names[i], NULL, "id", layout->variant_ids[i],
                    g_strcmp0(layout->variant_ids[i], variant_name ? variant_name : "") == 0);
    gtk_widget_show_all(variant_list);
    reveal_later(variant_list);
}

static void layout_chosen(GtkListBox *list, GtkListBoxRow *row, gpointer data) {
    (void)data;
    const char *id = g_object_get_data(G_OBJECT(row), "id");
    if (g_strcmp0(id, layout_name) != 0) {
        set_str(&layout_name, id);
        set_str(&variant_name, "");
        fill_variants();
    }
    choice_mark(list, row);
    apply_layout_live();
}

static void variant_chosen(GtkListBox *list, GtkListBoxRow *row, gpointer data) {
    (void)data;
    set_str(&variant_name, g_object_get_data(G_OBJECT(row), "id"));
    choice_mark(list, row);
    apply_layout_live();
}

static GtkWidget *list_card_with_tools(GtkWidget *list, GtkWidget *tool) {
    GtkWidget *scroll = gtk_widget_get_ancestor(list, GTK_TYPE_SCROLLED_WINDOW);
    GtkWidget *card = gtk_widget_get_parent(scroll);
    GtkWidget *tools = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    style(tools, "fg-list-tools");
    gtk_box_pack_start(GTK_BOX(tools), tool, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(card), tools, FALSE, FALSE, 0);
    gtk_box_reorder_child(GTK_BOX(card), tools, 0);
    GtkWidget *sep = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_box_pack_start(GTK_BOX(card), sep, FALSE, FALSE, 0);
    gtk_box_reorder_child(GTK_BOX(card), sep, 1);
    return tools;
}

static void build_keyboard(GtkWidget *body) {
    load_layouts();
    if (!layout_name)
        set_str(&layout_name, "us");
    page_head(body, "Keyboard", "Choose the layout printed on your keyboard. Type in the field below to try it.", NULL);
    GtkWidget *columns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
    gtk_box_set_homogeneous(GTK_BOX(columns), TRUE);
    gtk_box_pack_start(GTK_BOX(body), columns, FALSE, FALSE, 0);
    GtkWidget *left = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *right = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_pack_start(GTK_BOX(columns), left, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(columns), right, TRUE, TRUE, 0);
    GtkWidget *llist = choice_list(left, "Layout", 300, NULL);
    for (int i = 0; i < nlayouts; i++)
        choice_item(llist, layouts[i].description, NULL, "id", layouts[i].name, g_strcmp0(layouts[i].name, layout_name) == 0);
    list_card_with_tools(llist, search_for(llist, &layout_query, "Search layouts"));
    g_signal_connect(llist, "row-activated", G_CALLBACK(layout_chosen), NULL);
    variant_list = choice_list(right, "Variant", 300 + 45, NULL);
    g_signal_connect(variant_list, "row-activated", G_CALLBACK(variant_chosen), NULL);
    fill_variants();
    reveal_later(llist);
    GtkWidget *card = group_new(body, NULL, NULL);
    GtkWidget *try = entry_new(NULL, FALSE, preview ? "Type here" : "Type here to try the layout");
    gtk_widget_set_hexpand(try, TRUE);
    GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    style(line, "fg-row");
    gtk_box_pack_start(GTK_BOX(line), tile_new("input-keyboard-symbolic", NULL, FALSE), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(line), try, TRUE, TRUE, 0);
    card_add(card, line);
}

/* ---- Disk ----------------------------------------------------------------- */

static const Disk *chosen_disk(void) {
    for (guint i = 0; disks && i < disks->len; i++) {
        const Disk *disk = disks->pdata[i];
        if (g_strcmp0(disk->path, disk_path) == 0)
            return disk;
    }
    return NULL;
}

static gboolean disk_usable(const Disk *disk) {
    return !disk->protected_disk && disk->size >= DISK_MIN_BYTES;
}

static char *disk_contents(const Disk *disk) {
    if (!disk->nparts)
        return g_strdup("Empty");
    GString *text = g_string_new(NULL);
    for (int i = 0; i < disk->nparts; i++) {
        const Partition *part = &disk->parts[i];
        const char *what = part->label && *part->label ? part->label : part->fs && *part->fs ? part->fs : "Unformatted";
        if (g_strcmp0(part->fs, "vfat") == 0 && part->size < (2ull << 30))
            continue; /* EFI partitions say little */
        if (text->len)
            g_string_append(text, ", ");
        g_string_append(text, what);
    }
    if (!text->len)
        g_string_append(text, "EFI only");
    return g_string_free(text, FALSE);
}

typedef struct {
    double r, g, b;
} Rgb;

/* Neutral greys for what is there, the accent for Stillo. */
static const Rgb shades[] = {{0.56, 0.56, 0.58}, {0.42, 0.42, 0.44}, {0.68, 0.68, 0.70}, {0.34, 0.34, 0.36}};
#if STILLO_UBUNTU_THEME
static const Rgb accent = {0.91, 0.33, 0.13};
#else
static const Rgb accent = {0.04, 0.52, 1.0};
#endif
static const Rgb efi = {0.30, 0.30, 0.32};

static void rounded(cairo_t *cr, double x, double y, double w, double h, double r) {
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -G_PI / 2, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, G_PI / 2);
    cairo_arc(cr, x + r, y + h - r, r, G_PI / 2, G_PI);
    cairo_arc(cr, x + r, y + r, r, G_PI, 3 * G_PI / 2);
    cairo_close_path(cr);
}

static void bar_segment(cairo_t *cr, double x, double y, double w, double h, Rgb c, const char *label) {
    cairo_set_source_rgb(cr, c.r, c.g, c.b);
    cairo_rectangle(cr, x, y, w, h);
    cairo_fill(cr);
    cairo_set_source_rgba(cr, 0, 0, 0, 0.35);
    cairo_rectangle(cr, x + w - 1, y, 1, h);
    cairo_fill(cr);
    if (!label || w < 70)
        return;
    cairo_text_extents_t ext;
    cairo_select_font_face(cr, STILLO_UBUNTU_THEME ? "Ubuntu Sans" : "Inter", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, 11.5);
    cairo_text_extents(cr, label, &ext);
    if (ext.width + 16 > w)
        return;
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_move_to(cr, x + 9, y + h / 2 + ext.height / 2 - 1);
    cairo_show_text(cr, label);
}

/* Two bars: the disk as it is, and as Stillo leaves it. */
static gboolean draw_bars(GtkWidget *widget, cairo_t *cr, gpointer data) {
    (void)data;
    const Disk *disk = chosen_disk();
    if (!disk)
        return FALSE;
    double width = gtk_widget_get_allocated_width(widget), h = 24, gap = 30;
    PangoLayout *text = gtk_widget_create_pango_layout(widget, NULL);
    GtkStyleContext *ctx = gtk_widget_get_style_context(widget);
    GdkRGBA fg;
    gtk_style_context_get_color(ctx, gtk_style_context_get_state(ctx), &fg);
    const char *captions[] = {"Now", "After installing"};
    for (int row = 0; row < 2; row++) {
        double y = row * (h + gap) + 18;
        pango_layout_set_text(text, captions[row], -1);
        cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.65);
        cairo_move_to(cr, 0, y - 18);
        pango_cairo_show_layout(cr, text);
        cairo_save(cr);
        rounded(cr, 0, y, width, h, 7);
        cairo_clip(cr);
        cairo_set_source_rgba(cr, fg.red, fg.green, fg.blue, 0.10);
        cairo_paint(cr);
        if (row == 0) {
            double x = 0;
            for (int i = 0, shade = 0; i < disk->nparts; i++) {
                double w = width * (double)disk->parts[i].size / (double)MAX(disk->size, 1);
                gboolean is_efi = g_strcmp0(disk->parts[i].fs, "vfat") == 0 && disk->parts[i].size < (2ull << 30);
                const char *name = is_efi ? "EFI" : disk->parts[i].label && *disk->parts[i].label ? disk->parts[i].label
                                                                                                    : disk->parts[i].fs;
                bar_segment(cr, x, y, MAX(w, 3), h, is_efi ? efi : shades[shade++ % G_N_ELEMENTS(shades)], name);
                x += w;
            }
        } else {
            double efi_w = MAX(width * (double)(1ull << 30) / (double)MAX(disk->size, 1), 4);
            bar_segment(cr, 0, y, efi_w, h, efi, "EFI");
            g_autofree char *size = format_size(disk->size - (1ull << 30));
            g_autofree char *label = g_strdup_printf("Stillo  %s", size);
            bar_segment(cr, efi_w, y, width - efi_w, h, accent, label);
        }
        cairo_restore(cr);
    }
    g_object_unref(text);
    return FALSE;
}

static void disk_clicked(GtkButton *button, gpointer data) {
    (void)data;
    set_str(&disk_path, g_object_get_data(G_OBJECT(button), "path"));
    set_str(&confirm_text, "");
    go_page_later(PAGE_DISK);
}

static void encrypt_toggled(GObject *sw, GParamSpec *pspec, gpointer data) {
    (void)pspec;
    (void)data;
    encrypt_disk = gtk_switch_get_active(GTK_SWITCH(sw));
    go_page_later(PAGE_DISK);
}

static void refresh_passphrase_hint(void) {
    if (!hint_passphrase)
        return;
    const char *problem = install_check_password(passphrase, passphrase_again);
    gboolean typed = (passphrase && *passphrase) || (passphrase_again && *passphrase_again);
    set_hint(hint_passphrase, typed ? (problem ? problem : "The passphrases match.") : "Asked for at every start. It cannot be recovered.",
             typed && problem);
}

static void secret_changed(GtkEditable *editable, gpointer slot) {
    char **target = slot;
    clear_secret(target);
    *target = g_strdup(gtk_entry_get_text(GTK_ENTRY(editable)));
    refresh_passphrase_hint();
    refresh_footer();
}

static void build_disk(GtkWidget *body) {
    if (!filesystem_kind)
        set_str(&filesystem_kind, "ext4");
    if (!swap_kind)
        set_str(&swap_kind, "file");
    if (!boot_kind || bios_machine || install_uses_apt())
        set_str(&boot_kind, bios_machine || install_uses_apt() ? "grub" : "systemd-boot");
    if (!disks)
        disks = disks_list(preview);
    if (!chosen_disk()) {
        for (guint i = 0; i < disks->len; i++)
            if (disk_usable(disks->pdata[i])) {
                set_str(&disk_path, ((Disk *)disks->pdata[i])->path);
                break;
            }
    }
    page_head(body, "Choose a Disk", "Stillo erases the disk you choose and uses all of it. Nothing is written until you select Erase and Install.", NULL);
    GtkWidget *card = group_new(body, "Install on", NULL);
    if (!disks->len)
        row_new(card, tile_new("dialog-warning-symbolic", "orange", FALSE), "No disks found",
                "Connect a disk of at least 10 GB, then open the installer again.", NULL, FALSE);
    for (guint i = 0; i < disks->len; i++) {
        const Disk *disk = disks->pdata[i];
        g_autofree char *size = format_size(disk->size);
        g_autofree char *what = disk_contents(disk);
        g_autofree char *detail = disk->protected_disk ? g_strdup_printf("%s · The installation drive", size)
                                  : disk->size < DISK_MIN_BYTES ? g_strdup_printf("%s · Too small, Stillo needs 10 GB", size)
                                  : disk->size < DISK_GOOD_BYTES
                                      ? g_strdup_printf("%s · %s · %s · Little room for apps, 20 GB is better", size, disk->name, what)
                                      : g_strdup_printf("%s · %s · %s", size, disk->name, what);
        gboolean chosen = g_strcmp0(disk->path, disk_path) == 0;
        GtkWidget *row = row_new(card, tile_new(disk_icon(disk), chosen ? "active" : NULL, FALSE), disk->model, detail,
                                 check_new(chosen), TRUE);
        gtk_widget_set_sensitive(row, disk_usable(disk));
        g_object_set_data_full(G_OBJECT(row), "path", g_strdup(disk->path), g_free);
        g_signal_connect(row, "clicked", G_CALLBACK(disk_clicked), NULL);
    }
    if (chosen_disk()) {
        GtkWidget *bars_card = group_new(body, NULL, NULL);
        GtkWidget *bars = gtk_drawing_area_new();
        gtk_widget_set_size_request(bars, -1, 2 * 24 + 30 + 18);
        style(bars, "fg-bars");
        g_object_set(bars, "margin-start", 15, "margin-end", 15, "margin-top", 12, "margin-bottom", 12, NULL);
        g_signal_connect(bars, "draw", G_CALLBACK(draw_bars), NULL);
        card_add(bars_card, bars);
    }
    GtkWidget *note = label_new("Installing next to another system and manual partitioning are not offered yet.", "fg-group-hint");
    gtk_box_pack_start(GTK_BOX(body), note, FALSE, FALSE, 0);

    const char *fs_ids[] = {"ext4", "btrfs", "xfs"};
    const char *fs_labels[] = {"ext4", "Btrfs", "XFS"};
    const char *swap_ids[] = {"none", "file", "hibernate"};
    const char *swap_labels[] = {"None", "Swap file", "Hibernate"};
    const char *boot_ids[] = {"systemd-boot", "grub"};
    const char *boot_labels[] = {"systemd-boot", "GRUB"};
    GtkWidget *options = group_new(body, "Options", NULL);
    row_new(options, tile_new("drive-harddisk-system-symbolic", "blue", FALSE), "Filesystem",
            "ext4 is the safe choice. Btrfs adds restore points before every update.", segmented(&filesystem_kind, fs_ids, fs_labels, 3), FALSE);
    row_new(options, tile_new("media-memory-symbolic", "indigo", FALSE), "Swap",
            install_uses_apt() ? "A swap file on the Stillo partition." : "A file on the Stillo partition. Hibernate makes it as large as the memory.",
            segmented(&swap_kind, swap_ids, swap_labels, install_uses_apt() ? 2 : 3), FALSE);
    GtkWidget *boot = segmented(&boot_kind, boot_ids, boot_labels, 2);
    gtk_widget_set_sensitive(boot, !bios_machine && !install_uses_apt());
    row_new(options, tile_new("system-run-symbolic", "graphite", FALSE), "Boot loader",
            install_uses_apt() ? "This edition uses GRUB with a separate boot partition." :
            bios_machine ? "systemd-boot needs UEFI, and this computer started without it, so GRUB is used. In a "
                           "virtual machine, turn on EFI in its settings."
                         : "systemd-boot starts quickly. GRUB shows a menu.",
            boot, FALSE);
    GtkWidget *enc = gtk_switch_new();
    gtk_switch_set_active(GTK_SWITCH(enc), encrypt_disk);
    g_signal_connect(enc, "notify::active", G_CALLBACK(encrypt_toggled), NULL);
    row_new(options, tile_new("channel-secure-symbolic", "gray", FALSE), "Encrypt the disk",
            "LUKS2. A passphrase unlocks the disk at every start.", enc, FALSE);
    if (encrypt_disk) {
        typing_layout_row(options, "Used here and when the computer starts.");
        GtkWidget *a = entry_new(passphrase, TRUE, "Passphrase");
        GtkWidget *b = entry_new(passphrase_again, TRUE, "Again");
        g_signal_connect(a, "changed", G_CALLBACK(secret_changed), &passphrase);
        g_signal_connect(b, "changed", G_CALLBACK(secret_changed), &passphrase_again);
        field_row(options, "Passphrase", a, NULL);
        field_row(options, "Confirm passphrase", b, &hint_passphrase);
        refresh_passphrase_hint();
    }
}

/* ---- Account -------------------------------------------------------------- */

static char *initials(void) {
    GString *out = g_string_new(NULL);
    g_auto(GStrv) words = g_strsplit(person_name ? person_name : "", " ", -1);
    for (int i = 0; words[i] && out->len < 8; i++)
        if (*words[i] && (i == 0 || !words[i + 1])) {
            gunichar c = g_unichar_toupper(g_utf8_get_char(words[i]));
            g_string_append_unichar(out, c);
        }
    return g_string_free(out, FALSE);
}

static gboolean draw_avatar(GtkWidget *widget, cairo_t *cr, gpointer data) {
    (void)data;
    double w = gtk_widget_get_allocated_width(widget), h = gtk_widget_get_allocated_height(widget), r = MIN(w, h) / 2;
    cairo_pattern_t *fill = cairo_pattern_create_linear(0, h / 2 - r, 0, h / 2 + r);
    cairo_pattern_add_color_stop_rgb(fill, 0, 0.36, 0.64, 1.0);
    cairo_pattern_add_color_stop_rgb(fill, 1, 0.0, 0.42, 0.90);
    cairo_arc(cr, w / 2, h / 2, r, 0, 2 * G_PI);
    cairo_set_source(cr, fill);
    cairo_fill(cr);
    cairo_pattern_destroy(fill);
    g_autofree char *text = initials();
    if (!*text) {
        GtkIconTheme *theme = gtk_icon_theme_get_default();
        GdkPixbuf *icon = gtk_icon_theme_load_icon(theme, "avatar-default-symbolic", (int)r, GTK_ICON_LOOKUP_FORCE_SIZE, NULL);
        if (icon) {
            cairo_save(cr);
            cairo_set_source_rgb(cr, 1, 1, 1);
            cairo_mask_surface(cr, gdk_cairo_surface_create_from_pixbuf(icon, 1, NULL), w / 2 - r / 2, h / 2 - r / 2);
            cairo_restore(cr);
            g_object_unref(icon);
        }
        return FALSE;
    }
    PangoLayout *layout = gtk_widget_create_pango_layout(widget, text);
    PangoFontDescription *font = pango_font_description_from_string("Inter Semi-Bold");
    pango_font_description_set_absolute_size(font, r * 0.8 * PANGO_SCALE);
    pango_layout_set_font_description(layout, font);
    int tw, th;
    pango_layout_get_pixel_size(layout, &tw, &th);
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_move_to(cr, w / 2 - tw / 2.0, h / 2 - th / 2.0);
    pango_cairo_show_layout(cr, layout);
    pango_font_description_free(font);
    g_object_unref(layout);
    return FALSE;
}

static char *suggest_username(const char *full) {
    g_autofree char *ascii = g_str_to_ascii(full ? full : "", NULL);
    g_auto(GStrv) words = g_strsplit(ascii, " ", -1);
    GString *out = g_string_new(NULL);
    for (int i = 0; words[i] && !out->len; i++)
        for (const char *p = words[i]; *p && out->len < 32; p++)
            if (g_ascii_isalnum(*p) || *p == '-' || *p == '_')
                g_string_append_c(out, g_ascii_tolower(*p));
    while (out->len && !g_ascii_isalpha(out->str[0]) && out->str[0] != '_')
        g_string_erase(out, 0, 1);
    return g_string_free(out, FALSE);
}

static void refresh_account_hints(void) {
    const char *problem = install_check_username(user_name);
    if (user_name && *user_name)
        set_hint(hint_user, problem ? problem : "Used to sign in and for your home folder.", problem != NULL);
    else
        set_hint(hint_user, "Used to sign in and for your home folder.", FALSE);
    problem = install_check_hostname(host_name);
    set_hint(hint_host, problem && host_name && *host_name ? problem : "How other devices on the network see this computer.",
             problem && host_name && *host_name);
    problem = install_check_password(secret, secret_again);
    gboolean typed = (secret && *secret) || (secret_again && *secret_again);
    if (!typed)
        set_hint(hint_password, "At least 8 characters. Also used to unlock the screen and to make changes.", FALSE);
    else if (problem && !(secret_again && *secret_again) && !g_str_equal(problem, "The two passwords are not the same."))
        set_hint(hint_password, problem, TRUE);
    else if (problem && !(secret_again && *secret_again))
        set_hint(hint_password, "Type the password again.", FALSE);
    else
        set_hint(hint_password, problem ? problem : "The passwords match.", problem != NULL);
    if (avatar_area)
        gtk_widget_queue_draw(avatar_area);
}

static gboolean syncing;

static void name_changed(GtkEditable *editable, gpointer data) {
    (void)data;
    set_str(&person_name, gtk_entry_get_text(GTK_ENTRY(editable)));
    syncing = TRUE;
    if (!user_name_edited && entry_user) {
        g_autofree char *user = suggest_username(person_name);
        gtk_entry_set_text(GTK_ENTRY(entry_user), user);
        set_str(&user_name, user);
    }
    if (!host_name_edited && entry_host) {
        g_autofree char *host = user_name && *user_name ? g_strdup_printf("%s-stillo", user_name) : g_strdup("stillo");
        gtk_entry_set_text(GTK_ENTRY(entry_host), host);
        set_str(&host_name, host);
    }
    syncing = FALSE;
    refresh_account_hints();
    refresh_footer();
}

static void user_changed(GtkEditable *editable, gpointer data) {
    (void)data;
    set_str(&user_name, gtk_entry_get_text(GTK_ENTRY(editable)));
    if (!syncing) {
        user_name_edited = TRUE;
        if (!host_name_edited && entry_host) {
            g_autofree char *host = *user_name ? g_strdup_printf("%s-stillo", user_name) : g_strdup("stillo");
            syncing = TRUE;
            gtk_entry_set_text(GTK_ENTRY(entry_host), host);
            syncing = FALSE;
            set_str(&host_name, host);
        }
    }
    refresh_account_hints();
    refresh_footer();
}

static void host_changed(GtkEditable *editable, gpointer data) {
    (void)data;
    set_str(&host_name, gtk_entry_get_text(GTK_ENTRY(editable)));
    if (!syncing)
        host_name_edited = TRUE;
    refresh_account_hints();
    refresh_footer();
}

static void password_changed(GtkEditable *editable, gpointer slot) {
    char **target = slot;
    clear_secret(target);
    *target = g_strdup(gtk_entry_get_text(GTK_ENTRY(editable)));
    refresh_account_hints();
    refresh_footer();
}

static void autologin_toggled(GObject *sw, GParamSpec *pspec, gpointer data) {
    (void)pspec;
    (void)data;
    autologin = gtk_switch_get_active(GTK_SWITCH(sw));
}

static void build_account(GtkWidget *body) {
    if (!host_name)
        set_str(&host_name, "stillo");
    GtkWidget *head = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    style(head, "fg-hero-head");
    avatar_area = gtk_drawing_area_new();
    gtk_widget_set_size_request(avatar_area, 72, 72);
    gtk_widget_set_halign(avatar_area, GTK_ALIGN_CENTER);
    g_signal_connect(avatar_area, "draw", G_CALLBACK(draw_avatar), NULL);
    gtk_box_pack_start(GTK_BOX(head), avatar_area, FALSE, FALSE, 0);
    GtkWidget *title = label_new("Create Your Account", "fg-page-title");
    gtk_label_set_xalign(GTK_LABEL(title), 0.5);
    gtk_widget_set_margin_top(title, 8);
    gtk_box_pack_start(GTK_BOX(head), title, FALSE, FALSE, 0);
    GtkWidget *detail = label_new("This account administers the computer.", "fg-hero-detail");
    gtk_label_set_xalign(GTK_LABEL(detail), 0.5);
    gtk_box_pack_start(GTK_BOX(head), detail, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(body), head, FALSE, FALSE, 0);

    GtkWidget *who = group_new(body, NULL, NULL);
    GtkWidget *name = entry_new(person_name, FALSE, "Ada Lind");
    entry_user = entry_new(user_name, FALSE, "ada");
    entry_host = entry_new(host_name, FALSE, "stillo");
    g_signal_connect(name, "changed", G_CALLBACK(name_changed), NULL);
    g_signal_connect(entry_user, "changed", G_CALLBACK(user_changed), NULL);
    g_signal_connect(entry_host, "changed", G_CALLBACK(host_changed), NULL);
    field_row(who, "Full name", name, NULL);
    field_row(who, "Account name", entry_user, &hint_user);
    field_row(who, "Computer name", entry_host, &hint_host);
    GtkWidget *pass = group_new(body, NULL, NULL);
    typing_layout_row(pass, "Used here, at the login screen and on the lock screen.");
    GtkWidget *a = entry_new(secret, TRUE, "Required");
    GtkWidget *b = entry_new(secret_again, TRUE, "Again");
    g_signal_connect(a, "changed", G_CALLBACK(password_changed), &secret);
    g_signal_connect(b, "changed", G_CALLBACK(password_changed), &secret_again);
    field_row(pass, "Password", a, NULL);
    field_row(pass, "Confirm password", b, &hint_password);
    GtkWidget *automatic = gtk_switch_new();
    gtk_switch_set_active(GTK_SWITCH(automatic), autologin);
    g_signal_connect(automatic, "notify::active", G_CALLBACK(autologin_toggled), NULL);
    GtkWidget *options = group_new(body, NULL, NULL);
    row_new(options, tile_new("system-users-symbolic", "gray", FALSE), "Log in automatically",
            "Once at each start. Logging out or locking shows the login screen.", automatic, FALSE);
    refresh_account_hints();
    gtk_widget_grab_focus(person_name && *person_name ? a : name);
}

/* ---- Apps ------------------------------------------------------------------ */

static gboolean app_offered(const AppItem *item) {
    if (install_uses_apt() && (item->aur || item->nvidia_only || g_str_equal(item->id, "code") ||
                               g_str_equal(item->id, "firefox") || g_str_equal(item->id, "orage")))
        return FALSE;
    return !item->nvidia_only || has_nvidia;
}

static void apps_init(void) {
    if (apps_chosen)
        return;
    apps_chosen = g_hash_table_new(g_str_hash, g_str_equal);
    has_nvidia = apps_have_nvidia();
    int count = 0;
    const AppGroup *groups = apps_groups(&count);
    for (int g = 0; g < count; g++)
        for (int i = 0; i < groups[g].n_items; i++)
            if (groups[g].items[i].on_image)
                g_hash_table_add(apps_chosen, (gpointer)groups[g].items[i].id);
}

static gboolean app_is_chosen(const AppItem *item) {
    return apps_chosen && g_hash_table_contains(apps_chosen, item->id);
}

/* The ids to add (downloads that are on) or to leave out (image apps that are off), space-separated. */
static char *apps_list(gboolean additions, gboolean titles, int *megabytes) {
    apps_init();
    GString *text = g_string_new(NULL);
    int count = 0, mb = 0;
    const AppGroup *groups = apps_groups(&count);
    for (int g = 0; g < count; g++)
        for (int i = 0; i < groups[g].n_items; i++) {
            const AppItem *item = &groups[g].items[i];
            if (!app_offered(item) || item->on_image == additions || app_is_chosen(item) != additions)
                continue;
            if (text->len)
                g_string_append(text, titles ? ", " : " ");
            g_string_append(text, titles ? item->title : item->id);
            mb += item->download_mb;
        }
    if (megabytes)
        *megabytes = mb;
    return g_string_free(text, FALSE);
}

/* The words of the More Packages field that are not package names, or NULL. */
static char *bad_extra_names(void) {
    g_auto(GStrv) words = g_strsplit_set(extra_packages ? extra_packages : "", " ,\t", -1);
    GString *bad = g_string_new(NULL);
    for (int i = 0; words[i]; i++)
        if (*words[i] && (!apps_valid_package_name(words[i]) ||
            (install_uses_apt() && !g_regex_match_simple("^[a-z0-9][a-z0-9.+-]{0,98}[a-z0-9]$", words[i], 0, 0))))
            g_string_append_printf(bad, "%s%s", bad->len ? ", " : "", words[i]);
    return bad->len ? g_string_free(bad, FALSE) : (g_string_free(bad, TRUE), NULL);
}

static gboolean has_extra(void) {
    return extra_packages && strspn(extra_packages, " ,\t") < strlen(extra_packages);
}

static int word_count(const char *text) {
    g_auto(GStrv) words = g_strsplit(text, " ", -1);
    int n = 0;
    for (int i = 0; words[i]; i++)
        n += *words[i] != '\0';
    return n;
}

static void refresh_apps_summary(void) {
    if (!apps_summary)
        return;
    int mb = 0;
    g_autofree char *adds = apps_list(TRUE, FALSE, &mb);
    g_autofree char *gone = apps_list(FALSE, FALSE, NULL);
    int n_add = word_count(adds), n_gone = word_count(gone);
    GString *text = g_string_new(NULL);
    if (n_add)
        g_string_append_printf(text, "Adds %d %s, about %d MB to download.", n_add, n_add == 1 ? "app" : "apps", mb);
    if (n_gone)
        g_string_append_printf(text, "%sLeaves out %d %s.", text->len ? " " : "", n_gone, n_gone == 1 ? "app" : "apps");
    if (!text->len)
        g_string_append(text, "Installs the apps of the image.");
    if (n_add || has_extra())
        g_string_append(text, " Downloading also brings the system up to date.");
    gtk_label_set_text(GTK_LABEL(apps_summary), text->str);
    g_string_free(text, TRUE);
}

static void app_toggled(GObject *sw, GParamSpec *pspec, gpointer data) {
    (void)pspec;
    const AppItem *item = data;
    if (gtk_switch_get_active(GTK_SWITCH(sw)))
        g_hash_table_add(apps_chosen, (gpointer)item->id);
    else
        g_hash_table_remove(apps_chosen, item->id);
    refresh_apps_summary();
    refresh_footer();
}

static void extra_changed(GtkEditable *editable, gpointer data) {
    (void)data;
    set_str(&extra_packages, gtk_entry_get_text(GTK_ENTRY(editable)));
    g_autofree char *bad = bad_extra_names();
    g_autofree char *say = bad ? g_strdup_printf("Not a package name: %s", bad) : NULL;
    set_hint(hint_extra,
             say ? say : has_extra() ? install_uses_apt() ? "From the configured APT repositories." : "Installed by their exact names, from the Arch Linux repositories or the AUR." : NULL,
             bad != NULL);
    refresh_apps_summary();
    refresh_footer();
}

/* A full-colour app icon at the size of a row tile, or a tinted tile when the theme has no such icon. */
static GtkWidget *app_icon(const char *name) {
    if (!gtk_icon_theme_has_icon(gtk_icon_theme_get_default(), name))
        return tile_new("application-x-executable-symbolic", "gray", FALSE);
    GtkWidget *image = gtk_image_new_from_icon_name(name, GTK_ICON_SIZE_DND);
    gtk_image_set_pixel_size(GTK_IMAGE(image), 32);
    style(image, "fg-app-icon");
    gtk_widget_set_valign(image, GTK_ALIGN_CENTER);
    return image;
}

static void build_apps(GtkWidget *body) {
    apps_init();
    page_head(body, "Choose Your Apps",
              install_uses_apt() ? "Choose everyday apps from the image or add more from APT." :
              "Stillo comes with everyday apps. Add more from the Arch Linux repositories and the AUR, or leave out "
              "what you don't need. You can change this later.",
              NULL);
    if (!online) {
        GtkWidget *note = group_new(body, NULL, NULL);
        row_new(note, tile_new("network-offline-symbolic", "orange", FALSE), "Not connected to the internet",
                "Connect in the top bar to add apps. The apps on the image install without a connection.", NULL, FALSE);
    }
    if (!kernel_kind)
        set_str(&kernel_kind, "lts");
    if (!updates_kind)
        set_str(&updates_kind, "security");
    const char *kernel_ids[] = {"lts", "mainline"};
    const char *kernel_labels[] = {"Long-term support", "Latest"};
    const char *update_ids[] = {"off", "security", "all"};
    const char *update_labels[] = {"Off", "Security", "All"};
    GtkWidget *system = group_new(body, "System", NULL);
    if (install_uses_apt())
        row_new(system, tile_new("system-run-symbolic", "graphite", FALSE), "Kernel",
                "The standard distribution kernel is included on the image.", NULL, FALSE);
    else
        row_new(system, tile_new("system-run-symbolic", "graphite", FALSE), "Kernel",
            "Long-term support gets security fixes for years with fewer changes. Latest has the newest hardware "
            "support and is downloaded while installing.",
            segmented(&kernel_kind, kernel_ids, kernel_labels, 2), FALSE);
    row_new(system, tile_new("software-update-available-symbolic", "green", FALSE), "Automatic updates",
            install_uses_apt() ? "Security installs security updates through unattended upgrades." :
            "Security installs everything on days an update fixes a security problem. Off still tells you about "
            "updates. Change it later in Settings → Software Update.",
            segmented(&updates_kind, update_ids, update_labels, 3), FALSE);
    int count = 0;
    const AppGroup *groups = apps_groups(&count);
    for (int g = 0; g < count; g++) {
        GtkWidget *card = NULL;
        for (int i = 0; i < groups[g].n_items; i++) {
            const AppItem *item = &groups[g].items[i];
            if (!app_offered(item))
                continue;
            if (!card)
                card = group_new(body, groups[g].title, NULL);
            GtkWidget *sw = gtk_switch_new();
            gtk_switch_set_active(GTK_SWITCH(sw), app_is_chosen(item));
            gtk_widget_set_sensitive(sw, item->on_image || online || app_is_chosen(item));
            g_signal_connect(sw, "notify::active", G_CALLBACK(app_toggled), (gpointer)item);
            g_autofree char *detail =
                item->on_image ? g_strdup(item->detail)
                : item->detail ? g_strdup_printf("%s · %d MB", item->detail, item->download_mb)
                               : g_strdup_printf("%d MB", item->download_mb);
            GtkWidget *row = row_new(card, app_icon(item->icon), item->title, detail, sw, FALSE);
            atk_object_set_name(gtk_widget_get_accessible(sw), item->title);
            (void)row;
        }
        if (card && groups[g].detail)
            gtk_box_pack_start(GTK_BOX(body), label_new(groups[g].detail, "fg-group-hint"), FALSE, FALSE, 0);
    }
    GtkWidget *more = group_new(body, "More Packages", NULL);
    GtkWidget *entry = entry_new(extra_packages, FALSE, install_uses_apt() ? "htop curl" : "htop spotify");
    gtk_entry_set_width_chars(GTK_ENTRY(entry), 30);
    gtk_widget_set_sensitive(entry, online || has_extra());
    atk_object_set_name(gtk_widget_get_accessible(entry), "More packages");
    field_row(more, "Package names", entry, &hint_extra);
    g_signal_connect(entry, "changed", G_CALLBACK(extra_changed), NULL);
    GtkWidget *extra_hint = label_new(install_uses_apt() ? "Separate APT package names with spaces." : "Any package from the Arch Linux repositories or the AUR, separated by spaces. "
                                      "AUR packages are built from scripts anyone can publish, so add only ones you "
                                      "trust.",
                                      "fg-group-hint");
    gtk_box_pack_start(GTK_BOX(body), extra_hint, FALSE, FALSE, 0);
    apps_summary = label_new("", "fg-apps-summary");
    gtk_label_set_xalign(GTK_LABEL(apps_summary), 0.5);
    gtk_label_set_justify(GTK_LABEL(apps_summary), GTK_JUSTIFY_CENTER);
    gtk_box_pack_start(GTK_BOX(body), apps_summary, FALSE, FALSE, 0);
    refresh_apps_summary();
    if (extra_packages)
        extra_changed(GTK_EDITABLE(entry), NULL);
}

static void connectivity_changed(GObject *monitor, GParamSpec *pspec, gpointer data) {
    (void)pspec;
    (void)data;
    gboolean now = g_network_monitor_get_network_available(G_NETWORK_MONITOR(monitor)) &&
                   g_network_monitor_get_connectivity(G_NETWORK_MONITOR(monitor)) != G_NETWORK_CONNECTIVITY_LOCAL;
    if (now == online)
        return;
    online = now;
    if (page_index == PAGE_APPS && !installing)
        go_page_later(PAGE_APPS);
    else
        refresh_footer();
}

/* ---- Review --------------------------------------------------------------- */

static void edit_clicked(GtkButton *button, gpointer page) {
    (void)button;
    go_page_later(GPOINTER_TO_INT(page));
}

static GtkWidget *edit_button(int page) {
    GtkWidget *button = gtk_button_new_with_label("Edit");
    gtk_button_set_relief(GTK_BUTTON(button), GTK_RELIEF_NONE);
    style(button, "fg-link");
    g_signal_connect(button, "clicked", G_CALLBACK(edit_clicked), GINT_TO_POINTER(page));
    return button;
}

static void summary_row(GtkWidget *card, const char *title, const char *value) {
    GtkWidget *v = label_new(value ? value : "", "fg-value");
    gtk_label_set_xalign(GTK_LABEL(v), 1);
    gtk_label_set_line_wrap(GTK_LABEL(v), FALSE);
    gtk_label_set_ellipsize(GTK_LABEL(v), PANGO_ELLIPSIZE_MIDDLE);
    row_new(card, NULL, title, NULL, v, FALSE);
}

static void confirm_changed(GtkEditable *editable, gpointer data) {
    (void)data;
    set_str(&confirm_text, gtk_entry_get_text(GTK_ENTRY(editable)));
    refresh_footer();
}

static const char *language_title(void) {
    for (guint i = 0; i < G_N_ELEMENTS(languages); i++)
        if (g_strcmp0(languages[i].locale, language) == 0)
            return languages[i].title;
    return language;
}

static void build_review(GtkWidget *body) {
    page_head(body, "Ready to Install", "Check your choices. Installing erases the disk below and takes a few minutes.", NULL);
    const Zone *zone = zone_find(zone_name);
    const Disk *disk = chosen_disk();
    GtkWidget *system = group_new(body, "System", edit_button(PAGE_WELCOME));
    summary_row(system, "Language", language_title());
    g_autofree char *where = zone ? g_strdelimit(g_strdup(zone->name), "_", ' ') : g_strdup(zone_name);
    summary_row(system, "Time zone", where);
    summary_row(system, "Keyboard", variant_title());
    GtkWidget *storage = group_new(body, "Disk", edit_button(PAGE_DISK));
    g_autofree char *size = disk ? format_size(disk->size) : NULL;
    g_autofree char *disk_text = disk ? g_strdup_printf("%s · %s · %s", disk->model, disk->name, size) : g_strdup("None");
    summary_row(storage, "Disk", disk_text);
    summary_row(storage, "Filesystem", g_strcmp0(filesystem_kind, "btrfs") == 0 ? "Btrfs" : g_strcmp0(filesystem_kind, "xfs") == 0 ? "XFS" : "ext4");
    summary_row(storage, "Swap", g_strcmp0(swap_kind, "hibernate") == 0 ? "Swap file for hibernate" : g_strcmp0(swap_kind, "none") == 0 ? "None" : "Swap file, up to 4 GB");
    summary_row(storage, "Boot loader", g_strcmp0(boot_kind, "grub") == 0 ? "GRUB" : "systemd-boot");
    summary_row(storage, "Encryption", encrypt_disk ? "On, LUKS2" : "Off");
    GtkWidget *who = group_new(body, "Account", edit_button(PAGE_ACCOUNT));
    summary_row(who, "Name", person_name && *person_name ? person_name : "Not set");
    summary_row(who, "Account name", user_name);
    summary_row(who, "Computer name", host_name);
    summary_row(who, "Automatic login", autologin ? "On" : "Off");
    GtkWidget *apps = group_new(body, "Apps", edit_button(PAGE_APPS));
    int mb = 0;
    g_autofree char *adds = apps_list(TRUE, TRUE, &mb);
    g_autofree char *gone = apps_list(FALSE, TRUE, NULL);
    g_autofree char *add_text = *adds ? g_strdup_printf("%s (about %d MB)", adds, mb) : g_strdup("Nothing more");
    summary_row(apps, "Adds", add_text);
    summary_row(apps, "Leaves out", *gone ? gone : "Nothing");
    if (has_extra())
        summary_row(apps, "More packages", extra_packages);
    GtkWidget *sys = group_new(body, "System", edit_button(PAGE_APPS));
    summary_row(sys, "Kernel", install_uses_apt() ? "Standard" : g_strcmp0(kernel_kind, "mainline") == 0 ? "Latest" : "Long-term support");
    summary_row(sys, "Automatic updates", g_strcmp0(updates_kind, "all") == 0 ? "All updates"
                                          : g_strcmp0(updates_kind, "off") == 0 ? "Off, notify only"
                                                                                : "Security updates");

    if (disk) {
        GtkWidget *erase = group_new(body, NULL, NULL);
        style(erase, "fg-erase-card");
        g_autofree char *contents = disk_contents(disk);
        g_autofree char *title = g_strdup_printf("Everything on %s will be erased", disk->model);
        g_autofree char *detail = g_strdup_printf("%s, %s. This cannot be undone.", disk->name, contents);
        row_new(erase, tile_new("dialog-warning-symbolic", "red", FALSE), title, detail, NULL, FALSE);
        GtkWidget *confirm = entry_new(confirm_text, FALSE, disk->name);
        g_signal_connect(confirm, "changed", G_CALLBACK(confirm_changed), NULL);
        g_autofree char *ask = g_strdup_printf("Type %s to confirm", disk->name);
        field_row(erase, ask, confirm, NULL);
    }
}

/* ---- Install, Done and Failed --------------------------------------------- */

static const char *const install_steps[] = {"Preparing the disk", "Creating filesystems", "Copying Stillo",
                                            "Setting up the system", "Creating the account", "Adding and leaving out apps",
                                            "Installing the boot loader"};
static const double install_starts[] = {0, 0.2, 0.3, 0.62, 0.72, 0.74, 0.88};

static void update_install(void) {
    if (!install_bar)
        return;
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(install_bar), install_fraction);
    gtk_label_set_text(GTK_LABEL(install_caption_label), install_caption ? install_caption : "");
    for (guint i = 0; i < G_N_ELEMENTS(install_steps); i++) {
        double end = i + 1 < G_N_ELEMENTS(install_steps) ? install_starts[i + 1] : 1.0;
        gboolean done = install_fraction >= end;
        gboolean current = !done && install_fraction >= install_starts[i];
        gtk_widget_set_visible(install_marks[i], done);
        gtk_widget_set_visible(install_spinners[i], current);
        if (current)
            gtk_spinner_start(GTK_SPINNER(install_spinners[i]));
        GtkWidget *row = gtk_widget_get_parent(install_marks[i]);
        gtk_widget_set_opacity(row, done || current ? 1 : 0.45);
    }
}

static void build_install(GtkWidget *body) {
    page_head(body, "Installing Stillo", preview ? "This is a preview: the steps play, and no disk is changed."
                                                 : "This takes a few minutes. Keep the computer on and plugged in.",
              NULL);
    GtkWidget *card = group_new(body, NULL, NULL);
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    style(box, "fg-progress-row");
    install_bar = gtk_progress_bar_new();
    style(install_bar, "fg-install-bar");
    install_caption_label = label_new("", "fg-detail");
    gtk_box_pack_start(GTK_BOX(box), install_caption_label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(box), install_bar, FALSE, FALSE, 0);
    card_add(card, box);
    GtkWidget *steps = group_new(body, NULL, NULL);
    for (guint i = 0; i < G_N_ELEMENTS(install_steps); i++) {
        GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
        style(line, "fg-row");
        install_marks[i] = check_new(TRUE);
        install_spinners[i] = gtk_spinner_new();
        gtk_widget_set_no_show_all(install_marks[i], TRUE);
        gtk_widget_set_no_show_all(install_spinners[i], TRUE);
        gtk_box_pack_start(GTK_BOX(line), label_new(install_steps[i], NULL), TRUE, TRUE, 0);
        gtk_box_pack_end(GTK_BOX(line), install_marks[i], FALSE, FALSE, 0);
        gtk_box_pack_end(GTK_BOX(line), install_spinners[i], FALSE, FALSE, 0);
        card_add(steps, line);
    }
    update_install();
}

static void build_done(GtkWidget *body) {
    page_head(body, "Stillo Is Installed", "Remove the installation drive, then restart. Stillo starts with the login screen.", NULL);
    GtkWidget *card = group_new(body, NULL, NULL);
    g_autofree char *sign_in = g_strdup_printf("%s%s%s", person_name && *person_name ? person_name : user_name,
                                               autologin ? " is signed in automatically" : " signs in with the password",
                                               "");
    const Disk *disk = chosen_disk();
    g_autofree char *on = disk ? g_strdup_printf("On %s (%s)", disk->model, disk->name) : g_strdup("");
    row_new(card, tile_new("avatar-default-symbolic", "blue", FALSE), sign_in, user_name, NULL, FALSE);
    row_new(card, tile_new("drive-harddisk-symbolic", "graphite", FALSE), "Installed", on, NULL, FALSE);
    if (encrypt_disk)
        row_new(card, tile_new("channel-secure-symbolic", "gray", FALSE), "The disk is encrypted",
                "Type the passphrase when the computer starts.", NULL, FALSE);
    if (install_notes && install_notes->len) {
        GtkWidget *notes = group_new(body, "Worth a Look", NULL);
        for (guint i = 0; i < install_notes->len; i++) {
            GtkWidget *row = row_new(notes, tile_new("dialog-information-symbolic", "orange", FALSE),
                                     install_notes->pdata[i], NULL, NULL, FALSE);
            GList *kids = gtk_container_get_children(GTK_CONTAINER(row));
            for (GList *k = kids; k; k = k->next)
                if (GTK_IS_BOX(k->data)) {
                    GList *labels = gtk_container_get_children(GTK_CONTAINER(k->data));
                    if (labels && GTK_IS_LABEL(labels->data)) {
                        gtk_label_set_ellipsize(GTK_LABEL(labels->data), PANGO_ELLIPSIZE_NONE);
                        gtk_label_set_line_wrap(GTK_LABEL(labels->data), TRUE);
                        gtk_label_set_selectable(GTK_LABEL(labels->data), TRUE);
                    }
                    g_list_free(labels);
                }
            g_list_free(kids);
        }
    }
}

static void build_failed(GtkWidget *body) {
    page_head(body, "The Installation Stopped", "Nothing more was written. Check the message, then go back and try again.",
              "red");
    GtkWidget *card = group_new(body, "What happened", NULL);
    GtkWidget *message = label_new(install_error ? install_error : "The installer stopped without a message.", NULL);
    gtk_label_set_selectable(GTK_LABEL(message), TRUE);
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    style(row, "fg-row");
    gtk_box_pack_start(GTK_BOX(row), message, TRUE, TRUE, 0);
    card_add(card, row);
    gtk_box_pack_start(GTK_BOX(body),
                       label_new("The disk may be left without a working system. Installing again starts over.", "fg-group-hint"),
                       FALSE, FALSE, 0);
}

/* Preview: play the steps. */
static gboolean preview_tick(gpointer data) {
    (void)data;
    if (page_index != PAGE_INSTALL) {
        installing = FALSE;
        return G_SOURCE_REMOVE;
    }
    install_fraction = MIN(1.0, install_fraction + 0.012);
    for (guint i = 0; i < G_N_ELEMENTS(install_steps); i++)
        if (install_fraction >= install_starts[i])
            set_str(&install_caption, install_steps[i]);
    update_install();
    if (install_fraction >= 1.0) {
        installing = FALSE;
        go_page(PAGE_DONE);
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

/* The real write: the root helper reports progress on its stdout. Other lines (sudo's own complaints) are kept,
 * so that a helper that never started can say why. */
static char *helper_said;

static void helper_line(GObject *source, GAsyncResult *result, gpointer data) {
    GDataInputStream *in = G_DATA_INPUT_STREAM(source);
    gsize length = 0;
    GError *error = NULL;
    char *line = g_data_input_stream_read_line_finish_utf8(in, result, &length, &error);
    if (!line) {
        installing = FALSE;
        if (page_index == PAGE_INSTALL) {
            set_str(&install_error, error ? error->message
                                    : helper_said ? helper_said
                                                  : "The installer stopped before it finished.");
            go_page(PAGE_FAILED);
        }
        g_clear_error(&error);
        g_object_unref(in);
        g_object_unref(data);
        return;
    }
    if (g_str_has_prefix(line, "PROGRESS ")) {
        char *end = NULL;
        install_fraction = g_ascii_strtod(line + 9, &end);
        set_str(&install_caption, end && *end ? end + 1 : "");
        update_install();
    } else if (g_str_equal(line, "DONE")) {
        installing = FALSE;
        install_fraction = 1;
        go_page(PAGE_DONE);
    } else if (g_str_has_prefix(line, "WARN ")) {
        if (!install_notes)
            install_notes = g_ptr_array_new_with_free_func(g_free);
        g_ptr_array_add(install_notes, g_strdup(line + 5));
    } else if (g_str_has_prefix(line, "ERROR ")) {
        installing = FALSE;
        set_str(&install_error, line + 6);
        go_page(PAGE_FAILED);
    } else if (*line) {
        set_str(&helper_said, line);
    }
    g_free(line);
    g_data_input_stream_read_line_async(in, G_PRIORITY_DEFAULT, NULL, helper_line, data);
}

static void start_install(void) {
    installing = TRUE;
    install_fraction = 0;
    set_str(&install_caption, "Starting");
    g_clear_pointer(&install_error, g_free);
    g_clear_pointer(&helper_said, g_free);
    if (install_notes)
        g_ptr_array_set_size(install_notes, 0);
    if (preview) {
        g_timeout_add(60, preview_tick, NULL);
        return;
    }
    const Disk *disk = chosen_disk();
    g_autofree char *add_ids = apps_list(TRUE, FALSE, NULL);
    g_autofree char *remove_ids = apps_list(FALSE, FALSE, NULL);
    InstallPlan plan = {
        .language = language, .timezone = zone_name, .layout = layout_name, .variant = variant_name, .mode = "erase",
        .disk = disk ? disk->path : NULL, .filesystem = filesystem_kind, .swap = swap_kind, .bootloader = boot_kind,
        .full_name = person_name, .username = user_name, .password = secret, .hostname = host_name,
        .passphrase = encrypt_disk ? passphrase : NULL, .encrypt = encrypt_disk, .autologin = autologin, .light = light_mode,
        .confirm = confirm_text, .add = add_ids, .remove = remove_ids, .extra = extra_packages,
        .kernel = kernel_kind ? kernel_kind : "lts", .updates = updates_kind ? updates_kind : "security",
    };
    g_autofree char *text = install_plan_serialize(&plan);
    g_autofree char *self = g_file_read_link("/proc/self/exe", NULL);
    const char *as_root[] = {"sudo", "-n", self, "--apply", NULL};
    const char *direct[] = {self, "--apply", NULL};
    GError *error = NULL;
    GSubprocess *proc = g_subprocess_newv(geteuid() == 0 ? direct : as_root,
                                          G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                              G_SUBPROCESS_FLAGS_STDERR_MERGE,
                                          &error);
    if (!proc) {
        installing = FALSE;
        set_str(&install_error, error->message);
        g_error_free(error);
        explicit_bzero(text, strlen(text));
        go_page(PAGE_FAILED);
        return;
    }
    GOutputStream *out = g_subprocess_get_stdin_pipe(proc);
    g_output_stream_write_all(out, text, strlen(text), NULL, NULL, NULL);
    g_output_stream_close(out, NULL, NULL);
    explicit_bzero(text, strlen(text));
    GDataInputStream *in = g_data_input_stream_new(g_subprocess_get_stdout_pipe(proc));
    g_data_input_stream_read_line_async(in, G_PRIORITY_DEFAULT, NULL, helper_line, proc);
}

/* ---- the frame ------------------------------------------------------------ */

/* A problem that keeps Continue off, or NULL. */
static const char *page_problem(int page) {
    switch (page) {
    case PAGE_LOCATION:
        return zone_find(zone_name) ? NULL : "Choose a city.";
    case PAGE_DISK: {
        const Disk *disk = chosen_disk();
        if (!disk || !disk_usable(disk))
            return "Choose a disk of at least 10 GB.";
        if (encrypt_disk)
            return install_check_password(passphrase, passphrase_again) ? "Choose a passphrase for the encrypted disk." : NULL;
        return NULL;
    }
    case PAGE_ACCOUNT: {
        const char *problem = install_check_full_name(person_name);
        if (!problem)
            problem = install_check_username(user_name);
        if (!problem)
            problem = install_check_hostname(host_name);
        if (!problem && install_check_password(secret, secret_again))
            problem = "Choose a password and type it twice.";
        return problem;
    }
    case PAGE_APPS: {
        g_autofree char *bad = bad_extra_names();
        if (bad)
            return "Check the package names.";
        g_autofree char *adds = apps_list(TRUE, FALSE, NULL);
        if (!online && !preview && (*adds || has_extra()))
            return "Connect to the internet, or turn off the apps to download.";
        return NULL;
    }
    case PAGE_REVIEW: {
        const Disk *disk = chosen_disk();
        for (int p = PAGE_LOCATION; p < PAGE_REVIEW; p++)
            if (page_problem(p))
                return "Finish the steps before installing.";
        return disk && g_strcmp0(confirm_text, disk->name) == 0 ? NULL : "Type the disk name to confirm.";
    }
    default:
        return NULL;
    }
}

static void refresh_footer(void) {
    if (!next_button)
        return;
    gtk_widget_set_visible(back_button, page_index > PAGE_WELCOME && page_index != PAGE_INSTALL && page_index != PAGE_DONE);
    gtk_button_set_label(GTK_BUTTON(back_button), page_index == PAGE_FAILED ? "Back to Review" : "Back");
    const char *next = "Continue";
    GtkStyleContext *ctx = gtk_widget_get_style_context(next_button);
    gtk_style_context_remove_class(ctx, "destructive-action");
    gtk_style_context_add_class(ctx, "suggested-action");
    if (page_index == PAGE_REVIEW) {
        next = "Erase and Install";
        gtk_style_context_remove_class(ctx, "suggested-action");
        gtk_style_context_add_class(ctx, "destructive-action");
    } else if (page_index == PAGE_INSTALL) {
        next = "Installing…";
    } else if (page_index == PAGE_DONE) {
        next = preview ? "Close" : "Restart";
    } else if (page_index == PAGE_FAILED) {
        next = "Quit";
    }
    gtk_button_set_label(GTK_BUTTON(next_button), next);
    const char *problem = page_problem(page_index);
    gtk_widget_set_sensitive(next_button, page_index != PAGE_INSTALL && !problem);
    if (mode_buttons)
        gtk_widget_set_sensitive(mode_buttons, page_index < PAGE_INSTALL);
    gtk_label_set_text(GTK_LABEL(footer_hint), problem ? problem : "");

    /* The sidebar: done steps have a check, the current one is marked, later ones wait. */
    int current = MIN(page_index, PAGE_INSTALL);
    for (int i = 0; i < STEP_COUNT; i++) {
        if (!step_rows[i])
            continue;
        GtkStyleContext *row = gtk_widget_get_style_context(step_rows[i]);
        gboolean done = i < current || page_index == PAGE_DONE;
        gtk_style_context_remove_class(row, "fg-step-done");
        gtk_style_context_remove_class(row, "fg-step-current");
        gtk_style_context_remove_class(row, "fg-step-later");
        gtk_style_context_add_class(row, done ? "fg-step-done" : i == current ? "fg-step-current" : "fg-step-later");
        GtkWidget *badge = g_object_get_data(G_OBJECT(step_rows[i]), "badge");
        GtkWidget *number = g_object_get_data(G_OBJECT(step_rows[i]), "number");
        GtkWidget *check = g_object_get_data(G_OBJECT(step_rows[i]), "check");
        gboolean failed = page_index == PAGE_FAILED && i == PAGE_INSTALL;
        gtk_widget_set_visible(number, !done && !failed);
        gtk_widget_set_visible(check, done || failed);
        gtk_image_set_from_icon_name(GTK_IMAGE(check), failed ? "dialog-warning-symbolic" : "object-select-symbolic",
                                     GTK_ICON_SIZE_MENU);
        (void)badge;
        gboolean reachable = !installing && page_index != PAGE_DONE && i <= reached && i < PAGE_INSTALL;
        gtk_widget_set_sensitive(step_rows[i], reachable || i == current);
    }
}

static void build_page(void) {
    if (!contents)
        return;
    GList *kids = gtk_container_get_children(GTK_CONTAINER(contents));
    for (GList *p = kids; p; p = p->next)
        gtk_widget_destroy(p->data);
    g_list_free(kids);
    map_area = clock_label = zone_label = city_list = variant_list = install_bar = install_caption_label = NULL;
    hint_user = hint_host = hint_password = hint_passphrase = avatar_area = entry_user = entry_host = NULL;
    apps_summary = hint_extra = NULL;
    switch (page_index) {
    case PAGE_WELCOME: build_welcome(contents); break;
    case PAGE_LOCATION: build_location(contents); break;
    case PAGE_KEYBOARD: build_keyboard(contents); break;
    case PAGE_DISK: build_disk(contents); break;
    case PAGE_ACCOUNT: build_account(contents); break;
    case PAGE_APPS: build_apps(contents); break;
    case PAGE_REVIEW: build_review(contents); break;
    case PAGE_INSTALL: build_install(contents); break;
    case PAGE_DONE: build_done(contents); break;
    default: build_failed(contents); break;
    }
    gtk_widget_show_all(contents);
    if (page_index == PAGE_INSTALL)
        update_install();
    refresh_footer();
    if (scroller)
        gtk_adjustment_set_value(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroller)), 0);
}

static gboolean go_page_idle(gpointer data) {
    go_page(GPOINTER_TO_INT(data));
    return G_SOURCE_REMOVE;
}

/* For a handler of a widget the rebuild destroys. */
static void go_page_later(int next) {
    g_idle_add(go_page_idle, GINT_TO_POINTER(next));
}

static void go_page(int next) {
    if (next < 0 || next >= PAGE_COUNT)
        return;
    double keep = 0;
    gboolean same = next == page_index && scroller;
    if (same)
        keep = gtk_adjustment_get_value(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroller)));
    page_index = next;
    if (next <= PAGE_INSTALL)
        reached = MAX(reached, next);
    build_page();
    if (same) {
        while (gtk_events_pending())
            gtk_main_iteration_do(FALSE);
        gtk_adjustment_set_value(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroller)), keep);
    }
}

static void on_back(GtkButton *button, gpointer data) {
    (void)button;
    (void)data;
    go_page(page_index == PAGE_FAILED ? PAGE_REVIEW : page_index - 1);
}

static void on_next(GtkButton *button, gpointer data) {
    (void)button;
    (void)data;
    if (page_problem(page_index))
        return;
    switch (page_index) {
    case PAGE_REVIEW:
        go_page(PAGE_INSTALL);
        start_install();
        break;
    case PAGE_DONE:
        if (!preview)
            g_spawn_command_line_async("systemctl reboot", NULL);
        gtk_widget_destroy(window);
        break;
    case PAGE_FAILED:
        gtk_widget_destroy(window);
        break;
    default:
        go_page(page_index + 1);
    }
}

static void step_activated(GtkListBox *box, GtkListBoxRow *row, gpointer data) {
    (void)box;
    (void)data;
    int step = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(row), "page"));
    if (!installing && step <= reached && step < PAGE_INSTALL && page_index != PAGE_DONE && step != page_index)
        go_page(step);
}

static gboolean on_delete(GtkWidget *widget, GdkEvent *event, gpointer data) {
    (void)widget;
    (void)event;
    (void)data;
    return installing; /* closing mid-write would leave a half-written disk */
}

/* ---- the frosted backdrop ------------------------------------------------- */

static cairo_surface_t *backdrop;
static int backdrop_w, backdrop_h;

static void box_blur(cairo_surface_t *surface, int radius) {
    cairo_surface_flush(surface);
    int w = cairo_image_surface_get_width(surface), h = cairo_image_surface_get_height(surface);
    int stride = cairo_image_surface_get_stride(surface);
    unsigned char *data = cairo_image_surface_get_data(surface);
    unsigned char *tmp = g_malloc((gsize)stride * h);
    for (int pass = 0; pass < 3; pass++) {
        for (int dir = 0; dir < 2; dir++) {
            int lines = dir ? w : h, len = dir ? h : w;
            for (int l = 0; l < lines; l++) {
                for (int c = 0; c < 4; c++) {
                    int sum = 0;
                    for (int k = -radius; k <= radius; k++) {
                        int i = CLAMP(k, 0, len - 1);
                        sum += dir ? data[i * stride + l * 4 + c] : data[l * stride + i * 4 + c];
                    }
                    for (int i = 0; i < len; i++) {
                        unsigned char v = (unsigned char)(sum / (2 * radius + 1));
                        if (dir)
                            tmp[i * stride + l * 4 + c] = v;
                        else
                            tmp[l * stride + i * 4 + c] = v;
                        int add = MIN(i + radius + 1, len - 1), sub = MAX(i - radius, 0);
                        sum += dir ? data[add * stride + l * 4 + c] - data[sub * stride + l * 4 + c]
                                   : data[l * stride + add * 4 + c] - data[l * stride + sub * 4 + c];
                    }
                }
            }
            memcpy(data, tmp, (gsize)stride * h);
        }
    }
    g_free(tmp);
    cairo_surface_mark_dirty(surface);
}

static cairo_surface_t *make_backdrop(int width, int height) {
    /* Small enough that the blur leaves only soft colour fields, no shapes from the picture. */
    int sw = MAX(width / 24, 8), sh = MAX(height / 24, 8);
    cairo_surface_t *small = cairo_image_surface_create(CAIRO_FORMAT_RGB24, sw, sh);
    cairo_t *cr = cairo_create(small);
    GdkPixbuf *picture = STILLO_UBUNTU_THEME ? gdk_pixbuf_new_from_file_at_scale(fg_default_wallpaper(!light_mode), 560, 560, TRUE, NULL)
                                            : gdk_pixbuf_new_from_file(fg_default_wallpaper(TRUE), NULL);
    if (STILLO_UBUNTU_THEME) g_set_object(&wallpaper_preview, picture);
    if (picture) {
        double pw = gdk_pixbuf_get_width(picture), ph = gdk_pixbuf_get_height(picture);
        double scale = MAX(sw / pw, sh / ph);
        cairo_translate(cr, (sw - pw * scale) / 2, (sh - ph * scale) / 2);
        cairo_scale(cr, scale, scale);
        gdk_cairo_set_source_pixbuf(cr, picture, 0, 0);
        cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
        cairo_paint(cr);
        g_object_unref(picture);
    } else {
        cairo_pattern_t *fill = cairo_pattern_create_linear(0, 0, sw, sh);
        cairo_pattern_add_color_stop_rgb(fill, 0, 0.16, 0.20, 0.30);
        cairo_pattern_add_color_stop_rgb(fill, 1, 0.10, 0.10, 0.12);
        cairo_set_source(cr, fill);
        cairo_paint(cr);
        cairo_pattern_destroy(fill);
    }
    cairo_destroy(cr);
    if (STILLO_UBUNTU_THEME) {
        box_blur(small, 3);
        return small;
    }
    /* Keep the frame neutral grey whatever the picture's colours: most of the colour goes. */
    cairo_surface_flush(small);
    unsigned char *px = cairo_image_surface_get_data(small);
    int stride = cairo_image_surface_get_stride(small);
    for (int y = 0; y < sh; y++)
        for (int x = 0; x < sw; x++) {
            unsigned char *p = px + y * stride + x * 4;
            int grey = (p[0] * 11 + p[1] * 59 + p[2] * 30) / 100;
            for (int c = 0; c < 3; c++)
                p[c] = (unsigned char)((grey * 85 + p[c] * 15) / 100);
        }
    cairo_surface_mark_dirty(small);
    box_blur(small, 4);
    return small;
}

/* Under the title bar and the content: the blurred wallpaper. The sidebar and the content sheet tint it in CSS. */
static gboolean draw_backdrop(GtkWidget *widget, cairo_t *cr, gpointer data) {
    (void)data;
    GtkAllocation top, rest;
    if (!titlebar || !body_box)
        return FALSE;
    gtk_widget_get_allocation(titlebar, &top);
    gtk_widget_get_allocation(body_box, &rest);
    double x = top.x, y = top.y, w = top.width, h = rest.y + rest.height - top.y;
    if (w < 16 || h < 16)
        return FALSE;
    if (!backdrop || backdrop_w != (int)w || backdrop_h != (int)h) {
        g_clear_pointer(&backdrop, cairo_surface_destroy);
        backdrop = make_backdrop((int)w, (int)h);
        backdrop_w = (int)w;
        backdrop_h = (int)h;
    }
    GdkWindowState state = gtk_widget_get_window(widget) ? gdk_window_get_state(gtk_widget_get_window(widget)) : 0;
    double r = state & (GDK_WINDOW_STATE_MAXIMIZED | GDK_WINDOW_STATE_FULLSCREEN | GDK_WINDOW_STATE_TILED) ||
                       !gtk_style_context_has_class(gtk_widget_get_style_context(widget), "csd")
                   ? 0
                   : 10;
    cairo_save(cr);
    if (r > 0)
        rounded(cr, x, y, w, h, r);
    else
        cairo_rectangle(cr, x, y, w, h);
    cairo_clip(cr);
    cairo_translate(cr, x, y);
    cairo_scale(cr, w / cairo_image_surface_get_width(backdrop), h / cairo_image_surface_get_height(backdrop));
    cairo_set_source_surface(cr, backdrop, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BILINEAR);
    cairo_pattern_set_extend(cairo_get_source(cr), CAIRO_EXTEND_PAD);
    cairo_paint(cr);
    cairo_restore(cr);
    return FALSE;
}

/* Show the actual wallpaper under the steps without increasing the minimum window height. */
static gboolean draw_wallpaper_preview(GtkWidget *widget, cairo_t *cr, gpointer data) {
    (void)data;
    if (!wallpaper_preview) return FALSE;
    double width = gtk_widget_get_allocated_width(widget), height = gtk_widget_get_allocated_height(widget);
    double pw = gdk_pixbuf_get_width(wallpaper_preview), ph = gdk_pixbuf_get_height(wallpaper_preview);
    double scale = MIN((width - 40) / pw, (height - 24) / ph);
    if (scale * pw < 140) return FALSE;
    cairo_save(cr);
    cairo_translate(cr, (width - pw * scale) / 2, height - ph * scale - 6);
    rounded(cr, 0, 0, pw * scale, ph * scale, 10);
    cairo_set_source_rgba(cr, 0.5, 0.5, 0.5, 0.35);
    cairo_set_line_width(cr, 2);
    cairo_stroke_preserve(cr);
    cairo_clip(cr);
    cairo_scale(cr, scale, scale);
    gdk_cairo_set_source_pixbuf(cr, wallpaper_preview, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BEST);
    cairo_paint(cr);
    cairo_restore(cr);
    return FALSE;
}

static void apply_scheme(gboolean light) {
    light_mode = light;
    GtkSettings *settings = gtk_settings_get_default();
    g_object_set(settings, "gtk-theme-name", fg_theme_name(light), "gtk-application-prefer-dark-theme", !light, NULL);
    if (STILLO_UBUNTU_THEME) {
        g_object_set(settings, "gtk-icon-theme-name", fg_icon_theme(light), "gtk-font-name", "Ubuntu Sans 10", NULL);
    } else {
        g_autofree char *papirus = g_build_filename(g_get_user_data_dir(), "icons", "Papirus-Dark", NULL);
        if (g_file_test("/usr/share/icons/Papirus-Dark", G_FILE_TEST_IS_DIR) || g_file_test(papirus, G_FILE_TEST_IS_DIR))
            g_object_set(settings, "gtk-icon-theme-name", "Papirus-Dark", NULL);
        g_autofree char *font = NULL;
        g_object_get(settings, "gtk-font-name", &font, NULL);
        if (!font || !g_str_has_prefix(font, "Inter"))
            g_object_set(settings, "gtk-font-name", "Inter 10", NULL);
    }
    if (mode_buttons)
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(light ? light_button : dark_button), TRUE);
    g_clear_pointer(&backdrop, cairo_surface_destroy);
    if (window) gtk_widget_queue_draw(window);
}

static void scheme_changed(GSettings *settings, const char *key, gpointer data) {
    (void)data;
    g_autofree char *scheme = g_settings_get_string(settings, key);
    gboolean light = g_str_equal(scheme, "prefer-light");
    if (!window || (!installing && light_mode != light)) apply_scheme(light);
}

static void mode_toggled(GtkToggleButton *button, gpointer data) {
    gboolean light = GPOINTER_TO_INT(data);
    if (!gtk_toggle_button_get_active(button) || light_mode == light) return;
    apply_scheme(light);
    /* The preview changes only this window. On live media the shell follows along. */
    if (!preview)
        g_settings_set_string(interface, "color-scheme", light ? "prefer-light" : "prefer-dark");
}

static GtkWidget *scheme_switch(void) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    style(box, "linked");
    style(box, "fg-scheme");
    gtk_widget_set_valign(box, GTK_ALIGN_CENTER);
    light_button = gtk_radio_button_new_with_label(NULL, "Light");
    dark_button = gtk_radio_button_new_with_label_from_widget(GTK_RADIO_BUTTON(light_button), "Dark");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(light_mode ? light_button : dark_button), TRUE);
    GtkWidget *buttons[] = {light_button, dark_button};
    for (guint i = 0; i < G_N_ELEMENTS(buttons); i++) {
        GtkToggleButton *button = GTK_TOGGLE_BUTTON(buttons[i]);
        gtk_toggle_button_set_mode(button, FALSE);
        gtk_box_pack_start(GTK_BOX(box), buttons[i], TRUE, TRUE, 0);
        g_signal_connect(button, "toggled", G_CALLBACK(mode_toggled), GINT_TO_POINTER(i == 0));
    }
    gtk_widget_set_tooltip_text(box, preview ? "Preview the installer theme" : "Appearance for the live and installed desktop");
    return box;
}

static void load_css(void) {
    if (STILLO_UBUNTU_THEME) {
        interface = g_settings_new("org.gnome.desktop.interface");
        g_signal_connect(interface, "changed::color-scheme", G_CALLBACK(scheme_changed), NULL);
        scheme_changed(interface, "color-scheme", NULL);
    } else {
        apply_scheme(FALSE);
    }
    const char *paths[] = {STILLO_SETTINGS_CSS, STILLO_INSTALLER_CSS, NULL};
    for (int i = 0; paths[i]; i++) {
        GtkCssProvider *css = gtk_css_provider_new();
        GError *error = NULL;
        if (gtk_css_provider_load_from_path(css, paths[i], &error))
            gtk_style_context_add_provider_for_screen(gdk_screen_get_default(), GTK_STYLE_PROVIDER(css),
                                                      GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + i);
        else {
            g_printerr("stillo-installer: %s\n", error->message);
            g_error_free(error);
        }
        g_object_unref(css);
    }
}

static GtkWidget *step_row(int i) {
    GtkWidget *row = gtk_list_box_row_new();
    style(row, "fg-step");
    GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    GtkWidget *badge = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    style(badge, "fg-step-badge");
    gtk_widget_set_valign(badge, GTK_ALIGN_CENTER);
    g_autofree char *n = g_strdup_printf("%d", i + 1);
    GtkWidget *number = gtk_label_new(n);
    GtkWidget *check = gtk_image_new_from_icon_name("object-select-symbolic", GTK_ICON_SIZE_MENU);
    gtk_image_set_pixel_size(GTK_IMAGE(check), 12);
    gtk_widget_set_no_show_all(number, TRUE);
    gtk_widget_set_no_show_all(check, TRUE);
    gtk_box_set_center_widget(GTK_BOX(badge), number);
    gtk_box_pack_start(GTK_BOX(badge), check, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(line), badge, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(line), label_new(step_title[i], "fg-step-title"), TRUE, TRUE, 0);
    gtk_container_add(GTK_CONTAINER(row), line);
    g_object_set_data(G_OBJECT(row), "page", GINT_TO_POINTER(i));
    g_object_set_data(G_OBJECT(row), "badge", badge);
    g_object_set_data(G_OBJECT(row), "number", number);
    g_object_set_data(G_OBJECT(row), "check", check);
    return row;
}

static void close_clicked(GtkButton *button, gpointer data) {
    (void)button;
    (void)data;
    if (!installing)
        gtk_widget_destroy(window);
}

/* The window's parts. With a title bar slot (a normal window) the top strip goes there; an offscreen window
 * for screenshots packs it on top of the body. */
static void build_window(GtkWidget *win, gboolean use_titlebar) {
    window = win;
    gtk_window_set_title(GTK_WINDOW(win), "Install Stillo");
    GdkDisplay *display = gtk_widget_get_display(win);
    GdkMonitor *monitor = gdk_display_get_primary_monitor(display);
    if (!monitor)
        monitor = gdk_display_get_monitor(display, 0);
    GdkRectangle area = {0, 0, 1280, 900};
    if (monitor)
        gdk_monitor_get_workarea(monitor, &area);
    gtk_window_set_default_size(GTK_WINDOW(win), MIN(1080, area.width - 48), MIN(760, area.height - 132));
    gtk_window_set_icon_name(GTK_WINDOW(win), "org.stillo.Installer");
    style(win, "fg-installer");
    if (STILLO_UBUNTU_THEME) style(win, "fg-ubuntu");
    g_signal_connect(win, "draw", G_CALLBACK(draw_backdrop), NULL);
    g_signal_connect(win, "delete-event", G_CALLBACK(on_delete), NULL);

    /* The top strip continues the sidebar and the sheet below it, with the window's own close button. */
    titlebar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    style(titlebar, "fg-installer-bar");
    style(titlebar, "titlebar");
    GtkWidget *bar_side = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    style(bar_side, "fg-installer-side");
    gtk_widget_set_size_request(bar_side, 250, -1);
    GtkWidget *bar_main = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    style(bar_main, "fg-installer-sheet");
    GtkWidget *close = gtk_button_new_from_icon_name("window-close-symbolic", GTK_ICON_SIZE_MENU);
    style(close, "titlebutton");
    style(close, "close");
    gtk_widget_set_valign(close, GTK_ALIGN_CENTER);
    gtk_widget_set_margin_end(close, 10);
    atk_object_set_name(gtk_widget_get_accessible(close), "Close");
    g_signal_connect(close, "clicked", G_CALLBACK(close_clicked), NULL);
    gtk_box_pack_end(GTK_BOX(bar_main), close, FALSE, FALSE, 0);
    if (STILLO_UBUNTU_THEME) {
        mode_buttons = scheme_switch();
        gtk_box_pack_end(GTK_BOX(bar_main), mode_buttons, FALSE, FALSE, 12);
    }
    gtk_box_pack_start(GTK_BOX(titlebar), bar_side, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(titlebar), bar_main, TRUE, TRUE, 0);
    gtk_widget_set_size_request(titlebar, -1, 40);

    GtkWidget *outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    if (use_titlebar)
        gtk_window_set_titlebar(GTK_WINDOW(win), titlebar);
    else
        gtk_box_pack_start(GTK_BOX(outer), titlebar, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(win), outer);
    body_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_box_pack_start(GTK_BOX(outer), body_box, TRUE, TRUE, 0);

    GtkWidget *sidebar = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    style(sidebar, "fg-installer-side");
    gtk_widget_set_size_request(sidebar, 250, -1);
    GtkSizeGroup *sides = gtk_size_group_new(GTK_SIZE_GROUP_HORIZONTAL);
    gtk_size_group_add_widget(sides, bar_side);
    gtk_size_group_add_widget(sides, sidebar);
    g_object_unref(sides);
    gtk_box_pack_start(GTK_BOX(body_box), sidebar, FALSE, FALSE, 0);
    GtkWidget *brand = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    style(brand, "fg-installer-brand");
    GtkWidget *logo = gtk_image_new_from_icon_name("stillo", GTK_ICON_SIZE_DIALOG);
    gtk_image_set_pixel_size(GTK_IMAGE(logo), STILLO_UBUNTU_THEME ? 46 : 40);
    gtk_box_pack_start(GTK_BOX(brand), logo, FALSE, FALSE, 0);
    GtkWidget *names = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_valign(names, GTK_ALIGN_CENTER);
    gtk_box_pack_start(GTK_BOX(names), label_new("Install Stillo", "fg-installer-name"), FALSE, FALSE, 0);
    const char *subtitle = preview ? "Preview" : "Version " STILLO_VERSION;
    g_autofree char *edition = NULL;
    if (STILLO_UBUNTU_THEME) {
        g_autofree char *version = g_get_os_info(G_OS_INFO_KEY_VERSION_ID);
        edition = g_strdup_printf("Ubuntu %s%s", version ? version : "", preview ? " · Preview" : "");
        subtitle = edition;
    }
    gtk_box_pack_start(GTK_BOX(names), label_new(subtitle, "fg-detail"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(brand), names, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(sidebar), brand, FALSE, FALSE, 0);
    GtkWidget *nav = gtk_list_box_new();
    style(nav, "fg-steps");
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(nav), GTK_SELECTION_NONE);
    gtk_list_box_set_activate_on_single_click(GTK_LIST_BOX(nav), TRUE);
    for (int i = 0; i < STEP_COUNT; i++) {
        step_rows[i] = step_row(i);
        gtk_container_add(GTK_CONTAINER(nav), step_rows[i]);
    }
    g_signal_connect(nav, "row-activated", G_CALLBACK(step_activated), NULL);
    gtk_box_pack_start(GTK_BOX(sidebar), nav, FALSE, FALSE, 0);
    if (STILLO_UBUNTU_THEME) {
        GtkWidget *art = gtk_drawing_area_new();
        g_signal_connect(art, "draw", G_CALLBACK(draw_wallpaper_preview), NULL);
        gtk_box_pack_start(GTK_BOX(sidebar), art, TRUE, TRUE, 0);
    }
    GtkWidget *note = label_new(preview ? "This is not the installation image, so no disk is changed. Install plays the steps."
                                        : "Nothing is written to a disk until you select Erase and Install.",
                                "fg-installer-note");
    gtk_label_set_max_width_chars(GTK_LABEL(note), 30);
    gtk_box_pack_end(GTK_BOX(sidebar), note, FALSE, FALSE, 0);

    GtkWidget *right = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    style(right, "fg-installer-sheet");
    gtk_box_pack_start(GTK_BOX(body_box), right, TRUE, TRUE, 0);
    scroller = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    style(scroller, "fg-installer-scroll");
    gtk_box_pack_start(GTK_BOX(right), scroller, TRUE, TRUE, 0);
    contents = gtk_box_new(GTK_ORIENTATION_VERTICAL, 18);
    style(contents, "fg-installer-page");
    gtk_widget_set_halign(contents, GTK_ALIGN_CENTER);
    gtk_widget_set_size_request(contents, 620, -1);
    gtk_container_add(GTK_CONTAINER(scroller), contents);
    GtkWidget *footer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    style(footer, "fg-installer-footer");
    back_button = gtk_button_new_with_label("Back");
    next_button = gtk_button_new_with_label("Continue");
    gtk_widget_set_can_default(next_button, TRUE);
    gtk_window_set_default(GTK_WINDOW(win), next_button);
    footer_hint = label_new("", "fg-footer-hint");
    gtk_label_set_xalign(GTK_LABEL(footer_hint), 1);
    gtk_label_set_line_wrap(GTK_LABEL(footer_hint), FALSE);
    gtk_label_set_ellipsize(GTK_LABEL(footer_hint), PANGO_ELLIPSIZE_END);
    g_signal_connect(back_button, "clicked", G_CALLBACK(on_back), NULL);
    g_signal_connect(next_button, "clicked", G_CALLBACK(on_next), NULL);
    gtk_widget_set_no_show_all(back_button, TRUE);
    gtk_box_pack_start(GTK_BOX(footer), back_button, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(footer), next_button, FALSE, FALSE, 0);
    gtk_box_pack_end(GTK_BOX(footer), footer_hint, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(right), footer, FALSE, FALSE, 0);
    build_page();
}

static void activate(GtkApplication *app, gpointer data) {
    (void)data;
    if (window) {
        gtk_window_present(GTK_WINDOW(window));
        return;
    }
    load_css();
    GNetworkMonitor *monitor = g_network_monitor_get_default();
    g_signal_connect(monitor, "notify::connectivity", G_CALLBACK(connectivity_changed), NULL);
    g_signal_connect(monitor, "notify::network-available", G_CALLBACK(connectivity_changed), NULL);
    online = !g_network_monitor_get_network_available(monitor);
    connectivity_changed(G_OBJECT(monitor), NULL, NULL);
    GtkWidget *win = gtk_application_window_new(app);
    build_window(win, TRUE);
    gtk_widget_show_all(win);
    refresh_footer();
    g_timeout_add_seconds(15, clock_tick, NULL);
}

/* ---- screenshots ---------------------------------------------------------- */

static void preset_demo(void) {
    set_str(&language, "en_US.UTF-8");
    set_str(&zone_name, "Europe/Stockholm");
    set_str(&layout_name, "se");
    set_str(&variant_name, "");
    set_str(&filesystem_kind, "ext4");
    set_str(&swap_kind, "file");
    set_str(&boot_kind, "systemd-boot");
    set_str(&kernel_kind, "lts");
    set_str(&updates_kind, "security");
    set_str(&person_name, "Ada Lind");
    set_str(&user_name, "ada");
    set_str(&host_name, "ada-stillo");
    set_str(&secret, "stillo-demo");
    set_str(&secret_again, "stillo-demo");
    user_name_edited = host_name_edited = TRUE;
    autologin = TRUE;
    encrypt_disk = FALSE;
    preview = TRUE;
    reached = PAGE_REVIEW;
    online = TRUE;
    apps_init();
    g_hash_table_add(apps_chosen, (gpointer) "firefox");
    g_hash_table_add(apps_chosen, (gpointer) "libreoffice-fresh");
    g_hash_table_add(apps_chosen, (gpointer) "cups");
    g_hash_table_remove(apps_chosen, "orage");
}

static int shoot_pages(const char *directory) {
    g_mkdir_with_parents(directory, 0755);
    load_css();
    preset_demo();
    struct {
        int page;
        const char *name;
        gboolean encrypt;
        const char *confirm;
        double fraction;
        const char *query;
    } shots[] = {
        {PAGE_WELCOME, "welcome", FALSE, NULL, 0, NULL},
        {PAGE_LOCATION, "location", FALSE, NULL, 0, NULL},
        {PAGE_LOCATION, "location-moscow", FALSE, NULL, 0, "Moscow"},
        {PAGE_KEYBOARD, "keyboard", FALSE, NULL, 0, NULL},
        {PAGE_DISK, "disk", FALSE, NULL, 0, NULL},
        {PAGE_DISK, "disk-encrypted", TRUE, NULL, 0, NULL},
        {PAGE_ACCOUNT, "account", FALSE, NULL, 0, NULL},
        {PAGE_APPS, "apps", FALSE, NULL, 0, NULL},
        {PAGE_REVIEW, "review", FALSE, NULL, 0, NULL},
        {PAGE_REVIEW, "review-confirmed", FALSE, "nvme0n1", 0, NULL},
        {PAGE_INSTALL, "install", FALSE, "nvme0n1", 0.66, NULL},
        {PAGE_DONE, "done", FALSE, "nvme0n1", 1, NULL},
        {PAGE_FAILED, "failed", FALSE, "nvme0n1", 0.4, NULL},
    };
    for (guint s = 0; s < G_N_ELEMENTS(shots); s++) {
        encrypt_disk = shots[s].encrypt;
        if (encrypt_disk) {
            set_str(&passphrase, "correct horse");
            set_str(&passphrase_again, "correct hors");
        }
        set_str(&confirm_text, shots[s].confirm);
        set_str(&city_query, shots[s].query);
        install_fraction = shots[s].fraction;
        set_str(&install_caption, "Copying Stillo");
        set_str(&install_error, "Create the Stillo partition failed: Could not create partition 2 from 2099200 to "
                                "1000215182 (example message)");
        page_index = shots[s].page;
        GtkWidget *off = gtk_offscreen_window_new();
        const char *tall = g_getenv("STILLO_SHOT_HEIGHT"); /* a taller window shows whole pages */
        gtk_widget_set_size_request(off, 1120, tall ? MAX(800, atoi(tall)) : 800);
        build_window(off, FALSE);
        gtk_widget_show_all(off);
        refresh_footer();
        for (int i = 0; i < 40; i++) {
            while (gtk_events_pending())
                gtk_main_iteration();
            g_usleep(5000);
        }
        if (city_list && shots[s].query)
            gtk_list_box_invalidate_filter(GTK_LIST_BOX(city_list));
        while (gtk_events_pending())
            gtk_main_iteration();
        GdkPixbuf *pixbuf = gtk_offscreen_window_get_pixbuf(GTK_OFFSCREEN_WINDOW(off));
        if (!pixbuf) {
            fprintf(stderr, "no snapshot for %s\n", shots[s].name);
            return 1;
        }
        g_autofree char *path = g_strdup_printf("%s/%s.png", directory, shots[s].name);
        GError *error = NULL;
        if (!gdk_pixbuf_save(pixbuf, path, "png", &error, NULL)) {
            fprintf(stderr, "%s: %s\n", path, error->message);
            g_error_free(error);
            return 1;
        }
        printf("wrote %s (%dx%d)\n", path, gdk_pixbuf_get_width(pixbuf), gdk_pixbuf_get_height(pixbuf));
        g_object_unref(pixbuf);
        gtk_widget_destroy(off);
        contents = scroller = NULL;
        for (int i = 0; i < STEP_COUNT; i++)
            step_rows[i] = NULL;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc >= 2 && g_strcmp0(argv[1], "--check-zones") == 0)
        return zones_self_check();
    if (argc >= 2 && g_strcmp0(argv[1], "--apply") == 0)
        return install_apply_main();
    /* A test may name one loop device in STILLO_INSTALL_TARGET; then the real path runs outside the image. */
    preview = !install_is_live() && !g_getenv("STILLO_INSTALL_TARGET");
    bios_machine = !g_file_test("/sys/firmware/efi", G_FILE_TEST_IS_DIR) && !preview;
    set_str(&language, "en_US.UTF-8");
    /* The live image starts the installer next to the compositor, not from it, so it lacks the session's dconf
     * profile; the keyboard layout it applies must land in the database the compositor reads. */
    if (!preview && !g_getenv("DCONF_PROFILE") && g_file_test(STILLO_DCONF_PROFILE, G_FILE_TEST_EXISTS))
        g_setenv("DCONF_PROFILE", STILLO_DCONF_PROFILE, TRUE);
    if (argc >= 3 && g_strcmp0(argv[1], "--screenshots") == 0) {
        gtk_init(&argc, &argv);
        return shoot_pages(argv[2]);
    }
    GtkApplication *app = gtk_application_new("org.stillo.Installer", G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(app, "activate", G_CALLBACK(activate), NULL);
    int status = g_application_run(G_APPLICATION(app), argc, argv);
    g_clear_object(&wallpaper_preview);
    g_clear_object(&interface);
    g_object_unref(app);
    clear_secret(&secret);
    clear_secret(&secret_again);
    clear_secret(&passphrase);
    clear_secret(&passphrase_again);
    return status;
}
