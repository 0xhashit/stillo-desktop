#include "dynamic.h"

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <glib/gstdio.h>
#include <math.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#ifdef HAVE_LIBHEIF
#include <libheif/heif.h>
#endif

enum { DAY = 86400 };

typedef struct {
    char *from, *to; /* to is NULL for a picture that holds */
    double start, length;
} Segment;

struct FgDynamic {
    gint refs;
    GPtrArray *segments, *files;
    double offset, period; /* the cycle starts offset seconds after local midnight and lasts period seconds */
    gboolean daily;
    gint64 start_unix; /* a slideshow cycles from this moment */
    char *light, *dark;
};

static void segment_free(gpointer data) {
    Segment *s = data;
    g_free(s->from);
    g_free(s->to);
    g_free(s);
}

static FgDynamic *dynamic_new(void) {
    FgDynamic *d = g_new0(FgDynamic, 1);
    d->refs = 1;
    d->segments = g_ptr_array_new_with_free_func(segment_free);
    d->files = g_ptr_array_new_with_free_func(g_free);
    d->daily = TRUE;
    d->period = DAY;
    return d;
}

FgDynamic *fg_dynamic_ref(FgDynamic *d) {
    if (d) g_atomic_int_inc(&d->refs);
    return d;
}

void fg_dynamic_unref(FgDynamic *d) {
    if (!d || !g_atomic_int_dec_and_test(&d->refs)) return;
    g_ptr_array_unref(d->segments);
    g_ptr_array_unref(d->files);
    g_free(d->light);
    g_free(d->dark);
    g_free(d);
}

const GPtrArray *fg_dynamic_files(FgDynamic *d) {
    return d->files;
}

gboolean fg_dynamic_daily(FgDynamic *d) {
    return d->daily;
}

static void note_file(FgDynamic *d, const char *file) {
    for (guint i = 0; i < d->files->len; i++)
        if (g_str_equal(g_ptr_array_index(d->files, i), file)) return;
    g_ptr_array_add(d->files, g_strdup(file));
}

static void add_segment(FgDynamic *d, const char *from, const char *to, double length) {
    Segment *s = g_new0(Segment, 1);
    s->from = g_strdup(from);
    s->to = g_strdup(to);
    s->length = MAX(0, length);
    if (d->segments->len) {
        Segment *last = g_ptr_array_index(d->segments, d->segments->len - 1);
        s->start = last->start + last->length;
    }
    g_ptr_array_add(d->segments, s);
    note_file(d, from);
    if (to) note_file(d, to);
}

static void frame_in_cycle(FgDynamic *d, double elapsed, FgDynamicFrame *frame) {
    frame->from = frame->to = NULL;
    frame->blend = 0;
    if (!d->segments->len) return;
    double total = d->period > 0 ? d->period : DAY;
    elapsed = fmod(elapsed, total);
    if (elapsed < 0) elapsed += total;
    Segment *s = NULL;
    for (guint i = 0; i < d->segments->len; i++) {
        s = g_ptr_array_index(d->segments, i);
        if (elapsed < s->start + s->length) break;
    }
    frame->from = s->from;
    if (s->to && s->length > 0) {
        frame->blend = CLAMP((elapsed - s->start) / s->length, 0, 1);
        frame->to = s->to;
        if (frame->blend >= 1) {
            frame->from = s->to;
            frame->to = NULL;
            frame->blend = 0;
        }
    }
}

void fg_dynamic_at(FgDynamic *d, double day_seconds, FgDynamicFrame *frame) {
    if (d->daily) {
        frame_in_cycle(d, day_seconds - d->offset, frame);
    } else {
        double now = g_get_real_time() / 1e6;
        frame_in_cycle(d, now - (double)d->start_unix, frame);
    }
}

static const char *settled(FgDynamic *d, double day_seconds) {
    FgDynamicFrame f;
    frame_in_cycle(d, d->daily ? day_seconds - d->offset : day_seconds, &f);
    return f.to && f.blend >= 0.5 ? f.to : f.from;
}

const char *fg_dynamic_appearance(FgDynamic *d, gboolean dark) {
    if (dark && d->dark) return d->dark;
    if (!dark && d->light) return d->light;
    return settled(d, dark ? 0 : DAY / 2);
}

/* ---- GNOME time-based XML ---- */

typedef struct {
    FgDynamic *d;
    char *dir;
    GString *text;
    GPtrArray *stack; /* element names */
    int year, month, day, hour, minute;
    double second, duration;
    char *file, *from, *to;
    gboolean root_ok, any;
} XmlParse;

static char *xml_path(XmlParse *p, const char *text) {
    g_autofree char *trimmed = g_strstrip(g_strdup(text));
    if (!*trimmed) return NULL;
    if (g_str_has_prefix(trimmed, "file://")) return g_filename_from_uri(trimmed, NULL, NULL);
    if (g_path_is_absolute(trimmed)) return g_steal_pointer(&trimmed);
    return g_build_filename(p->dir, trimmed, NULL);
}

static const char *xml_parent(XmlParse *p) {
    return p->stack->len >= 2 ? g_ptr_array_index(p->stack, p->stack->len - 2) : "";
}

static void xml_start(GMarkupParseContext *context, const char *name, const char **attr_names, const char **attr_values,
                      gpointer data, GError **error) {
    (void)context; (void)attr_names; (void)attr_values;
    XmlParse *p = data;
    if (p->stack->len == 0 && !g_str_equal(name, "background")) {
        g_set_error(error, G_MARKUP_ERROR, G_MARKUP_ERROR_INVALID_CONTENT, "not a background description");
        return;
    }
    p->root_ok = TRUE;
    g_ptr_array_add(p->stack, g_strdup(name));
    g_string_truncate(p->text, 0);
    if (g_str_equal(name, "static") || g_str_equal(name, "transition")) {
        p->duration = 0;
        g_clear_pointer(&p->file, g_free);
        g_clear_pointer(&p->from, g_free);
        g_clear_pointer(&p->to, g_free);
    }
}

