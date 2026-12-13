#define _POSIX_C_SOURCE 200809L
#include "display.h"
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/extensions/Xrandr.h>
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <linux/netlink.h>
#include <sys/socket.h>
#include <unistd.h>

static void free_mode(gpointer data) {
    DisplayMode *mode = data;
    g_free(mode->name);
    g_free(mode);
}

static void free_head(gpointer data) {
    DisplayHead *head = data;
    g_free(head->name);
    g_free(head->description);
    g_free(head->identity);
    g_free(head->key);
    g_ptr_array_unref(head->modes);
    g_free(head);
}

static DisplayHead *add_head(DisplayState *state, char *name, char *description) {
    DisplayHead *head = g_new0(DisplayHead, 1);
    head->name = name;
    head->description = description;
    head->current = -1;
    head->scale = 1;
    head->modes = g_ptr_array_new_with_free_func(free_mode);
    g_ptr_array_add(state->heads, head);
    return head;
}

static void add_mode(DisplayHead *head, char *name, int w, int h, double hz, gboolean current,
                     gboolean preferred) {
    DisplayMode *mode = g_new0(DisplayMode, 1);
    mode->name = name;
    mode->width = w;
    mode->height = h;
    mode->refresh = hz;
    mode->preferred = preferred;
    if (current)
        head->current = (int)head->modes->len;
    g_ptr_array_add(head->modes, mode);
}

static const char *wl_rotations[] = {"normal",  "90",         "180",         "270",
                                     "flipped", "flipped-90", "flipped-180", "flipped-270"};
static const char *x_rotations[] = {"normal", "left", "inverted", "right"};

static char *clean_identity(char *text) {
    if (!text)
        return NULL;
    g_strstrip(text);
    if (!*text || g_ascii_strcasecmp(text, "unknown") == 0 || g_str_equal(text, "(null)")) {
        g_free(text);
        return NULL;
    }
    return text;
}

static void edid_text(const guint8 *d, char *out) {
    int n = 0;
    for (int i = 5; i < 18 && d[i] != '\n' && d[i]; ++i)
        out[n++] = g_ascii_isprint(d[i]) ? (char)d[i] : ' ';
    out[n] = '\0';
    g_strstrip(out);
}

void display_identity_from_edid(const guint8 *edid, gsize length, char **identity,
                                char **description) {
    *identity = NULL;
    if (description)
        *description = NULL;
    static const guint8 header[] = {0, 255, 255, 255, 255, 255, 255, 0};
    if (!edid || length < 128 || memcmp(edid, header, sizeof(header)) != 0)
        return;
    unsigned vendor = (unsigned)edid[8] << 8 | edid[9];
    char make[4] = {(char)('@' + ((vendor >> 10) & 31)), (char)('@' + ((vendor >> 5) & 31)),
                    (char)('@' + (vendor & 31)), 0};
    unsigned product = edid[10] | (unsigned)edid[11] << 8;
    guint32 serial = edid[12] | (guint32)edid[13] << 8 | (guint32)edid[14] << 16 |
                     (guint32)edid[15] << 24;
    char name[16] = "", serial_text[16] = "";
    for (int offset = 54; offset <= 108; offset += 18) {
        const guint8 *d = edid + offset;
        if (d[0] || d[1] || d[2])
            continue;
        if (d[3] == 0xfc)
            edid_text(d, name);
        else if (d[3] == 0xff)
            edid_text(d, serial_text);
    }
    g_autofree char *serial_value =
        *serial_text ? g_strdup(serial_text) : serial ? g_strdup_printf("%u", serial) : g_strdup("");
    *identity = g_strdup_printf("%s %04X %s%s%s", make, product, *name ? name : "",
                                *serial_value ? " #" : "", serial_value);
    g_strstrip(*identity);
    if (description)
        *description = *name ? g_strdup_printf("%s %s", make, name) : g_strdup(make);
}

