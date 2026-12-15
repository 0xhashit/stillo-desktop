/* Hidden-character cleaning for clipboard text. Some text generators and watermarking schemes hide data in
 * characters that do not show: zero-width spaces and joiners, Unicode tag characters (an invisible copy of
 * ASCII), runs of variation selectors after an emoji, direction overrides that reorder what is displayed, and
 * odd spaces. This removes them, while keeping the uses that real text needs: joiners inside emoji sequences
 * and in scripts that join letters (Arabic, Indic), one variation selector after a base that takes it,
 * subdivision flags made of tags, and direction marks in right-to-left text. */
#include "clip-clean.h"

#include <string.h>

static gboolean pictographic(gunichar c) {
    return (c >= 0x1F000 && c <= 0x1FAFF) || (c >= 0x2600 && c <= 0x27BF) || (c >= 0x2B00 && c <= 0x2BFF) ||
           (c >= 0x2300 && c <= 0x23FF) || (c >= 0x2190 && c <= 0x21FF) || (c >= 0x25A0 && c <= 0x25FF) ||
           c == 0x00A9 || c == 0x00AE || c == 0x203C || c == 0x2049 || c == 0x2122 || c == 0x2139 ||
           c == 0x2934 || c == 0x2935 || c == 0x3030 || c == 0x303D || c == 0x3297 || c == 0x3299;
}

/* Letters of scripts where ZWJ and ZWNJ choose letter shapes (Arabic, Persian, Indic, Sinhala …). */
static gboolean joining_letter(gunichar c) {
    if (!g_unichar_isalpha(c) && !g_unichar_ismark(c)) return FALSE;
    switch (g_unichar_get_script(c)) {
    case G_UNICODE_SCRIPT_LATIN:
    case G_UNICODE_SCRIPT_GREEK:
    case G_UNICODE_SCRIPT_CYRILLIC:
    case G_UNICODE_SCRIPT_COMMON:
    case G_UNICODE_SCRIPT_INHERITED:
    case G_UNICODE_SCRIPT_UNKNOWN:
        return FALSE;
    default:
        return TRUE;
    }
}

static gboolean right_to_left(gunichar c) {
    return (c >= 0x0590 && c <= 0x08FF) || (c >= 0xFB1D && c <= 0xFDFF) || (c >= 0xFE70 && c <= 0xFEFC) ||
           (c >= 0x10800 && c <= 0x10FFF) || (c >= 0x1E800 && c <= 0x1EFFF);
}

static gboolean direction_control(gunichar c) {
    return c == 0x200E || c == 0x200F || c == 0x061C || (c >= 0x202A && c <= 0x202E) || (c >= 0x2066 && c <= 0x2069);
}

static gboolean variation_selector(gunichar c) {
    return (c >= 0xFE00 && c <= 0xFE0F) || (c >= 0xE0100 && c <= 0xE01EF);
}

static gboolean tag(gunichar c) {
    return c >= 0xE0000 && c <= 0xE007F;
}

static gboolean invisible(gunichar c) {
    return (c >= 0x2061 && c <= 0x2065) || (c >= 0x206A && c <= 0x206F) || c == 0x115F || c == 0x1160 ||
           c == 0x3164 || c == 0xFFA0 || c == 0x17B4 || c == 0x17B5 || (c >= 0xFFF9 && c <= 0xFFFB) ||
           (c >= 0x1D173 && c <= 0x1D17A) || c == 0x034F;
}

/* Cyrillic and Greek letters drawn like Latin ones. */
static gunichar latin_twin(gunichar c) {
    static const gunichar map[][2] = {
        {0x0430, 'a'}, {0x0435, 'e'}, {0x043E, 'o'}, {0x0440, 'p'}, {0x0441, 'c'}, {0x0443, 'y'}, {0x0445, 'x'},
        {0x0456, 'i'}, {0x0458, 'j'}, {0x0455, 's'}, {0x0501, 'd'}, {0x051B, 'q'}, {0x051D, 'w'}, {0x04BB, 'h'},
        {0x04CF, 'l'}, {0x0410, 'A'}, {0x0412, 'B'}, {0x0415, 'E'}, {0x041A, 'K'}, {0x041C, 'M'}, {0x041D, 'H'},
        {0x041E, 'O'}, {0x0420, 'P'}, {0x0421, 'C'}, {0x0422, 'T'}, {0x0425, 'X'}, {0x0423, 'Y'}, {0x0406, 'I'},
        {0x0408, 'J'}, {0x0405, 'S'}, {0x03BF, 'o'}, {0x0391, 'A'}, {0x0392, 'B'}, {0x0395, 'E'}, {0x0396, 'Z'},
        {0x0397, 'H'}, {0x0399, 'I'}, {0x039A, 'K'}, {0x039C, 'M'}, {0x039D, 'N'}, {0x039F, 'O'}, {0x03A1, 'P'},
        {0x03A4, 'T'}, {0x03A5, 'Y'}, {0x03A7, 'X'},
    };
    for (gsize i = 0; i < G_N_ELEMENTS(map); i++)
        if (map[i][0] == c) return map[i][1];
    return 0;
}