static void xml_text(GMarkupParseContext *context, const char *text, gsize len, gpointer data, GError **error) {
    (void)context; (void)error;
    g_string_append_len(((XmlParse *)data)->text, text, len);
}

static void xml_end(GMarkupParseContext *context, const char *name, gpointer data, GError **error) {
    (void)context; (void)error;
    XmlParse *p = data;
    const char *parent = xml_parent(p);
    const char *text = p->text->str;
    if (g_str_equal(parent, "starttime")) {
        int v = atoi(text);
        if (g_str_equal(name, "year")) p->year = v;
        else if (g_str_equal(name, "month")) p->month = v;
        else if (g_str_equal(name, "day")) p->day = v;
        else if (g_str_equal(name, "hour")) p->hour = v;
        else if (g_str_equal(name, "minute")) p->minute = v;
        else if (g_str_equal(name, "second")) p->second = g_ascii_strtod(text, NULL);
    } else if (g_str_equal(name, "duration")) {
        p->duration = g_ascii_strtod(text, NULL);
    } else if (g_str_equal(name, "file") || (g_str_equal(name, "size") && g_str_equal(parent, "file"))) {
        /* <file> holds a path, or <size> children with one path each: take the first. */
        g_autofree char *path = xml_path(p, text);
        if (path && !p->file) p->file = g_steal_pointer(&path);
    } else if (g_str_equal(name, "from")) {
        g_free(p->from);
        p->from = xml_path(p, text);
    } else if (g_str_equal(name, "to")) {
        g_free(p->to);
        p->to = xml_path(p, text);
    } else if (g_str_equal(name, "static") && p->file) {
        add_segment(p->d, p->file, NULL, p->duration);
        p->any = TRUE;
    } else if (g_str_equal(name, "transition") && p->from && p->to) {
        add_segment(p->d, p->from, p->to, p->duration);
        p->any = TRUE;
    }
    g_string_truncate(p->text, 0);
    if (p->stack->len) g_ptr_array_remove_index(p->stack, p->stack->len - 1);
}

static FgDynamic *load_xml(const char *path, GError **error) {
    g_autofree char *contents = NULL;
    gsize length = 0;
    if (!g_file_get_contents(path, &contents, &length, error)) return NULL;
    /* Cheap rejection of every other kind of XML before parsing. */
    if (!strstr(contents, "<background")) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "%s is not a background description", path);
        return NULL;
    }
    XmlParse p = {0};
    p.d = dynamic_new();
    p.dir = g_path_get_dirname(path);
    p.text = g_string_new(NULL);
    p.stack = g_ptr_array_new_with_free_func(g_free);
    p.year = 2000;
    p.month = p.day = 1;
    GMarkupParser parser = {xml_start, xml_end, xml_text, NULL, NULL};
    GMarkupParseContext *context = g_markup_parse_context_new(&parser, 0, &p, NULL);
    gboolean ok = g_markup_parse_context_parse(context, contents, length, error) &&
                  g_markup_parse_context_end_parse(context, error);
    g_markup_parse_context_free(context);
    FgDynamic *d = p.d;
    if (ok && !p.any) {
        ok = FALSE;
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "%s lists no pictures", path);
    }
    if (ok) {
        double total = 0;
        for (guint i = 0; i < d->segments->len; i++) total += ((Segment *)g_ptr_array_index(d->segments, i))->length;
        d->period = total > 0 ? total : DAY;
        d->daily = fabs(d->period - DAY) < 1;
        d->offset = p.hour * 3600 + p.minute * 60 + p.second;
        g_autoptr(GDateTime) start = g_date_time_new_local(p.year, MAX(1, p.month), MAX(1, p.day), p.hour, p.minute, p.second);
        d->start_unix = start ? g_date_time_to_unix(start) : 0;
    }
    g_free(p.dir);
    g_string_free(p.text, TRUE);
    g_ptr_array_unref(p.stack);
    g_free(p.file);
    g_free(p.from);
    g_free(p.to);
    if (!ok) {
        fg_dynamic_unref(d);
        return NULL;
    }
    return d;
}

/* ---- Sets built from pictures at times of the standard day (the decoded .heic sets) ---- */

typedef struct {
    double time;
    const char *file;
} Key;

static int key_order(gconstpointer a, gconstpointer b) {
    double x = ((const Key *)a)->time, y = ((const Key *)b)->time;
    return x < y ? -1 : x > y;
}

/* Each picture holds from its time, then fades into the next one over the last part of the gap (at most an
 * hour), so that the last picture of the evening is still fully shown when the next one begins to take over. */
static void build_from_keys(FgDynamic *d, GArray *keys) {
    g_array_sort(keys, key_order);
    if (keys->len == 0) return;
    Key *first = &g_array_index(keys, Key, 0);
    d->offset = first->time;
    if (keys->len == 1) {
        add_segment(d, first->file, NULL, DAY);
        return;
    }
    for (guint i = 0; i < keys->len; i++) {
        Key *k = &g_array_index(keys, Key, i), *next = &g_array_index(keys, Key, (i + 1) % keys->len);
        double gap = next->time - k->time;
        if (i + 1 == keys->len) gap += DAY;
        if (gap <= 0) continue;
        double fade = g_str_equal(k->file, next->file) ? 0 : MIN(gap * 0.5, 3600);
        add_segment(d, k->file, NULL, gap - fade);
        if (fade > 0) add_segment(d, k->file, next->file, fade);
    }
}

/* Where a sun at altitude/azimuth stands on the standard day: an equinox at 45 degrees north, so that its
 * sunrise is at 06:00 and its sunset at 18:00. */
