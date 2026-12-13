/* Unread badges: launcher-entry updates from separate senders add up, partial updates keep earlier values,
 * reverse-DNS ids match short desktop ids, a sender's values go when it leaves the bus, and apps that
 * report nothing fall back to their unseen notifications. Run inside dbus-run-session. */
#include "../src/shell/shell.h"
#include <stdio.h>
#include <stdlib.h>

static guint unseen_discord = 0;
guint fg_notification_unseen_for(const char *app, gint64 since) {
    return app && g_ascii_strcasecmp(app, "Discord") == 0 && since == 0 ? unseen_discord : 0;
}
void fg_notification_watch_unseen(void (*callback)(gpointer), gpointer data) { (void)callback; (void)data; }

static int changes;
static void changed(gpointer data) { (void)data; changes++; }

static void settle(void) {
    for (int i = 0; i < 40; i++) {
        while (g_main_context_iteration(NULL, FALSE)) {}
        g_usleep(5000);
    }
}

static GDBusConnection *client(void) {
    char *address = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    GDBusConnection *c = g_dbus_connection_new_for_address_sync(address,
        G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, NULL);
    g_free(address);
    return c;
}

static void send(GDBusConnection *c, const char *uri, const char *props) {
    GVariant *dict = g_variant_parse(G_VARIANT_TYPE("a{sv}"), props, NULL, NULL, NULL);
    g_dbus_connection_emit_signal(c, NULL, "/com/canonical/unity/launcherentry/1", "com.canonical.Unity.LauncherEntry",
                                  "Update", g_variant_new("(s@a{sv})", uri, dict), NULL);
    g_dbus_connection_flush_sync(c, NULL, NULL);
}

static GAppInfo *app(const char *name) {
    char *text = g_strdup_printf("[Desktop Entry]\nType=Application\nName=%s\nExec=true\n", name);
    GKeyFile *file = g_key_file_new();
    g_key_file_load_from_data(file, text, -1, G_KEY_FILE_NONE, NULL);
    GDesktopAppInfo *info = g_desktop_app_info_new_from_keyfile(file);
    g_key_file_unref(file);
    g_free(text);
    return G_APP_INFO(info);
}

#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); exit(1); } } while (0)

int main(void) {
    fg_badges_init();
    fg_badges_watch(changed, NULL);
    GDBusConnection *a = client(), *b = client();
    send(a, "application://org.telegram.desktop.desktop", "{'count': <int64 3>, 'count-visible': <true>}");
    send(b, "application://org.telegram.desktop.desktop", "{'count': <int64 4>, 'count-visible': <true>}");
    settle();
    CHECK(changes >= 1);
    FgBadge badge = fg_badge_for(NULL, "org.telegram.desktop");
    CHECK(badge.count == 7);
    /* A partial update keeps the count; progress and urgency show. */
    send(a, "application://org.telegram.desktop.desktop", "{'progress': <0.5>, 'progress-visible': <true>, 'urgent': <true>}");
    settle();
    badge = fg_badge_for(NULL, "org.telegram.desktop");
    CHECK(badge.count == 7 && badge.urgent && badge.show_progress && badge.progress > 0.49 && badge.progress < 0.51);
    /* Hidden counts do not show. */
    send(b, "application://org.telegram.desktop.desktop", "{'count-visible': <false>}");
    settle();
    CHECK(fg_badge_for(NULL, "org.telegram.desktop").count == 3);
    /* Reverse-DNS ids match a short desktop id by their last part. */
    send(a, "application://com.discordapp.Discord.desktop", "{'count': <int64 120>, 'count-visible': <true>}");
    settle();
    CHECK(fg_badge_for(NULL, "discord").count == 120);
    /* A sender that leaves takes its values along. */
    g_dbus_connection_close_sync(a, NULL, NULL);
    settle();
    CHECK(fg_badge_for(NULL, "org.telegram.desktop").count == 0);
    CHECK(fg_badge_for(NULL, "discord").count == 0);
    /* Apps that never report fall back to unseen notifications, matched by name. */
    unseen_discord = 2;
    GAppInfo *slack = app("Slack"), *discord = app("Discord");
    CHECK(fg_badge_for(slack, NULL).count == 0);
    CHECK(fg_badge_for(discord, NULL).count == 2);
    /* Bringing the app to the front counts its notifications as seen. */
    fg_badge_seen(discord);
    CHECK(fg_badge_for(discord, NULL).count == 0);
    puts("badges ok");
    return 0;
}