static gboolean read_wayland(DisplayState *state, GError **error) {
    char *argv[] = {"wlr-randr", NULL};
    g_auto(GStrv) env = g_get_environ();
    env = g_environ_setenv(env, "LC_ALL", "C", TRUE);
    g_autofree char *out = NULL, *err = NULL;
    int status;
    if (!g_spawn_sync(NULL, argv, env, G_SPAWN_SEARCH_PATH, NULL, NULL, &out, &err, &status, error))
        return FALSE;
    if (!g_spawn_check_wait_status(status, NULL)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                            err && *err ? g_strstrip(err) : "Display service unavailable");
        return FALSE;
    }
    DisplayHead *head = NULL;
    g_autofree char *make = NULL, *model = NULL, *serial = NULL;
    /* wlr-randr 0.3 prints Make/Model/Serial, or "(null)" when the panel sent no EDID. */
    gboolean described = FALSE, described_null = FALSE;
    g_auto(GStrv) lines = g_strsplit(out, "\n", -1);
    for (char **it = lines;; ++it) {
        char *line = *it;
        if (!line || !g_ascii_isspace(*line)) {
            /* Finish the previous head's identity. */
            if (head && !head->identity) {
                if (described)
                    head->identity = clean_identity(g_strdup_printf(
                        "%s %s%s%s", make ? make : "", model ? model : "",
                        serial && *serial ? " #" : "", serial ? serial : ""));
                else if (head->description && !described_null) {
                    /* wlroots describes an output as "make model serial (connector)". */
                    g_autofree char *suffix = g_strdup_printf(" (%s)", head->name);
                    char *text = g_strdup(head->description);
                    if (g_str_has_suffix(text, suffix))
                        text[strlen(text) - strlen(suffix)] = '\0';
                    head->identity = clean_identity(text);
                }
            }
            g_clear_pointer(&make, g_free);
            g_clear_pointer(&model, g_free);
            g_clear_pointer(&serial, g_free);
            described = described_null = FALSE;
        }
        if (!line)
            break;
        if (!*line)
            continue;
        if (!g_ascii_isspace(*line)) {
            char *space = strchr(line, ' ');
            if (space)
                *space++ = '\0';
            char *desc = space ? g_strstrip(space) : (char *)"";
            if (*desc == '"')
                ++desc;
            size_t len = strlen(desc);
            if (len && desc[len - 1] == '"')
                desc[len - 1] = '\0';
            head = add_head(state, g_strdup(line), *desc ? g_strdup(desc) : NULL);
            continue;
        }
        if (!head)
            continue;
        line = g_strstrip(line);
        int w, h, consumed = 0;
        if (g_str_has_prefix(line, "Enabled: "))
            head->enabled = g_str_equal(line + 9, "yes");
        else if (g_str_has_prefix(line, "Make: ") || g_str_has_prefix(line, "Model: ")) {
            gboolean is_make = line[1] == 'a';
            char *value = clean_identity(g_strdup(strchr(line, ' ') + 1));
            described_null |= !value;
            described |= value != NULL;
            if (is_make)
                make = value;
            else
                model = value;
        }
        else if (g_str_has_prefix(line, "Serial: "))
            serial = clean_identity(g_strdup(line + 8));
        else if (g_str_has_prefix(line, "Position: "))
            sscanf(line + 10, "%d,%d", &head->x, &head->y);
        else if (g_str_has_prefix(line, "Scale: "))
            head->scale = g_ascii_strtod(line + 7, NULL);
        else if (g_str_has_prefix(line, "Transform: ")) {
            for (guint n = 0; n < G_N_ELEMENTS(wl_rotations); ++n)
                if (g_str_equal(line + 11, wl_rotations[n]))
                    head->rotation = n;
        } else if (sscanf(line, "%dx%d px%n", &w, &h, &consumed) == 2 && consumed) {
            double hz = line[consumed] == ',' ? g_ascii_strtod(line + consumed + 1, NULL) : 0;
            add_mode(head, g_strdup_printf("%dx%d", w, h), w, h, hz,
                     strstr(line, "current") != NULL, strstr(line, "preferred") != NULL);
        }
    }
    return TRUE;
}

static void read_edid(Display *dpy, RROutput output, DisplayHead *head) {
    Atom edid = XInternAtom(dpy, RR_PROPERTY_RANDR_EDID, True);
    if (edid == None)
        return;
    Atom type;
    int format;
    unsigned long items, rest;
    unsigned char *data = NULL;
    if (XRRGetOutputProperty(dpy, output, edid, 0, 64, False, False, AnyPropertyType, &type,
                             &format, &items, &rest, &data) == Success &&
        format == 8 && data) {
        char *description = NULL;
        display_identity_from_edid(data, items, &head->identity, &description);
        if (description && !head->description)
            head->description = description;
        else
            g_free(description);
    }
    if (data)
        XFree(data);
}