static double standard_time_of_sun(double altitude, double azimuth) {
    double lat = 45 * G_PI / 180;
    double c = sin(altitude * G_PI / 180) / cos(lat);
    double hour_angle = acos(CLAMP(c, -1, 1)) * 180 / G_PI; /* degrees from noon */
    gboolean morning = fmod(azimuth + 360, 360) < 180;
    double t = DAY / 2.0 + (morning ? -1 : 1) * hour_angle / 15 * 3600;
    return fmod(t + DAY, DAY);
}

static char *cache_dir_for(const char *path) {
    GStatBuf st;
    if (g_stat(path, &st) != 0) return NULL;
    g_autofree char *key = g_strdup_printf("%s\n%lld\n%lld", path, (long long)st.st_size, (long long)st.st_mtime);
    g_autofree char *hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, key, -1);
    hash[24] = '\0';
    return g_build_filename(g_get_user_cache_dir(), "stillo", "dynamic", hash, NULL);
}

static gboolean is_heic(const char *path) {
    g_autofree char *lower = g_ascii_strdown(path, -1);
    return g_str_has_suffix(lower, ".heic") || g_str_has_suffix(lower, ".heif");
}

static FgDynamic *load_manifest(const char *dir, GError **error) {
    g_autofree char *file = g_build_filename(dir, "set.ini", NULL);
    g_autoptr(GKeyFile) kf = g_key_file_new();
    if (!g_key_file_load_from_file(kf, file, G_KEY_FILE_NONE, error)) return NULL;
    gsize n = 0, nt = 0;
    g_auto(GStrv) frames = g_key_file_get_string_list(kf, "Set", "Frames", &n, NULL);
    g_autofree double *times = g_key_file_get_double_list(kf, "Set", "Times", &nt, NULL);
    if (!frames || n == 0) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "%s lists no pictures", file);
        return NULL;
    }
    g_autoptr(GPtrArray) paths = g_ptr_array_new_with_free_func(g_free);
    for (gsize i = 0; i < n; i++) g_ptr_array_add(paths, g_build_filename(dir, frames[i], NULL));
    FgDynamic *d = dynamic_new();
    int light = g_key_file_get_integer(kf, "Set", "Light", NULL), dark = g_key_file_get_integer(kf, "Set", "Dark", NULL);
    gboolean has_appearance = g_key_file_has_key(kf, "Set", "Light", NULL) && g_key_file_has_key(kf, "Set", "Dark", NULL);
    if (has_appearance && light >= 0 && dark >= 0 && (gsize)light < n && (gsize)dark < n) {
        d->light = g_strdup(g_ptr_array_index(paths, light));
        d->dark = g_strdup(g_ptr_array_index(paths, dark));
    }
    GArray *keys = g_array_new(FALSE, FALSE, sizeof(Key));
    if (times && nt == n) {
        for (gsize i = 0; i < n; i++) {
            Key k = {fmod(fmod(times[i], DAY) + DAY, DAY), g_ptr_array_index(paths, i)};
            g_array_append_val(keys, k);
        }
    } else if (d->light && d->dark) {
        /* Light and dark only: day from shortly after sunrise to shortly before sunset. */
        Key day = {7 * 3600, d->light}, night = {19 * 3600, d->dark};
        g_array_append_val(keys, day);
        g_array_append_val(keys, night);
    } else {
        Key k = {0, g_ptr_array_index(paths, 0)};
        g_array_append_val(keys, k);
    }
    build_from_keys(d, keys);
    g_array_unref(keys);
    /* Light and dark pictures without times: a light-and-dark set follows the time between them. */
    return d;
}

gboolean fg_dynamic_needs_decoding(const char *path) {
    if (!is_heic(path)) return FALSE;
    g_autofree char *dir = cache_dir_for(path);
    g_autofree char *manifest = dir ? g_build_filename(dir, "set.ini", NULL) : NULL;
    return manifest && !g_file_test(manifest, G_FILE_TEST_IS_REGULAR);
}

/* ---- Apple's binary property lists (the metadata of a macOS dynamic wallpaper) ---- */

typedef struct {
    const guint8 *data;
    gsize size, offsets_at;
    int offset_size, ref_size;
    guint64 count;
} Plist;

static guint64 be(const guint8 *p, int n) {
    guint64 v = 0;
    for (int i = 0; i < n; i++) v = v << 8 | p[i];
    return v;
}

static GVariant *plist_object(Plist *pl, guint64 index, int depth);

static gboolean plist_offset(Plist *pl, guint64 index, gsize *at) {
    if (index >= pl->count) return FALSE;
    gsize where = pl->offsets_at + index * pl->offset_size;
    if (where + pl->offset_size > pl->size) return FALSE;
    *at = be(pl->data + where, pl->offset_size);
    return *at < pl->size;
}

static gboolean plist_length(Plist *pl, gsize *at, guint8 info, guint64 *length) {
    if (info != 0xF) {
        *length = info;
        return TRUE;
    }
    if (*at >= pl->size || (pl->data[*at] >> 4) != 0x1) return FALSE;
    int bytes = 1 << (pl->data[*at] & 0xF);
    if (*at + 1 + bytes > pl->size) return FALSE;
    *length = be(pl->data + *at + 1, bytes);
    *at += 1 + bytes;
    return TRUE;
}

