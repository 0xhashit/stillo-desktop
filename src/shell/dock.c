/* The dock: pinned launchers, running apps with window indicators, a context menu
 * and live reordering. Window state comes from tasks.c on both display backends. */
#include "shell.h"
#include "../motion/animation.h"
#include "tasks.h"
#include "profiles.h"
#include "pinned-apps.h"

#include <gdk/gdkx.h>
#include <gtk-layer-shell.h>
#include <math.h>

enum { EDGE_BOTTOM, EDGE_LEFT, EDGE_RIGHT };
enum { DOT = 4, DOT_GAP = 3, MAX_DOTS = 3, EDGE_GAP = 8, HOT_STRIP = 3 };
/* org.stillo.dock visibility: always shown (reserves its strip), auto-hide (macOS: hidden until the pointer
 * touches the edge) or smart hide (shown until a window covers it). Both hiding modes reserve nothing. */
enum { MODE_ALWAYS, MODE_AUTO, MODE_SMART };

typedef struct Item Item;

struct FgDock {
    GdkMonitor *monitor;
    GtkWidget *window, *revealer, *frame, *items, *grid, *grid_image, *plate, *outer, *separator;
    GHashTable *by_key; /* key -> Item */
    GList *order;       /* Item, as shown */
    int edge, icon_size;
    gboolean x11, light, hovered;
    gboolean auto_hide; /* a hiding mode: auto-hide or smart hide */
    int mode;
    gboolean covered;   /* a window overlaps the dock (smart hide), from org.stillo.Shell.DockOverlap */
    int bar_extent;     /* the bar's thickness at rest, without magnification */
    int full_extent;    /* the window's thickness: the bar, room for magnified icons and the edge strip */
    /* Magnification: icons near the pointer grow, falling off over about two neighbours. */
    gboolean magnify;
    int magnify_size;
    gboolean bounce;    /* launch-bounce: an icon hops while its app opens */
    int background;     /* background-opacity, in percent: 0 shows the icons with no bar behind them */
    double level;       /* 0 at rest, 1 fully magnified; eased toward hovered */
    double pointer;     /* pointer position along the dock, in rest-layout frame coordinates */
    gboolean have_pointer, base_valid;
    guint tick;
    double grow_from, grow_to;
    guint hide_timer, hover_check;
    int menus;
    gulong geometry_signal;
    /* Live reordering */
    Item *pressed;
    double press_x, press_y;
    gboolean dragging, suppress_click;
};

struct Item {
    FgDock *dock;
    char *key;
    GDesktopAppInfo *app; /* NULL for a window without a matching desktop entry */
    char *window_app_id;
    GtkWidget *button, *image, *dots, *badge, *progress;
    gboolean pinned, active;
    guint windows;
    GIcon *window_icon;
    char *divider; /* app groups: the divider entry shown before this item, or NULL */
    guint hop;          /* tick callback of the launch hop */
};

static GSettings *settings;
static GSettings *desktop;   /* org.stillo.desktop, for preferred-display */
static GPtrArray *docks;
static GHashTable *app_cache; /* window app id -> GDesktopAppInfo, or the miss marker */
static gpointer cache_miss = &cache_miss;
static gboolean initialised;

static void rebuild(FgDock *dock);
static void sync_items(FgDock *dock);
static void update_reveal(FgDock *dock);
static void capture_rest(FgDock *dock);
static gboolean visible_band(FgDock *dock, cairo_rectangle_int_t *r, gboolean *shown);
static void magnify_track(FgDock *dock, double x_root, double y_root);
static void magnify_animate(FgDock *dock);

static void style(GtkWidget *widget, const char *name) {
    gtk_style_context_add_class(gtk_widget_get_style_context(widget), name);
}

/* ------------------------------------------------------------ Settings */

static char **pinned_ids(void) {
    if (settings) return g_settings_get_strv(settings, "pinned-apps");
    const char *fallback[] = {"thunar.desktop", "org.gnome.Epiphany.desktop", "org.xfce.mousepad.desktop",
                              "org.xfce.orage.desktop", "org.stillo.Terminal.desktop",
                              "org.stillo.Settings.desktop", NULL};
    return g_strdupv((char **)fallback);
}

static void save_pinned(GPtrArray *ids) {
    if (!settings) return;
    g_ptr_array_add(ids, NULL);
    g_settings_set_strv(settings, "pinned-apps", (const char *const *)ids->pdata);
    g_ptr_array_remove_index(ids, ids->len - 1);
}

static int setting_int(const char *key, int fallback) {
    return settings ? g_settings_get_int(settings, key) : fallback;
}

static gboolean setting_bool(const char *key, gboolean fallback) {
    return settings ? g_settings_get_boolean(settings, key) : fallback;
}

static int setting_enum(const char *key, int fallback) {
    return settings ? g_settings_get_enum(settings, key) : fallback;
}

/* --------------------------------------------------------- App lookup */

static char *strip_desktop(const char *id) {
    return g_str_has_suffix(id, ".desktop") ? g_strndup(id, strlen(id) - 8) : g_strdup(id);
}

static gboolean same_name(const char *a, const char *b) {
    return a && b && *a && !g_ascii_strcasecmp(a, b);
}

static GDesktopAppInfo *match_window(const char *app_id, const char *instance) {
    if (!app_id || !*app_id) return NULL;
    g_autofree char *exact = g_strconcat(app_id, ".desktop", NULL);
    GDesktopAppInfo *app = fg_installed_app(exact);
    if (app) return app;
    g_autofree char *lower = g_ascii_strdown(exact, -1);
    if ((app = fg_installed_app(lower))) return app;
    GList *all = g_app_info_get_all();
    for (int pass = 0; pass < 3 && !app; pass++) {
        for (GList *p = all; p && !app; p = p->next) {
            if (!G_IS_DESKTOP_APP_INFO(p->data)) continue;
            GDesktopAppInfo *candidate = p->data;
            const char *id = g_app_info_get_id(G_APP_INFO(candidate));
            const char *wm_class = g_desktop_app_info_get_startup_wm_class(candidate);
            g_autofree char *base = id ? strip_desktop(id) : NULL;
            const char *last = base ? strrchr(base, '.') : NULL;
            g_autofree char *exe = g_app_info_get_executable(G_APP_INFO(candidate))
                ? g_path_get_basename(g_app_info_get_executable(G_APP_INFO(candidate))) : NULL;
            gboolean hit = FALSE;
            if (pass == 0) hit = same_name(wm_class, app_id) || same_name(wm_class, instance);
            else if (pass == 1) hit = same_name(base, app_id) || same_name(last ? last + 1 : NULL, app_id) ||
                                     same_name(base, instance);
            else hit = same_name(exe, instance) || same_name(exe, app_id);
            /* A hidden helper entry is still better than a generic icon, but not a Hidden=true one. */
            if (hit && g_desktop_app_info_get_is_hidden(candidate)) hit = FALSE;
            if (hit) app = g_object_ref(candidate);
        }
    }
    g_list_free_full(all, g_object_unref);
    return app;
}

static GDesktopAppInfo *app_for_task(FgTask *task) {
    if (!task->app_id) return NULL;
    g_autofree char *key = g_strconcat(task->app_id, "\x1f", task->instance ? task->instance : "", NULL);
    gpointer cached = g_hash_table_lookup(app_cache, key);
    if (cached == cache_miss) return NULL;
    if (cached) return cached;
    GDesktopAppInfo *app = match_window(task->app_id, task->instance);
    g_hash_table_insert(app_cache, g_steal_pointer(&key), app ? (gpointer)app : cache_miss);
    return app;
}

static void init_once(void);
GDesktopAppInfo *fg_task_app(FgTask *task) {
    init_once();
    return app_for_task(task);
}

static gboolean own_window(FgTask *task) {
    return task->app_id && (same_name(task->app_id, g_get_prgname()) || same_name(task->app_id, "stillo-shell"));
}

static char *task_key(FgTask *task) {
    GDesktopAppInfo *app = app_for_task(task);
    if (app) return g_strdup(g_app_info_get_id(G_APP_INFO(app)));
    return g_strconcat("window:", task->app_id && *task->app_id ? task->app_id : task->title ? task->title : "", NULL);
}

/* Windows that belong to an item, most recently focused first. */
static gint by_recent(gconstpointer a, gconstpointer b) {
    const FgTask *x = *(FgTask *const *)a, *y = *(FgTask *const *)b;
    return x->focus_order < y->focus_order ? 1 : x->focus_order > y->focus_order ? -1 : 0;
}

static GPtrArray *item_tasks(Item *item) {
    GPtrArray *all = fg_tasks_list(), *mine = g_ptr_array_new();
    for (guint i = 0; i < all->len; i++) {
        FgTask *task = g_ptr_array_index(all, i);
        if (own_window(task)) continue;
        g_autofree char *key = task_key(task);
        if (g_str_equal(key, item->key)) g_ptr_array_add(mine, task);
    }
    g_ptr_array_unref(all);
    g_ptr_array_sort(mine, by_recent);
    return mine;
}

/* ---------------------------------------------------------- Indicators */

static gboolean draw_dots(GtkWidget *widget, cairo_t *cr, gpointer data) {
    Item *item = data;
    guint count = MIN(item->windows, MAX_DOTS);
    if (!count) return FALSE;
    int width = gtk_widget_get_allocated_width(widget), height = gtk_widget_get_allocated_height(widget);
    gboolean vertical = item->dock->edge != EDGE_BOTTOM;
    int span = count * DOT + (count - 1) * DOT_GAP;
    /* The focused app's dots take the theme accent; others use the theme ink, softened. */
    GtkStyleContext *context = gtk_widget_get_style_context(widget);
    GdkRGBA color = {0.04, 0.52, 1.0, 1.0}, ink = {0.95, 0.95, 0.97, 1.0};
    if (item->active) gtk_style_context_lookup_color(context, "stillo_accent", &color);
    else {
        if (!gtk_style_context_lookup_color(context, "stillo_ink", &ink) && item->dock->light)
            ink = (GdkRGBA){0.11, 0.11, 0.12, 1.0};
        color = ink;
        color.alpha = 0.6;
    }
    gdk_cairo_set_source_rgba(cr, &color);
    for (guint i = 0; i < count; i++) {
        double offset = i * (DOT + DOT_GAP) + DOT / 2.0;
        double x = vertical ? width / 2.0 : (width - span) / 2.0 + offset;
        double y = vertical ? (height - span) / 2.0 + offset : height / 2.0;
        cairo_arc(cr, x, y, DOT / 2.0, 0, 2 * G_PI);
        cairo_fill(cr);
    }
    return FALSE;
}

/* -------------------------------------------------------------- Actions */

static void after_launch(void) {
    fg_launcher_close();
}

static void choose_profile(Item *item, const char *action);

/* The profile of the app's most recently focused window, when the app has profiles. */
static char *recent_profile(Item *item) {
    g_autoptr(GPtrArray) tasks = item_tasks(item);
    for (guint i = 0; item->app && i < tasks->len; i++) {
        char *profile = fg_profiles_of_task(item->app, g_ptr_array_index(tasks, i));
        if (profile) return profile;
    }
    return NULL;
}

static void launch_profile(Item *item, const char *action, const char *profile) {
    if (fg_profiles_launch(item->app, action, profile, item->button)) after_launch();
}

/* An app with profiles opens in the profile already in use, or asks which one. */
/* ------------------------------------------------------------ Launch hop */

/* How high an icon hops, and how much room the dock keeps above the bar for it. */
static int hop_height(FgDock *dock) {
    return MAX(8, dock->icon_size * 2 / 5);
}

static void set_hop(Item *item, int offset) {
    FgDock *dock = item->dock;
    if (dock->edge == EDGE_BOTTOM) gtk_widget_set_margin_bottom(item->image, offset);
    else if (dock->edge == EDGE_LEFT) gtk_widget_set_margin_start(item->image, offset);
    else gtk_widget_set_margin_end(item->image, offset);
}

/* Like the macOS dock: the icon hops away from the edge and drops back with a little give, a few times or until
 * the app's first window shows. Each hop is a parabola (thrown up, falling back), 0.55 s long. */