static gboolean read_x11(DisplayState *state, GError **error) {
    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Cannot open the X display");
        return FALSE;
    }
    XRRScreenResources *r = XRRGetScreenResourcesCurrent(dpy, DefaultRootWindow(dpy));
    if (!r) {
        XCloseDisplay(dpy);
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "RandR is unavailable");
        return FALSE;
    }
    RROutput primary = XRRGetOutputPrimary(dpy, DefaultRootWindow(dpy));
    for (int i = 0; i < r->noutput; ++i) {
        XRROutputInfo *out = XRRGetOutputInfo(dpy, r, r->outputs[i]);
        if (!out)
            continue;
        if (out->connection != RR_Connected) {
            if (out->crtc)
                g_ptr_array_add(state->stale, g_strndup(out->name, out->nameLen));
            XRRFreeOutputInfo(out);
            continue;
        }
        DisplayHead *head = add_head(state, g_strndup(out->name, out->nameLen), NULL);
        read_edid(dpy, r->outputs[i], head);
        head->primary = r->outputs[i] == primary;
        XRRCrtcInfo *c = out->crtc ? XRRGetCrtcInfo(dpy, r, out->crtc) : NULL;
        if (c) {
            head->enabled = c->mode != None;
            head->x = c->x;
            head->y = c->y;
            for (int n = 0; n < 4; ++n)
                if (c->rotation & (1 << n))
                    head->rotation = n;
        }
        for (int j = 0; j < out->nmode; ++j) {
            for (int k = 0; k < r->nmode; ++k) {
                XRRModeInfo *m = &r->modes[k];
                if (m->id != out->modes[j])
                    continue;
                double hz =
                    m->hTotal && m->vTotal ? m->dotClock / (double)m->hTotal / m->vTotal : 0;
                if (m->modeFlags & RR_DoubleScan)
                    hz /= 2;
                if (m->modeFlags & RR_Interlace)
                    hz *= 2;
                add_mode(head, g_strndup(m->name, m->nameLength), m->width, m->height, hz,
                         c && c->mode == m->id, j < out->npreferred);
                break;
            }
        }
        if (c)
            XRRFreeCrtcInfo(c);
        XRRFreeOutputInfo(out);
    }
    XRRFreeScreenResources(r);
    XCloseDisplay(dpy);
    return TRUE;
}

void display_assign_keys(DisplayState *s) {
    for (guint i = 0; i < s->heads->len; ++i) {
        DisplayHead *h = s->heads->pdata[i];
        gboolean duplicate = FALSE;
        for (guint j = 0; h->identity && j < s->heads->len; ++j) {
            DisplayHead *o = s->heads->pdata[j];
            duplicate |= j != i && g_strcmp0(o->identity, h->identity) == 0;
        }
        /* Identical or anonymous panels fall back to the connector they use. */
        h->key = !h->identity  ? g_strdup_printf("@%s", h->name)
                 : duplicate   ? g_strdup_printf("%s@%s", h->identity, h->name)
                               : g_strdup(h->identity);
    }
}

/* Numbered by connector, so "display 1" means the same panel in every session. */
static gint compare_heads(const DisplayHead *a, const DisplayHead *b) {
    return g_utf8_collate(a->name, b->name);
}

DisplayState *display_state_new(gboolean wayland) {
    DisplayState *s = g_new0(DisplayState, 1);
    s->wayland = wayland;
    s->heads = g_ptr_array_new_with_free_func(free_head);
    s->stale = g_ptr_array_new_with_free_func(g_free);
    return s;
}

DisplayHead *display_add_head(DisplayState *s, const char *connector, const char *identity) {
    DisplayHead *h = add_head(s, g_strdup(connector), NULL);
    h->identity = g_strdup(identity);
    return h;
}

void display_add_mode(DisplayHead *h, int width, int height, double refresh, gboolean current,
                      gboolean preferred) {
    add_mode(h, g_strdup_printf("%dx%d", width, height), width, height, refresh, current,
             preferred);
}

DisplayState *display_read(gboolean wayland, GError **error) {
    DisplayState *s = display_state_new(wayland);
    if (!(wayland ? read_wayland(s, error) : read_x11(s, error))) {
        display_free(s);
        return NULL;
    }
    if (!s->heads->len) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                            "No connected displays were reported");
        display_free(s);
        return NULL;
    }
    g_ptr_array_sort_values(s->heads, (GCompareFunc)compare_heads);
    display_assign_keys(s);
    if (wayland) {
        g_autofree char *preferred = display_preferred_connector();
        for (guint i = 0; i < s->heads->len; ++i) {
            DisplayHead *h = s->heads->pdata[i];
            h->primary = preferred && g_str_equal(preferred, h->name);
        }
    }
    return s;
}

void display_free(DisplayState *s) {
    if (s) {
        g_ptr_array_unref(s->heads);
        g_ptr_array_unref(s->stale);
        g_free(s);
    }
}

DisplayHead *display_find(DisplayState *s, const char *connector) {
    for (guint i = 0; s && i < s->heads->len; ++i) {
        DisplayHead *h = s->heads->pdata[i];
        if (g_strcmp0(h->name, connector) == 0)
            return h;
    }
    return NULL;
}

static void arg(GPtrArray *a, const char *text) { g_ptr_array_add(a, g_strdup(text)); }