static GVariant *plist_object(Plist *pl, guint64 index, int depth) {
    gsize at;
    if (depth > 16 || !plist_offset(pl, index, &at)) return NULL;
    guint8 marker = pl->data[at++], type = marker >> 4, info = marker & 0xF;
    guint64 n;
    switch (type) {
    case 0x0:
        return info == 0x8 || info == 0x9 ? g_variant_new_boolean(info == 0x9) : NULL;
    case 0x1: {
        int bytes = 1 << info;
        if (bytes > 8 || at + bytes > pl->size) return NULL;
        return g_variant_new_int64((gint64)be(pl->data + at, bytes));
    }
    case 0x2: {
        int bytes = 1 << info;
        if (at + bytes > pl->size) return NULL;
        if (bytes == 4) {
            guint32 bits = (guint32)be(pl->data + at, 4);
            float f;
            memcpy(&f, &bits, 4);
            return g_variant_new_double(f);
        }
        if (bytes == 8) {
            guint64 bits = be(pl->data + at, 8);
            double v;
            memcpy(&v, &bits, 8);
            return g_variant_new_double(v);
        }
        return NULL;
    }
    case 0x5:
        if (!plist_length(pl, &at, info, &n) || at + n > pl->size) return NULL;
        {
            g_autofree char *s = g_strndup((const char *)pl->data + at, n);
            return g_utf8_validate(s, -1, NULL) ? g_variant_new_string(s) : NULL;
        }
    case 0xA:
    case 0xD: {
        if (!plist_length(pl, &at, info, &n)) return NULL;
        guint64 refs = type == 0xD ? n * 2 : n;
        if (n > 4096 || at + refs * pl->ref_size > pl->size) return NULL;
        GVariantBuilder b;
        g_variant_builder_init(&b, type == 0xD ? G_VARIANT_TYPE("a{sv}") : G_VARIANT_TYPE("av"));
        for (guint64 i = 0; i < n; i++) {
            guint64 vref = be(pl->data + at + (type == 0xD ? n + i : i) * pl->ref_size, pl->ref_size);
            GVariant *value = plist_object(pl, vref, depth + 1);
            if (!value) continue;
            if (type == 0xD) {
                GVariant *key = plist_object(pl, be(pl->data + at + i * pl->ref_size, pl->ref_size), depth + 1);
                if (key && g_variant_is_of_type(key, G_VARIANT_TYPE_STRING))
                    g_variant_builder_add(&b, "{sv}", g_variant_get_string(key, NULL), value);
                else
                    g_variant_unref(g_variant_ref_sink(value));
                if (key) g_variant_unref(g_variant_ref_sink(key));
            } else {
                g_variant_builder_add(&b, "v", value);
            }
        }
        return g_variant_builder_end(&b);
    }
    default:
        return NULL;
    }
}

/* A binary property list as a GVariant: dictionaries a{sv}, arrays av, numbers x or d. */
GVariant *fg_plist_parse(const guint8 *data, gsize size);
GVariant *fg_plist_parse(const guint8 *data, gsize size) {
    if (size < 8 + 32 || memcmp(data, "bplist00", 8) != 0) return NULL;
    const guint8 *trailer = data + size - 32;
    Plist pl = {data, size, 0, trailer[6], trailer[7], be(trailer + 8, 8)};
    guint64 top = be(trailer + 16, 8);
    pl.offsets_at = be(trailer + 24, 8);
    if (pl.offset_size < 1 || pl.offset_size > 8 || pl.ref_size < 1 || pl.ref_size > 8 || pl.offsets_at >= size)
        return NULL;
    GVariant *v = plist_object(&pl, top, 0);
    return v ? g_variant_ref_sink(v) : NULL;
}

static gboolean lookup_number(GVariant *dict, const char *key, double *out) {
    g_autoptr(GVariant) v = g_variant_lookup_value(dict, key, NULL);
    if (!v) return FALSE;
    if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT64)) *out = (double)g_variant_get_int64(v);
    else if (g_variant_is_of_type(v, G_VARIANT_TYPE_DOUBLE)) *out = g_variant_get_double(v);
    else return FALSE;
    return TRUE;
}

/* The base64 value of an apple_desktop property in XMP, as an attribute or as an element. */
static GVariant *xmp_property(const char *xmp, const char *name) {
    g_autofree char *attribute = g_strdup_printf("apple_desktop:%s=\"", name);
    g_autofree char *element = g_strdup_printf("<apple_desktop:%s>", name);
    const char *at = strstr(xmp, attribute), *end = NULL;
    if (at) {
        at += strlen(attribute);
        end = strchr(at, '"');
    } else if ((at = strstr(xmp, element))) {
        at += strlen(element);
        end = strchr(at, '<');
    }
    if (!at || !end) return NULL;
    g_autofree char *text = g_strndup(at, end - at);
    gsize size = 0;
    g_autofree guint8 *bytes = g_base64_decode(g_strstrip(text), &size);
    return bytes ? fg_plist_parse(bytes, size) : NULL;
}

/* Times and the light and dark pictures from macOS metadata; time[i] < 0 when picture i has no time. */
void fg_dynamic_apple_layout(const char *xmp, guint count, double *times, int *light, int *dark);
void fg_dynamic_apple_layout(const char *xmp, guint count, double *times, int *light, int *dark) {
    for (guint i = 0; i < count; i++) times[i] = -1;
    *light = *dark = -1;
    g_autoptr(GVariant) solar = xmp ? xmp_property(xmp, "solar") : NULL;
    g_autoptr(GVariant) h24 = xmp ? xmp_property(xmp, "h24") : NULL;
    g_autoptr(GVariant) apr = xmp ? xmp_property(xmp, "apr") : NULL;
    GVariant *with_list = solar ? solar : h24;
    if (with_list) {
        g_autoptr(GVariant) list = g_variant_lookup_value(with_list, solar ? "si" : "ti", G_VARIANT_TYPE("av"));
        for (gsize i = 0; list && i < g_variant_n_children(list); i++) {
            g_autoptr(GVariant) boxed = g_variant_get_child_value(list, i);
            g_autoptr(GVariant) item = g_variant_get_variant(boxed);
            double index = -1, a = 0, z = 0, t = 0;
            if (!g_variant_is_of_type(item, G_VARIANT_TYPE("a{sv}")) || !lookup_number(item, "i", &index)) continue;
            if (index < 0 || index >= count) continue;
            if (solar && lookup_number(item, "a", &a) && lookup_number(item, "z", &z))
                times[(int)index] = standard_time_of_sun(a, z);
            else if (!solar && lookup_number(item, "t", &t))
                times[(int)index] = fmod(t, 1) * DAY;
        }
    }
    GVariant *appearance = NULL;
    g_autoptr(GVariant) ap = with_list ? g_variant_lookup_value(with_list, "ap", G_VARIANT_TYPE("a{sv}")) : NULL;
    appearance = ap ? ap : apr;
    double l, dk;
    if (appearance && lookup_number(appearance, "l", &l) && lookup_number(appearance, "d", &dk) && l >= 0 && dk >= 0 &&
        l < count && dk < count) {
        *light = (int)l;
        *dark = (int)dk;
    }
}