static gboolean word_part(gunichar c) {
    return g_unichar_isalpha(c) || g_unichar_ismark(c) || g_unichar_type(c) == G_UNICODE_FORMAT ||
           variation_selector(c);
}

/* Lookalikes are replaced only inside words that are otherwise Latin: "pаypal" with a Cyrillic а, not
 * Russian or Greek words. Hidden format characters inside the word do not split it. */
static void find_lookalikes(const gunichar *u, glong n, gunichar *twin) {
    for (glong i = 0; i < n;) {
        if (!word_part(u[i])) {
            i++;
            continue;
        }
        glong end = i;
        guint latin = 0, twins = 0, other = 0;
        for (; end < n && word_part(u[end]); end++) {
            if (!g_unichar_isalpha(u[end])) continue;
            if (latin_twin(u[end])) twins++;
            else if (g_unichar_get_script(u[end]) == G_UNICODE_SCRIPT_LATIN) latin++;
            else other++;
        }
        if (latin && twins && !other)
            for (glong k = i; k < end; k++) twin[k] = latin_twin(u[k]);
        i = end;
    }
}

/* Whether a variation selector at i belongs to the character before it. Only one selector per base: a run
 * of them after an emoji is how data is smuggled. */
static gboolean selector_fits(const gunichar *u, glong n, glong i, gboolean previous_removed) {
    if (i == 0 || previous_removed || variation_selector(u[i - 1])) return FALSE;
    gunichar base = u[i - 1], c = u[i];
    if (c >= 0xE0100) return g_unichar_get_script(base) == G_UNICODE_SCRIPT_HAN;
    if (g_unichar_isspace(base) || g_unichar_iscntrl(base) || g_unichar_type(base) == G_UNICODE_FORMAT) return FALSE;
    if (c == 0xFE0E || c == 0xFE0F) {
        if (base == '#' || base == '*' || (base >= '0' && base <= '9')) return i + 1 < n && u[i + 1] == 0x20E3;
        return base >= 0x80;
    }
    return base >= 0x1000;
}

/* A subdivision flag: black flag, then lowercase tag letters or digits, then CANCEL TAG. */
static gboolean flag_tags(const gunichar *u, glong start, glong end, gunichar before, gboolean previous_removed) {
    glong len = end - start;
    if (before != 0x1F3F4 || previous_removed || len < 3 || len > 8 || u[end - 1] != 0xE007F) return FALSE;
    for (glong k = start; k < end - 1; k++)
        if (!((u[k] >= 0xE0030 && u[k] <= 0xE0039) || (u[k] >= 0xE0061 && u[k] <= 0xE007A))) return FALSE;
    return TRUE;
}