char **display_command(DisplayState *s, DisplayHead *only) {
    GPtrArray *a = g_ptr_array_new();
    arg(a, s->wayland ? "wlr-randr" : "xrandr");
    for (guint i = 0; i < s->heads->len; ++i) {
        DisplayHead *h = s->heads->pdata[i];
        if (only && h != only)
            continue;
        arg(a, "--output");
        arg(a, h->name);
        if (!h->enabled) {
            arg(a, "--off");
            continue;
        }
        if (s->wayland)
            arg(a, "--on");
        if (h->current >= 0 && h->current < (int)h->modes->len) {
            DisplayMode *m = h->modes->pdata[h->current];
            char hz[G_ASCII_DTOSTR_BUF_SIZE];
            g_ascii_formatd(hz, sizeof(hz), "%.6f", m->refresh);
            arg(a, "--mode");
            if (s->wayland && m->refresh > 0)
                g_ptr_array_add(a, g_strdup_printf("%s@%sHz", m->name, hz));
            else
                arg(a, m->name);
            if (!s->wayland && m->refresh > 0) {
                arg(a, "--rate");
                arg(a, hz);
            }
        } else
            arg(a, s->wayland ? "--preferred" : "--auto");
        arg(a, "--pos");
        g_ptr_array_add(a, g_strdup_printf(s->wayland ? "%d,%d" : "%dx%d", h->x, h->y));
        arg(a, s->wayland ? "--transform" : "--rotate");
        arg(a, s->wayland ? wl_rotations[h->rotation] : x_rotations[h->rotation % 4]);
        if (s->wayland) {
            char value[G_ASCII_DTOSTR_BUF_SIZE];
            arg(a, "--scale");
            arg(a, g_ascii_dtostr(value, sizeof(value), h->scale));
        } else if (h->primary)
            arg(a, "--primary");
    }
    for (guint i = 0; !only && i < s->stale->len; ++i) {
        arg(a, "--output");
        arg(a, s->stale->pdata[i]);
        arg(a, "--off");
    }
    g_ptr_array_add(a, NULL);
    return (char **)g_ptr_array_free(a, FALSE);
}

gboolean display_run(char **argv, gboolean dry, GError **error) {
    g_auto(GStrv) args = g_new0(char *, g_strv_length(argv) + 2);
    guint n = 0;
    args[n++] = g_strdup(argv[0]);
    if (dry)
        args[n++] = g_strdup("--dryrun");
    for (guint j = 1; argv[j]; ++j)
        args[n++] = g_strdup(argv[j]);
    int status;
    g_autofree char *message = NULL;
    if (!g_spawn_sync(NULL, args, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL, NULL,
                      NULL, NULL, &message, &status, error))
        return FALSE;
    if (g_spawn_check_wait_status(status, NULL))
        return TRUE;
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                        message && *message ? g_strstrip(message)
                                            : "The display server rejected this layout");
    return FALSE;
}

void display_head_size(DisplayHead *h, int *width, int *height) {
    int index = h->current < 0 ? 0 : h->current;
    DisplayMode *m = index < (int)h->modes->len ? h->modes->pdata[index] : NULL;
    double scale = MAX(0.25, h->scale);
    int w = m ? (int)lround(m->width / scale) : 800, t = m ? (int)lround(m->height / scale) : 600;
    *width = h->rotation % 2 ? t : w;
    *height = h->rotation % 2 ? w : t;
}

int display_mode_for(DisplayHead *h, int width, int height, double refresh) {
    int best = -1;
    for (guint i = 0; i < h->modes->len; ++i) {
        DisplayMode *m = h->modes->pdata[i];
        if (m->width != width || m->height != height)
            continue;
        if (best < 0)
            best = (int)i;
        else {
            DisplayMode *b = h->modes->pdata[best];
            gboolean closer = refresh > 0 ? fabs(m->refresh - refresh) < fabs(b->refresh - refresh)
                                          : m->refresh > b->refresh;
            if (closer)
                best = (int)i;
        }
    }
    return best;
}

static int preferred_mode(DisplayHead *h) {
    for (guint i = 0; i < h->modes->len; ++i)
        if (((DisplayMode *)h->modes->pdata[i])->preferred)
            return (int)i;
    return h->modes->len ? 0 : -1;
}

static gint larger(gconstpointer a, gconstpointer b) {
    const DisplaySize *x = a, *y = b;
    long ax = (long)x->width * x->height, by = (long)y->width * y->height;
    return ax < by ? 1 : ax > by ? -1 : y->width - x->width;
}

GArray *display_common_sizes(DisplayState *s) {
    GArray *sizes = g_array_new(FALSE, FALSE, sizeof(DisplaySize));
    if (!s->heads->len)
        return sizes;
    DisplayHead *first = s->heads->pdata[0];
    for (guint i = 0; i < first->modes->len; ++i) {
        DisplayMode *m = first->modes->pdata[i];
        gboolean everywhere = TRUE, seen = FALSE;
        for (guint j = 0; j < sizes->len; ++j) {
            DisplaySize *z = &g_array_index(sizes, DisplaySize, j);
            seen |= z->width == m->width && z->height == m->height;
        }
        for (guint j = 1; !seen && everywhere && j < s->heads->len; ++j)
            everywhere = display_mode_for(s->heads->pdata[j], m->width, m->height, 0) >= 0;
        if (!seen && everywhere)
            g_array_append_val(sizes, ((DisplaySize){m->width, m->height}));
    }
    g_array_sort(sizes, larger);
    return sizes;
}

