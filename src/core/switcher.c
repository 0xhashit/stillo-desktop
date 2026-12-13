#include "switcher.h"
#include <gio/gio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define SWITCHER_SCHEMA "org.stillo.desktop.switcher"

void fg_switch_prefs_defaults(FgSwitchPrefs *p) {
    *p = (FgSwitchPrefs){.group = FG_SWITCH_GROUP_WINDOWS, .profiles_apart = true, .all_workspaces = false,
                         .current_monitor = false, .style = FG_SWITCH_STYLE_PREVIEWS, .size = FG_SWITCH_SIZE_MEDIUM,
                         .order = FG_SWITCH_ORDER_RECENT, .minimized = true, .delay = 120};
}

static int nick(GSettings *s, GSettingsSchema *schema, const char *key, const char *const *nicks, int fallback) {
    if (!g_settings_schema_has_key(schema, key)) return fallback;
    g_autofree char *value = g_settings_get_string(s, key);
    for (int i = 0; nicks[i]; ++i)
        if (g_strcmp0(value, nicks[i]) == 0) return i;
    return fallback;
}

static bool flag(GSettings *s, GSettingsSchema *schema, const char *key, bool fallback) {
    return g_settings_schema_has_key(schema, key) ? g_settings_get_boolean(s, key) : fallback;
}

void fg_switch_prefs_load(FgSwitchPrefs *p) {
    fg_switch_prefs_defaults(p);
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema = source ? g_settings_schema_source_lookup(source, SWITCHER_SCHEMA, TRUE) : NULL;
    if (!schema) return;
    /* Kept for the session: dconf notices changes by itself, so every read sees the current values. */
    static GSettings *settings;
    if (!settings) settings = g_settings_new_full(schema, NULL, NULL);
    static const char *const groups[] = {"windows", "apps", NULL};
    static const char *const styles[] = {"previews", "icons", NULL};
    static const char *const sizes[] = {"small", "medium", "large", NULL};
    static const char *const orders[] = {"recent", "opened", "name", NULL};
    static const char *const workspaces[] = {"current", "all", NULL};
    static const char *const displays[] = {"all", "current", NULL};
    p->group = nick(settings, schema, "group", groups, p->group);
    p->style = nick(settings, schema, "style", styles, p->style);
    p->size = nick(settings, schema, "size", sizes, p->size);
    p->order = nick(settings, schema, "order", orders, p->order);
    p->all_workspaces = nick(settings, schema, "workspaces", workspaces, 0) == 1;
    p->current_monitor = nick(settings, schema, "displays", displays, 0) == 1;
    p->profiles_apart = flag(settings, schema, "separate-profiles", p->profiles_apart);
    p->minimized = flag(settings, schema, "show-minimized", p->minimized);
    if (g_settings_schema_has_key(schema, "delay")) p->delay = CLAMP(g_settings_get_int(settings, "delay"), 0, 1000);
}

char *fg_switch_app_key(const char *app_id, const char *profile, bool profiles_apart) {
    g_autofree char *id = g_ascii_strdown(app_id && *app_id ? app_id : "?", -1);
    /* Window lists sometimes give the desktop file name. */
    if (g_str_has_suffix(id, ".desktop")) id[strlen(id) - strlen(".desktop")] = '\0';
    if (profiles_apart && profile && *profile) return g_strconcat(id, "#", profile, NULL);
    return g_steal_pointer(&id);
}

const char *fg_switch_profile_name(const char *profile) {
    if (!profile || !*profile) return NULL;
    const char *colon = strrchr(profile, ':');
    return colon && colon[1] ? colon + 1 : NULL;
}

static void clear_entries(FgSwitchList *l) {
    for (size_t i = 0; i < l->entry_count; ++i) {
        free(l->entries[i].members);
        g_free(l->entries[i].key);
    }
    free(l->entries);
    l->entries = NULL;
    l->entry_count = 0;
}

void fg_switch_free(FgSwitchList *l) {
    clear_entries(l);
    for (size_t i = 0; i < l->window_count; ++i) {
        g_free((char *)l->windows[i].app_id);
        g_free((char *)l->windows[i].profile);
        g_free((char *)l->windows[i].title);
    }
    free(l->windows);
    memset(l, 0, sizeof(*l));
    l->expanded = -1;
}

static char *window_key(const FgSwitchList *l, size_t i) {
    return fg_switch_app_key(l->windows[i].app_id, l->windows[i].profile, l->prefs.profiles_apart);
}

static const FgSwitchList *sorting; /* qsort has no user data */