static gboolean hop_tick(GtkWidget *widget, double progress, gpointer data) {
    (void)widget;
    Item *item = data;
    int hops = (int)(progress * 3);
    double phase = progress * 3 - hops;
    if (hops >= 3 || (item->windows > 0 && phase * 550 < 20)) {
        set_hop(item, 0);
        item->hop = 0;
        return G_SOURCE_REMOVE;
    }
    double lift = 4 * phase * (1 - phase); /* 0 -> 1 -> 0 */
    double scale = hops == 0 ? 1.0 : hops == 1 ? 0.7 : 0.45;
    set_hop(item, (int)lround(hop_height(item->dock) * lift * scale));
    return G_SOURCE_CONTINUE;
}

static void stop_hop(GtkWidget *button, Item *item) {
    if (item->hop) gtk_widget_remove_tick_callback(button, item->hop);
    item->hop = 0;
}

static void start_hop(Item *item) {
    if (!item->dock->bounce || !item->dock->plate || item->hop) return;
    fg_animate(item->button, &item->hop, 3 * 550, FG_LINEAR, FALSE, hop_tick, item);
    if (!g_object_get_data(G_OBJECT(item->button), "fg-hop-watch")) {
        g_object_set_data(G_OBJECT(item->button), "fg-hop-watch", GINT_TO_POINTER(1));
        g_signal_connect(item->button, "destroy", G_CALLBACK(stop_hop), item);
    }
}

static void launch_item(Item *item) {
    if (!item->app) return;
    start_hop(item);
    g_auto(GStrv) profiles = fg_profiles_for(item->app);
    if (profiles) {
        g_autofree char *profile = recent_profile(item);
        if (profile) launch_profile(item, NULL, profile);
        else choose_profile(item, NULL);
        return;
    }
    if (fg_shell_launch(G_APP_INFO(item->app), item->button)) after_launch();
}

static void activate_item(Item *item) {
    g_autoptr(GPtrArray) tasks = item_tasks(item);
    if (!tasks->len) {
        launch_item(item);
        return;
    }
    FgTask *recent = g_ptr_array_index(tasks, 0);
    if (recent->active && !recent->minimized) {
        /* Clicking the focused app minimizes a single window, or cycles through several. */
        if (tasks->len == 1) fg_task_minimize(recent);
        else fg_task_activate(g_ptr_array_index(tasks, tasks->len - 1));
    } else {
        fg_task_activate(recent);
    }
    after_launch();
}

static FgTask *find_task(gpointer handle) {
    g_autoptr(GPtrArray) all = fg_tasks_list();
    for (guint i = 0; i < all->len; i++) {
        FgTask *task = g_ptr_array_index(all, i);
        if (task->handle == handle) return task;
    }
    return NULL;
}

static void menu_activate_window(GtkMenuItem *menu_item, gpointer handle) {
    (void)menu_item;
    FgTask *task = find_task(handle);
    if (task) fg_task_activate(task);
    after_launch();
}

static void menu_new_window(GtkMenuItem *menu_item, Item *item) {
    (void)menu_item;
    launch_item(item);
}

static void menu_action(GtkMenuItem *menu_item, Item *item) {
    const char *action = g_object_get_data(G_OBJECT(menu_item), "action");
    g_auto(GStrv) profiles = fg_profiles_for(item->app);
    if (profiles) {
        g_autofree char *profile = recent_profile(item);
        if (profile) launch_profile(item, action, profile);
        else choose_profile(item, action);
        return;
    }
    GdkAppLaunchContext *context = gdk_display_get_app_launch_context(gtk_widget_get_display(item->button));
    g_desktop_app_info_launch_action(item->app, action, G_APP_LAUNCH_CONTEXT(context));
    g_object_unref(context);
    after_launch();
}

static void set_pinned(const char *id, gboolean pin, int position) {
    g_auto(GStrv) current = pinned_ids();
    g_autoptr(GPtrArray) next = g_ptr_array_new_with_free_func(g_free);
    for (char **p = current; *p; p++) {
        g_autoptr(GDesktopAppInfo) resolved = fg_resolve_pinned(*p);
        const char *effective = resolved ? g_app_info_get_id(G_APP_INFO(resolved)) : *p;
        if (!g_str_equal(*p, id) && !g_str_equal(effective, id)) g_ptr_array_add(next, g_strdup(*p));
    }
    if (pin) g_ptr_array_insert(next, position < 0 ? -1 : MIN(position, (int)next->len), g_strdup(id));
    save_pinned(next);
}

/* App groups from an icon's menu: start a new group at this app, or join it to the group before. */
static void menu_toggle_divider(GtkMenuItem *menu_item, Item *item) {
    (void)menu_item;
    g_auto(GStrv) current = pinned_ids();
    g_autoptr(GPtrArray) next = g_ptr_array_new_with_free_func(g_free);
    const char *own = g_app_info_get_id(G_APP_INFO(item->app));
    for (char **p = current; *p; p++) {
        if (item->divider && g_str_equal(*p, item->divider)) continue;
        g_autoptr(GDesktopAppInfo) resolved = fg_pinned_is_divider(*p) ? NULL : fg_resolve_pinned(*p);
        const char *effective = resolved ? g_app_info_get_id(G_APP_INFO(resolved)) : *p;
        if (!item->divider && (g_str_equal(*p, own) || g_str_equal(effective, own)))
            g_ptr_array_add(next, fg_pinned_new_divider(current));
        g_ptr_array_add(next, g_strdup(*p));
    }
    save_pinned(next);
}

static void menu_toggle_pin(GtkMenuItem *menu_item, Item *item) {
    (void)menu_item;
    set_pinned(g_app_info_get_id(G_APP_INFO(item->app)), !item->pinned, -1);
}

static void menu_quit(GtkMenuItem *menu_item, Item *item) {
    (void)menu_item;
    g_autoptr(GPtrArray) tasks = item_tasks(item);
    for (guint i = 0; i < tasks->len; i++) fg_task_close(g_ptr_array_index(tasks, i));
}

/* Details live on the Apps page of Stillo Settings. */
static void show_details(GtkMenuItem *menu_item, Item *item) {
    (void)menu_item;
    fg_profiles_edit(item->app, item->button);
    after_launch();
}

static void menu_done(GtkMenuShell *menu, FgDock *dock) {
    (void)menu;
    dock->menus = MAX(0, dock->menus - 1);
    update_reveal(dock);
}

/* A menu row: a fixed icon column keeps every label aligned, with or without an icon. */
static GtkWidget *menu_row(GtkWidget *menu, const char *label, const char *icon, GIcon *gicon) {
    GtkWidget *entry = gtk_menu_item_new();
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    GtkWidget *image = gicon ? gtk_image_new_from_gicon(gicon, GTK_ICON_SIZE_MENU)
                     : icon ? gtk_image_new_from_icon_name(icon, GTK_ICON_SIZE_MENU) : gtk_image_new();
    gtk_image_set_pixel_size(GTK_IMAGE(image), 16);
    gtk_widget_set_size_request(image, 16, 16);
    style(image, "fg-dock-menu-icon");
    GtkWidget *text = gtk_label_new(label);
    gtk_label_set_xalign(GTK_LABEL(text), 0);
    gtk_label_set_ellipsize(GTK_LABEL(text), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(text), 34);
    gtk_box_pack_start(GTK_BOX(row), image, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(row), text, TRUE, TRUE, 0);
    gtk_container_add(GTK_CONTAINER(entry), row);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), entry);
    return entry;
}

static GtkWidget *menu_entry(GtkWidget *menu, const char *label) {
    return menu_row(menu, label, NULL, NULL);
}

static void menu_section(GtkWidget *menu, const char *title) {
    GtkWidget *entry = gtk_menu_item_new_with_label(title);
    gtk_widget_set_sensitive(entry, FALSE);
    style(entry, "fg-dock-menu-title");
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), entry);
}

static void menu_separator(GtkWidget *menu) {
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
}

static void init_once(void);

static void round_menu(GtkWidget *menu) {
    /* Let the popup's corners show what is behind them, like the dock itself. */
    GtkWidget *top = gtk_widget_get_toplevel(menu);
    if (!GTK_IS_WINDOW(top)) return;
    GdkVisual *visual = gdk_screen_get_rgba_visual(gtk_widget_get_screen(top));
    if (visual && !gtk_widget_get_realized(top)) gtk_widget_set_visual(top, visual);
    style(top, "fg-dock-menu-window");
}

/* The dock's menu look for other shell menus, such as the one on the desktop background. */
GtkWidget *fg_dock_menu_new(void) {
    init_once();
    GtkWidget *menu = gtk_menu_new();
    style(menu, "fg-dock-menu");
    round_menu(menu);
    return menu;
}

GtkWidget *fg_dock_menu_row(GtkWidget *menu, const char *label, const char *icon) {
    return menu_row(menu, label, icon, NULL);
}

static void present_menu(Item *item, GtkWidget *menu, GdkEvent *event) {
    FgDock *dock = item->dock;
    gtk_menu_attach_to_widget(GTK_MENU(menu), item->button, NULL);
    g_signal_connect(menu, "deactivate", G_CALLBACK(menu_done), dock);
    g_signal_connect(menu, "selection-done", G_CALLBACK(gtk_widget_destroy), NULL);
    dock->menus++;
    round_menu(menu);
    gtk_widget_show_all(menu);
    GdkGravity widget_side = dock->edge == EDGE_BOTTOM ? GDK_GRAVITY_NORTH
                           : dock->edge == EDGE_LEFT ? GDK_GRAVITY_EAST : GDK_GRAVITY_WEST;
    GdkGravity menu_side = dock->edge == EDGE_BOTTOM ? GDK_GRAVITY_SOUTH
                         : dock->edge == EDGE_LEFT ? GDK_GRAVITY_WEST : GDK_GRAVITY_EAST;
    /* Keep a 6px gap between the menu and the dock frame, which sits 4px outside the buttons, on whichever
     * edge the dock is. The popup's transparent padding for the shadow is outside its window geometry. */
    g_object_set(menu, "rect-anchor-dy", dock->edge == EDGE_BOTTOM ? -10 : 0,
                 "rect-anchor-dx", dock->edge == EDGE_LEFT ? 10 : dock->edge == EDGE_RIGHT ? -10 : 0, NULL);
    gtk_menu_popup_at_widget(GTK_MENU(menu), item->button, widget_side, menu_side, event);
}
static void menu_open_profile(GtkMenuItem *menu_item, Item *item) {
    launch_profile(item, g_object_get_data(G_OBJECT(menu_item), "action"),
                   g_object_get_data(G_OBJECT(menu_item), "profile"));
}

static void menu_edit_profiles(GtkMenuItem *menu_item, Item *item) {
    (void)menu_item;
    fg_profiles_edit(item->app, item->button);
    after_launch();
}

static GtkWidget *profile_row(GtkWidget *menu, Item *item, const char *label, const char *icon, const char *profile,
                              const char *action) {
    GtkWidget *entry = menu_row(menu, label, icon, NULL);
    g_object_set_data_full(G_OBJECT(entry), "profile", g_strdup(profile), g_free);
    g_object_set_data_full(G_OBJECT(entry), "action", g_strdup(action), g_free);
    g_signal_connect(entry, "activate", G_CALLBACK(menu_open_profile), item);
    return entry;
}

typedef struct {
    FgDock *dock;
    char *key, *action;
    GdkEvent *event; /* the click that asked, so Wayland grants the popup its grab */
} Choice;

static gboolean show_chooser(gpointer data) {
    Choice *choice = data;
    /* The dock may have replaced the item since the click. */
    Item *item = docks && g_ptr_array_find(docks, choice->dock, NULL) ? g_hash_table_lookup(choice->dock->by_key, choice->key) : NULL;
    g_auto(GStrv) profiles = item && item->app ? fg_profiles_for(item->app) : NULL;
    if (profiles) {
        GtkWidget *menu = gtk_menu_new();
        style(menu, "fg-dock-menu");
        if (item->dock->light) style(menu, "fg-light");
        g_autofree char *title = g_strdup_printf("Open %s as", g_app_info_get_display_name(G_APP_INFO(item->app)));
        menu_section(menu, title);
        for (char **p = profiles; *p; p++) profile_row(menu, item, *p, "avatar-default-symbolic", *p, choice->action);
        menu_separator(menu);
        g_signal_connect(menu_row(menu, "Edit Profiles…", "system-users-symbolic", NULL), "activate",
                         G_CALLBACK(menu_edit_profiles), item);
        present_menu(item, menu, choice->event);
    }
    g_clear_pointer(&choice->event, gdk_event_free);
    g_free(choice->action);
    g_free(choice->key);
    g_free(choice);
    return G_SOURCE_REMOVE;
}