gboolean display_mirror_size(DisplayState *s, int *width, int *height) {
    g_autoptr(GArray) sizes = display_common_sizes(s);
    for (guint i = 0; i < sizes->len; ++i) {
        DisplaySize *z = &g_array_index(sizes, DisplaySize, i);
        gboolean fits = TRUE;
        for (guint j = 0; fits && j < s->heads->len; ++j) {
            DisplayHead *h = s->heads->pdata[j];
            int p = preferred_mode(h);
            DisplayMode *m = p >= 0 ? h->modes->pdata[p] : NULL;
            fits = !m || (z->width <= m->width && z->height <= m->height);
        }
        /* The largest size no panel has to upscale beyond its native mode. */
        if (fits || i + 1 == sizes->len) {
            *width = z->width;
            *height = z->height;
            return TRUE;
        }
    }
    return FALSE;
}

gboolean display_is_mirrored(DisplayState *s) {
    DisplayHead *first = NULL;
    int fw = 0, fh = 0, enabled = 0;
    for (guint i = 0; i < s->heads->len; ++i) {
        DisplayHead *h = s->heads->pdata[i];
        if (!h->enabled)
            continue;
        int w, t;
        display_head_size(h, &w, &t);
        if (!first) {
            first = h;
            fw = w;
            fh = t;
        } else if (h->x != first->x || h->y != first->y || w != fw || t != fh)
            return FALSE;
        ++enabled;
    }
    return enabled > 1;
}

gboolean display_mirror(DisplayState *s, int width, int height) {
    for (guint i = 0; i < s->heads->len; ++i)
        if (display_mode_for(s->heads->pdata[i], width, height, 0) < 0)
            return FALSE;
    for (guint i = 0; i < s->heads->len; ++i) {
        DisplayHead *h = s->heads->pdata[i];
        h->enabled = TRUE;
        h->current = display_mode_for(h, width, height, 0);
        h->x = h->y = 0;
        h->rotation = 0;
        h->scale = 1;
    }
    return TRUE;
}

void display_extend(DisplayState *s) {
    int x = 0;
    for (guint i = 0; i < s->heads->len; ++i) {
        DisplayHead *h = s->heads->pdata[i];
        if (!h->enabled)
            continue;
        int w, t;
        display_head_size(h, &w, &t);
        h->x = x;
        h->y = 0;
        x += w;
    }
}

char *display_connected(DisplayState *s) {
    g_autoptr(GPtrArray) names = g_ptr_array_new();
    for (guint i = 0; i < s->heads->len; ++i)
        g_ptr_array_add(names, ((DisplayHead *)s->heads->pdata[i])->name);
    g_ptr_array_sort_values(names, (GCompareFunc)g_strcmp0);
    g_ptr_array_add(names, NULL);
    return g_strjoinv("\n", (char **)names->pdata);
}

char **display_revalidate(char **command, DisplayState *now) {
    GPtrArray *a = g_ptr_array_new();
    arg(a, command[0]);
    gboolean any = FALSE;
    g_autoptr(GHashTable) named = g_hash_table_new(g_str_hash, g_str_equal);
    for (guint i = 1; command[i];) {
        if (!g_str_equal(command[i], "--output") || !command[i + 1]) {
            ++i;
            continue;
        }
        const char *name = command[i + 1];
        guint end = i + 2;
        gboolean off = FALSE;
        while (command[end] && !g_str_equal(command[end], "--output"))
            off |= g_str_equal(command[end++], "--off");
        if (display_find(now, name)) {
            g_hash_table_add(named, (gpointer)name);
            any |= !off;
            for (guint j = i; j < end; ++j)
                arg(a, command[j]);
        }
        i = end;
    }
    for (guint i = 0; i < now->stale->len; ++i) {
        if (g_hash_table_contains(named, now->stale->pdata[i]))
            continue;
        arg(a, "--output");
        arg(a, now->stale->pdata[i]);
        arg(a, "--off");
    }
    if (!any) {
        /* Nothing that was enabled before is still connected: light up whatever is. */
        DisplayHead *h = now->heads->pdata[0];
        arg(a, "--output");
        arg(a, h->name);
        if (now->wayland) {
            arg(a, "--on");
            arg(a, "--preferred");
            arg(a, "--pos");
            arg(a, "0,0");
        } else {
            arg(a, "--auto");
            arg(a, "--pos");
            arg(a, "0x0");
        }
    }
    g_ptr_array_add(a, NULL);
    return (char **)g_ptr_array_free(a, FALSE);
}