static int entry_rank(const FgSwitchEntry *e) {
    /* Minimized windows go last, so the next window is one on screen. */
    return sorting->prefs.minimized && sorting->windows[e->members[0]].minimized ? 1 : 0;
}

static int compare_entries(const void *a, const void *b) {
    const FgSwitchEntry *x = a, *y = b;
    const FgSwitchWindow *wx = &sorting->windows[x->members[0]], *wy = &sorting->windows[y->members[0]];
    switch (sorting->prefs.order) {
    case FG_SWITCH_ORDER_OPENED: {
        /* An app's place is its first window's. */
        uint64_t ox = UINT64_MAX, oy = UINT64_MAX;
        for (size_t i = 0; i < x->count; ++i) ox = MIN(ox, sorting->windows[x->members[i]].opened);
        for (size_t i = 0; i < y->count; ++i) oy = MIN(oy, sorting->windows[y->members[i]].opened);
        if (ox != oy) return ox < oy ? -1 : 1;
        break;
    }
    case FG_SWITCH_ORDER_NAME: {
        g_autofree char *nx = g_utf8_casefold(wx->app_id ? wx->app_id : "", -1);
        g_autofree char *ny = g_utf8_casefold(wy->app_id ? wy->app_id : "", -1);
        int c = g_utf8_collate(nx, ny);
        if (c) return c;
        g_autofree char *tx = g_utf8_casefold(wx->title ? wx->title : "", -1);
        g_autofree char *ty = g_utf8_casefold(wy->title ? wy->title : "", -1);
        if ((c = g_utf8_collate(tx, ty))) return c;
        break;
    }
    case FG_SWITCH_ORDER_RECENT: {
        int rx = entry_rank(x), ry = entry_rank(y);
        if (rx != ry) return rx - ry;
        break;
    }
    }
    /* Otherwise by use: members[0] is the entry's most recent window, and windows are in that order. */
    return x->members[0] < y->members[0] ? -1 : x->members[0] > y->members[0];
}

static void make_entries(FgSwitchList *l) {
    clear_entries(l);
    l->entries = calloc(MAX(l->window_count, 1), sizeof(FgSwitchEntry));
    if (!l->entries) return;
    bool apps = l->prefs.group == FG_SWITCH_GROUP_APPS && l->expanded < 0 && !l->single_app;
    for (size_t i = 0; i < l->window_count; ++i) {
        g_autofree char *key = window_key(l, i);
        FgSwitchEntry *e = NULL;
        for (size_t k = 0; apps && k < l->entry_count && !e; ++k)
            if (strcmp(l->entries[k].key, key) == 0) e = &l->entries[k];
        if (!e) {
            e = &l->entries[l->entry_count++];
            e->key = g_strdup(key);
            e->members = calloc(l->window_count, sizeof(size_t));
            if (!e->members) {
                --l->entry_count;
                g_clear_pointer(&e->key, g_free);
                continue;
            }
        }
        e->members[e->count++] = i;
    }
    sorting = l;
    if (l->entry_count > 1) qsort(l->entries, l->entry_count, sizeof(FgSwitchEntry), compare_entries);
    sorting = NULL;
}

static bool wanted(const FgSwitchPrefs *p, const FgSwitchWindow *w, unsigned workspace, int monitor) {
    if (w->minimized && !p->minimized) return false;
    if (!p->all_workspaces && w->workspace != FG_WORKSPACE_ALL && w->workspace != workspace) return false;
    if (p->current_monitor && monitor >= 0 && w->monitor != monitor) return false;
    return true;
}

bool fg_switch_build(FgSwitchList *l, const FgSwitchPrefs *prefs, const FgSwitchWindow *windows, size_t count,
                     unsigned workspace, int monitor, bool single_app) {
    memset(l, 0, sizeof(*l));
    l->prefs = *prefs;
    l->expanded = -1;
    l->single_app = single_app;
    l->workspace = workspace;
    l->monitor = monitor;
    g_autofree char *only = NULL;
    if (single_app) {
        for (size_t i = 0; i < count && !only; ++i)
            if (windows[i].focused) only = fg_switch_app_key(windows[i].app_id, windows[i].profile, prefs->profiles_apart);
        if (!only && count) only = fg_switch_app_key(windows[0].app_id, windows[0].profile, prefs->profiles_apart);
    }
    l->windows = calloc(MAX(count, 1), sizeof(FgSwitchWindow));
    if (!l->windows) return false;
    for (size_t i = 0; i < count; ++i) {
        const FgSwitchWindow *w = &windows[i];
        if (!wanted(prefs, w, workspace, monitor)) continue;
        if (only) {
            g_autofree char *key = fg_switch_app_key(w->app_id, w->profile, prefs->profiles_apart);
            if (strcmp(key, only) != 0) continue;
        }
        FgSwitchWindow *copy = &l->windows[l->window_count++];
        *copy = *w;
        copy->app_id = g_strdup(w->app_id ? w->app_id : "");
        copy->profile = w->profile && *w->profile ? g_strdup(w->profile) : NULL;
        copy->title = g_utf8_make_valid(w->title && *w->title ? w->title : "", -1);
    }
    make_entries(l);
    return l->entry_count > 0;
}