/* Ask which profile to open. Deferred, so a menu that is closing has released its grab. */
static void choose_profile(Item *item, const char *action) {
    Choice *choice = g_new0(Choice, 1);
    choice->dock = item->dock;
    choice->key = g_strdup(item->key);
    choice->action = g_strdup(action);
    choice->event = gtk_get_current_event();
    g_idle_add(show_chooser, choice);
}

static void popup_menu(Item *item, GdkEvent *event) {
    FgDock *dock = item->dock;
    GtkWidget *menu = gtk_menu_new();
    style(menu, "fg-dock-menu");
    if (dock->light) style(menu, "fg-light");
    g_autoptr(GPtrArray) tasks = item_tasks(item);
    g_auto(GStrv) profiles = item->app ? fg_profiles_for(item->app) : NULL;
    /* With profiles open, their names head the window groups instead of the app's name. */
    if (item->app && !(profiles && tasks->len)) menu_section(menu, g_app_info_get_display_name(G_APP_INFO(item->app)));
    g_autoptr(GPtrArray) running = g_ptr_array_new_with_free_func(g_free); /* profiles with windows */
    if (profiles && tasks->len) {
        /* Windows grouped under their profile, in the order the profiles are configured. */
        g_autoptr(GPtrArray) labels = g_ptr_array_new_with_free_func(g_free);
        for (guint i = 0; i < tasks->len; i++) {
            char *label = fg_profiles_of_task(item->app, g_ptr_array_index(tasks, i));
            g_ptr_array_add(labels, label);
            if (label && !g_ptr_array_find_with_equal_func(running, label, g_str_equal, NULL))
                g_ptr_array_add(running, g_strdup(label));
        }
        g_autoptr(GPtrArray) order = g_ptr_array_new();
        for (char **p = profiles; *p; p++)
            if (g_ptr_array_find_with_equal_func(running, *p, g_str_equal, NULL)) g_ptr_array_add(order, *p);
        for (guint i = 0; i < running->len; i++)
            if (!g_strv_contains((const char *const *)profiles, g_ptr_array_index(running, i)))
                g_ptr_array_add(order, g_ptr_array_index(running, i));
        g_ptr_array_add(order, NULL); /* windows outside every profile */
        for (guint g = 0; g < order->len; g++) {
            const char *group = g_ptr_array_index(order, g);
            gboolean any = FALSE;
            for (guint i = 0; i < tasks->len; i++) {
                if (g_strcmp0(g_ptr_array_index(labels, i), group) != 0) continue;
                FgTask *task = g_ptr_array_index(tasks, i);
                if (!any) menu_section(menu, group ? group : "Other windows");
                any = TRUE;
                const char *title = task->title && *task->title ? task->title : "Window";
                GtkWidget *entry = menu_row(menu, title, task->minimized ? "window-minimize-symbolic"
                                                                        : "focus-windows-symbolic", NULL);
                g_signal_connect(entry, "activate", G_CALLBACK(menu_activate_window), task->handle);
            }
        }
        menu_separator(menu);
    } else if (tasks->len > 1) {
        for (guint i = 0; i < tasks->len; i++) {
            FgTask *task = g_ptr_array_index(tasks, i);
            const char *title = task->title && *task->title ? task->title : "Window";
            GtkWidget *entry = menu_row(menu, title, task->minimized ? "window-minimize-symbolic"
                                                                    : "focus-windows-symbolic", NULL);
            g_signal_connect(entry, "activate", G_CALLBACK(menu_activate_window), task->handle);
        }
        menu_separator(menu);
    }
    if (item->app) {
        const char *const *actions = g_desktop_app_info_list_actions(item->app);
        for (size_t i = 0; actions && actions[i]; i++) {
            g_autofree char *name = g_desktop_app_info_get_action_name(item->app, actions[i]);
            GtkWidget *entry = menu_entry(menu, name);
            g_object_set_data_full(G_OBJECT(entry), "action", g_strdup(actions[i]), g_free);
            g_signal_connect(entry, "activate", G_CALLBACK(menu_action), item);
        }
        g_autofree char *recent = profiles ? recent_profile(item) : NULL;
        g_autofree char *new_label = recent ? g_strdup_printf("New %s Window", recent)
                                   : g_strdup(profiles ? "New Window…" : "New Window");
        g_signal_connect(menu_row(menu, new_label, "window-new-symbolic", NULL), "activate",
                         G_CALLBACK(menu_new_window), item);
        for (char **p = profiles; p && *p; p++) {
            if (g_ptr_array_find_with_equal_func(running, *p, g_str_equal, NULL)) {
                if (g_strcmp0(*p, recent) == 0) continue;
                g_autofree char *label = g_strdup_printf("New %s Window", *p);
                profile_row(menu, item, label, "window-new-symbolic", *p, NULL);
            } else {
                g_autofree char *label = g_strdup_printf("Open %s Profile", *p);
                profile_row(menu, item, label, "avatar-default-symbolic", *p, NULL);
            }
        }
        menu_separator(menu);
        g_signal_connect(menu_row(menu, item->pinned ? "Unpin from Dock" : "Pin to Dock",
                                  "view-pin-symbolic", NULL),
                         "activate", G_CALLBACK(menu_toggle_pin), item);
        /* App groups: offered on pinned apps after the first, once groups are turned on in Settings. */
        if (item->pinned && setting_bool("groups", FALSE) && item->dock->order && item->dock->order->data != item)
            g_signal_connect(menu_row(menu, item->divider ? "Join Previous Group" : "Start New Group Here",
                                      item->divider ? "list-remove-symbolic" : "list-add-symbolic", NULL),
                             "activate", G_CALLBACK(menu_toggle_divider), item);
        g_signal_connect(menu_row(menu, "Show Details", "dialog-information-symbolic", NULL), "activate",
                         G_CALLBACK(show_details), item);
        g_signal_connect(menu_row(menu, profiles ? "Edit Profiles…" : "Add Profiles…", "system-users-symbolic", NULL),
                         "activate", G_CALLBACK(menu_edit_profiles), item);
    }
    if (tasks->len) {
        if (item->app) menu_separator(menu);
        g_autofree char *label = tasks->len == 1 ? g_strdup("Quit") : g_strdup_printf("Close %u Windows", tasks->len);
        GtkWidget *quit = menu_row(menu, label, "window-close-symbolic", NULL);
        style(quit, "fg-dock-menu-danger");
        g_signal_connect(quit, "activate", G_CALLBACK(menu_quit), item);
    }
    present_menu(item, menu, event);
}

/* ------------------------------------------------------ Item widgets */

/* Where a dragged icon would land: the number of other icons before the pointer. */
static int drop_index(FgDock *dock, double x, double y) {
    int index = 0;
    for (GList *p = dock->order; p; p = p->next) {
        Item *item = p->data;
        if (item == dock->pressed) continue;
        int cx, cy;
        GtkAllocation a;
        gtk_widget_get_allocation(item->button, &a);
        if (!gtk_widget_translate_coordinates(item->button, dock->window, a.width / 2, a.height / 2, &cx, &cy)) continue;
        if (dock->edge == EDGE_BOTTOM ? x > cx : y > cy) index++;
    }
    return index;
}

static void move_item(FgDock *dock, Item *item, int index) {
    if (g_list_index(dock->order, item) == index) return;
    dock->order = g_list_remove(dock->order, item);
    dock->order = g_list_insert(dock->order, item, index);
    gtk_box_reorder_child(GTK_BOX(dock->items), item->button, index);
}

/* App groups: a divider belongs to its gap, so after a reorder it goes back before the app that followed it.
 * When that app is the one that moved, the divider stays in the gap: before the app that came after it. */
static void keep_dividers(GPtrArray *ids, char **previous, const char *moved) {
    for (char **p = previous; *p; p++) {
        if (!fg_pinned_is_divider(*p)) continue;
        g_autofree char *anchor = NULL;
        for (char **q = p + 1; *q && !anchor; q++) {
            if (fg_pinned_is_divider(*q)) break;
            g_autoptr(GDesktopAppInfo) resolved = fg_resolve_pinned(*q);
            const char *id = resolved ? g_app_info_get_id(G_APP_INFO(resolved)) : *q;
            if (g_strcmp0(id, moved) != 0) anchor = g_strdup(id);
        }
        guint at = ids->len;
        for (guint i = 0; anchor && i < ids->len; i++) {
            g_autoptr(GDesktopAppInfo) resolved = fg_resolve_pinned(g_ptr_array_index(ids, i));
            const char *id = resolved ? g_app_info_get_id(G_APP_INFO(resolved)) : g_ptr_array_index(ids, i);
            if (g_strcmp0(id, anchor) == 0) { at = i; break; }
        }
        g_ptr_array_insert(ids, (gint)at, g_strdup(*p));
    }
}

static void finish_drag(FgDock *dock) {
    Item *moved = dock->pressed;
    dock->pressed = NULL;
    if (!dock->dragging || !moved) return;
    dock->dragging = FALSE;
    gtk_style_context_remove_class(gtk_widget_get_style_context(moved->button), "fg-dock-moving");
    int pinned_before = 0, index = g_list_index(dock->order, moved);
    for (GList *p = dock->order; p; p = p->next) {
        Item *item = p->data;
        if (item->pinned && item != moved) pinned_before++;
    }
    /* Dropping a running app among the pinned ones pins it there. */
    gboolean pin = moved->pinned || (moved->app && index <= pinned_before);
    g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
    for (GList *p = dock->order; p; p = p->next) {
        Item *item = p->data;
        if (item->app && (item->pinned || (item == moved && pin)))
            g_ptr_array_add(ids, g_strdup(g_app_info_get_id(G_APP_INFO(item->app))));
    }
    /* Keep pinned entries that are not installed right now, so a reinstall restores them. */
    g_auto(GStrv) previous = pinned_ids();
    for (char **p = previous; *p; p++) {
        if (fg_pinned_is_divider(*p)) continue;
        g_autoptr(GDesktopAppInfo) resolved = fg_resolve_pinned(*p);
        if (!resolved) g_ptr_array_add(ids, g_strdup(*p));
    }
    keep_dividers(ids, previous, moved->app ? g_app_info_get_id(G_APP_INFO(moved->app)) : NULL);
    save_pinned(ids);
}

static gboolean item_press(GtkWidget *button, GdkEventButton *event, Item *item) {
    (void)button;
    if (event->type != GDK_BUTTON_PRESS) return FALSE;
    if (event->button == GDK_BUTTON_SECONDARY) {
        popup_menu(item, (GdkEvent *)event);
        return TRUE;
    }
    if (event->button == GDK_BUTTON_PRIMARY) {
        item->dock->pressed = item;
        item->dock->dragging = FALSE;
        item->dock->suppress_click = FALSE;
        item->dock->press_x = event->x_root;
        item->dock->press_y = event->y_root;
    }
    return FALSE;
}

static gboolean item_release(GtkWidget *button, GdkEventButton *event, Item *item) {
    (void)button;
    FgDock *dock = item->dock;
    if (event->button == GDK_BUTTON_MIDDLE) {
        launch_item(item);
        return TRUE;
    }
    if (event->button != GDK_BUTTON_PRIMARY) return FALSE;
    if (dock->dragging) {
        finish_drag(dock);
        dock->suppress_click = TRUE; /* let GtkButton reset its state, but do not activate */
        return FALSE;
    }
    dock->pressed = NULL;
    return FALSE; /* GtkButton emits "clicked" */
}