#ifdef HAVE_LIBHEIF
static char *heic_xmp(struct heif_image_handle *handle) {
    int n = heif_image_handle_get_number_of_metadata_blocks(handle, "mime");
    if (n <= 0) return NULL;
    heif_item_id *ids = g_new(heif_item_id, n);
    heif_image_handle_get_list_of_metadata_block_IDs(handle, "mime", ids, n);
    char *found = NULL;
    for (int i = 0; i < n && !found; i++) {
        size_t size = heif_image_handle_get_metadata_size(handle, ids[i]);
        if (size == 0 || size > 16 << 20) continue;
        char *data = g_malloc0(size + 1);
        struct heif_error err = heif_image_handle_get_metadata(handle, ids[i], data);
        if (err.code == heif_error_Ok && strstr(data, "apple_desktop")) found = data;
        else g_free(data);
    }
    g_free(ids);
    return found;
}

static gboolean save_frame(struct heif_image_handle *handle, const char *target, GError **error) {
    struct heif_image *image = NULL;
    struct heif_error err = heif_decode_image(handle, &image, heif_colorspace_RGB, heif_chroma_interleaved_RGB, NULL);
    if (err.code != heif_error_Ok) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "%s", err.message);
        return FALSE;
    }
    int w = heif_image_get_width(image, heif_channel_interleaved), h = heif_image_get_height(image, heif_channel_interleaved);
#if LIBHEIF_NUMERIC_VERSION >= ((1 << 24) | (20 << 16))
    size_t stride = 0;
    const uint8_t *plane = heif_image_get_plane_readonly2(image, heif_channel_interleaved, &stride);
#else
    int stride = 0;
    const uint8_t *plane = heif_image_get_plane_readonly(image, heif_channel_interleaved, &stride);
#endif
    gboolean ok = FALSE;
    if (plane && w > 0 && h > 0) {
        g_autoptr(GdkPixbuf) pixbuf = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, w, h);
        guint8 *pixels = gdk_pixbuf_get_pixels(pixbuf);
        int rowstride = gdk_pixbuf_get_rowstride(pixbuf);
        for (int y = 0; y < h; y++) memcpy(pixels + (gsize)y * rowstride, plane + (gsize)y * stride, (gsize)w * 3);
        ok = gdk_pixbuf_save(pixbuf, target, "jpeg", error, "quality", "92", NULL);
    } else {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "no picture data");
    }
    heif_image_release(image);
    return ok;
}

/* Decode every picture of a .heic into the cache, then describe the set in set.ini. A file that is being
 * decoded elsewhere is decoded again into its own temporary folder; the first one to finish wins. */
static gboolean decode_heic(const char *path, const char *dir, GError **error) {
    struct heif_context *ctx = heif_context_alloc();
    struct heif_error err = heif_context_read_from_file(ctx, path, NULL);
    if (err.code != heif_error_Ok) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "%s: %s", path, err.message);
        heif_context_free(ctx);
        return FALSE;
    }
    int count = heif_context_get_number_of_top_level_images(ctx);
    if (count <= 0 || count > 256) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "%s holds no pictures", path);
        heif_context_free(ctx);
        return FALSE;
    }
    heif_item_id *ids = g_new(heif_item_id, count);
    heif_context_get_list_of_top_level_image_IDs(ctx, ids, count);
    heif_item_id primary_id = 0;
    heif_context_get_primary_image_ID(ctx, &primary_id);
    struct heif_image_handle *primary = NULL;
    heif_context_get_primary_image_handle(ctx, &primary);
    g_autofree char *xmp = primary ? heic_xmp(primary) : NULL;
    if (primary) heif_image_handle_release(primary);
    double *times = g_new(double, count);
    int light, dark;
    fg_dynamic_apple_layout(xmp, count, times, &light, &dark);
    /* A picture without dynamic metadata is shown as a still. */
    gboolean any_time = FALSE;
    for (int i = 0; i < count; i++) any_time |= times[i] >= 0;
    int shown = any_time || light >= 0 ? count : 1;
    int first = 0;
    if (shown == 1)
        for (int i = 0; i < count; i++)
            if (ids[i] == primary_id) first = i;
    g_autofree char *parent = g_path_get_dirname(dir);
    g_mkdir_with_parents(parent, 0700);
    g_autofree char *tmpl = g_build_filename(parent, "decode-XXXXXX", NULL);
    gboolean ok = g_mkdtemp(tmpl) != NULL;
    if (!ok) g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Cannot create %s", tmpl);
    g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
    GString *time_list = g_string_new(NULL);
    for (int i = first; ok && i < first + shown; i++) {
        struct heif_image_handle *handle = NULL;
        err = heif_context_get_image_handle(ctx, ids[i], &handle);
        if (err.code != heif_error_Ok) {
            g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "%s", err.message);
            ok = FALSE;
            break;
        }
        char *name = g_strdup_printf("frame-%03d.jpg", i);
        g_autofree char *target = g_build_filename(tmpl, name, NULL);
        ok = save_frame(handle, target, error);
        heif_image_handle_release(handle);
        g_ptr_array_add(names, name);
        char number[G_ASCII_DTOSTR_BUF_SIZE];
        if (times[i] >= 0) g_string_append_printf(time_list, "%s;", g_ascii_dtostr(number, sizeof number, times[i]));
    }
    if (ok) {
        g_autoptr(GKeyFile) kf = g_key_file_new();
        g_key_file_set_string(kf, "Set", "Source", path);
        g_ptr_array_add(names, NULL);
        g_key_file_set_string_list(kf, "Set", "Frames", (const char *const *)names->pdata, names->len - 1);
        g_ptr_array_remove_index(names, names->len - 1);
        if (any_time && shown == count) {
            /* Pictures without a time of their own share their neighbour's, so that the list stays aligned. */
            double last = 0;
            g_string_truncate(time_list, 0);
            for (int i = 0; i < count; i++) {
                if (times[i] >= 0) last = times[i];
                char number[G_ASCII_DTOSTR_BUF_SIZE];
                g_string_append_printf(time_list, "%s;", g_ascii_dtostr(number, sizeof number, times[i] >= 0 ? times[i] : last));
            }
            g_key_file_set_value(kf, "Set", "Times", time_list->str);
        }
        if (light >= 0 && shown == count) {
            g_key_file_set_integer(kf, "Set", "Light", light);
            g_key_file_set_integer(kf, "Set", "Dark", dark);
        }
        g_autofree char *manifest = g_build_filename(tmpl, "set.ini", NULL);
        ok = g_key_file_save_to_file(kf, manifest, error);
    }
    g_string_free(time_list, TRUE);
    if (ok && g_rename(tmpl, dir) != 0 && !g_file_test(dir, G_FILE_TEST_IS_DIR)) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Cannot keep the pictures of %s", path);
        ok = FALSE;
    }
    if (g_file_test(tmpl, G_FILE_TEST_IS_DIR)) {
        /* Lost the race or failed: remove the temporary copy. */
        g_autoptr(GDir) listing = g_dir_open(tmpl, 0, NULL);
        const char *name;
        while (listing && (name = g_dir_read_name(listing))) {
            g_autofree char *file = g_build_filename(tmpl, name, NULL);
            g_unlink(file);
        }
        g_rmdir(tmpl);
    }
    g_free(times);
    g_free(ids);
    heif_context_free(ctx);
    return ok;
}
#endif

