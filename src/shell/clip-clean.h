#ifndef STILLO_CLIP_CLEAN_H
#define STILLO_CLIP_CLEAN_H

#include <glib.h>

/* Hidden-character cleaning for clipboard text (clip-clean.c). Pure text in, text out; no display code. */

typedef struct {
    gboolean spaces;     /* narrow, thin, em … spaces become ' ', U+2028/2029 become '\n' */
    gboolean nbsp;       /* U+00A0 becomes ' ' too */
    gboolean keep_rtl;   /* direction marks survive in text that has right-to-left letters */
    gboolean lookalikes; /* Cyrillic/Greek letters inside Latin words become Latin */
} FgCleanOptions;

typedef enum {
    FG_CLEAN_ZERO_WIDTH,
    FG_CLEAN_DIRECTION,
    FG_CLEAN_TAG,
    FG_CLEAN_VARIATION,
    FG_CLEAN_CONTROL,
    FG_CLEAN_SOFT_HYPHEN,
    FG_CLEAN_INVISIBLE,
    FG_CLEAN_SPACE,     /* replaced, not removed */
    FG_CLEAN_LOOKALIKE, /* replaced, not removed */
    FG_CLEAN_KINDS
} FgCleanKind;

typedef struct {
    guint count[FG_CLEAN_KINDS];
} FgCleanReport;

/* The cleaned copy of UTF-8 text, or NULL when nothing changes. report (may be NULL) gets what was found;
 * counts add up, so one report can cover several pieces of text. */
char *fg_clip_clean(const char *text, gssize length, const FgCleanOptions *options, FgCleanReport *report);
guint fg_clip_clean_total(const FgCleanReport *report);
/* A sentence for the notice, such as "Removed 2 zero-width characters and 1 direction control." */
char *fg_clip_clean_summary(const FgCleanReport *report);

#endif
