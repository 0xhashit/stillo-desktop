/* The greetd IPC client: each message is a 32-bit native-endian length and a JSON object. One request is in
 * flight at a time; the caller's state machine ensures that. Requests are written in full before the reply
 * is read asynchronously. A request that carries a secret is built in a locked, undumpable buffer that is
 * wiped as soon as it is written. Any failure is reported as FG_GREETD_BROKEN and the caller fails closed. */
#include "greeter.h"
#include <gio/gio.h>
#include <gio/gunixsocketaddress.h>
#include <json-glib/json-glib.h>
#include <string.h>
#include <sys/mman.h>

#define MAX_REPLY (64 * 1024)

static GSocketConnection *connection;
static gboolean busy;

typedef struct {
    FgGreetdDone done;
    gpointer data;
    guint32 length;
    char *body;
} Pending;

gboolean fg_greetd_busy(void) {
    return busy;
}

gboolean fg_greetd_connect(GError **error) {
    const char *path = g_getenv("GREETD_SOCK");
    if (!path || !*path) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "GREETD_SOCK is not set");
        return FALSE;
    }
    g_autoptr(GSocketClient) client = g_socket_client_new();
    g_autoptr(GSocketAddress) address = g_unix_socket_address_new(path);
    connection = g_socket_client_connect(client, G_SOCKET_CONNECTABLE(address), NULL, error);
    return connection != NULL;
}

/* ---- locked buffers for requests ---- */

typedef struct {
    char *data;
    size_t length, size;
} Buffer;

static gboolean buffer_init(Buffer *b, size_t size) {
    b->size = size;
    b->length = 4; /* room for the length prefix */
    b->data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (b->data == MAP_FAILED) { b->data = NULL; return FALSE; }
    mlock(b->data, size);
    madvise(b->data, size, MADV_DONTDUMP);
    return TRUE;
}

static void buffer_free(Buffer *b) {
    if (!b->data) return;
    explicit_bzero(b->data, b->size);
    munlock(b->data, b->size);
    munmap(b->data, b->size);
    b->data = NULL;
}

static void put(Buffer *b, const char *s, size_t n) {
    if (b->length + n > b->size) return; /* sized up front, cannot happen */
    memcpy(b->data + b->length, s, n);
    b->length += n;
}

static void put_text(Buffer *b, const char *s) {
    put(b, s, strlen(s));
}

/* A JSON string with quotes. UTF-8 passes through; control characters are escaped. */
static void put_string(Buffer *b, const char *s) {
    put(b, "\"", 1);
    for (const unsigned char *c = (const unsigned char *)s; *c; c++) {
        char escape[8];
        if (*c == '"' || *c == '\\') {
            escape[0] = '\\';
            escape[1] = (char)*c;
            put(b, escape, 2);
        } else if (*c < 0x20) {
            g_snprintf(escape, sizeof escape, "\\u%04x", *c);
            put(b, escape, 6);
        } else {
            put(b, (const char *)c, 1);
        }
    }
    put(b, "\"", 1);
}

static size_t string_room(const char *s) {
    return s ? strlen(s) * 6 + 2 : 2;
}

/* ---- replies ---- */

static void reply_free(FgGreetdReply *reply) {
    g_free(reply->error_type);
    g_free(reply->description);
    g_free(reply->message_type);
    g_free(reply->message);
}

static void finish(Pending *p, FgGreetdReply *reply) {
    busy = FALSE;
    FgGreetdDone done = p->done;
    gpointer data = p->data;
    g_free(p->body);
    g_free(p);
    if (done) done(reply, data);
    reply_free(reply);
}

static void broken(Pending *p, const char *why) {
    g_warning("greetd: %s", why);
    FgGreetdReply reply = {.kind = FG_GREETD_BROKEN, .description = g_strdup(why)};
    finish(p, &reply);
}

static char *member(JsonObject *object, const char *name) {
    if (!json_object_has_member(object, name)) return NULL;
    JsonNode *node = json_object_get_member(object, name);
    if (!JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_STRING) return NULL;
    return g_strdup(json_node_get_string(node));
}