static GSettings *desktop_settings(void) {
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    g_autoptr(GSettingsSchema) schema =
        source ? g_settings_schema_source_lookup(source, "org.stillo.desktop", TRUE) : NULL;
    if (!schema || !g_settings_schema_has_key(schema, "preferred-display"))
        return NULL;
    return g_settings_new_full(schema, NULL, NULL);
}

char *display_preferred_connector(void) {
    g_autoptr(GSettings) settings = desktop_settings();
    char *value = settings ? g_settings_get_string(settings, "preferred-display") : NULL;
    if (value && !*value)
        g_clear_pointer(&value, g_free);
    return value;
}

void display_set_preferred_connector(const char *connector) {
    g_autoptr(GSettings) settings = desktop_settings();
    if (!settings)
        return;
    g_autofree char *old = g_settings_get_string(settings, "preferred-display");
    if (g_strcmp0(old, connector ? connector : "") != 0) {
        g_settings_set_string(settings, "preferred-display", connector ? connector : "");
        g_settings_sync();
    }
}

double display_interface_scale(void) {
    g_autoptr(GSettings) settings = desktop_settings();
    g_autoptr(GSettingsSchema) schema = NULL;
    if (settings)
        g_object_get(settings, "settings-schema", &schema, NULL);
    if (!schema || !g_settings_schema_has_key(schema, "interface-scale"))
        return 0; /* An older installed schema: the Xorg scale is unavailable. */
    return g_settings_get_double(settings, "interface-scale");
}

void display_set_interface_scale(double scale) {
    g_autoptr(GSettings) settings = desktop_settings();
    if (settings && display_interface_scale() > 0) {
        g_settings_set_double(settings, "interface-scale", scale);
        g_settings_sync();
    }
}

char *display_guard_path(void) {
    return g_build_filename(g_get_user_runtime_dir(), "stillo-displays-guard", NULL);
}

gboolean display_guard_active(void) {
    g_autofree char *path = display_guard_path(), *text = NULL;
    if (!g_file_get_contents(path, &text, NULL, NULL))
        return FALSE;
    gint64 pid = g_ascii_strtoll(text, NULL, 10);
    return pid > 0 && kill((pid_t)pid, 0) == 0;
}

static char *profile_dir(void) {
    return g_build_filename(g_get_user_config_dir(), "stillo", "displays", NULL);
}

char *display_profile_path(DisplayState *s) {
    g_autoptr(GPtrArray) keys = g_ptr_array_new();
    for (guint i = 0; i < s->heads->len; ++i)
        g_ptr_array_add(keys, ((DisplayHead *)s->heads->pdata[i])->key);
    g_ptr_array_sort_values(keys, (GCompareFunc)g_strcmp0);
    g_ptr_array_add(keys, NULL);
    g_autofree char *joined = g_strjoinv("\n", (char **)keys->pdata);
    g_autofree char *hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, joined, -1);
    g_autofree char *file = g_strdup_printf("%s-v2-%s.ini", s->wayland ? "wayland" : "x11", hash);
    g_autofree char *dir = profile_dir();
    return g_build_filename(dir, file, NULL);
}

/* Profiles written before identities were recorded, keyed by connector and description. */
static char *legacy_profile_path(DisplayState *s) {
    GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
    for (guint i = 0; i < s->heads->len; ++i) {
        DisplayHead *h = s->heads->pdata[i];
        const char *description = s->wayland && h->description ? h->description : "";
        g_ptr_array_add(names, g_strdup_printf("%s|%s", h->name, description));
    }
    g_ptr_array_sort_values(names, (GCompareFunc)g_strcmp0);
    g_ptr_array_add(names, NULL);
    g_autofree char *joined = g_strjoinv("\n", (char **)names->pdata);
    g_ptr_array_free(names, TRUE);
    g_autofree char *hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, joined, -1);
    g_autofree char *file = g_strdup_printf("%s-%s.ini", s->wayland ? "wayland" : "x11", hash);
    g_autofree char *dir = profile_dir();
    return g_build_filename(dir, file, NULL);
}