/* The entry holding the focused window, or -1. */
static long focused_entry(const FgSwitchList *l) {
    for (size_t e = 0; e < l->entry_count; ++e)
        for (size_t i = 0; i < l->entries[e].count; ++i)
            if (l->windows[l->entries[e].members[i]].focused) return (long)e;
    return -1;
}

void fg_switch_select_initial(FgSwitchList *l, bool backwards) {
    if (!l->entry_count) return;
    long at = focused_entry(l);
    if (at < 0) {
        /* Nothing listed has focus: the first entry is the one to go to (the last one going backwards). */
        l->selected = backwards ? l->entry_count - 1 : 0;
        return;
    }
    l->selected = (size_t)at;
    fg_switch_step(l, backwards ? -1 : 1);
}

void fg_switch_step(FgSwitchList *l, int delta) {
    if (!l->entry_count) return;
    long n = (long)l->entry_count;
    l->selected = (size_t)((((long)l->selected + delta) % n + n) % n);
}

bool fg_switch_expand(FgSwitchList *l) {
    if (l->prefs.group != FG_SWITCH_GROUP_APPS || l->expanded >= 0 || l->single_app || !l->entry_count) return false;
    FgSwitchEntry *e = &l->entries[l->selected];
    if (e->count < 2) return false;
    /* Keep only this app's windows, as entries of their own. */
    g_autofree char *key = g_strdup(e->key);
    l->expanded = (long)l->selected;
    size_t kept = 0;
    for (size_t i = 0; i < l->window_count; ++i) {
        g_autofree char *k = window_key(l, i);
        if (strcmp(k, key) == 0) l->windows[kept++] = l->windows[i];
        else {
            g_free((char *)l->windows[i].app_id);
            g_free((char *)l->windows[i].profile);
            g_free((char *)l->windows[i].title);
        }
    }
    l->window_count = kept;
    make_entries(l);
    long at = focused_entry(l);
    l->selected = at == 0 && l->entry_count > 1 ? 1 : 0;
    return true;
}

bool fg_switch_collapse(FgSwitchList *l) {
    (void)l;
    /* The other apps' windows are gone once a group is opened: Up and Escape close the switcher instead. */
    return false;
}

const FgSwitchWindow *fg_switch_face(const FgSwitchList *l, size_t entry) {
    if (entry >= l->entry_count || !l->entries[entry].count) return NULL;
    return &l->windows[l->entries[entry].members[0]];
}

void *fg_switch_chosen(const FgSwitchList *l) {
    const FgSwitchWindow *w = fg_switch_face(l, l->selected);
    return w ? w->handle : NULL;
}

bool fg_switch_forget(FgSwitchList *l, void *handle) {
    size_t at = l->window_count;
    for (size_t i = 0; i < l->window_count; ++i)
        if (l->windows[i].handle == handle) at = i;
    if (at == l->window_count) return l->entry_count > 0;
    void *chosen = fg_switch_chosen(l);
    g_free((char *)l->windows[at].app_id);
    g_free((char *)l->windows[at].profile);
    g_free((char *)l->windows[at].title);
    memmove(&l->windows[at], &l->windows[at + 1], (l->window_count - at - 1) * sizeof(FgSwitchWindow));
    --l->window_count;
    make_entries(l);
    /* Keep the selection on the same window when it is still there. */
    l->selected = 0;
    for (size_t e = 0; e < l->entry_count; ++e)
        for (size_t i = 0; i < l->entries[e].count; ++i)
            if (l->windows[l->entries[e].members[i]].handle == chosen) l->selected = e;
    return l->entry_count > 0;
}

/* ---- Layout ---- */

enum { PANEL_PAD = 18, GAP = 10, CELL_PAD = 10, CAPTION = 30, RADIUS = 24, TITLE = 36 };

static const int preview_heights[] = {116, 156, 208};
static const int icon_sizes[] = {64, 88, 112};

static double aspect(const FgSwitchWindow *w) {
    if (!w || w->rect.width < 1 || w->rect.height < 1) return 1.5;
    return CLAMP((double)w->rect.width / w->rect.height, 0.62, 1.9);
}