static void got_body(GObject *source, GAsyncResult *result, gpointer data) {
    Pending *p = data;
    gsize read = 0;
    g_autoptr(GError) error = NULL;
    if (!g_input_stream_read_all_finish(G_INPUT_STREAM(source), result, &read, &error) || read != p->length) {
        broken(p, error ? error->message : "short reply");
        return;
    }
    g_autoptr(JsonParser) parser = json_parser_new();
    if (!json_parser_load_from_data(parser, p->body, (gssize)p->length, NULL) ||
        !JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser))) {
        broken(p, "the reply is not a JSON object");
        return;
    }
    JsonObject *object = json_node_get_object(json_parser_get_root(parser));
    g_autofree char *type = member(object, "type");
    FgGreetdReply reply = {0};
    if (g_strcmp0(type, "success") == 0) {
        reply.kind = FG_GREETD_SUCCESS;
    } else if (g_strcmp0(type, "error") == 0) {
        reply.kind = FG_GREETD_ERROR;
        reply.error_type = member(object, "error_type");
        reply.description = member(object, "description");
    } else if (g_strcmp0(type, "auth_message") == 0) {
        reply.kind = FG_GREETD_AUTH_MESSAGE;
        reply.message_type = member(object, "auth_message_type");
        reply.message = member(object, "auth_message");
        const char *known[] = {"visible", "secret", "info", "error"};
        gboolean ok = FALSE;
        for (gsize i = 0; i < G_N_ELEMENTS(known); i++) ok |= g_strcmp0(reply.message_type, known[i]) == 0;
        if (!ok) {
            reply_free(&reply);
            broken(p, "unknown auth message type");
            return;
        }
        if (!reply.message) reply.message = g_strdup("");
    } else {
        broken(p, "unknown reply type");
        return;
    }
    finish(p, &reply);
}

static void got_length(GObject *source, GAsyncResult *result, gpointer data) {
    Pending *p = data;
    gsize read = 0;
    g_autoptr(GError) error = NULL;
    if (!g_input_stream_read_all_finish(G_INPUT_STREAM(source), result, &read, &error) || read != 4) {
        broken(p, error ? error->message : "greetd closed the connection");
        return;
    }
    if (p->length == 0 || p->length > MAX_REPLY) {
        broken(p, "the reply has an impossible length");
        return;
    }
    p->body = g_malloc(p->length + 1);
    p->body[p->length] = 0;
    g_input_stream_read_all_async(g_io_stream_get_input_stream(G_IO_STREAM(connection)), p->body, p->length,
                                  G_PRIORITY_DEFAULT, NULL, got_body, p);
}

/* Write the request (and wipe it), then read the reply. */
static void send_request(Buffer *b, FgGreetdDone done, gpointer data) {
    Pending *p = g_new0(Pending, 1);
    p->done = done;
    p->data = data;
    if (!connection || busy || !b->data) {
        buffer_free(b);
        if (busy) { g_free(p); g_warning("greetd: a request is already in flight"); return; }
        broken(p, "not connected to greetd");
        return;
    }
    busy = TRUE;
    guint32 length = (guint32)(b->length - 4);
    memcpy(b->data, &length, 4);
    g_autoptr(GError) error = NULL;
    gsize written = 0;
    gboolean ok = g_output_stream_write_all(g_io_stream_get_output_stream(G_IO_STREAM(connection)), b->data,
                                            b->length, &written, NULL, &error);
    buffer_free(b);
    if (!ok) {
        broken(p, error ? error->message : "cannot write to greetd");
        return;
    }
    g_input_stream_read_all_async(g_io_stream_get_input_stream(G_IO_STREAM(connection)), &p->length, 4,
                                  G_PRIORITY_DEFAULT, NULL, got_length, p);
}

void fg_greetd_create_session(const char *username, FgGreetdDone done, gpointer data) {
    Buffer b = {0};
    buffer_init(&b, 64 + string_room(username));
    put_text(&b, "{\"type\":\"create_session\",\"username\":");
    put_string(&b, username);
    put_text(&b, "}");
    send_request(&b, done, data);
}

void fg_greetd_respond(const char *response, FgGreetdDone done, gpointer data) {
    Buffer b = {0};
    buffer_init(&b, 96 + string_room(response));
    put_text(&b, "{\"type\":\"post_auth_message_response\"");
    if (response) {
        put_text(&b, ",\"response\":");
        put_string(&b, response);
    }
    put_text(&b, "}");
    send_request(&b, done, data);
}

static void put_list(Buffer *b, char **list) {
    put_text(b, "[");
    for (int i = 0; list && list[i]; i++) {
        if (i) put_text(b, ",");
        put_string(b, list[i]);
    }
    put_text(b, "]");
}

static size_t list_room(char **list) {
    size_t room = 2;
    for (int i = 0; list && list[i]; i++) room += string_room(list[i]) + 1;
    return room;
}

void fg_greetd_start_session(char **command, char **environment, FgGreetdDone done, gpointer data) {
    Buffer b = {0};
    buffer_init(&b, 64 + list_room(command) + list_room(environment));
    put_text(&b, "{\"type\":\"start_session\",\"cmd\":");
    put_list(&b, command);
    put_text(&b, ",\"env\":");
    put_list(&b, environment);
    put_text(&b, "}");
    send_request(&b, done, data);
}

void fg_greetd_cancel(FgGreetdDone done, gpointer data) {
    Buffer b = {0};
    buffer_init(&b, 64);
    put_text(&b, "{\"type\":\"cancel_session\"}");
    send_request(&b, done, data);
}