gboolean display_save(DisplayState *s, GError **error) {
    g_autofree char *path = display_profile_path(s);
    g_autofree char *dir = g_path_get_dirname(path);
    if (g_mkdir_with_parents(dir, 0700) < 0) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                            "Cannot create the display profile directory");
        return FALSE;
    }
    g_autoptr(GKeyFile) f = g_key_file_new();
    g_key_file_set_integer(f, "Profile", "Version", 2);
    g_key_file_set_boolean(f, "Profile", "Mirror", display_is_mirrored(s));
    for (guint i = 0; i < s->heads->len; ++i) {
        DisplayHead *h = s->heads->pdata[i];
        g_autofree char *group = g_strdup_printf("Display %s", h->key);
        if (h->primary)
            g_key_file_set_string(f, "Profile", "Primary", h->key);
        g_key_file_set_string(f, group, "Connector", h->name);
        if (h->description)
            g_key_file_set_string(f, group, "Description", h->description);
        g_key_file_set_boolean(f, group, "Enabled", h->enabled);
        if (h->current >= 0 && h->current < (int)h->modes->len) {
            DisplayMode *m = h->modes->pdata[h->current];
            g_key_file_set_integer(f, group, "Width", m->width);
            g_key_file_set_integer(f, group, "Height", m->height);
            g_key_file_set_double(f, group, "Refresh", m->refresh);
        }
        g_key_file_set_integer(f, group, "X", h->x);
        g_key_file_set_integer(f, group, "Y", h->y);
        g_key_file_set_integer(f, group, "Rotation", h->rotation);
        g_key_file_set_double(f, group, "Scale", h->scale);
    }
    return g_key_file_save_to_file(f, path, error);
}

static char *group_for(GKeyFile *f, DisplayState *s, DisplayHead *h) {
    g_autofree char *group = g_strdup_printf("Display %s", h->key);
    if (g_key_file_has_group(f, group) || h->identity)
        return g_key_file_has_group(f, group) ? g_steal_pointer(&group) : NULL;
    /* A panel that reports no identity (e.g. EDID unavailable) takes its connector's saved
     * settings, unless that entry belongs to a panel that is still connected elsewhere. */
    g_auto(GStrv) groups = g_key_file_get_groups(f, NULL);
    for (char **g = groups; *g; ++g) {
        if (!g_str_has_prefix(*g, "Display "))
            continue;
        g_autofree char *connector = g_key_file_get_string(f, *g, "Connector", NULL);
        if (g_strcmp0(connector, h->name) != 0)
            continue;
        gboolean claimed = FALSE;
        for (guint i = 0; i < s->heads->len; ++i)
            claimed |= g_str_equal(*g + 8, ((DisplayHead *)s->heads->pdata[i])->key);
        if (!claimed)
            return g_strdup(*g);
    }
    return NULL;
}

/* True when every connected head has its own saved entry, by identity or by connector. */
static gboolean profile_fits(GKeyFile *f, DisplayState *s) {
    gsize groups = 0;
    g_auto(GStrv) names = g_key_file_get_groups(f, NULL);
    for (char **g = names; *g; ++g)
        groups += g_str_has_prefix(*g, "Display ");
    if (groups != s->heads->len)
        return FALSE;
    g_autoptr(GHashTable) used = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    for (guint i = 0; i < s->heads->len; ++i) {
        char *group = group_for(f, s, s->heads->pdata[i]);
        if (!group || g_hash_table_contains(used, group)) {
            g_free(group);
            return FALSE;
        }
        g_hash_table_add(used, group);
    }
    return TRUE;
}

/* The exact profile for these identities, or else the most recently saved profile
 * whose displays all match by identity or connector. A panel can lose its identity,
 * for example when a dock or KVM switch stops passing EDID through. */
static gboolean load_profile(GKeyFile *f, DisplayState *s) {
    g_autofree char *path = display_profile_path(s);
    if (g_key_file_load_from_file(f, path, G_KEY_FILE_NONE, NULL))
        return TRUE;
    g_autofree char *dir = profile_dir();
    g_autoptr(GDir) listing = g_dir_open(dir, 0, NULL);
    const char *name;
    g_autofree char *prefix = g_strdup_printf("%s-v2-", s->wayland ? "wayland" : "x11");
    g_autofree char *best = NULL;
    gint64 newest = G_MININT64;
    while (listing && (name = g_dir_read_name(listing))) {
        if (!g_str_has_prefix(name, prefix) || !g_str_has_suffix(name, ".ini"))
            continue;
        g_autofree char *candidate = g_build_filename(dir, name, NULL);
        g_autoptr(GKeyFile) k = g_key_file_new();
        GStatBuf st;
        if (!g_key_file_load_from_file(k, candidate, G_KEY_FILE_NONE, NULL) ||
            !profile_fits(k, s) || g_stat(candidate, &st) != 0)
            continue;
        if ((gint64)st.st_mtime > newest) {
            newest = st.st_mtime;
            g_free(best);
            best = g_steal_pointer(&candidate);
        }
    }
    return best && g_key_file_load_from_file(f, best, G_KEY_FILE_NONE, NULL);
}