static gboolean dock_motion(GtkWidget *widget, GdkEventMotion *event, FgDock *dock) {
    (void)widget;
    if (!dock->dragging) magnify_track(dock, event->x_root, event->y_root);
    if (!dock->pressed || !(event->state & GDK_BUTTON1_MASK)) return FALSE;
    if (!dock->dragging) {
        if (!gtk_drag_check_threshold(dock->pressed->button, (int)dock->press_x, (int)dock->press_y,
                                      (int)event->x_root, (int)event->y_root)) return FALSE;
        dock->dragging = TRUE;
        magnify_animate(dock);
        style(dock->pressed->button, "fg-dock-moving");
    }
    int ox = 0, oy = 0;
    gdk_window_get_origin(gtk_widget_get_window(dock->window), &ox, &oy);
    move_item(dock, dock->pressed, drop_index(dock, event->x_root - ox, event->y_root - oy));
    return TRUE;
}

static void item_clicked(GtkButton *button, Item *item) {
    (void)button;
    if (item->dock->dragging || item->dock->suppress_click) {
        item->dock->suppress_click = FALSE;
        return;
    }
    activate_item(item);
}

static void item_free(gpointer data) {
    Item *item = data;
    g_clear_object(&item->app);
    g_clear_object(&item->window_icon);
    if (item->hop) stop_hop(item->button, item);
    g_free(item->window_app_id);
    g_free(item->divider);
    g_free(item->key);
    g_free(item);
}

static void update_icon_geometry(GtkWidget *widget, GdkRectangle *size, Item *item) {
    (void)widget; (void)size;
    g_autoptr(GPtrArray) tasks = item_tasks(item);
    for (guint i = 0; i < tasks->len; i++) {
        FgTask *task = g_ptr_array_index(tasks, i);
        /* Each window shrinks into the dock on its own display. */
        if (!task->monitor || task->monitor == item->dock->monitor) fg_task_set_icon_geometry(task, item->image);
    }
}

static void update_badge(Item *item) {
    FgBadge badge = fg_badge_for(item->app ? G_APP_INFO(item->app) : NULL, item->window_app_id);
    if (badge.count > 0) {
        char text[8];
        if (badge.count > 99) g_strlcpy(text, "99+", sizeof(text));
        else g_snprintf(text, sizeof(text), "%d", (int)badge.count);
        gtk_label_set_text(GTK_LABEL(item->badge), text);
    }
    gtk_widget_set_visible(item->badge, badge.count > 0);
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(item->progress), badge.progress);
    gtk_widget_set_visible(item->progress, badge.show_progress);
    GtkStyleContext *context = gtk_widget_get_style_context(item->button);
    if (badge.urgent) gtk_style_context_add_class(context, "fg-dock-urgent");
    else gtk_style_context_remove_class(context, "fg-dock-urgent");
    /* Screen readers hear the count with the app's name. */
    const char *name = item->app ? g_app_info_get_display_name(G_APP_INFO(item->app)) : item->window_app_id;
    if (!name) return;
    g_autofree char *spoken = badge.count > 0 ? g_strdup_printf("%s, %d unread", name, (int)MIN(badge.count, 9999))
                                              : g_strdup(name);
    atk_object_set_name(gtk_widget_get_accessible(item->button), spoken);
}

static void badges_changed(gpointer data) {
    FgDock *dock = data;
    GHashTableIter it;
    gpointer item;
    g_hash_table_iter_init(&it, dock->by_key);
    while (g_hash_table_iter_next(&it, NULL, &item)) update_badge(item);
}

static Item *item_new(FgDock *dock, const char *key, GDesktopAppInfo *app, FgTask *task) {
    Item *item = g_new0(Item, 1);
    item->dock = dock;
    item->key = g_strdup(key);
    item->app = app ? g_object_ref(app) : NULL;
    if (!app && task) item->window_app_id = g_strdup(task->app_id);
    GIcon *icon = app ? g_app_info_get_icon(G_APP_INFO(app)) : NULL;
    if (!icon && task && task->app_id) {
        /* Many apps name their icon after their window class. */
        g_autofree char *lower = g_ascii_strdown(task->app_id, -1);
        const char *names[] = {task->app_id, lower, "application-x-executable", NULL};
        item->window_icon = g_themed_icon_new_from_names((char **)names, -1);
        icon = item->window_icon;
    }
    item->image = icon ? gtk_image_new_from_gicon(icon, GTK_ICON_SIZE_DND)
                       : gtk_image_new_from_icon_name("application-x-executable", GTK_ICON_SIZE_DND);
    gtk_image_set_pixel_size(GTK_IMAGE(item->image), dock->icon_size);
    item->dots = gtk_drawing_area_new();
    gboolean vertical = dock->edge != EDGE_BOTTOM;
    gtk_widget_set_size_request(item->dots, vertical ? DOT + 2 : -1, vertical ? -1 : DOT + 2);
    g_signal_connect(item->dots, "draw", G_CALLBACK(draw_dots), item);
    GtkWidget *box = gtk_box_new(vertical ? GTK_ORIENTATION_HORIZONTAL : GTK_ORIENTATION_VERTICAL, 1);
    if (dock->edge == EDGE_RIGHT) gtk_box_pack_start(GTK_BOX(box), item->dots, FALSE, FALSE, 0);
    /* The unread count sits on the icon's top-right corner; a download or task progress runs along its foot.
     * GTK clips each child to its parent, so the badge (and the ring around it) stays inside the overlay: a
     * negative margin to hang it off the corner got it cut off at the top of the button. */
    GtkWidget *overlay = gtk_overlay_new();
    gtk_container_add(GTK_CONTAINER(overlay), item->image);
    item->badge = gtk_label_new(NULL);
    style(item->badge, "fg-dock-badge");
    gtk_widget_set_halign(item->badge, GTK_ALIGN_END);
    gtk_widget_set_valign(item->badge, GTK_ALIGN_START);
    gtk_widget_set_no_show_all(item->badge, TRUE);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), item->badge);
    gtk_overlay_set_overlay_pass_through(GTK_OVERLAY(overlay), item->badge, TRUE);
    item->progress = gtk_progress_bar_new();
    style(item->progress, "fg-dock-progress");
    gtk_widget_set_valign(item->progress, GTK_ALIGN_END);
    gtk_widget_set_margin_start(item->progress, 4);
    gtk_widget_set_margin_end(item->progress, 4);
    gtk_widget_set_no_show_all(item->progress, TRUE);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), item->progress);
    gtk_overlay_set_overlay_pass_through(GTK_OVERLAY(overlay), item->progress, TRUE);
    gtk_box_pack_start(GTK_BOX(box), overlay, FALSE, FALSE, 0);
    if (dock->edge != EDGE_RIGHT) gtk_box_pack_start(GTK_BOX(box), item->dots, FALSE, FALSE, 0);
    item->button = gtk_button_new();
    gtk_button_set_relief(GTK_BUTTON(item->button), GTK_RELIEF_NONE);
    if (dock->edge == EDGE_BOTTOM) gtk_widget_set_valign(item->button, GTK_ALIGN_END);
    else gtk_widget_set_halign(item->button, dock->edge == EDGE_LEFT ? GTK_ALIGN_START : GTK_ALIGN_END);
    style(item->button, "fg-dock-item");
    gtk_container_add(GTK_CONTAINER(item->button), box);
    const char *name = app ? g_app_info_get_display_name(G_APP_INFO(app))
                     : task && task->title && *task->title ? task->title : task ? task->app_id : key;
    gtk_widget_set_tooltip_text(item->button, name);
    atk_object_set_name(gtk_widget_get_accessible(item->button), name);
    /* The button's input window holds the implicit grab while dragging, so it must report motion. */
    gtk_widget_add_events(item->button, GDK_POINTER_MOTION_MASK | GDK_BUTTON1_MOTION_MASK);
    g_signal_connect(item->button, "button-press-event", G_CALLBACK(item_press), item);
    g_signal_connect(item->button, "button-release-event", G_CALLBACK(item_release), item);
    g_signal_connect(item->button, "clicked", G_CALLBACK(item_clicked), item);
    g_signal_connect(item->button, "motion-notify-event", G_CALLBACK(dock_motion), dock);
    g_signal_connect(item->image, "size-allocate", G_CALLBACK(update_icon_geometry), item);
    gtk_widget_show_all(item->button);
    update_badge(item);
    return item;
}

/* ------------------------------------------------------------ App groups */

/* The room a group divider takes: a little more than the space between icons, like the macOS dock. */
static int group_gap(FgDock *dock) {
    return MAX(12, dock->icon_size * 2 / 5);
}

static void set_group_gap(Item *item) {
    gboolean vertical = item->dock->edge != EDGE_BOTTOM;
    int gap = item->divider ? group_gap(item->dock) : 0;
    if (vertical) gtk_widget_set_margin_top(item->button, gap);
    else gtk_widget_set_margin_start(item->button, gap);
}

/* Each divider is a hairline in the middle of its gap, drawn like the line after the app grid button and as long
 * as it is, so the groups read as one bar. It stays at rest while icons magnify around it. */
static gboolean draw_dividers(GtkWidget *items, cairo_t *cr, FgDock *dock) {
    if (!dock->separator || !gtk_widget_get_visible(dock->separator)) return FALSE;
    gboolean vertical = dock->edge != EDGE_BOTTOM;
    GtkAllocation line;
    gtk_widget_get_allocation(dock->separator, &line);
    int sx = 0, sy = 0;
    if (!gtk_widget_translate_coordinates(dock->separator, items, 0, 0, &sx, &sy)) return FALSE;
    double cross_start = vertical ? sx : sy, cross = vertical ? line.width : line.height;
    double inset = cross * 0.12;
    GtkStyleContext *context = gtk_widget_get_style_context(dock->separator);
    Item *previous = NULL;
    for (GList *p = dock->order; p; p = p->next) {
        Item *item = p->data;
        if (item->divider && previous) {
            GtkAllocation a, b;
            gtk_widget_get_allocation(previous->button, &a);
            gtk_widget_get_allocation(item->button, &b);
            int ax = 0, ay = 0, bx = 0, by = 0;
            if (gtk_widget_translate_coordinates(previous->button, items, 0, 0, &ax, &ay) &&
                gtk_widget_translate_coordinates(item->button, items, 0, 0, &bx, &by)) {
                double end = vertical ? ay + a.height : ax + a.width;
                double middle = floor(((vertical ? by : bx) + end) / 2);
                if (vertical) gtk_render_background(context, cr, cross_start + inset, middle, cross - 2 * inset, 1);
                else gtk_render_background(context, cr, middle, cross_start + inset, 1, cross - 2 * inset);
            }
        }
        previous = item;
    }
    return FALSE;
}

/* ---------------------------------------------------------- Synchronising */

typedef struct {
    char *key;
    GDesktopAppInfo *app;
    FgTask *task;
    gboolean pinned, active;
    guint windows;
    char *divider; /* app groups: a divider entry comes before this pinned app */
} Wanted;

static void wanted_free(gpointer data) {
    Wanted *w = data;
    g_free(w->divider);
    g_free(w->key);
    g_clear_object(&w->app);
    g_free(w);
}