/* ---- Loading, with a cache of sets ---- */

static GMutex cache_lock;
static GHashTable *cache; /* path -> Cached */

typedef struct {
    FgDynamic *d;
    gint64 mtime;
    goffset size;
} Cached;

static void cached_free(gpointer data) {
    Cached *c = data;
    fg_dynamic_unref(c->d);
    g_free(c);
}

gboolean fg_dynamic_candidate(const char *path) {
    if (!path) return FALSE;
    g_autofree char *lower = g_ascii_strdown(path, -1);
    return g_str_has_suffix(lower, ".xml") || is_heic(path);
}

FgDynamic *fg_dynamic_load(const char *path, gboolean decode, GError **error) {
    GStatBuf st;
    if (!path || g_stat(path, &st) != 0) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "%s is missing", path ? path : "(none)");
        return NULL;
    }
    g_mutex_lock(&cache_lock);
    if (!cache) cache = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, cached_free);
    Cached *c = g_hash_table_lookup(cache, path);
    FgDynamic *found = c && c->mtime == (gint64)st.st_mtime && c->size == (goffset)st.st_size ? fg_dynamic_ref(c->d) : NULL;
    g_mutex_unlock(&cache_lock);
    if (found) return found;
    FgDynamic *d = NULL;
    if (is_heic(path)) {
        g_autofree char *dir = cache_dir_for(path);
        g_autofree char *manifest = dir ? g_build_filename(dir, "set.ini", NULL) : NULL;
        if (manifest && !g_file_test(manifest, G_FILE_TEST_IS_REGULAR)) {
            if (!decode) {
                g_set_error(error, G_IO_ERROR, G_IO_ERROR_PENDING, "%s is not decoded yet", path);
                return NULL;
            }
#ifdef HAVE_LIBHEIF
            if (!decode_heic(path, dir, error)) return NULL;
#else
            g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "This Stillo was built without HEIC support");
            return NULL;
#endif
        }
        d = dir ? load_manifest(dir, error) : NULL;
    } else if (fg_dynamic_candidate(path)) {
        d = load_xml(path, error);
    } else {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "%s is a still picture", path);
    }
    if (!d) return NULL;
    g_mutex_lock(&cache_lock);
    Cached *fresh = g_new0(Cached, 1);
    fresh->d = fg_dynamic_ref(d);
    fresh->mtime = st.st_mtime;
    fresh->size = st.st_size;
    g_hash_table_replace(cache, g_strdup(path), fresh);
    g_mutex_unlock(&cache_lock);
    return d;
}

static void load_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancel) {
    (void)source; (void)cancel;
    GError *error = NULL;
    FgDynamic *d = fg_dynamic_load(data, TRUE, &error);
    if (d) g_task_return_pointer(task, d, (GDestroyNotify)fg_dynamic_unref);
    else g_task_return_error(task, error);
}

void fg_dynamic_load_async(const char *path, GCancellable *cancel, GAsyncReadyCallback done, gpointer data) {
    GTask *task = g_task_new(NULL, cancel, done, data);
    g_task_set_task_data(task, g_strdup(path), g_free);
    g_task_run_in_thread(task, load_thread);
    g_object_unref(task);
}

FgDynamic *fg_dynamic_load_finish(GAsyncResult *result, GError **error) {
    return g_task_propagate_pointer(G_TASK(result), error);
}

/* ---- The sun ---- */

static double rad(double deg) { return deg * G_PI / 180; }
static double deg(double r) { return r * 180 / G_PI; }

