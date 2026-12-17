/* Hidden-character cleaning of clipboard text (src/shell/clip-clean.c). */
#include "clip-clean.h"

static const FgCleanOptions defaults = {.spaces = TRUE, .nbsp = FALSE, .keep_rtl = TRUE, .lookalikes = FALSE};

static void expect(const char *in, const char *out, const FgCleanOptions *o, FgCleanKind kind, guint count) {
    FgCleanReport r = {0};
    g_autofree char *got = fg_clip_clean(in, -1, o ? o : &defaults, &r);
    if (!out) {
        if (got) g_error("expected no change for %s, got %s", g_strescape(in, NULL), g_strescape(got, NULL));
        g_assert_cmpuint(fg_clip_clean_total(&r), ==, 0);
        return;
    }
    if (!got) g_error("expected a change for %s", g_strescape(in, NULL));
    g_assert_cmpstr(got, ==, out);
    g_assert_cmpuint(r.count[kind], ==, count);
}

static void test_removes(void) {
    expect("plain text, nothing hidden.\n\tok", NULL, NULL, 0, 0);
    expect("Hel​lo wor‌ld⁠!﻿", "Hello world!", NULL, FG_CLEAN_ZERO_WIDTH, 4);
    expect("﻿start", "start", NULL, FG_CLEAN_ZERO_WIDTH, 1);
    expect("ab‍cd", "abcd", NULL, FG_CLEAN_ZERO_WIDTH, 1);
    /* Trojan Source style overrides in left-to-right text */
    expect("if (a‮ } ⁦// x⁩‬)", "if (a } // x)", NULL, FG_CLEAN_DIRECTION, 4);
    expect("left‎right‏", "leftright", NULL, FG_CLEAN_DIRECTION, 2);
    /* ASCII smuggled as Unicode tags */
    expect("Hi\U000E0049\U000E0047\U000E004E\U000E004F\U000E0052\U000E0045!", "Hi!", NULL, FG_CLEAN_TAG, 6);
    expect("a\x01\x02" "b\x7F" "c\xC2\x85" "d\r\n", "abcd\r\n", NULL, FG_CLEAN_CONTROL, 4);
    expect("hy­phen", "hyphen", NULL, FG_CLEAN_SOFT_HYPHEN, 1);
    expect("nameㅤ⁢x͏", "namex", NULL, FG_CLEAN_INVISIBLE, 3);
    /* data hidden in variation selectors after an emoji, and selectors on plain letters */
    expect("\U0001F600️︁\U000E0100\U000E0101", "\U0001F600️", NULL, FG_CLEAN_VARIATION, 3);
    expect("a️b", "ab", NULL, FG_CLEAN_VARIATION, 1);
    expect("x​️", "x", NULL, FG_CLEAN_VARIATION, 1);
}

static void test_keeps(void) {
    expect("\U0001F468‍\U0001F469‍\U0001F467 family", NULL, NULL, 0, 0);
    expect("❤️‍\U0001F525 \U0001F3F3️‍\U0001F308", NULL, NULL, 0, 0);
    expect("1️⃣ ©️ ♥︎", NULL, NULL, 0, 0);
    expect("\U0001F44B\U0001F3FD", NULL, NULL, 0, 0);
    /* England flag: black flag + "gbeng" tags + cancel tag */
    expect("\U0001F3F4\U000E0067\U000E0062\U000E0065\U000E006E\U000E0067\U000E007F", NULL, NULL, 0, 0);
    /* Persian ZWNJ and Devanagari ZWJ */
    expect("می‌خواهم", NULL, NULL, 0, 0);
    expect("क्‍ष", NULL, NULL, 0, 0);
    /* Han ideographic variation sequence */
    expect("葛\U000E0100", NULL, NULL, 0, 0);
    /* direction marks inside Hebrew text stay by default, and go when asked */
    expect("שלום ‏abc‬", NULL, NULL, 0, 0);
    FgCleanOptions strict = defaults;
    strict.keep_rtl = FALSE;
    expect("שלום ‏abc", "שלום abc", &strict, FG_CLEAN_DIRECTION, 1);
    expect("German äöüß, 中文, 日本語　ok, Русский", NULL, NULL, 0, 0);
    expect("no break", NULL, NULL, 0, 0);
}

static void test_spaces(void) {
    expect("12 000 a b c d", "12 000 a b c d", NULL, FG_CLEAN_SPACE, 4);
    expect("line next end", "line\nnext\nend", NULL, FG_CLEAN_SPACE, 2);
    FgCleanOptions off = defaults;
    off.spaces = FALSE;
    expect("12 000", NULL, &off, 0, 0);
    FgCleanOptions nbsp = defaults;
    nbsp.nbsp = TRUE;
    expect("no break", "no break", &nbsp, FG_CLEAN_SPACE, 1);
}

static void test_lookalikes(void) {
    FgCleanOptions o = defaults;
    o.lookalikes = TRUE;
    expect("pаypаl.com", "paypal.com", &o, FG_CLEAN_LOOKALIKE, 2);
    expect("Русский κόσμος", NULL, &o, 0, 0);
    expect("Сat", "Cat", &o, FG_CLEAN_LOOKALIKE, 1);
    expect("pаypаl", NULL, NULL, 0, 0);
}

static void test_summary(void) {
    FgCleanReport r = {0};
    g_autofree char *a = fg_clip_clean("a​b​c‮d‬ e", -1, &defaults, &r);
    g_assert_cmpstr(a, ==, "abcd e");
    g_autofree char *s = fg_clip_clean_summary(&r);
    g_assert_cmpstr(s, ==, "Removed 2 zero-width and 2 direction characters. Replaced 1 space.");
    g_assert_null(fg_clip_clean("\xff invalid", -1, &defaults, NULL));
}

int main(int argc, char **argv) {
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/clip-clean/removes", test_removes);
    g_test_add_func("/clip-clean/keeps", test_keeps);
    g_test_add_func("/clip-clean/spaces", test_spaces);
    g_test_add_func("/clip-clean/lookalikes", test_lookalikes);
    g_test_add_func("/clip-clean/summary", test_summary);
    return g_test_run();
}