static GPtrArray *wanted_items(void) {
    GPtrArray *list = g_ptr_array_new_with_free_func(wanted_free);
    GHashTable *index = g_hash_table_new(g_str_hash, g_str_equal);
    g_auto(GStrv) pinned = pinned_ids();
    /* With app groups on, a divider entry starts a new group before the next pinned app that shows; one at the
     * start or end of the list, or right after another, has nothing to separate and stays hidden. */
    gboolean groups = setting_bool("groups", FALSE);
    const char *divider = NULL;
    for (char **p = pinned; *p; p++) {
        if (fg_pinned_is_divider(*p)) {
            if (groups && list->len) divider = *p;
            continue;
        }
        GDesktopAppInfo *app = fg_resolve_pinned(*p);
        if (!app) continue;
        const char *id = g_app_info_get_id(G_APP_INFO(app));
        if (g_hash_table_contains(index, id)) { g_object_unref(app); continue; }
        Wanted *w = g_new0(Wanted, 1);
        w->key = g_strdup(id);
        w->app = app;
        w->pinned = TRUE;
        w->divider = g_strdup(divider);
        divider = NULL;
        g_ptr_array_add(list, w);
        g_hash_table_insert(index, w->key, w);
    }
    gboolean running = setting_bool("show-running", TRUE);
    /* Optionally a divider sets open apps that are not pinned apart from the pinned ones, as on macOS. */
    gboolean divide = setting_bool("divide-running", FALSE) && list->len > 0;
    g_autoptr(GPtrArray) tasks = fg_tasks_list();
    for (guint i = 0; i < tasks->len; i++) {
        FgTask *task = g_ptr_array_index(tasks, i);
        if (own_window(task)) continue;
        g_autofree char *key = task_key(task);
        Wanted *w = g_hash_table_lookup(index, key);
        if (!w) {
            if (!running) continue;
            w = g_new0(Wanted, 1);
            w->key = g_steal_pointer(&key);
            GDesktopAppInfo *app = app_for_task(task);
            w->app = app ? g_object_ref(app) : NULL;
            w->task = task;
            if (divide) {
                w->divider = g_strdup("divider:open-apps");
                divide = FALSE;
            }
            g_ptr_array_add(list, w);
            g_hash_table_insert(index, w->key, w);
        }
        w->windows++;
        w->active |= task->active;
    }
    g_hash_table_unref(index);
    return list;
}

/* An app with profiles names the profiles that have windows open, such as "Claude: Work, Personal". */
static void update_profile_tooltip(Item *item) {
    const char *name = g_app_info_get_display_name(G_APP_INFO(item->app));
    g_auto(GStrv) profiles = fg_profiles_for(item->app);
    g_autoptr(GString) text = g_string_new(name);
    if (profiles) {
        g_autoptr(GPtrArray) tasks = item_tasks(item);
        g_autoptr(GPtrArray) running = g_ptr_array_new_with_free_func(g_free);
        for (guint i = 0; i < tasks->len; i++) {
            char *profile = fg_profiles_of_task(item->app, g_ptr_array_index(tasks, i));
            if (!profile || g_ptr_array_find_with_equal_func(running, profile, g_str_equal, NULL)) g_free(profile);
            else g_ptr_array_add(running, profile);
        }
        for (guint i = 0; i < running->len; i++)
            g_string_append_printf(text, i ? ", %s" : ": %s", (char *)g_ptr_array_index(running, i));
    }
    g_autofree char *shown = gtk_widget_get_tooltip_text(item->button);
    if (g_strcmp0(shown, text->str) != 0) {
        gtk_widget_set_tooltip_text(item->button, text->str);
        atk_object_set_name(gtk_widget_get_accessible(item->button), text->str);
    }
}

static void sync_items(FgDock *dock) {
    if (dock->dragging) return;
    g_autoptr(GPtrArray) wanted = wanted_items();
    GHashTable *keep = g_hash_table_new(g_str_hash, g_str_equal);
    GList *order = NULL;
    for (guint i = 0; i < wanted->len; i++) {
        Wanted *w = g_ptr_array_index(wanted, i);
        Item *item = g_hash_table_lookup(dock->by_key, w->key);
        if (item && item->app != w->app && (!item->app || !w->app ||
            g_strcmp0(g_app_info_get_id(G_APP_INFO(item->app)), g_app_info_get_id(G_APP_INFO(w->app))))) {
            gtk_widget_destroy(item->button);
            g_hash_table_remove(dock->by_key, w->key);
            item = NULL;
        }
        if (!item) {
            item = item_new(dock, w->key, w->app, w->task);
            gtk_box_pack_start(GTK_BOX(dock->items), item->button, FALSE, FALSE, 0);
            g_hash_table_insert(dock->by_key, item->key, item);
        }
        if (item->app) update_profile_tooltip(item);
        gboolean redraw = item->windows != w->windows || item->active != w->active;
        item->pinned = w->pinned;
        item->windows = w->windows;
        item->active = w->active;
        if (g_strcmp0(item->divider, w->divider) != 0) {
            g_free(item->divider);
            item->divider = g_strdup(w->divider);
        }
        set_group_gap(item);
        if (w->active && item->app) fg_badge_seen(G_APP_INFO(item->app));
        GtkStyleContext *context = gtk_widget_get_style_context(item->button);
        if (w->active) gtk_style_context_add_class(context, "fg-dock-active");
        else gtk_style_context_remove_class(context, "fg-dock-active");
        if (redraw) gtk_widget_queue_draw(item->dots);
        g_hash_table_add(keep, item->key);
        order = g_list_append(order, item);
    }
    GHashTableIter iter;
    gpointer key, value;
    g_hash_table_iter_init(&iter, dock->by_key);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        if (g_hash_table_contains(keep, key)) continue;
        Item *item = value;
        if (dock->pressed == item) dock->pressed = NULL;
        gtk_widget_destroy(item->button);
        g_hash_table_iter_remove(&iter);
    }
    g_hash_table_unref(keep);
    int i = 0;
    for (GList *p = order; p; p = p->next, i++) gtk_box_reorder_child(GTK_BOX(dock->items), ((Item *)p->data)->button, i);
    gtk_widget_queue_draw(dock->items);
    g_list_free(dock->order);
    dock->order = order;
    for (GList *p = order; p; p = p->next) update_icon_geometry(NULL, NULL, p->data);
}

static void tasks_changed(gpointer data) {
    sync_items(data);
}

/* ------------------------------------------------------------- Placement */

static GdkMonitor *preferred_monitor(GdkDisplay *display) {
    g_autofree char *connector = desktop ? g_settings_get_string(desktop, "preferred-display") : NULL;
    if (!connector || !*connector) return NULL;
    for (int i = 0; i < gdk_display_get_n_monitors(display); i++) {
        GdkMonitor *monitor = gdk_display_get_monitor(display, i);
        if (g_strcmp0(fg_monitor_connector(monitor), connector) == 0) return monitor;
    }
    return NULL;
}

/* "Primary display only" means the display chosen in Stillo Displays, then the system's primary. */
static gboolean wanted_on(FgDock *dock) {
    if (setting_enum("monitors", 0) == 0) return TRUE;
    GdkDisplay *display = gdk_monitor_get_display(dock->monitor);
    GdkMonitor *primary = preferred_monitor(display);
    if (!primary) primary = gdk_display_get_primary_monitor(display);
    if (!primary && gdk_display_get_n_monitors(display)) primary = gdk_display_get_monitor(display, 0);
    return primary == dock->monitor;
}

static void place(FgDock *dock) {
    if (!dock->x11 || !dock->window) return;
    GdkRectangle area;
    gdk_monitor_get_geometry(dock->monitor, &area);
    GtkRequisition size;
    gtk_widget_get_preferred_size(dock->window, NULL, &size);
    gtk_window_resize(GTK_WINDOW(dock->window), size.width, size.height);
    /* The hiding modes keep a strip at the very edge instead of a gap. */
    int x, y, gap = dock->auto_hide ? 0 : EDGE_GAP;
    if (dock->edge == EDGE_BOTTOM) {
        x = area.x + (area.width - size.width) / 2;
        y = area.y + area.height - size.height - gap;
    } else {
        y = area.y + (area.height - size.height) / 2;
        x = dock->edge == EDGE_LEFT ? area.x + gap : area.x + area.width - size.width - gap;
    }
    gtk_window_move(GTK_WINDOW(dock->window), x, y);
}

static void publish_space(FgDock *dock) {
    /* Reserve the dock's space so maximized windows end above it, unless it hides itself. */
    /* Only the bar at rest counts: magnified icons rise over windows, as on macOS. */
    int extent = dock->bar_extent;
    int reserved = dock->auto_hide || !gtk_widget_get_visible(dock->window) ? 0 : extent + EDGE_GAP;
    if (!dock->x11) {
        gtk_layer_set_exclusive_zone(GTK_WINDOW(dock->window), dock->auto_hide ? 0 : extent);
        return;
    }
    GdkWindow *window = gtk_widget_get_window(dock->window);
    if (!window) return;
    GdkRectangle area;
    gdk_monitor_get_geometry(dock->monitor, &area);
    int scale = gdk_window_get_scale_factor(window);
    GdkScreen *screen = gtk_widget_get_screen(dock->window);
    int screen_w = WidthOfScreen(gdk_x11_screen_get_xscreen(screen));
    int screen_h = HeightOfScreen(gdk_x11_screen_get_xscreen(screen));
    long strut[12] = {0};
    if (reserved) {
        if (dock->edge == EDGE_BOTTOM) {
            strut[3] = (screen_h - (area.y + area.height) * scale) + reserved * scale;
            strut[10] = area.x * scale;
            strut[11] = (area.x + area.width) * scale - 1;
        } else if (dock->edge == EDGE_LEFT) {
            strut[0] = area.x * scale + reserved * scale;
            strut[4] = area.y * scale;
            strut[5] = (area.y + area.height) * scale - 1;
        } else {
            strut[1] = (screen_w - (area.x + area.width) * scale) + reserved * scale;
            strut[6] = area.y * scale;
            strut[7] = (area.y + area.height) * scale - 1;
        }
    }
    gdk_property_change(window, gdk_atom_intern_static_string("_NET_WM_STRUT_PARTIAL"),
                        gdk_atom_intern_static_string("CARDINAL"), 32, GDK_PROP_MODE_REPLACE,
                        (guchar *)strut, 12);
}

static void dock_allocated(GtkWidget *widget, GtkAllocation *size, FgDock *dock) {
    (void)widget; (void)size;
    publish_space(dock);
    place(dock);
    capture_rest(dock);
}

/* Without a compositor the window cannot be see-through: its shape is the rounded bar, or only the strip
 * while hidden. */
static void shape_now(FgDock *dock) {
    if (!dock->x11 || !dock->window) return;
    GdkWindow *window = gtk_widget_get_window(dock->window);
    if (!window) return;
    if (gdk_screen_is_composited(gtk_widget_get_screen(dock->window))) {
        gdk_window_shape_combine_region(window, NULL, 0, 0);
        return;
    }
    cairo_rectangle_int_t box;
    gboolean shown;
    if (!visible_band(dock, &box, &shown)) return;
    /* While hidden or sliding, show only the edge strip; the bar's own corners are rounded. */
    if (dock->auto_hide && !gtk_revealer_get_child_revealed(GTK_REVEALER(dock->revealer))) {
        shown = FALSE;
        if (dock->edge == EDGE_BOTTOM) { box.y += box.height - HOT_STRIP; box.height = HOT_STRIP; }
        else if (dock->edge == EDGE_LEFT) box.width = HOT_STRIP;
        else { box.x += box.width - HOT_STRIP; box.width = HOT_STRIP; }
    } else if (dock->auto_hide) {
        /* Shown: the rounded bar only, without the edge strip under it. */
        if (dock->edge == EDGE_BOTTOM) box.height -= HOT_STRIP;
        else if (dock->edge == EDGE_LEFT) { box.x += HOT_STRIP; box.width -= HOT_STRIP; }
        else box.width -= HOT_STRIP;
    }
    cairo_region_t *region = cairo_region_create();
    const int radius = shown ? MIN(17, MIN(box.width, box.height) / 2) : 0;
    for (int y = 0; y < box.height; y++) {
        int dy = MAX(0, radius - MIN(y + 1, box.height - y));
        int inset = 0;
        while (radius && (radius - inset) * (radius - inset) + dy * dy > radius * radius) inset++;
        cairo_rectangle_int_t row = {box.x + inset, box.y + y, box.width - inset * 2, 1};
        cairo_region_union_rectangle(region, &row);
    }
    gdk_window_shape_combine_region(window, region, 0, 0);
    cairo_region_destroy(region);
}

static void shape(GtkWidget *widget, GtkAllocation *size, FgDock *dock) {
    (void)widget; (void)size;
    shape_now(dock);
}

/* ------------------------------------------------------------- Hiding */

static gboolean wants_shown(FgDock *dock) {
    return dock->mode == MODE_ALWAYS || dock->hovered || dock->menus || dock->dragging ||
           (dock->mode == MODE_SMART && !dock->covered);
}

/* In the hiding modes, and with magnification, the dock's window keeps its full size so it never resizes
 * while sliding or growing; only the part that shows takes the pointer, and clicks elsewhere go through. */