gboolean display_restore_state(DisplayState *s, gboolean *found, GError **error) {
    *found = FALSE;
    g_autoptr(GKeyFile) f = g_key_file_new();
    if (!load_profile(f, s)) {
        g_autofree char *legacy = legacy_profile_path(s);
        if (!g_key_file_load_from_file(f, legacy, G_KEY_FILE_NONE, NULL))
            return TRUE;
        g_auto(GStrv) args = g_key_file_get_string_list(f, "Layout", "Arguments", NULL, NULL);
        if (!args || !*args)
            return TRUE;
        *found = TRUE;
        g_auto(GStrv) command = g_new0(char *, g_strv_length(args) + 2);
        command[0] = g_strdup(s->wayland ? "wlr-randr" : "xrandr");
        for (guint i = 0; args[i]; ++i)
            command[i + 1] = g_strdup(args[i]);
        g_auto(GStrv) valid = display_revalidate(command, s);
        return display_run(valid, TRUE, error) && display_run(valid, FALSE, error);
    }
    *found = TRUE;
    g_autofree char *primary = g_key_file_get_string(f, "Profile", "Primary", NULL);
    gboolean any = FALSE;
    for (guint i = 0; i < s->heads->len; ++i) {
        DisplayHead *h = s->heads->pdata[i];
        g_autofree char *group = group_for(f, s, h);
        h->primary = primary && group && g_str_equal(group + 8, primary);
        if (!group)
            continue;
        h->enabled = g_key_file_get_boolean(f, group, "Enabled", NULL);
        int width = g_key_file_get_integer(f, group, "Width", NULL);
        int height = g_key_file_get_integer(f, group, "Height", NULL);
        double refresh = g_key_file_get_double(f, group, "Refresh", NULL);
        int mode = display_mode_for(h, width, height, refresh);
        /* A mode the panel no longer offers falls back to its preferred mode. */
        h->current = mode >= 0 ? mode : preferred_mode(h);
        h->x = CLAMP(g_key_file_get_integer(f, group, "X", NULL), -65535, 65535);
        h->y = CLAMP(g_key_file_get_integer(f, group, "Y", NULL), -65535, 65535);
        h->rotation = CLAMP(g_key_file_get_integer(f, group, "Rotation", NULL), 0,
                            s->wayland ? 7 : 3);
        double scale = g_key_file_get_double(f, group, "Scale", NULL);
        h->scale = s->wayland && isfinite(scale) && scale >= 0.25 && scale <= 8 ? scale : 1;
        any |= h->enabled;
    }
    if (!any)
        ((DisplayHead *)s->heads->pdata[0])->enabled = TRUE;
    gboolean has_primary = FALSE;
    for (guint i = 0; i < s->heads->len; ++i) {
        DisplayHead *h = s->heads->pdata[i];
        h->primary &= h->enabled;
        if (h->primary) {
            has_primary = TRUE;
            display_set_preferred_connector(h->name);
        }
    }
    if (!has_primary && primary)
        display_set_preferred_connector(NULL);
    g_auto(GStrv) command = display_command(s, NULL);
    return display_run(command, TRUE, error) && display_run(command, FALSE, error);
}

int display_restore(gboolean wayland) {
    g_autofree char *dir = profile_dir();
    if (!g_file_test(dir, G_FILE_TEST_IS_DIR))
        return 0;
    DisplayState *s = display_read(wayland, NULL);
    if (!s)
        return 1;
    gboolean found;
    g_autoptr(GError) error = NULL;
    gboolean ok = display_restore_state(s, &found, &error);
    if (!ok)
        g_printerr("stillo-displays: %s\n", error ? error->message : "restore failed");
    display_free(s);
    return ok ? 0 : 1;
}

int display_hotplug_open(void) {
    int fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT);
    if (fd < 0)
        return -1;
    struct sockaddr_nl address = {.nl_family = AF_NETLINK, .nl_pid = 0, .nl_groups = 1};
    if (bind(fd, (struct sockaddr *)&address, sizeof(address)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

gboolean display_hotplug_drain(int fd) {
    gboolean drm = FALSE;
    char buffer[8192];
    ssize_t n;
    while ((n = recv(fd, buffer, sizeof(buffer) - 1, 0)) > 0) {
        buffer[n] = '\0';
        /* The kernel's uevent is a sequence of NUL-separated KEY=value strings. */
        for (char *p = buffer; p < buffer + n; p += strlen(p) + 1)
            drm |= g_str_equal(p, "SUBSYSTEM=drm");
    }
    return drm;
}

void display_probe_x11(void) {
    Display *dpy = XOpenDisplay(NULL);
    if (!dpy)
        return;
    /* Unlike the "current" query, this makes the server re-detect its connectors. */
    XRRScreenResources *r = XRRGetScreenResources(dpy, DefaultRootWindow(dpy));
    if (r)
        XRRFreeScreenResources(r);
    XCloseDisplay(dpy);
}
