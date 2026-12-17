/* Per-app notification preferences in org.stillo.desktop notification-apps, shared by the shell (which
 * records each app that notifies and writes dunst rules from them) and Settings > Notifications. */
#ifndef STILLO_NOTIFICATION_APPS_H
#define STILLO_NOTIFICATION_APPS_H

#include <gio/gdesktopappinfo.h>

typedef struct {
    char *key;     /* desktop id, such as "firefox.desktop", or "name:" and the sender's app name */
    char *name;    /* shown to people */
    char *appname; /* the name the app sends, matched by dunst's appname */
    char *entry;   /* desktop id or "" */
    gboolean allow, banners, sound, previews;
} FgNoteApp;

/* org.stillo.desktop when its schema has notification-apps, else NULL. The caller owns it. */
GSettings *fg_note_apps_settings(void);
/* The installed app a notification came from: its desktop-entry hint, else an app whose id or name is
 * the sender's app name. NULL when none matches. */
GDesktopAppInfo *fg_note_app_info(const char *appname, const char *entry);
char *fg_note_app_key(const char *appname, const char *entry);
/* Every recorded app, sorted by name. */
GPtrArray *fg_note_apps_list(GSettings *settings);
FgNoteApp *fg_note_app_get(GSettings *settings, const char *key);
void fg_note_app_free(FgNoteApp *app);
G_DEFINE_AUTOPTR_CLEANUP_FUNC(FgNoteApp, fg_note_app_free)
/* field is "allow", "banners", "sound" or "previews". */
void fg_note_app_set(GSettings *settings, const char *key, const char *field, gboolean value);
/* Adds the app when it is new. Returns its key. */
char *fg_note_app_record(GSettings *settings, const char *appname, const char *entry);
void fg_note_app_forget(GSettings *settings, const char *key);
/* The app's icon from its desktop entry, or NULL. */
GIcon *fg_note_app_icon(const FgNoteApp *app);

#endif