/* The part of the dock's window that shows: the bar at rest (and the edge strip), or only the strip. */
static gboolean visible_band(FgDock *dock, cairo_rectangle_int_t *r, gboolean *shown) {
    GtkAllocation size;
    gtk_widget_get_allocation(dock->window, &size);
    *shown = gtk_revealer_get_reveal_child(GTK_REVEALER(dock->revealer)) ||
             gtk_revealer_get_child_revealed(GTK_REVEALER(dock->revealer));
    int band = *shown ? dock->bar_extent + (dock->auto_hide ? HOT_STRIP : 0) : HOT_STRIP;
    *r = (cairo_rectangle_int_t){0, 0, size.width, size.height};
    if (dock->edge == EDGE_BOTTOM) { r->y = MAX(0, size.height - band); r->height = MIN(band, size.height); }
    else if (dock->edge == EDGE_LEFT) r->width = MIN(band, size.width);
    else { r->x = MAX(0, size.width - band); r->width = MIN(band, size.width); }
    return size.width > 0 && size.height > 0;
}

static void shape_now(FgDock *dock);

static void update_input(FgDock *dock) {
    GtkWidget *window = dock->window;
    if (!window || !gtk_widget_get_realized(window)) return;
    shape_now(dock);
    gboolean headroom = dock->plate != NULL;
    if ((!dock->auto_hide && !headroom) || dock->hovered || dock->menus || dock->dragging) {
        gtk_widget_input_shape_combine_region(window, NULL);
        return;
    }
    cairo_rectangle_int_t r;
    gboolean shown;
    if (!visible_band(dock, &r, &shown)) return;
    cairo_region_t *region = cairo_region_create_rectangle(&r);
    gtk_widget_input_shape_combine_region(window, region);
    cairo_region_destroy(region);
}

static gboolean hide_now(gpointer data) {
    FgDock *dock = data;
    dock->hide_timer = 0;
    if (!wants_shown(dock)) gtk_revealer_set_reveal_child(GTK_REVEALER(dock->revealer), FALSE);
    update_input(dock);
    return G_SOURCE_REMOVE;
}

static void update_reveal(FgDock *dock) {
    if (!dock->revealer) return;
    if (wants_shown(dock)) {
        g_clear_handle_id(&dock->hide_timer, g_source_remove);
        gtk_revealer_set_reveal_child(GTK_REVEALER(dock->revealer), TRUE);
    } else if (!dock->hide_timer) {
        /* A short grace period, so brushing past the edge or a window passing by does not flicker. */
        dock->hide_timer = g_timeout_add(MAX(0, setting_int("hide-delay", 450)), hide_now, dock);
    }
    update_input(dock);
}

/* ---------------------------------------------------------- Magnification */

typedef struct {
    GtkWidget *button, *image;
    int rest; /* icon size at rest */
} Magnified;

static GArray *magnified(FgDock *dock) {
    GArray *list = g_array_new(FALSE, FALSE, sizeof(Magnified));
    Magnified grid = {dock->grid, dock->grid_image, MAX(18, dock->icon_size * 5 / 6)};
    g_array_append_val(list, grid);
    for (GList *p = dock->order; p; p = p->next) {
        Item *item = p->data;
        Magnified entry = {item->button, item->image, dock->icon_size};
        g_array_append_val(list, entry);
    }
    return list;
}

/* Where a widget sits along the dock, in frame coordinates. */
static gboolean along(FgDock *dock, GtkWidget *widget, double *start, double *length) {
    GtkAllocation size;
    gtk_widget_get_allocation(widget, &size);
    int x = 0, y = 0;
    if (!gtk_widget_translate_coordinates(widget, dock->frame, 0, 0, &x, &y)) return FALSE;
    gboolean vertical = dock->edge != EDGE_BOTTOM;
    *start = vertical ? y : x;
    *length = vertical ? size.height : size.width;
    return TRUE;
}

/* Remember each icon's place in the resting layout, which magnification is computed against. */
static void capture_rest(FgDock *dock) {
    if (dock->level > 0 || dock->tick) return;
    GArray *list = magnified(dock);
    gboolean valid = list->len > 0;
    for (guint i = 0; i < list->len; i++) {
        Magnified *m = &g_array_index(list, Magnified, i);
        double start, length;
        if (!along(dock, m->button, &start, &length) || length <= 0) { valid = FALSE; continue; }
        g_object_set_data(G_OBJECT(m->button), "fg-rest-center", GINT_TO_POINTER((int)(start + length / 2) + 1));
        g_object_set_data(G_OBJECT(m->button), "fg-rest-length", GINT_TO_POINTER((int)length));
    }
    g_array_unref(list);
    dock->base_valid = valid;
}

static double rest_center(GtkWidget *button) {
    return GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "fg-rest-center")) - 1;
}

/* Maps the pointer from the current, magnified layout back to the resting one: over an icon it keeps the same
 * fraction of that icon, between icons it interpolates. Computing from the resting layout keeps icons still
 * under a still pointer, instead of chasing their own growth. */
static double to_rest(FgDock *dock, GArray *list, double position) {
    double prev_now = 0, prev_rest = 0;
    gboolean have_prev = FALSE;
    for (guint i = 0; i < list->len; i++) {
        Magnified *m = &g_array_index(list, Magnified, i);
        if (!g_object_get_data(G_OBJECT(m->button), "fg-rest-center")) continue;
        double start, length;
        if (!along(dock, m->button, &start, &length) || length <= 0) continue;
        double rest = rest_center(m->button);
        double rest_length = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(m->button), "fg-rest-length"));
        if (position >= start && position < start + length)
            return rest - rest_length / 2 + (position - start) / length * rest_length;
        double now = start + length / 2;
        if (position < now) {
            if (!have_prev) return rest - (now - position);
            return prev_rest + (position - prev_now) / MAX(1.0, now - prev_now) * (rest - prev_rest);
        }
        prev_now = now;
        prev_rest = rest;
        have_prev = TRUE;
    }
    return have_prev ? prev_rest + (position - prev_now) : position;
}

static void apply_magnification(FgDock *dock) {
    GArray *list = magnified(dock);
    double cell = dock->icon_size + 10;
    double reach = 2.3 * cell;
    for (guint i = 0; i < list->len; i++) {
        Magnified *m = &g_array_index(list, Magnified, i);
        double grow = 0;
        if (dock->level > 0 && dock->have_pointer && dock->base_valid &&
            g_object_get_data(G_OBJECT(m->button), "fg-rest-center")) {
            double distance = fabs(dock->pointer - rest_center(m->button));
            if (distance < reach) grow = 0.5 * (1 + cos(G_PI * distance / reach));
        }
        int largest = m->rest * dock->magnify_size / MAX(1, dock->icon_size);
        int size = m->rest + (int)lround((largest - m->rest) * grow * dock->level);
        if (gtk_image_get_pixel_size(GTK_IMAGE(m->image)) != size) gtk_image_set_pixel_size(GTK_IMAGE(m->image), size);
    }
    g_array_unref(list);
}

static gboolean magnify_tick(GtkWidget *widget, double progress, gpointer data) {
    (void)widget;
    FgDock *dock = data;
    /* Four time constants to rest. The same trajectory applies at every refresh rate. */
    double grow = expm1(-4 * progress) / expm1(-4);
    dock->level = dock->grow_from + (dock->grow_to - dock->grow_from) * grow;
    if (progress >= 1) dock->level = dock->grow_to;
    apply_magnification(dock);
    if (progress < 1) return G_SOURCE_CONTINUE;
    dock->tick = 0;
    if (dock->level == 0) dock->have_pointer = FALSE;
    return G_SOURCE_REMOVE;
}

static void magnify_animate(FgDock *dock) {
    if (!dock->magnify || dock->magnify_size <= dock->icon_size || !dock->frame) return;
    double target = dock->hovered && !dock->dragging ? 1 : 0;
    if (dock->tick && target == dock->grow_to) return;
    dock->grow_from = dock->level;
    dock->grow_to = target;
    guint ms = target == dock->level ? 0 : target > 0 ? 250 : 364;
    fg_animate(dock->frame, &dock->tick, ms, FG_LINEAR, FALSE, magnify_tick, dock);
}

static void magnify_track(FgDock *dock, double x_root, double y_root) {
    if (!dock->magnify || dock->magnify_size <= dock->icon_size || dock->dragging) return;
    if (dock->level == 0 && !dock->tick) capture_rest(dock);
    if (!dock->base_valid) return;
    int ox = 0, oy = 0, fx = 0, fy = 0;
    gdk_window_get_origin(gtk_widget_get_window(dock->window), &ox, &oy);
    if (!gtk_widget_translate_coordinates(dock->window, dock->frame, (int)(x_root - ox), (int)(y_root - oy), &fx, &fy))
        return;
    GArray *list = magnified(dock);
    dock->pointer = to_rest(dock, list, dock->edge == EDGE_BOTTOM ? fx : fy);
    g_array_unref(list);
    dock->have_pointer = TRUE;
    if (dock->tick || dock->level < 1) magnify_animate(dock);
    else apply_magnification(dock);
}

static void leave_dock(FgDock *dock) {
    g_clear_handle_id(&dock->hover_check, g_source_remove);
    dock->hovered = FALSE;
    if (dock->pressed && dock->dragging) finish_drag(dock);
    update_reveal(dock);
    magnify_animate(dock);
}

/* GTK can miss a toplevel leave during a grab. On Wayland, GDK tracks the
 * seat's focused surface independently of widget crossing events. Check it
 * only during a hover, without a compositor round trip or global coordinates. */
static gboolean check_hover(gpointer data) {
    FgDock *dock = data;
    GdkWindow *window = gtk_widget_get_window(dock->window);
    GdkSeat *seat = gdk_display_get_default_seat(gtk_widget_get_display(dock->window));
    GdkDevice *pointer = seat ? gdk_seat_get_pointer(seat) : NULL;
    GdkWindow *under = pointer ? gdk_device_get_window_at_position(pointer, NULL, NULL) : NULL;
    if (under && gdk_window_get_toplevel(under) == window) return G_SOURCE_CONTINUE;
    if (window && pointer && dock->pressed) {
        GdkModifierType buttons = 0;
        gdk_window_get_device_position(window, pointer, NULL, NULL, &buttons);
        if (buttons & GDK_BUTTON1_MASK) return G_SOURCE_CONTINUE;
    }
    dock->hover_check = 0;
    leave_dock(dock);
    return G_SOURCE_REMOVE;
}

static gboolean crossing(GtkWidget *widget, GdkEventCrossing *event, FgDock *dock) {
    (void)widget;
    if (event->detail == GDK_NOTIFY_INFERIOR) return FALSE;
    if (event->type == GDK_LEAVE_NOTIFY) {
        leave_dock(dock);
        return FALSE;
    }
    dock->hovered = TRUE;
    if (!dock->x11 && !dock->hover_check)
        dock->hover_check = g_timeout_add(150, check_hover, dock);
    update_reveal(dock);
    magnify_track(dock, event->x_root, event->y_root);
    return FALSE;
}

static void revealed(GObject *revealer, GParamSpec *property, FgDock *dock) {
    (void)revealer; (void)property;
    place(dock);
    update_input(dock);
}

/* With magnification the bar is painted here, at its resting thickness along the screen edge, so icons that
 * grow rise out of it instead of inflating it. */
static gboolean draw_plate(GtkWidget *frame, cairo_t *cr, FgDock *dock) {
    if (!dock->plate) return FALSE;
    GtkAllocation size;
    gtk_widget_get_allocation(frame, &size);
    double x = 0, y = 0, w = size.width, h = size.height;
    if (dock->edge == EDGE_BOTTOM) { y = h - dock->bar_extent; h = dock->bar_extent; }
    else if (dock->edge == EDGE_LEFT) w = dock->bar_extent;
    else { x = w - dock->bar_extent; w = dock->bar_extent; }
    if (dock->background <= 0) return FALSE;
    GtkStyleContext *context = gtk_widget_get_style_context(dock->plate);
    gboolean faded = dock->background < 100;
    if (faded) cairo_push_group(cr);
    gtk_render_background(context, cr, x, y, w, h);
    gtk_render_frame(context, cr, x, y, w, h);
    if (faded) {
        cairo_pop_group_to_source(cr);
        cairo_paint_with_alpha(cr, dock->background / 100.0);
    }
    return FALSE;
}