/* The width of each cell at a given preview height, and the rows they wrap into. */
static int cell_width(const FgSwitchList *l, size_t e, double h) {
    if (l->prefs.style == FG_SWITCH_STYLE_ICONS) return (int)lround(h) + 2 * CELL_PAD + 12;
    return (int)lround(aspect(fg_switch_face(l, e)) * h) + 2 * CELL_PAD;
}

void fg_switch_layout(FgSwitchLayout *out, const FgSwitchList *l, int max_width, int max_height) {
    memset(out, 0, sizeof(*out));
    out->radius = RADIUS;
    size_t n = l->entry_count;
    if (!n) return;
    out->cells = calloc(n, sizeof(FgSwitchCell));
    if (!out->cells) return;
    out->count = n;
    bool icons = l->prefs.style == FG_SWITCH_STYLE_ICONS;
    double base = icons ? icon_sizes[l->prefs.size] : preview_heights[l->prefs.size];
    int caption = icons ? 0 : CAPTION;
    int title = icons ? TITLE : 0;
    int inner_w = MAX(80, max_width - 2 * PANEL_PAD);
    /* Shrink until the rows fit the display, wrapping into more rows as needed (at most four). */
    double h = base;
    size_t *row_of = calloc(n, sizeof(size_t));
    if (!row_of) return;
    size_t rows = 1;
    for (int attempt = 0; attempt < 40; ++attempt) {
        rows = 1;
        int x = 0;
        for (size_t e = 0; e < n; ++e) {
            int w = cell_width(l, e, h);
            if (x > 0 && x + GAP + w > inner_w) {
                ++rows;
                x = 0;
            }
            x += (x ? GAP : 0) + w;
            row_of[e] = rows - 1;
        }
        int cell_h = (int)lround(h) + 2 * CELL_PAD + caption;
        int total_h = (int)rows * cell_h + ((int)rows - 1) * GAP + 2 * PANEL_PAD + title;
        bool fits = total_h <= max_height && (rows <= 3 || h <= base * 0.5);
        if (fits || h <= base * 0.36) break;
        h *= 0.92;
    }
    int ph = (int)lround(h);
    int cell_h = ph + 2 * CELL_PAD + caption;
    /* Row widths, to centre each row. */
    int *widths = calloc(rows, sizeof(int));
    if (!widths) {
        free(row_of);
        return;
    }
    for (size_t e = 0; e < n; ++e) widths[row_of[e]] += (widths[row_of[e]] ? GAP : 0) + cell_width(l, e, h);
    int widest = 0;
    for (size_t r = 0; r < rows; ++r) widest = MAX(widest, widths[r]);
    out->width = widest + 2 * PANEL_PAD;
    out->height = (int)rows * cell_h + ((int)rows - 1) * GAP + 2 * PANEL_PAD + title;
    int x = 0;
    size_t row = SIZE_MAX;
    for (size_t e = 0; e < n; ++e) {
        if (row_of[e] != row) {
            row = row_of[e];
            x = PANEL_PAD + (widest - widths[row]) / 2;
        }
        int w = cell_width(l, e, h);
        int y = PANEL_PAD + (int)row * (cell_h + GAP);
        FgSwitchCell *c = &out->cells[e];
        c->card = (FgRect){x, y, w, cell_h};
        if (icons)
            c->preview = (FgRect){x + (w - ph) / 2, y + CELL_PAD, ph, ph};
        else
            c->preview = (FgRect){x + CELL_PAD, y + CELL_PAD, w - 2 * CELL_PAD, ph};
        c->caption = (FgRect){x + 4, y + CELL_PAD + ph + 6, w - 8, caption - 8};
        x += w + GAP;
    }
    out->title = (FgRect){PANEL_PAD, out->height - PANEL_PAD - title + 6, out->width - 2 * PANEL_PAD, title - 8};
    free(widths);
    free(row_of);
}

void fg_switch_layout_free(FgSwitchLayout *layout) {
    free(layout->cells);
    memset(layout, 0, sizeof(*layout));
}

long fg_switch_hit(const FgSwitchLayout *layout, double x, double y) {
    for (size_t i = 0; i < layout->count; ++i) {
        FgRect r = layout->cells[i].card;
        if (x >= r.x - GAP / 2 && x < r.x + r.width + GAP / 2 && y >= r.y - GAP / 2 && y < r.y + r.height + GAP / 2)
            return (long)i;
    }
    return -1;
}

FgRect fg_switch_highlight_box(const FgSwitchLayout *layout, size_t entry) {
    if (entry >= layout->count) return (FgRect){0};
    return layout->cells[entry].card;
}