gboolean fg_sun_times(double latitude, double longitude, GDateTime *day, double *rise, double *noon, double *set,
                      gboolean *polar_day) {
    /* The NOAA approximation (Wikipedia's "sunrise equation"), good to a minute or two. */
    g_autoptr(GDateTime) midnight = g_date_time_new_local(g_date_time_get_year(day), g_date_time_get_month(day),
                                                          g_date_time_get_day_of_month(day), 0, 0, 0);
    double midnight_unix = (double)g_date_time_to_unix(midnight);
    double local_noon_jd = (midnight_unix + 12 * 3600) / DAY + 2440587.5;
    double n = ceil(local_noon_jd - 2451545.0 + 0.0008);
    double j_star = n - longitude / 360;
    double m = fmod(357.5291 + 0.98560028 * j_star, 360);
    double c = 1.9148 * sin(rad(m)) + 0.02 * sin(rad(2 * m)) + 0.0003 * sin(rad(3 * m));
    double lambda = fmod(m + c + 180 + 102.9372, 360);
    double transit = 2451545.0 + j_star + 0.0053 * sin(rad(m)) - 0.0069 * sin(rad(2 * lambda));
    double sin_dec = sin(rad(lambda)) * sin(rad(23.4397));
    double cos_dec = cos(asin(sin_dec));
    double cos_w = (sin(rad(-0.833)) - sin(rad(latitude)) * sin_dec) / (cos(rad(latitude)) * cos_dec);
    double transit_unix = (transit - 2440587.5) * DAY;
    /* Today's transit: the equation gives the one nearest to the day number, which can be a day off. */
    while (transit_unix - midnight_unix > DAY) transit_unix -= DAY;
    while (transit_unix - midnight_unix < 0) transit_unix += DAY;
    *noon = transit_unix - midnight_unix;
    if (polar_day) *polar_day = cos_w < -1;
    if (cos_w < -1 || cos_w > 1) {
        *rise = *set = *noon;
        return FALSE;
    }
    double w = deg(acos(cos_w)) / 360 * DAY;
    *rise = *noon - w;
    *set = *noon + w;
    return TRUE;
}

double fg_dynamic_standard_time(GDateTime *now, FgDynamicTiming timing, gboolean has_place, double latitude,
                                double longitude) {
    double t = g_date_time_get_hour(now) * 3600 + g_date_time_get_minute(now) * 60 + g_date_time_get_seconds(now);
    if (timing == FG_DYNAMIC_CLOCK || !has_place) return t;
    double rise, noon, set;
    gboolean polar_day = FALSE;
    gboolean ok = fg_sun_times(latitude, longitude, now, &rise, &noon, &set, &polar_day);
    /* Measured from the solar midnight before today's noon, so that the four anchors are in order. */
    double from_midnight = fmod(t - (noon - DAY / 2.0) + 2.0 * DAY, DAY);
    if (!ok) {
        /* The midnight sun or the polar night: daylight or night all day, still moving gently. */
        double start = polar_day ? 6 * 3600 : 18 * 3600;
        return fmod(start + from_midnight / 2, DAY);
    }
    double r = rise - (noon - DAY / 2.0), nn = DAY / 2.0, s = set - (noon - DAY / 2.0);
    double out;
    if (from_midnight < r) out = from_midnight / r * 6 * 3600;
    else if (from_midnight < nn) out = 6 * 3600 + (from_midnight - r) / (nn - r) * 6 * 3600;
    else if (from_midnight < s) out = 12 * 3600 + (from_midnight - nn) / (s - nn) * 6 * 3600;
    else out = 18 * 3600 + (from_midnight - s) / (DAY - s) * 6 * 3600;
    return fmod(out, DAY);
}

/* ---- Places ---- */

static double tab_coordinate(const char **p, int degree_digits) {
    const char *s = *p;
    int sign = *s == '-' ? -1 : 1;
    s++;
    int len = 0;
    while (g_ascii_isdigit(s[len])) len++;
    int whole = degree_digits + 2 + (len >= degree_digits + 4 ? 2 : 0);
    if (len < degree_digits + 2) return NAN;
    char buf[4] = {0};
    memcpy(buf, s, degree_digits);
    double v = atoi(buf);
    memcpy(buf, s + degree_digits, 2);
    buf[2] = 0;
    v += atoi(buf) / 60.0;
    if (whole > degree_digits + 2) {
        memcpy(buf, s + degree_digits + 2, 2);
        v += atoi(buf) / 3600.0;
    }
    *p = s + whole;
    return sign * v;
}

static void place_free(gpointer data) {
    FgPlace *p = data;
    g_free(p->name);
    g_free(p->zone);
    g_free(p);
}

static int place_order(gconstpointer a, gconstpointer b) {
    return g_utf8_collate((*(FgPlace *const *)a)->name, (*(FgPlace *const *)b)->name);
}

static void read_zone_table(const char *file, GPtrArray *places, GHashTable *seen) {
    g_autofree char *contents = NULL;
    if (!g_file_get_contents(file, &contents, NULL, NULL)) return;
    g_auto(GStrv) lines = g_strsplit(contents, "\n", -1);
    for (char **line = lines; *line; line++) {
        if (**line == '#' || !**line) continue;
        g_auto(GStrv) fields = g_strsplit(*line, "\t", 4);
        if (g_strv_length(fields) < 3 || g_hash_table_contains(seen, fields[2])) continue;
        const char *c = fields[1];
        double lat = tab_coordinate(&c, 2);
        double lon = isnan(lat) ? NAN : tab_coordinate(&c, 3);
        if (isnan(lon)) continue;
        const char *slash = strrchr(fields[2], '/');
        if (!slash) continue;
        FgPlace *p = g_new0(FgPlace, 1);
        p->name = g_strdelimit(g_strdup(slash + 1), "_", ' ');
        p->zone = g_strdup(fields[2]);
        p->latitude = lat;
        p->longitude = lon;
        g_hash_table_add(seen, g_strdup(fields[2]));
        g_ptr_array_add(places, p);
    }
}