/* ----------------------------------------------------------------- Window */

static void toggle_library(GtkButton *button, FgDock *dock) {
    (void)button;
    fg_launcher_toggle(dock->monitor);
}

static void destroy_window(FgDock *dock) {
    g_clear_handle_id(&dock->hide_timer, g_source_remove);
    g_clear_handle_id(&dock->hover_check, g_source_remove);
    if (dock->tick && dock->frame) gtk_widget_remove_tick_callback(dock->frame, dock->tick);
    dock->tick = 0;
    dock->hovered = FALSE;
    /* Destroying the window mid-slide ends the slide, which would call revealed() on the cleared pointers below:
     * the panel crashed whenever a display that went dark while locked came back. */
    if (dock->revealer) g_signal_handlers_disconnect_by_data(dock->revealer, dock);
    dock->plate = dock->frame = dock->revealer = dock->outer = dock->grid = dock->grid_image = NULL;
    dock->pressed = NULL;
    dock->dragging = FALSE;
    g_list_free(dock->order);
    dock->order = NULL;
    g_hash_table_remove_all(dock->by_key);
    if (dock->window) gtk_widget_destroy(dock->window);
    dock->window = NULL;
}

static void build(FgDock *dock) {
    dock->edge = setting_enum("edge", EDGE_BOTTOM);
    dock->icon_size = setting_int("icon-size", 30);
    dock->mode = setting_enum("visibility", MODE_AUTO);
    dock->auto_hide = dock->mode != MODE_ALWAYS;
    dock->magnify = setting_bool("magnify", TRUE);
    dock->magnify_size = MAX(dock->icon_size, setting_int("magnify-size", 56));
    dock->bounce = setting_bool("launch-bounce", TRUE);
    dock->background = CLAMP(setting_int("background-opacity", 100), 0, 100);
    dock->level = 0;
    dock->have_pointer = dock->base_valid = FALSE;
    /* Growing icons need a compositor to draw the room above the bar as transparent. */
    if (dock->x11 && !gdk_screen_is_composited(gdk_screen_get_default())) {
        dock->magnify = dock->bounce = FALSE;
        dock->background = 100; /* without a compositor nothing behind the dock can show through */
    }
    GtkWindow *window = GTK_WINDOW(gtk_window_new(GTK_WINDOW_TOPLEVEL));
    dock->window = GTK_WIDGET(window);
    gtk_window_set_title(window, "Stillo Dock");
    gtk_window_set_decorated(window, FALSE);
    gtk_window_set_accept_focus(window, FALSE);
    gtk_window_set_focus_on_map(window, FALSE);
    gtk_window_set_skip_taskbar_hint(window, TRUE);
    gtk_window_set_skip_pager_hint(window, TRUE);
    GdkVisual *visual = gdk_screen_get_rgba_visual(gtk_widget_get_screen(dock->window));
    if (visual) gtk_widget_set_visual(dock->window, visual);
    style(dock->window, "fg-surface");
    if (dock->light) style(dock->window, "fg-light");
    gboolean vertical = dock->edge != EDGE_BOTTOM;
    if (dock->x11) {
        gtk_window_set_type_hint(window, GDK_WINDOW_TYPE_HINT_DOCK);
        gtk_window_set_keep_above(window, TRUE);
        gtk_window_stick(window);
        g_signal_connect(dock->window, "size-allocate", G_CALLBACK(shape), dock);
    } else {
        gtk_layer_init_for_window(window);
        gtk_layer_set_namespace(window, "stillo-dock");
        gtk_layer_set_monitor(window, dock->monitor);
        gtk_layer_set_layer(window, GTK_LAYER_SHELL_LAYER_TOP);
        gtk_layer_set_keyboard_mode(window, GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
        GtkLayerShellEdge edge = dock->edge == EDGE_BOTTOM ? GTK_LAYER_SHELL_EDGE_BOTTOM
                               : dock->edge == EDGE_LEFT ? GTK_LAYER_SHELL_EDGE_LEFT : GTK_LAYER_SHELL_EDGE_RIGHT;
        gtk_layer_set_anchor(window, edge, TRUE);
        gtk_layer_set_margin(window, edge, dock->auto_hide ? 0 : EDGE_GAP);
    }
    GtkWidget *outer = gtk_box_new(vertical ? GTK_ORIENTATION_HORIZONTAL : GTK_ORIENTATION_VERTICAL, 0);
    dock->outer = outer;
    gtk_container_add(GTK_CONTAINER(dock->window), outer);
    dock->revealer = gtk_revealer_new();
    gtk_revealer_set_transition_type(GTK_REVEALER(dock->revealer),
        dock->edge == EDGE_BOTTOM ? GTK_REVEALER_TRANSITION_TYPE_SLIDE_UP
        : dock->edge == EDGE_LEFT ? GTK_REVEALER_TRANSITION_TYPE_SLIDE_RIGHT : GTK_REVEALER_TRANSITION_TYPE_SLIDE_LEFT);
    gtk_revealer_set_transition_duration(GTK_REVEALER(dock->revealer), 240);
    gtk_revealer_set_reveal_child(GTK_REVEALER(dock->revealer), dock->mode != MODE_AUTO);
    g_signal_connect(dock->revealer, "notify::child-revealed", G_CALLBACK(revealed), dock);
    /* A thin strip at the screen edge stays mapped, so the pointer can bring a hidden dock back. */
    GtkWidget *strip = gtk_event_box_new();
    gtk_widget_set_size_request(strip, vertical ? HOT_STRIP : -1, vertical ? -1 : HOT_STRIP);
    gtk_widget_set_no_show_all(strip, !dock->auto_hide);
    /* The bar sits against its edge with the strip outside it; any spare room is on the inner side. */
    if (dock->edge == EDGE_LEFT) {
        gtk_box_pack_start(GTK_BOX(outer), strip, FALSE, FALSE, 0);
        gtk_box_pack_start(GTK_BOX(outer), dock->revealer, FALSE, FALSE, 0);
    } else {
        gtk_box_pack_end(GTK_BOX(outer), strip, FALSE, FALSE, 0);
        gtk_box_pack_end(GTK_BOX(outer), dock->revealer, FALSE, FALSE, 0);
    }
    dock->frame = gtk_box_new(vertical ? GTK_ORIENTATION_VERTICAL : GTK_ORIENTATION_HORIZONTAL, 2);
    style(dock->frame, "fg-dock");
    gtk_container_add(GTK_CONTAINER(dock->revealer), dock->frame);
    if ((dock->magnify && dock->magnify_size > dock->icon_size) || dock->bounce || dock->background < 100) {
        /* The bar is painted from a hidden twin, so the frame itself stays clear above it, where icons grow
         * (magnification) and hop (launch bounce). */
        dock->plate = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
        style(dock->plate, "fg-dock");
        gtk_widget_set_no_show_all(dock->plate, TRUE);
        gtk_box_pack_start(GTK_BOX(outer), dock->plate, FALSE, FALSE, 0);
        GtkCssProvider *clear = gtk_css_provider_new();
        gtk_css_provider_load_from_data(clear, "* {background:none; border-color:transparent; box-shadow:none;}", -1, NULL);
        gtk_style_context_add_provider(gtk_widget_get_style_context(dock->frame), GTK_STYLE_PROVIDER(clear),
                                       GTK_STYLE_PROVIDER_PRIORITY_USER + 10);
        g_object_unref(clear);
        g_signal_connect(dock->frame, "draw", G_CALLBACK(draw_plate), dock);
    }
    GtkWidget *grid_icon = gtk_image_new_from_icon_name("view-app-grid-symbolic", GTK_ICON_SIZE_DND);
    dock->grid_image = grid_icon;
    gtk_image_set_pixel_size(GTK_IMAGE(grid_icon), MAX(18, dock->icon_size * 5 / 6));
    dock->grid = gtk_button_new();
    gtk_button_set_relief(GTK_BUTTON(dock->grid), GTK_RELIEF_NONE);
    gtk_container_add(GTK_CONTAINER(dock->grid), grid_icon);
    gtk_widget_set_tooltip_text(dock->grid, "Show applications");
    atk_object_set_name(gtk_widget_get_accessible(dock->grid), "Show applications");
    g_signal_connect(dock->grid, "clicked", G_CALLBACK(toggle_library), dock);
    gtk_box_pack_start(GTK_BOX(dock->frame), dock->grid, FALSE, FALSE, 0);
    GtkWidget *separator = gtk_separator_new(vertical ? GTK_ORIENTATION_HORIZONTAL : GTK_ORIENTATION_VERTICAL);
    gtk_box_pack_start(GTK_BOX(dock->frame), separator, FALSE, FALSE, 0);
    dock->separator = separator;
    dock->items = gtk_box_new(vertical ? GTK_ORIENTATION_VERTICAL : GTK_ORIENTATION_HORIZONTAL, 2);
    g_signal_connect_after(dock->items, "draw", G_CALLBACK(draw_dividers), dock);
    gtk_box_pack_start(GTK_BOX(dock->frame), dock->items, FALSE, FALSE, 0);
    /* Growing icons rise away from the edge, so everything in the bar hugs the edge side. */
    GtkWidget *hugging[] = {dock->grid, separator, dock->items};
    for (gsize i = 0; i < G_N_ELEMENTS(hugging); i++) {
        if (dock->edge == EDGE_BOTTOM) gtk_widget_set_valign(hugging[i], GTK_ALIGN_END);
        else gtk_widget_set_halign(hugging[i], dock->edge == EDGE_LEFT ? GTK_ALIGN_START : GTK_ALIGN_END);
    }
    gtk_widget_set_size_request(separator, vertical ? dock->icon_size : -1, vertical ? -1 : dock->icon_size);
    gtk_widget_add_events(dock->window, GDK_POINTER_MOTION_MASK | GDK_ENTER_NOTIFY_MASK | GDK_LEAVE_NOTIFY_MASK |
                                        GDK_BUTTON_PRESS_MASK | GDK_BUTTON_RELEASE_MASK);
    g_signal_connect(dock->window, "motion-notify-event", G_CALLBACK(dock_motion), dock);
    g_signal_connect(dock->window, "enter-notify-event", G_CALLBACK(crossing), dock);
    g_signal_connect(dock->window, "leave-notify-event", G_CALLBACK(crossing), dock);
    g_signal_connect(dock->frame, "size-allocate", G_CALLBACK(dock_allocated), dock);
    sync_items(dock);
    gtk_widget_show_all(outer);
    /* Fix the window's thickness: the bar at rest, room for magnified icons, and the edge strip. Then
     * hiding and growing happen inside a window that never resizes, and the compositor always knows
     * where the dock shows (smart hide). */
    int rest = 0;
    if (vertical) gtk_widget_get_preferred_width(dock->frame, NULL, &rest);
    else gtk_widget_get_preferred_height(dock->frame, NULL, &rest);
    dock->bar_extent = dock->full_extent = rest;
    int headroom = 0;
    if (dock->plate && dock->magnify && dock->magnify_size > dock->icon_size)
        headroom = dock->magnify_size - dock->icon_size + 6;
    if (dock->plate && dock->bounce) headroom = MAX(headroom, hop_height(dock) + 4);
    if (dock->auto_hide || headroom) {
        int thickness = rest + headroom + (dock->auto_hide ? HOT_STRIP : 0);
        dock->full_extent = thickness;
        gtk_widget_set_size_request(outer, vertical ? thickness : -1, vertical ? -1 : thickness);
    }
    g_signal_connect_swapped(dock->window, "realize", G_CALLBACK(update_input), dock);
    g_signal_connect_swapped(dock->window, "size-allocate", G_CALLBACK(update_input), dock);
    if (wanted_on(dock)) gtk_widget_show(dock->window);
    place(dock);
    update_reveal(dock);
}

static void rebuild(FgDock *dock) {
    destroy_window(dock);
    build(dock);
}

static guint rebuild_source;

static gboolean rebuild_all(gpointer unused) {
    (void)unused;
    rebuild_source = 0;
    for (guint i = 0; docks && i < docks->len; i++) rebuild(g_ptr_array_index(docks, i));
    return G_SOURCE_REMOVE;
}

static void settings_changed(GSettings *source, const char *key, gpointer unused) {
    (void)source; (void)unused;
    gboolean layout = g_str_equal(key, "edge") || g_str_equal(key, "icon-size") ||
                      g_str_equal(key, "visibility") || g_str_equal(key, "magnify") ||
                      g_str_equal(key, "magnify-size") || g_str_equal(key, "monitors") ||
                      g_str_equal(key, "launch-bounce");
    if (g_str_equal(key, "background-opacity")) {
        /* A slider: repaint each dock now; a rebuild is needed only to start or stop painting the bar itself. */
        gboolean rebuild = FALSE;
        for (guint i = 0; docks && i < docks->len; i++) {
            FgDock *dock = g_ptr_array_index(docks, i);
            if (dock->x11 && !gdk_screen_is_composited(gdk_screen_get_default())) continue;
            dock->background = CLAMP(setting_int("background-opacity", 100), 0, 100);
            if (!dock->plate && dock->background < 100) rebuild = TRUE;
            else if (dock->frame) gtk_widget_queue_draw(dock->frame);
        }
        if (!rebuild) return;
        layout = TRUE;
    }
    if (layout) {
        /* A slider sends many changes; build the dock once it settles. */
        g_clear_handle_id(&rebuild_source, g_source_remove);
        rebuild_source = g_timeout_add(200, rebuild_all, NULL);
        return;
    }
    for (guint i = 0; docks && i < docks->len; i++) sync_items(g_ptr_array_index(docks, i));
}

static void profiles_changed(void) {
    for (guint i = 0; docks && i < docks->len; i++) sync_items(g_ptr_array_index(docks, i));
}

static void apps_changed(GAppInfoMonitor *monitor, gpointer unused) {
    (void)monitor; (void)unused;
    g_hash_table_remove_all(app_cache);
    for (guint i = 0; docks && i < docks->len; i++) {
        FgDock *dock = g_ptr_array_index(docks, i);
        /* Icons or names may have changed. Recreate the items. */
        g_list_free(dock->order);
        dock->order = NULL;
        GHashTableIter iter;
        gpointer value;
        g_hash_table_iter_init(&iter, dock->by_key);
        while (g_hash_table_iter_next(&iter, NULL, &value)) gtk_widget_destroy(((Item *)value)->button);
        g_hash_table_remove_all(dock->by_key);
        sync_items(dock);
    }
}

static void monitor_geometry(GdkMonitor *monitor, GParamSpec *property, FgDock *dock) {
    (void)monitor; (void)property;
    publish_space(dock);
    place(dock);
}

static void primary_changed(GdkScreen *screen, FgDock *dock) {
    (void)screen;
    if (!dock->window) return;
    if (wanted_on(dock)) gtk_widget_show(dock->window);
    else gtk_widget_hide(dock->window);
}

static void preferred_changed(GSettings *source, const char *key, gpointer unused) {
    (void)source; (void)key; (void)unused;
    for (guint i = 0; docks && i < docks->len; i++) primary_changed(NULL, g_ptr_array_index(docks, i));
}

/* The compositor or window manager says whether a window covers the dock on an output (smart hide). */
static void dock_overlap(GDBusConnection *connection, const char *sender, const char *path, const char *iface,
                         const char *signal, GVariant *params, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)iface; (void)signal; (void)data;
    const char *output;
    gboolean covered;
    gint32 reach = -1;
    if (g_variant_is_of_type(params, G_VARIANT_TYPE("(sbi)"))) g_variant_get(params, "(&sbi)", &output, &covered, &reach);
    else if (g_variant_is_of_type(params, G_VARIANT_TYPE("(sb)"))) g_variant_get(params, "(&sb)", &output, &covered);
    else return;
    for (guint i = 0; docks && i < docks->len; i++) {
        FgDock *dock = g_ptr_array_index(docks, i);
        const char *connector = fg_monitor_connector(dock->monitor);
        /* An unnamed output (some nested servers) matches when there is only one dock. */
        if (g_strcmp0(connector, output) != 0 && !(docks->len == 1 && (!*output || !connector))) continue;
        /* Only a window over the bar itself covers it, not one crossing the room kept above it for
         * magnified icons. */
        dock->covered = covered && (reach < 0 || reach < dock->bar_extent + (dock->auto_hide ? HOT_STRIP : 0));
        update_reveal(dock);
    }
}

