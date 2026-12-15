/* Actions by Stillo Agent: Summarize, Action Items, Rewrite, Proofread, Translate and the like.
 *
 * Notes sends the agent one request over D-Bus ({"op":"complete", "system": instructions, "text": note}) and
 * gets the answer back as text. The agent uses whatever model is chosen in Settings > Agent, so Notes holds no
 * keys of its own. When stillo-agent is not installed the actions are simply not offered. */
#include "notes.h"
#include <json-glib/json-glib.h>

gboolean agent_installed(void) {
    if (g_getenv("STILLO_NOTES_NO_AGENT")) return FALSE;
    g_autofree char *path = g_find_program_in_path("stillo-agent");
    return path != NULL;
}

typedef struct {
    AgentReply cb;
    gpointer data;
} Request;

static void called(GObject *source, GAsyncResult *result, gpointer data) {
    Request *r = data;
    g_autoptr(GError) error = NULL;
    g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);
    if (!reply) {
        if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) r->cb(NULL, NULL, r->data);
        else r->cb(NULL, "Stillo Agent did not answer. Try again in a moment.", r->data);
        g_free(r);
        return;
    }
    const char *json = NULL;
    g_variant_get(reply, "(&s)", &json);
    g_autoptr(JsonParser) parser = json_parser_new();
    JsonNode *root = json_parser_load_from_data(parser, json, -1, NULL) ? json_parser_get_root(parser) : NULL;
    JsonObject *o = root && JSON_NODE_HOLDS_OBJECT(root) ? json_node_get_object(root) : NULL;
    const char *text = o ? json_object_get_string_member_with_default(o, "text", "") : "";
    const char *err = o ? json_object_get_string_member_with_default(o, "error", NULL) : "Stillo Agent sent an answer Notes could not read.";
    if (o && !json_object_has_member(o, "text") && !err) err = "This version of Stillo Agent can’t do this yet. Update stillo-agent.";
    r->cb(text, err && *err ? err : NULL, r->data);
    g_free(r);
}

void agent_complete(const char *system, const char *text, GCancellable *cancel, AgentReply cb, gpointer data) {
    g_autoptr(GError) error = NULL;
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &error);
    if (!bus) {
        cb(NULL, "There is no session bus to reach Stillo Agent.", data);
        return;
    }
    g_autoptr(JsonBuilder) b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "op");
    json_builder_add_string_value(b, "complete");
    json_builder_set_member_name(b, "system");
    json_builder_add_string_value(b, system);
    json_builder_set_member_name(b, "text");
    json_builder_add_string_value(b, text);
    json_builder_end_object(b);
    g_autoptr(JsonNode) root = json_builder_get_root(b);
    g_autofree char *request = json_to_string(root, FALSE);
    Request *r = g_new0(Request, 1);
    r->cb = cb;
    r->data = data;
    /* A long note on a slow model can take a while. */
    g_dbus_connection_call(bus, "org.stillo.Agent", "/org/stillo/Agent", "org.stillo.Agent.Settings", "Call",
                           g_variant_new("(s)", request), G_VARIANT_TYPE("(s)"), G_DBUS_CALL_FLAGS_NONE, 300000, cancel,
                           called, r);
}