char *fg_clip_clean(const char *text, gssize length, const FgCleanOptions *options, FgCleanReport *report) {
    static const FgCleanOptions defaults = {TRUE, FALSE, TRUE, FALSE};
    if (!options) options = &defaults;
    if (!text) return NULL;
    glong n = 0;
    gunichar *u = g_utf8_to_ucs4(text, length, NULL, &n, NULL);
    if (!u) return NULL;
    gboolean rtl = FALSE;
    for (glong i = 0; i < n && !rtl; i++) rtl = right_to_left(u[i]);
    gunichar *twin = NULL;
    if (options->lookalikes) {
        twin = g_new0(gunichar, n + 1);
        find_lookalikes(u, n, twin);
    }
    FgCleanReport found = {0};
    GString *out = g_string_sized_new(length < 0 ? strlen(text) : (gsize)length);
    gunichar kept = 0;          /* the last character written */
    gboolean removed = FALSE;   /* whether the character before i was dropped */
    for (glong i = 0; i < n; i++) {
        gunichar c = u[i];
        int kind = -1;
        gunichar replace = 0;
        if (tag(c)) {
            glong end = i;
            while (end < n && tag(u[end])) end++;
            if (flag_tags(u, i, end, kept, removed)) {
                for (glong k = i; k < end; k++) g_string_append_unichar(out, u[k]);
                kept = u[end - 1];
                removed = FALSE;
            } else {
                found.count[FG_CLEAN_TAG] += end - i;
                removed = TRUE;
            }
            i = end - 1;
            continue;
        }
        if (c == '\t' || c == '\n' || c == '\r') kind = -1;
        else if (c < 0x20 || c == 0x7F || (c >= 0x80 && c <= 0x9F)) kind = FG_CLEAN_CONTROL;
        else if (c == 0x00AD) kind = FG_CLEAN_SOFT_HYPHEN;
        else if (c == 0x200B || c == 0x2060 || c == 0xFEFF || c == 0x180E) kind = FG_CLEAN_ZERO_WIDTH;
        else if (c == 0x200C || c == 0x200D) {
            gunichar next = i + 1 < n ? u[i + 1] : 0;
            gboolean emoji = c == 0x200D && !removed && (pictographic(kept) || kept == 0xFE0F) && pictographic(next);
            gboolean letters = !removed && joining_letter(kept) && joining_letter(next);
            if (!emoji && !letters) kind = FG_CLEAN_ZERO_WIDTH;
        } else if (direction_control(c)) {
            if (!(options->keep_rtl && rtl)) kind = FG_CLEAN_DIRECTION;
        } else if (variation_selector(c)) {
            if (!selector_fits(u, n, i, removed)) kind = FG_CLEAN_VARIATION;
        } else if (invisible(c)) {
            kind = FG_CLEAN_INVISIBLE;
        } else if (options->spaces && ((c >= 0x2000 && c <= 0x200A) || c == 0x202F || c == 0x205F || c == 0x1680)) {
            replace = ' ';
        } else if (options->spaces && (c == 0x2028 || c == 0x2029)) {
            replace = '\n';
        } else if (options->nbsp && c == 0x00A0) {
            replace = ' ';
        } else if (twin && twin[i]) {
            replace = twin[i];
        }
        if (kind >= 0) {
            found.count[kind]++;
            removed = TRUE;
            continue;
        }
        if (replace) found.count[twin && twin[i] == replace ? FG_CLEAN_LOOKALIKE : FG_CLEAN_SPACE]++;
        kept = replace ? replace : c;
        removed = FALSE;
        g_string_append_unichar(out, kept);
    }
    g_free(u);
    g_free(twin);
    if (report)
        for (int k = 0; k < FG_CLEAN_KINDS; k++) report->count[k] += found.count[k];
    if (!fg_clip_clean_total(&found)) {
        g_string_free(out, TRUE);
        return NULL;
    }
    return g_string_free(out, FALSE);
}

guint fg_clip_clean_total(const FgCleanReport *report) {
    guint total = 0;
    for (int k = 0; k < FG_CLEAN_KINDS; k++) total += report->count[k];
    return total;
}

static void join(GString *s, GPtrArray *parts) {
    for (guint i = 0; i < parts->len; i++) {
        if (i) g_string_append(s, i + 1 == parts->len ? " and " : ", ");
        g_string_append(s, g_ptr_array_index(parts, i));
    }
}

/* Short enough for a two-line notice: "Removed 2 zero-width and 1 direction characters. Replaced 1 space." */
char *fg_clip_clean_summary(const FgCleanReport *r) {
    static const char *names[FG_CLEAN_KINDS] = {
        [FG_CLEAN_ZERO_WIDTH] = "zero-width", [FG_CLEAN_DIRECTION] = "direction", [FG_CLEAN_TAG] = "hidden tag",
        [FG_CLEAN_VARIATION] = "variation selector", [FG_CLEAN_CONTROL] = "control",
        [FG_CLEAN_SOFT_HYPHEN] = "soft hyphen", [FG_CLEAN_INVISIBLE] = "invisible",
    };
    GString *s = g_string_new(NULL);
    GPtrArray *gone = g_ptr_array_new_with_free_func(g_free);
    guint removed = 0;
    for (int k = 0; k < FG_CLEAN_KINDS; k++) {
        if (!r->count[k] || k == FG_CLEAN_SPACE || k == FG_CLEAN_LOOKALIKE) continue;
        removed += r->count[k];
        g_ptr_array_add(gone, g_strdup_printf("%u %s", r->count[k], names[k]));
    }
    if (gone->len > 3) g_string_append_printf(s, "Removed %u hidden characters of %u kinds.", removed, gone->len);
    else if (gone->len) {
        g_string_append(s, "Removed ");
        join(s, gone);
        g_string_append(s, removed == 1 ? " character." : " characters.");
    }
    g_ptr_array_unref(gone);
    guint spaces = r->count[FG_CLEAN_SPACE], twins = r->count[FG_CLEAN_LOOKALIKE];
    if (spaces || twins) {
        if (s->len) g_string_append_c(s, ' ');
        g_string_append(s, "Replaced ");
        if (spaces) g_string_append_printf(s, "%u %s", spaces, spaces == 1 ? "space" : "spaces");
        if (spaces && twins) g_string_append(s, " and ");
        if (twins) g_string_append_printf(s, "%u lookalike %s", twins, twins == 1 ? "letter" : "letters");
        g_string_append_c(s, '.');
    }
    return g_string_free(s, FALSE);
}