const GPtrArray *fg_places(void) {
    static GPtrArray *places;
    static gsize once;
    if (g_once_init_enter(&once)) {
        GPtrArray *found = g_ptr_array_new_with_free_func(place_free);
        g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
        const char *dir = g_getenv("TZDIR");
        g_autofree char *z1970 = g_build_filename(dir ? dir : "/usr/share/zoneinfo", "zone1970.tab", NULL);
        g_autofree char *z = g_build_filename(dir ? dir : "/usr/share/zoneinfo", "zone.tab", NULL);
        read_zone_table(z1970, found, seen);
        read_zone_table(z, found, seen);
        g_ptr_array_sort(found, place_order);
        places = found;
        g_once_init_leave(&once, 1);
    }
    return places;
}

static char *local_zone_name(void) {
    const char *tz = g_getenv("TZ");
    if (tz && *tz) return g_strdup(tz[0] == ':' ? tz + 1 : tz);
    g_autofree char *link = g_file_read_link("/etc/localtime", NULL);
    const char *at = link ? strstr(link, "zoneinfo/") : NULL;
    if (at) return g_strdup(at + strlen("zoneinfo/"));
    g_autofree char *text = NULL;
    if (g_file_get_contents("/etc/timezone", &text, NULL, NULL)) return g_strdup(g_strstrip(text));
    g_autoptr(GTimeZone) zone = g_time_zone_new_local();
    return g_strdup(g_time_zone_get_identifier(zone));
}

const FgPlace *fg_place_of_time_zone(void) {
    g_autofree char *zone = local_zone_name();
    if (g_str_has_prefix(zone ? zone : "", "posix/") || g_str_has_prefix(zone ? zone : "", "right/"))
        memmove(zone, strchr(zone, '/') + 1, strlen(strchr(zone, '/')));
    const GPtrArray *places = fg_places();
    for (guint i = 0; zone && i < places->len; i++) {
        const FgPlace *p = g_ptr_array_index(places, i);
        if (g_str_equal(p->zone, zone)) return p;
    }
    return NULL;
}

static gboolean coordinate(const char **p, double *value, const char *positive, const char *negative, gboolean *had_letter) {
    const char *s = *p;
    while (*s == ' ' || *s == ',' || *s == ';' || *s == '\t') s++;
    char *end = NULL;
    double v = g_ascii_strtod(s, &end);
    if (end == s) return FALSE;
    s = end;
    while (*s == ' ' || *s == '\xc2' || *s == '\xb0') s++; /* a degree sign is optional */
    char c = g_ascii_toupper(*s);
    *had_letter = FALSE;
    if (c && strchr(positive, c)) {
        s++;
        *had_letter = TRUE;
    } else if (c && strchr(negative, c)) {
        v = -fabs(v);
        s++;
        *had_letter = TRUE;
    }
    *value = v;
    *p = s;
    return TRUE;
}

gboolean fg_parse_coordinates(const char *text, double *latitude, double *longitude) {
    if (!text) return FALSE;
    const char *p = text;
    double lat, lon;
    gboolean letter;
    if (!coordinate(&p, &lat, "N", "S", &letter) || !coordinate(&p, &lon, "E", "W", &letter)) return FALSE;
    while (*p == ' ') p++;
    if (*p || fabs(lat) > 90 || fabs(lon) > 180) return FALSE;
    *latitude = lat;
    *longitude = lon;
    return TRUE;
}

/* ---- Preferences ---- */

void fg_dynamic_prefs_read(GSettings *background, FgDynamicPrefs *prefs) {
    memset(prefs, 0, sizeof *prefs);
    prefs->timing = FG_DYNAMIC_SUN;
    g_autofree char *place = NULL;
    if (background) {
        GSettingsSchema *schema = NULL;
        g_object_get(background, "settings-schema", &schema, NULL);
        if (schema && g_settings_schema_has_key(schema, "dynamic-mode")) {
            prefs->mode = (FgDynamicMode)g_settings_get_enum(background, "dynamic-mode");
            prefs->timing = (FgDynamicTiming)g_settings_get_enum(background, "dynamic-timing");
            place = g_settings_get_string(background, "sun-location");
            prefs->latitude = g_settings_get_double(background, "sun-latitude");
            prefs->longitude = g_settings_get_double(background, "sun-longitude");
        }
        if (schema) g_settings_schema_unref(schema);
    }
    if (place && *place) {
        prefs->has_place = TRUE;
        prefs->place = g_steal_pointer(&place);
    } else {
        const FgPlace *p = fg_place_of_time_zone();
        prefs->automatic = TRUE;
        if (p) {
            prefs->has_place = TRUE;
            prefs->latitude = p->latitude;
            prefs->longitude = p->longitude;
            prefs->place = g_strdup(p->name);
        }
    }
}

void fg_dynamic_prefs_clear(FgDynamicPrefs *prefs) {
    g_clear_pointer(&prefs->place, g_free);
}

void fg_dynamic_frame_now(FgDynamic *d, const FgDynamicPrefs *prefs, gboolean dark, double at, FgDynamicFrame *frame) {
    if (prefs->mode == FG_DYNAMIC_APPEARANCE && fg_dynamic_daily(d) && at < 0) {
        frame->from = fg_dynamic_appearance(d, dark);
        frame->to = NULL;
        frame->blend = 0;
        return;
    }
    if (at < 0) {
        g_autoptr(GDateTime) now = g_date_time_new_now_local();
        /* For checks: STILLO_WALLPAPER_CLOCK=HH:MM stands in for the local time of day. */
        const char *clock = g_getenv("STILLO_WALLPAPER_CLOCK");
        int hh, mm;
        if (clock && sscanf(clock, "%d:%d", &hh, &mm) == 2) {
            GDateTime *fake = g_date_time_new_local(g_date_time_get_year(now), g_date_time_get_month(now),
                                                    g_date_time_get_day_of_month(now), hh % 24, mm % 60, 0);
            g_date_time_unref(now);
            now = fake;
        }
        at = fg_dynamic_standard_time(now, prefs->timing, prefs->has_place, prefs->latitude, prefs->longitude);
    }
    fg_dynamic_at(d, at, frame);
}