static void init_once(void) {
    if (initialised) return;
    initialised = TRUE;
    docks = g_ptr_array_new();
    app_cache = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    GSettingsSchemaSource *schemas = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = schemas ? g_settings_schema_source_lookup(schemas, "org.stillo.dock", TRUE) : NULL;
    if (schema) {
        settings = g_settings_new_full(schema, NULL, NULL);
        g_signal_connect(settings, "changed", G_CALLBACK(settings_changed), NULL);
    } else {
        g_message("Stillo dock: org.stillo.dock is not installed; using built-in defaults");
    }
    g_autoptr(GSettingsSchema) desktop_schema =
        schemas ? g_settings_schema_source_lookup(schemas, "org.stillo.desktop", TRUE) : NULL;
    if (desktop_schema && g_settings_schema_has_key(desktop_schema, "preferred-display")) {
        desktop = g_settings_new_full(desktop_schema, NULL, NULL);
        g_signal_connect(desktop, "changed::preferred-display", G_CALLBACK(preferred_changed), NULL);
    }
    g_signal_connect(g_app_info_monitor_get(), "changed", G_CALLBACK(apps_changed), NULL);
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    if (bus) g_dbus_connection_signal_subscribe(bus, NULL, "org.stillo.Shell", "DockOverlap", "/org/stillo/Shell", NULL,
                                                G_DBUS_SIGNAL_FLAGS_NONE, dock_overlap, NULL, NULL);
    fg_tasks_init();
    fg_badges_init();
    fg_profiles_watch(profiles_changed);
}

const char fg_dock_css[] =
    ".fg-dock button.fg-dock-item {padding:4px 5px 1px; min-width:32px; border-radius:11px;}"
    /* Colors come from the Stillo GTK theme (data/themes/gtk.css.in), which the shell switches between
     * its light and dark variants, so the dock and its menu follow any palette change. */
    ".fg-dock button.fg-dock-active {background:alpha(@stillo_accent,0.18);}"
    ".fg-dock button.fg-dock-moving {background:alpha(@stillo_accent,0.34);}"
    /* Unread badge: a red pill on the icon's corner, ringed in the dock color so it reads on any icon. */
    ".fg-dock .fg-dock-badge {background:@stillo_danger; color:#ffffff; font-size:10px; font-weight:700;"
    " min-width:16px; min-height:16px; padding:0 4px; border-radius:9px; margin:2px 2px 0 0;"
    " box-shadow:0 0 0 2px alpha(@stillo_bg,0.92), 0 1px 3px alpha(black,0.35);}"
    ".fg-dock .fg-dock-progress trough {min-height:4px; border-radius:2px; background:alpha(black,0.45);"
    " border:none; padding:0;}"
    ".fg-dock .fg-dock-progress progress {min-height:4px; border-radius:2px; background:@stillo_accent;"
    " border:none;}"
    ".fg-dock button.fg-dock-urgent {background:alpha(@stillo_danger,0.22);}"
    /* The context menu matches the theme's menus: 10px menu, 6px items, lines alpha(ink, 0.11), the theme
     * shadow, and a solid accent or danger highlight. The margin leaves room in the popup for the shadow. */
    "window.fg-dock-menu-window, window.fg-dock-menu-window decoration {background:transparent;"
    " box-shadow:none; border:none;}"
    "window.fg-dock-menu-window {padding:12px;}"
    "menu.fg-dock-menu {background:@stillo_surface; color:@stillo_ink; border:1px solid @stillo_line;"
    " border-radius:10px; padding:5px; margin:0; box-shadow:0 8px 24px alpha(black,0.3);}"
    "menu.fg-dock-menu menuitem {padding:6px 14px 6px 9px; margin:1px 0; border-radius:6px; min-height:18px;"
    " color:inherit; text-shadow:none;}"
    "menu.fg-dock-menu menuitem:hover {background:@stillo_accent; color:@stillo_on_accent;}"
    "menu.fg-dock-menu .fg-dock-menu-icon {color:@stillo_muted;}"
    "menu.fg-dock-menu menuitem:hover .fg-dock-menu-icon {color:@stillo_on_accent;}"
    "menu.fg-dock-menu menuitem.fg-dock-menu-danger:hover {background:@stillo_danger; color:#ffffff;}"
    "menu.fg-dock-menu menuitem.fg-dock-menu-danger:hover .fg-dock-menu-icon {color:#ffffff;}"
    "menu.fg-dock-menu menuitem.fg-dock-menu-title {padding:4px 14px 5px 35px; min-height:0;}"
    "menu.fg-dock-menu menuitem.fg-dock-menu-title label {font-weight:bold; font-size:0.86em; color:@stillo_muted;}"
    "menu.fg-dock-menu separator {margin:4px 8px; min-height:1px; background:@stillo_line;}";

FgDock *fg_dock_new(GdkMonitor *monitor) {
    init_once();
    FgDock *dock = g_new0(FgDock, 1);
    dock->monitor = g_object_ref(monitor);
    dock->x11 = GDK_IS_X11_DISPLAY(gdk_monitor_get_display(monitor));
    gboolean dark = TRUE;
    g_object_get(gtk_settings_get_default(), "gtk-application-prefer-dark-theme", &dark, NULL);
    dock->light = !dark;
    dock->by_key = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, item_free);
    build(dock);
    fg_tasks_watch(tasks_changed, dock);
    fg_badges_watch(badges_changed, dock);
    dock->geometry_signal = g_signal_connect(monitor, "notify::geometry", G_CALLBACK(monitor_geometry), dock);
    g_signal_connect(gdk_screen_get_default(), "monitors-changed", G_CALLBACK(primary_changed), dock);
    g_ptr_array_add(docks, dock);
    return dock;
}

void fg_dock_free(FgDock *dock) {
    g_ptr_array_remove(docks, dock);
    fg_tasks_unwatch(tasks_changed, dock);
    fg_badges_unwatch(dock);
    g_signal_handlers_disconnect_by_data(gdk_screen_get_default(), dock);
    g_signal_handler_disconnect(dock->monitor, dock->geometry_signal);
    destroy_window(dock);
    g_hash_table_unref(dock->by_key);
    g_object_unref(dock->monitor);
    g_free(dock);
}

int fg_dock_bottom_space(GdkMonitor *monitor) {
    for (guint i = 0; docks && i < docks->len; i++) {
        FgDock *dock = g_ptr_array_index(docks, i);
        if (dock->monitor != monitor || !dock->window || dock->auto_hide || dock->edge != EDGE_BOTTOM ||
            !gtk_widget_get_visible(dock->window)) continue;
        return dock->bar_extent + EDGE_GAP;
    }
    return 0;
}

GtkBorder fg_dock_overview_room(GdkMonitor *monitor) {
    GtkBorder room = {0};
    for (guint i = 0; docks && i < docks->len; i++) {
        FgDock *dock = g_ptr_array_index(docks, i);
        if (dock->monitor != monitor || !dock->window || !gtk_widget_get_visible(dock->window)) continue;
        int extent = dock->full_extent + (dock->auto_hide ? 0 : EDGE_GAP);
        if (dock->edge == EDGE_LEFT) room.left = extent;
        else if (dock->edge == EDGE_RIGHT) room.right = extent;
        else room.bottom = extent;
    }
    return room;
}

void fg_dock_set_light(FgDock *dock, gboolean light) {
    dock->light = light;
    if (!dock->window) return;
    GtkStyleContext *context = gtk_widget_get_style_context(dock->window);
    if (light) gtk_style_context_add_class(context, "fg-light");
    else gtk_style_context_remove_class(context, "fg-light");
    for (GList *p = dock->order; p; p = p->next) gtk_widget_queue_draw(((Item *)p->data)->dots);
}
