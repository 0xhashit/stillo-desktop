/* Phone integration through Valent, a GTK app that speaks the KDE Connect protocol. Valent is optional: it
 * owns pairing, the connection, and showing phone notifications. Stillo reads its devices over D-Bus (an
 * ObjectManager at /ca/andyholmes/Valent with one org.gtk.Actions group per device) and presses those
 * actions, from the status panel's Phone pill and from Settings > Phone. GIO only, shared by both. */
#ifndef STILLO_PHONE_H
#define STILLO_PHONE_H
#include <gio/gio.h>

#define FG_PHONE_SERVICE "ca.andyholmes.Valent"
#define FG_PHONE_PATH "/ca/andyholmes/Valent"

/* Valent's device state flags. */
enum {
    FG_PHONE_CONNECTED = 1 << 0,
    FG_PHONE_PAIRED = 1 << 1,
    FG_PHONE_PAIR_INCOMING = 1 << 2,
    FG_PHONE_PAIR_OUTGOING = 1 << 3,
};

typedef struct {
    char *id, *path, *name, *icon;
    guint state;
    int battery;            /* percent, or -1 when the phone does not share it */
    gboolean charging;
    GHashTable *actions;    /* enabled action names, such as "share.uris" */
} FgPhone;

typedef void (*FgPhoneChanged)(gpointer data);

/* Track Valent on the session bus; changed runs after every refresh. Several watchers may register. */
void fg_phone_watch(FgPhoneChanged changed, gpointer data);
/* Devices Valent knows: paired and connected first. Owned by the client; valid until the next change. */
GPtrArray *fg_phone_devices(void);
const FgPhone *fg_phone_find(const char *id);
/* The phone the pill speaks for: the first connected paired one, else the first paired one, else NULL. */
const FgPhone *fg_phone_primary(void);
gboolean fg_phone_running(void);
/* The first look at the bus is done: fg_phone_running() means something. */
gboolean fg_phone_known(void);
gboolean fg_phone_installed(void);
/* Start or stop Valent as a background service. On a Wayland session it runs through Xwayland, where
 * clipboard changes reach it without focus, so clipboard sync works. */
gboolean fg_phone_start(void);
void fg_phone_quit(void);
gboolean fg_phone_can(const FgPhone *phone, const char *action);
void fg_phone_activate(const FgPhone *phone, const char *action, GVariant *parameter);
void fg_phone_send_uris(const FgPhone *phone, const char *const *uris);
/* "76% · Charging", or NULL when unknown. */
char *fg_phone_battery_text(const FgPhone *phone);
/* "Connected · 76% battery", "Not connected", "Wants to pair"... */
char *fg_phone_status_text(const FgPhone *phone);
const char *fg_phone_icon(const FgPhone *phone);
/* Valent's per-device plugin settings, or NULL while Valent's schemas are not installed. module is a
 * Valent plugin such as "clipboard"; common selects its "enabled" switch rather than its own keys. */
GSettings *fg_phone_plugin_settings(const FgPhone *phone, const char *module, gboolean common);
#endif
