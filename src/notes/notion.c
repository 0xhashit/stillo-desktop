/* Notion through its hosted MCP server (https://mcp.notion.com/mcp), with no developer app of our own.
 *
 * Sign-in is OAuth 2.0 with PKCE. The app registers itself as a public client the first time (dynamic client
 * registration), opens the browser at Notion's consent page and catches the answer on a loopback address
 * (http://127.0.0.1:<port>/callback). The tokens live in the keyring; notion.ini in ~/.config/stillo/notes keeps
 * only what Settings shows (workspace name) and the page ids sync uses.
 *
 * Calls go one at a time (Notion asks clients to avoid parallel calls). The access token is refreshed shortly
 * before it runs out; every refresh returns a new refresh token, saved before anything else is sent.
 * STILLO_NOTES_NOTION_URL points at another server (the lab's fake one). */
#include "notes.h"
#include <json-glib/json-glib.h>
#include <libsecret/secret.h>
#include <libsoup/soup.h>
#include <string.h>

#define PROTOCOL "2025-06-18"

static const SecretSchema token_schema = {
    "org.stillo.Notes.Account", SECRET_SCHEMA_NONE,
    {{"service", SECRET_SCHEMA_ATTRIBUTE_STRING}, {NULL, 0}},
    0, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
};

typedef struct {
    char *client_id, *redirect, *access, *refresh, *token_url;
    gint64 expires; /* seconds since the epoch */
} Tokens;

static Tokens *tokens;
static gboolean tokens_loaded;
static char *session_id;
static gboolean initialized;
static SoupSession *http;

static const char *base_url(void) {
    const char *env = g_getenv("STILLO_NOTES_NOTION_URL");
    return env && *env ? env : "https://mcp.notion.com";
}

static SoupSession *session(void) {
    if (!http) {
        http = soup_session_new();
        soup_session_set_user_agent(http, "StilloNotes/1");
        soup_session_set_timeout(http, 60);
    }
    return http;
}

/* ---------------------------------------------------------------- notion.ini (no secrets) */

static char *ini_path(void) {
    return g_build_filename(g_get_user_config_dir(), "stillo", "notes", "notion.ini", NULL);
}

static GKeyFile *ini_load(void) {
    GKeyFile *k = g_key_file_new();
    g_autofree char *path = ini_path();
    g_key_file_load_from_file(k, path, G_KEY_FILE_KEEP_COMMENTS, NULL);
    return k;
}

static void ini_save(GKeyFile *k) {
    g_autofree char *path = ini_path();
    g_autofree char *dir = g_path_get_dirname(path);
    g_mkdir_with_parents(dir, 0700);
    g_key_file_save_to_file(k, path, NULL);
}

char *notion_get(const char *group, const char *key) {
    g_autoptr(GKeyFile) k = ini_load();
    return g_key_file_get_string(k, group, key, NULL);
}

void notion_set(const char *group, const char *key, const char *value) {
    g_autoptr(GKeyFile) k = ini_load();
    if (value) g_key_file_set_string(k, group, key, value);
    else g_key_file_remove_key(k, group, key, NULL);
    ini_save(k);
}

/* ---------------------------------------------------------------- tokens in the keyring */

static void tokens_free(Tokens *t) {
    if (!t) return;
    g_free(t->client_id); g_free(t->redirect); g_free(t->access); g_free(t->refresh); g_free(t->token_url);
    g_free(t);
}

static Tokens *load_tokens(void) {
    if (tokens_loaded) return tokens;
    tokens_loaded = TRUE;
    g_autoptr(GError) error = NULL;
    char *secret = secret_password_lookup_sync(&token_schema, NULL, &error, "service", "notion", NULL);
    if (!secret) return NULL;
    g_autoptr(JsonParser) p = json_parser_new();
    if (json_parser_load_from_data(p, secret, -1, NULL) && JSON_NODE_HOLDS_OBJECT(json_parser_get_root(p))) {
        JsonObject *o = json_node_get_object(json_parser_get_root(p));
        tokens = g_new0(Tokens, 1);
        tokens->client_id = g_strdup(json_object_get_string_member_with_default(o, "client_id", NULL));
        tokens->redirect = g_strdup(json_object_get_string_member_with_default(o, "redirect_uri", NULL));
        tokens->access = g_strdup(json_object_get_string_member_with_default(o, "access_token", NULL));
        tokens->refresh = g_strdup(json_object_get_string_member_with_default(o, "refresh_token", NULL));
        tokens->token_url = g_strdup(json_object_get_string_member_with_default(o, "token_endpoint", NULL));
        tokens->expires = json_object_get_int_member_with_default(o, "expires_at", 0);
    }
    secret_password_free(secret);
    return tokens;
}

static gboolean save_tokens(Tokens *t, GError **error) {
    g_autoptr(JsonBuilder) b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "client_id"); json_builder_add_string_value(b, t->client_id);
    json_builder_set_member_name(b, "redirect_uri"); json_builder_add_string_value(b, t->redirect);
    json_builder_set_member_name(b, "access_token"); json_builder_add_string_value(b, t->access);
    json_builder_set_member_name(b, "refresh_token"); json_builder_add_string_value(b, t->refresh);
    json_builder_set_member_name(b, "token_endpoint"); json_builder_add_string_value(b, t->token_url);
    json_builder_set_member_name(b, "expires_at"); json_builder_add_int_value(b, t->expires);
    json_builder_end_object(b);
    g_autoptr(JsonGenerator) g = json_generator_new();
    g_autoptr(JsonNode) root = json_builder_get_root(b);
    json_generator_set_root(g, root);
    g_autofree char *text = json_generator_to_data(g, NULL);
    return secret_password_store_sync(&token_schema, SECRET_COLLECTION_DEFAULT, "Notion (Stillo Notes)", text, NULL,
                                      error, "service", "notion", NULL);
}

gboolean notion_signed_in(void) {
    Tokens *t = load_tokens();
    return t && t->refresh && t->access;
}

void notion_sign_out(void) {
    secret_password_clear_sync(&token_schema, NULL, NULL, "service", "notion", NULL);
    tokens_free(tokens);
    tokens = NULL;
    tokens_loaded = TRUE;
    g_clear_pointer(&session_id, g_free);
    initialized = FALSE;
    /* Sync's page ids stay: signing in to the same workspace again carries on where it was. */
    g_autoptr(GKeyFile) k = ini_load();
    g_key_file_remove_group(k, "account", NULL);
    ini_save(k);
}

/* ---------------------------------------------------------------- small HTTP helpers */

typedef void (*HttpDone)(guint status, GBytes *body, SoupMessage *msg, const char *error, gpointer data);
typedef struct {
    HttpDone done;
    gpointer data;
} HttpCall;

static void http_done(GObject *src, GAsyncResult *res, gpointer user) {
    HttpCall *c = user;
    SoupMessage *msg = soup_session_get_async_result_message(SOUP_SESSION(src), res);
    g_autoptr(GError) error = NULL;
    g_autoptr(GBytes) body = soup_session_send_and_read_finish(SOUP_SESSION(src), res, &error);
    c->done(error ? 0 : soup_message_get_status(msg), body, msg, error ? error->message : NULL, c->data);
    g_free(c);
}

static gboolean http_bad(gpointer data) {
    HttpCall *c = data;
    c->done(0, NULL, NULL, "The Notion address is not valid.", c->data);
    g_free(c);
    return G_SOURCE_REMOVE;
}

static void http_send(SoupMessage *msg, HttpDone done, gpointer data) {
    if (!msg) { /* a bad STILLO_NOTES_NOTION_URL */
        HttpCall *c = g_new0(HttpCall, 1);
        c->done = done;
        c->data = data;
        g_idle_add(http_bad, c);
        return;
    }
    HttpCall *c = g_new0(HttpCall, 1);
    c->done = done;
    c->data = data;
    soup_session_send_and_read_async(session(), msg, G_PRIORITY_DEFAULT, NULL, http_done, c);
    g_object_unref(msg);
}

static SoupMessage *form_post(const char *url, GHashTable *form) {
    SoupMessage *msg = soup_message_new_from_encoded_form("POST", url, soup_form_encode_hash(form));
    soup_message_headers_replace(soup_message_get_request_headers(msg), "Accept", "application/json");
    return msg;
}

static JsonObject *parse_object(GBytes *body, JsonParser **keep) {
    if (!body) return NULL;
    gsize len = 0;
    const char *data = g_bytes_get_data(body, &len);
    JsonParser *p = json_parser_new();
    if (!data || !json_parser_load_from_data(p, data, len, NULL) || !JSON_NODE_HOLDS_OBJECT(json_parser_get_root(p))) {
        g_object_unref(p);
        return NULL;
    }
    *keep = p;
    return json_node_get_object(json_parser_get_root(p));
}

static char *random_token(int bytes) {
    guint8 buf[64];
    for (int i = 0; i < bytes; i++) buf[i] = g_random_int_range(0, 256);
    g_autofree char *b64 = g_base64_encode(buf, bytes);
    GString *s = g_string_new(NULL); /* base64url without padding */
    for (char *p = b64; *p; p++)
        if (*p == '+') g_string_append_c(s, '-');
        else if (*p == '/') g_string_append_c(s, '_');
        else if (*p != '=') g_string_append_c(s, *p);
    return g_string_free(s, FALSE);
}

static char *pkce_challenge(const char *verifier) {
    g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
    g_checksum_update(sum, (const guchar *)verifier, strlen(verifier));
    guint8 digest[32];
    gsize len = sizeof digest;
    g_checksum_get_digest(sum, digest, &len);
    g_autofree char *b64 = g_base64_encode(digest, len);
    GString *s = g_string_new(NULL);
    for (char *p = b64; *p; p++)
        if (*p == '+') g_string_append_c(s, '-');
        else if (*p == '/') g_string_append_c(s, '_');
        else if (*p != '=') g_string_append_c(s, *p);
    return g_string_free(s, FALSE);
}

/* ---------------------------------------------------------------- sign-in */

typedef struct {
    NotionDone done;
    gpointer data;
    char *authorize, *token, *registration, *issuer;
    char *verifier, *state, *redirect, *client_id;
    GSocketService *server;
    guint timeout;
    gboolean finished;
} SignIn;

static SignIn *signing_in;

static void sign_in_finish(SignIn *s, const char *error) {
    if (s->finished) return;
    s->finished = TRUE;
    if (s->server) {
        g_socket_service_stop(s->server);
        g_socket_listener_close(G_SOCKET_LISTENER(s->server));
        g_clear_object(&s->server);
    }
    if (s->timeout) g_source_remove(s->timeout);
    if (s->done) s->done(error == NULL, error, s->data);
    if (signing_in == s) signing_in = NULL;
    g_free(s->authorize); g_free(s->token); g_free(s->registration); g_free(s->issuer);
    g_free(s->verifier); g_free(s->state); g_free(s->redirect); g_free(s->client_id);
    g_free(s);
}

static gboolean sign_in_timeout(gpointer data) {
    SignIn *s = data;
    s->timeout = 0;
    sign_in_finish(s, "The sign-in took too long. Try again.");
    return G_SOURCE_REMOVE;
}

static void token_done(guint status, GBytes *body, SoupMessage *msg, const char *error, gpointer data) {
    (void)msg;
    SignIn *s = data;
    g_autoptr(JsonParser) keep = NULL;
    JsonObject *o = parse_object(body, &keep);
    const char *access = o ? json_object_get_string_member_with_default(o, "access_token", NULL) : NULL;
    if (error || status != 200 || !access) {
        g_autofree char *why = g_strdup_printf("Notion did not accept the sign-in (%s).",
                                               error ? error : o ? json_object_get_string_member_with_default(o, "error", "error") : "no answer");
        sign_in_finish(s, why);
        return;
    }
    Tokens *t = g_new0(Tokens, 1);
    t->client_id = g_strdup(s->client_id);
    t->redirect = g_strdup(s->redirect);
    t->access = g_strdup(access);
    t->refresh = g_strdup(json_object_get_string_member_with_default(o, "refresh_token", NULL));
    t->token_url = g_strdup(s->token);
    t->expires = g_get_real_time() / G_USEC_PER_SEC + json_object_get_int_member_with_default(o, "expires_in", 3600);
    g_autoptr(GError) e = NULL;
    if (!save_tokens(t, &e)) {
        tokens_free(t);
        g_autofree char *why = g_strdup_printf("Could not keep the sign-in in the keyring: %s", e->message);
        sign_in_finish(s, why);
        return;
    }
    tokens_free(tokens);
    tokens = t;
    tokens_loaded = TRUE;
    g_clear_pointer(&session_id, g_free);
    initialized = FALSE;
    g_autoptr(GKeyFile) k = ini_load();
    const char *workspace = json_object_get_string_member_with_default(o, "workspace_name", NULL);
    g_key_file_set_string(k, "account", "workspace", workspace && *workspace ? workspace : "Notion");
    const char *email = json_object_get_string_member_with_default(o, "email_domain", NULL);
    if (email) g_key_file_set_string(k, "account", "email-domain", email);
    g_key_file_remove_key(k, "account", "needs-sign-in", NULL);
    ini_save(k);
    sign_in_finish(s, NULL);
}

static const char *page_done =
    "<!DOCTYPE html><html><head><meta charset=utf-8><title>Stillo Notes</title><style>body{font:16px Inter,sans-serif;"
    "background:#1e1e20;color:#f2f2f7;display:flex;align-items:center;justify-content:center;height:90vh}"
    "div{text-align:center}p{color:#98989f}</style></head><body><div><h2>%s</h2><p>%s</p></div></body></html>";

static gboolean on_callback(GSocketService *service, GSocketConnection *conn, GObject *source, gpointer data) {
    (void)service; (void)source;
    SignIn *s = data;
    GInputStream *in = g_io_stream_get_input_stream(G_IO_STREAM(conn));
    char buf[8192];
    gssize n = g_input_stream_read(in, buf, sizeof buf - 1, NULL, NULL); /* the request line is all we need */
    if (n <= 0) return TRUE;
    buf[n] = 0;
    char *line_end = strstr(buf, "\r\n");
    if (line_end) *line_end = 0;
    /* GET /callback?code=…&state=… HTTP/1.1 */
    char *path = strchr(buf, ' ');
    char *end = path ? strchr(path + 1, ' ') : NULL;
    if (!path || !end) return TRUE;
    *end = 0;
    path++;
    g_autoptr(GHashTable) q = NULL;
    char *qm = strchr(path, '?');
    gboolean is_callback = g_str_has_prefix(path, "/callback");
    if (qm) q = soup_form_decode(qm + 1);
    const char *code = q ? g_hash_table_lookup(q, "code") : NULL;
    const char *state = q ? g_hash_table_lookup(q, "state") : NULL;
    const char *iss = q ? g_hash_table_lookup(q, "iss") : NULL;
    const char *err = q ? g_hash_table_lookup(q, "error") : NULL;
    gboolean ok = is_callback && code && g_strcmp0(state, s->state) == 0 && (!iss || !s->issuer || g_str_equal(iss, s->issuer));
    g_autofree char *html = g_strdup_printf(page_done, ok ? "You’re signed in to Notion" : "Sign-in was not completed",
                                            ok ? "You can close this tab and go back to Notes." : "You can close this tab and try again from Settings.");
    g_autofree char *reply = g_strdup_printf("HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                                             "Content-Length: %zu\r\nConnection: close\r\n\r\n%s", strlen(html), html);
    GOutputStream *out = g_io_stream_get_output_stream(G_IO_STREAM(conn));
    g_output_stream_write_all(out, reply, strlen(reply), NULL, NULL, NULL);
    g_io_stream_close(G_IO_STREAM(conn), NULL, NULL);
    if (!is_callback) return TRUE; /* favicon and the like */
    if (!ok) {
        sign_in_finish(s, err && g_str_equal(err, "access_denied") ? "Notion access was not allowed." : "Notion sign-in did not complete.");
        return TRUE;
    }
    g_autoptr(GHashTable) form = g_hash_table_new(g_str_hash, g_str_equal);
    g_autofree char *resource = g_strconcat(base_url(), "/mcp", NULL);
    g_hash_table_insert(form, "grant_type", "authorization_code");
    g_hash_table_insert(form, "code", (char *)code);
    g_hash_table_insert(form, "redirect_uri", s->redirect);
    g_hash_table_insert(form, "client_id", s->client_id);
    g_hash_table_insert(form, "code_verifier", s->verifier);
    g_hash_table_insert(form, "resource", resource);
    http_send(form_post(s->token, form), token_done, s);
    return TRUE;
}

static void open_browser(SignIn *s) {
    g_autofree char *resource = g_strconcat(base_url(), "/mcp", NULL);
    g_autofree char *challenge = pkce_challenge(s->verifier);
    g_autofree char *e_client = g_uri_escape_string(s->client_id, NULL, FALSE);
    g_autofree char *e_redirect = g_uri_escape_string(s->redirect, NULL, FALSE);
    g_autofree char *e_resource = g_uri_escape_string(resource, NULL, FALSE);
    g_autofree char *url = g_strdup_printf("%s%sresponse_type=code&client_id=%s&redirect_uri=%s&state=%s"
                                           "&code_challenge=%s&code_challenge_method=S256&resource=%s&prompt=consent",
                                           s->authorize, strchr(s->authorize, '?') ? "&" : "?", e_client, e_redirect,
                                           s->state, challenge, e_resource);
    const char *opener = g_getenv("STILLO_NOTES_OPEN_URL"); /* the lab answers the consent page itself */
    g_autoptr(GError) error = NULL;
    if (opener && *opener) {
        const char *argv[] = {opener, url, NULL};
        g_spawn_async(NULL, (char **)argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, &error);
    } else
        g_app_info_launch_default_for_uri(url, NULL, &error);
    if (error) sign_in_finish(s, "Could not open the browser for the Notion sign-in.");
}

static void register_done(guint status, GBytes *body, SoupMessage *msg, const char *error, gpointer data) {
    (void)msg;
    SignIn *s = data;
    g_autoptr(JsonParser) keep = NULL;
    JsonObject *o = parse_object(body, &keep);
    const char *id = o ? json_object_get_string_member_with_default(o, "client_id", NULL) : NULL;
    if (error || (status != 200 && status != 201) || !id) {
        g_autofree char *why = g_strdup_printf("Notion did not register Stillo Notes (%s).", error ? error : "HTTP error");
        sign_in_finish(s, why);
        return;
    }
    s->client_id = g_strdup(id);
    open_browser(s);
}

static void start_registration(SignIn *s) {
    /* A loopback port of our own for the answer from the browser. */
    s->server = g_socket_service_new();
    g_autoptr(GInetAddress) lo = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
    g_autoptr(GSocketAddress) any = g_inet_socket_address_new(lo, 0);
    g_autoptr(GSocketAddress) bound = NULL;
    if (!g_socket_listener_add_address(G_SOCKET_LISTENER(s->server), any, G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP,
                                       NULL, &bound, NULL)) {
        sign_in_finish(s, "Could not get ready for the Notion sign-in.");
        return;
    }
    guint16 port = g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(bound));
    s->redirect = g_strdup_printf("http://127.0.0.1:%u/callback", port);
    g_signal_connect(s->server, "incoming", G_CALLBACK(on_callback), s);
    g_socket_service_start(s->server);

    /* A new registration each sign-in: the loopback port changes, and the old grant is replaced anyway. */
    g_autoptr(JsonBuilder) b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "client_name"); json_builder_add_string_value(b, "Stillo Notes");
    json_builder_set_member_name(b, "client_uri"); json_builder_add_string_value(b, "https://stillo.org");
    json_builder_set_member_name(b, "redirect_uris");
    json_builder_begin_array(b); json_builder_add_string_value(b, s->redirect); json_builder_end_array(b);
    json_builder_set_member_name(b, "grant_types");
    json_builder_begin_array(b);
    json_builder_add_string_value(b, "authorization_code"); json_builder_add_string_value(b, "refresh_token");
    json_builder_end_array(b);
    json_builder_set_member_name(b, "response_types");
    json_builder_begin_array(b); json_builder_add_string_value(b, "code"); json_builder_end_array(b);
    json_builder_set_member_name(b, "token_endpoint_auth_method"); json_builder_add_string_value(b, "none");
    json_builder_end_object(b);
    g_autoptr(JsonGenerator) g = json_generator_new();
    g_autoptr(JsonNode) root = json_builder_get_root(b);
    json_generator_set_root(g, root);
    gsize len = 0;
    char *text = json_generator_to_data(g, &len);
    SoupMessage *msg = soup_message_new("POST", s->registration);
    if (!msg) {
        g_free(text);
        sign_in_finish(s, "Notion’s sign-in address is not valid.");
        return;
    }
    soup_message_headers_replace(soup_message_get_request_headers(msg), "Accept", "application/json");
    g_autoptr(GBytes) bytes = g_bytes_new_take(text, len);
    soup_message_set_request_body_from_bytes(msg, "application/json", bytes);
    http_send(msg, register_done, s);
}

static void metadata_done(guint status, GBytes *body, SoupMessage *msg, const char *error, gpointer data) {
    (void)msg; (void)error;
    SignIn *s = data;
    g_autoptr(JsonParser) keep = NULL;
    JsonObject *o = status == 200 ? parse_object(body, &keep) : NULL;
    const char *base = base_url();
#define META(field, key, fallback)                                                                                    \
    s->field = g_strdup(o && json_object_has_member(o, key) ? json_object_get_string_member(o, key) : NULL);           \
    if (!s->field) s->field = g_strconcat(base, fallback, NULL);
    META(authorize, "authorization_endpoint", "/authorize");
    META(token, "token_endpoint", "/token");
    META(registration, "registration_endpoint", "/register");
#undef META
    s->issuer = g_strdup(o ? json_object_get_string_member_with_default(o, "issuer", NULL) : NULL);
    start_registration(s);
}

void notion_sign_in(NotionDone done, gpointer data) {
    if (signing_in) {
        /* A second request (Settings again) restarts the browser step with the same wait. */
        open_browser(signing_in);
        if (done) done(FALSE, "A sign-in is already open in the browser.", data);
        return;
    }
    SignIn *s = signing_in = g_new0(SignIn, 1);
    s->done = done;
    s->data = data;
    s->verifier = random_token(32);
    s->state = random_token(24);
    s->timeout = g_timeout_add_seconds(600, sign_in_timeout, s);
    g_autofree char *url = g_strconcat(base_url(), "/.well-known/oauth-authorization-server", NULL);
    SoupMessage *msg = soup_message_new("GET", url);
    http_send(msg, metadata_done, s);
}

/* ---------------------------------------------------------------- calls, one at a time */

typedef struct {
    char *tool;
    JsonObject *args;
    NotionResult cb;
    gpointer data;
    int attempts;
} Call;

static GQueue calls = G_QUEUE_INIT;
static gboolean busy;
static int next_id = 1;
static JsonObject *tool_schemas; /* tool name -> inputSchema, from tools/list */
static void pump(void);

static void call_free(Call *c) {
    g_free(c->tool);
    if (c->args) json_object_unref(c->args);
    g_free(c);
}

static void needs_sign_in(void) {
    notion_set("account", "needs-sign-in", "true");
}

static void finish_call(Call *c, JsonNode *result, const char *text, const char *error) {
    busy = FALSE;
    if (c->cb) c->cb(result, text, error, c->data);
    call_free(c);
    pump();
}

static void fail_all(const char *error) {
    Call *c;
    busy = FALSE;
    while ((c = g_queue_pop_head(&calls))) {
        if (c->cb) c->cb(NULL, NULL, error, c->data);
        call_free(c);
    }
}

/* The JSON-RPC answer, from a plain JSON body or from an event stream ("data: {…}"). */
static JsonNode *rpc_answer(GBytes *body, SoupMessage *msg, int id) {
    if (!body) return NULL;
    gsize len = 0;
    const char *data = g_bytes_get_data(body, &len);
    const char *type = soup_message_headers_get_content_type(soup_message_get_response_headers(msg), NULL);
    g_autofree char *text = g_strndup(data ? data : "", len);
    g_auto(GStrv) chunks = NULL;
    if (type && g_str_equal(type, "text/event-stream")) {
        GPtrArray *found = g_ptr_array_new();
        g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
        for (int i = 0; lines[i]; i++)
            if (g_str_has_prefix(lines[i], "data:")) g_ptr_array_add(found, g_strdup(g_strchug(lines[i] + 5)));
        g_ptr_array_add(found, NULL);
        chunks = (GStrv)g_ptr_array_free(found, FALSE);
    } else {
        chunks = g_new0(char *, 2);
        chunks[0] = g_strdup(text);
    }
    for (int i = 0; chunks[i]; i++) {
        g_autoptr(JsonParser) p = json_parser_new();
        if (!json_parser_load_from_data(p, chunks[i], -1, NULL)) continue;
        JsonNode *root = json_parser_get_root(p);
        if (!JSON_NODE_HOLDS_OBJECT(root)) continue;
        JsonObject *o = json_node_get_object(root);
        if (json_object_has_member(o, "id") && json_object_get_int_member(o, "id") == id) return json_node_copy(root);
    }
    return NULL;
}

static SoupMessage *rpc_message(const char *method, JsonNode *params, int id, const char *tool) {
    g_autofree char *url = g_strconcat(base_url(), "/mcp", NULL);
    SoupMessage *msg = soup_message_new("POST", url);
    if (!msg) return NULL;
    SoupMessageHeaders *h = soup_message_get_request_headers(msg);
    g_autofree char *bearer = g_strconcat("Bearer ", tokens->access, NULL);
    soup_message_headers_replace(h, "Authorization", bearer);
    soup_message_headers_replace(h, "Accept", "application/json, text/event-stream");
    soup_message_headers_replace(h, "MCP-Protocol-Version", PROTOCOL);
    soup_message_headers_replace(h, "Mcp-Method", method);
    if (tool) soup_message_headers_replace(h, "Mcp-Name", tool);
    if (session_id) soup_message_headers_replace(h, "Mcp-Session-Id", session_id);
    g_autoptr(JsonBuilder) b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "jsonrpc"); json_builder_add_string_value(b, "2.0");
    if (id) { json_builder_set_member_name(b, "id"); json_builder_add_int_value(b, id); }
    json_builder_set_member_name(b, "method"); json_builder_add_string_value(b, method);
    if (params) { json_builder_set_member_name(b, "params"); json_builder_add_value(b, json_node_copy(params)); }
    json_builder_end_object(b);
    g_autoptr(JsonGenerator) g = json_generator_new();
    g_autoptr(JsonNode) root = json_builder_get_root(b);
    json_generator_set_root(g, root);
    gsize len = 0;
    char *text = json_generator_to_data(g, &len);
    g_autoptr(GBytes) bytes = g_bytes_new_take(text, len);
    soup_message_set_request_body_from_bytes(msg, "application/json", bytes);
    return msg;
}

static void send_call(Call *c);

static void refresh_done(guint status, GBytes *body, SoupMessage *msg, const char *error, gpointer data) {
    (void)msg;
    Call *c = data;
    g_autoptr(JsonParser) keep = NULL;
    JsonObject *o = parse_object(body, &keep);
    const char *access = o ? json_object_get_string_member_with_default(o, "access_token", NULL) : NULL;
    if (!access) {
        const char *code = o ? json_object_get_string_member_with_default(o, "error", "") : "";
        if (!error && (g_str_equal(code, "invalid_grant") || g_str_equal(code, "invalid_client") || status == 401)) {
            needs_sign_in();
            g_queue_push_head(&calls, c);
            fail_all("Notion signed Stillo Notes out. Sign in again in Settings > Notes.");
        } else {
            g_queue_push_head(&calls, c);
            fail_all(error ? "Notion can’t be reached right now." : "Notion did not renew the sign-in.");
        }
        return;
    }
    g_free(tokens->access);
    tokens->access = g_strdup(access);
    const char *refresh = json_object_get_string_member_with_default(o, "refresh_token", NULL);
    if (refresh) {
        g_free(tokens->refresh);
        tokens->refresh = g_strdup(refresh);
    }
    tokens->expires = g_get_real_time() / G_USEC_PER_SEC + json_object_get_int_member_with_default(o, "expires_in", 3600);
    save_tokens(tokens, NULL); /* the old refresh token is retired: keep the new one before anything else */
    send_call(c);
}

static void refresh_tokens(Call *c) {
    g_autoptr(GHashTable) form = g_hash_table_new(g_str_hash, g_str_equal);
    g_autofree char *resource = g_strconcat(base_url(), "/mcp", NULL);
    g_autofree char *url = tokens->token_url ? g_strdup(tokens->token_url) : g_strconcat(base_url(), "/token", NULL);
    g_hash_table_insert(form, "grant_type", "refresh_token");
    g_hash_table_insert(form, "refresh_token", tokens->refresh);
    g_hash_table_insert(form, "client_id", tokens->client_id);
    g_hash_table_insert(form, "resource", resource);
    http_send(form_post(url, form), refresh_done, c);
}

static void handle_tool_answer(Call *c, JsonNode *answer) {
    JsonObject *o = json_node_get_object(answer);
    if (json_object_has_member(o, "error")) {
        JsonObject *e = json_object_get_object_member(o, "error");
        const char *m = e ? json_object_get_string_member_with_default(e, "message", "Notion refused the request.") : "Notion refused the request.";
        finish_call(c, NULL, NULL, m);
        return;
    }
    JsonObject *r = json_object_get_object_member(o, "result");
    if (!r) {
        finish_call(c, NULL, NULL, "Notion sent an answer Stillo Notes does not understand.");
        return;
    }
    GString *text = g_string_new(NULL);
    JsonArray *content = json_object_has_member(r, "content") ? json_object_get_array_member(r, "content") : NULL;
    for (guint i = 0; content && i < json_array_get_length(content); i++) {
        JsonObject *part = json_array_get_object_element(content, i);
        if (part && g_strcmp0(json_object_get_string_member_with_default(part, "type", ""), "text") == 0)
            g_string_append(text, json_object_get_string_member_with_default(part, "text", ""));
    }
    gboolean is_error = json_object_get_boolean_member_with_default(r, "isError", FALSE);
    /* The tool's own answer: structured content when there is some, else the text when it is JSON. */
    JsonNode *result = json_object_has_member(r, "structuredContent") ? json_node_copy(json_object_get_member(r, "structuredContent")) : NULL;
    if (!result) {
        g_autoptr(JsonParser) p = json_parser_new();
        if (json_parser_load_from_data(p, text->str, -1, NULL)) result = json_node_copy(json_parser_get_root(p));
    }
    if (is_error) {
        g_autofree char *m = g_strdup(text->len ? text->str : "Notion could not do that.");
        if (result) json_node_unref(result);
        g_string_free(text, TRUE);
        finish_call(c, NULL, NULL, m);
        return;
    }
    finish_call(c, result, text->str, NULL);
    if (result) json_node_unref(result);
    g_string_free(text, TRUE);
}

static void call_done(guint status, GBytes *body, SoupMessage *msg, const char *error, gpointer data) {
    Call *c = data;
    if (error) {
        g_queue_push_head(&calls, c);
        fail_all("Notion can’t be reached right now.");
        return;
    }
    if (status == 401 && c->attempts++ < 1) {
        tokens->expires = 0; /* renew, then try once more */
        refresh_tokens(c);
        return;
    }
    if (status == 404 && session_id && c->attempts++ < 2) { /* the server forgot our session */
        g_clear_pointer(&session_id, g_free);
        initialized = FALSE;
        send_call(c);
        return;
    }
    if (status == 429) {
        finish_call(c, NULL, NULL, "Notion asks to slow down. Sync will try again in a few minutes.");
        return;
    }
    g_autoptr(JsonNode) answer = rpc_answer(body, msg, GPOINTER_TO_INT(g_object_get_data(G_OBJECT(msg), "rpc-id")));
    if (!answer) {
        g_autofree char *m = g_strdup_printf("Notion answered with an error (HTTP %u).", status);
        finish_call(c, NULL, NULL, m);
        return;
    }
    if (g_str_equal(c->tool, "tools/list")) {
        JsonObject *r = json_object_get_object_member(json_node_get_object(answer), "result");
        JsonArray *list = r && json_object_has_member(r, "tools") ? json_object_get_array_member(r, "tools") : NULL;
        if (tool_schemas) json_object_unref(tool_schemas);
        tool_schemas = json_object_new();
        for (guint i = 0; list && i < json_array_get_length(list); i++) {
            JsonObject *t = json_array_get_object_element(list, i);
            const char *name = t ? json_object_get_string_member_with_default(t, "name", NULL) : NULL;
            if (name && json_object_has_member(t, "inputSchema"))
                json_object_set_member(tool_schemas, name, json_node_copy(json_object_get_member(t, "inputSchema")));
        }
        /* Kept for troubleshooting: the tools this Notion offers and their arguments (no account data). */
        g_autofree char *dir = g_build_filename(g_get_user_cache_dir(), "stillo", "notes", NULL);
        g_mkdir_with_parents(dir, 0700);
        g_autofree char *path = g_build_filename(dir, "notion-tools.json", NULL);
        g_autoptr(JsonGenerator) gen = json_generator_new();
        JsonNode *node = json_node_new(JSON_NODE_OBJECT);
        json_node_set_object(node, tool_schemas);
        json_generator_set_root(gen, node);
        json_generator_set_pretty(gen, TRUE);
        json_generator_to_file(gen, path, NULL);
        json_node_unref(node);
        finish_call(c, NULL, NULL, NULL);
        return;
    }
    handle_tool_answer(c, answer);
}

static void initialized_done(guint status, GBytes *body, SoupMessage *msg, const char *error, gpointer data) {
    (void)status; (void)body; (void)msg; (void)error;
    send_call(data);
}

static void initialize_done(guint status, GBytes *body, SoupMessage *msg, const char *error, gpointer data) {
    Call *c = data;
    if (error || status == 401) {
        if (!error && c->attempts++ < 1) {
            tokens->expires = 0;
            refresh_tokens(c);
            return;
        }
        g_queue_push_head(&calls, c);
        fail_all(error ? "Notion can’t be reached right now." : "Notion did not accept the sign-in. Sign in again in Settings > Notes.");
        if (!error) needs_sign_in();
        return;
    }
    (void)body;
    const char *sid = soup_message_headers_get_one(soup_message_get_response_headers(msg), "Mcp-Session-Id");
    g_free(session_id);
    session_id = sid && *sid ? g_strdup(sid) : NULL;
    initialized = TRUE;
    SoupMessage *note = rpc_message("notifications/initialized", NULL, 0, NULL);
    http_send(note, initialized_done, c);
}

static void send_call(Call *c) {
    gint64 now = g_get_real_time() / G_USEC_PER_SEC;
    if (tokens->expires && tokens->expires - now < 600) {
        refresh_tokens(c);
        return;
    }
    if (!initialized) {
        /* initialize once per session (protocol 2025-06-18) */
        g_autoptr(JsonBuilder) b = json_builder_new();
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "protocolVersion"); json_builder_add_string_value(b, PROTOCOL);
        json_builder_set_member_name(b, "capabilities"); json_builder_begin_object(b); json_builder_end_object(b);
        json_builder_set_member_name(b, "clientInfo");
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "name"); json_builder_add_string_value(b, "stillo-notes");
        json_builder_set_member_name(b, "title"); json_builder_add_string_value(b, "Stillo Notes");
        json_builder_set_member_name(b, "version"); json_builder_add_string_value(b, "1.0");
        json_builder_end_object(b);
        json_builder_end_object(b);
        g_autoptr(JsonNode) params = json_builder_get_root(b);
        int id = next_id++;
        SoupMessage *msg = rpc_message("initialize", params, id, NULL);
        http_send(msg, initialize_done, c);
        return;
    }
    int id = next_id++;
    SoupMessage *msg;
    if (g_str_equal(c->tool, "tools/list")) {
        msg = rpc_message("tools/list", NULL, id, NULL);
    } else {
        g_autoptr(JsonBuilder) b = json_builder_new();
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "name"); json_builder_add_string_value(b, c->tool);
        json_builder_set_member_name(b, "arguments");
        JsonNode *args = json_node_new(JSON_NODE_OBJECT);
        json_node_set_object(args, c->args ? c->args : json_object_new());
        json_builder_add_value(b, args);
        json_builder_end_object(b);
        g_autoptr(JsonNode) params = json_builder_get_root(b);
        msg = rpc_message("tools/call", params, id, c->tool);
    }
    if (msg) g_object_set_data(G_OBJECT(msg), "rpc-id", GINT_TO_POINTER(id));
    http_send(msg, call_done, c);
}

static void pump(void) {
    if (busy) return;
    Call *c = g_queue_pop_head(&calls);
    if (!c) return;
    if (!notion_signed_in()) {
        g_queue_push_head(&calls, c);
        fail_all("Sign in to Notion in Settings > Notes.");
        return;
    }
    busy = TRUE;
    static gboolean listed;
    if (!tool_schemas && !listed && !g_str_equal(c->tool, "tools/list")) {
        listed = TRUE; /* once: a server without tools/list still gets the calls */
        /* learn the tools' argument shapes first */
        Call *list = g_new0(Call, 1);
        list->tool = g_strdup("tools/list");
        g_queue_push_head(&calls, c);
        send_call(list);
        return;
    }
    send_call(c);
}

void notion_tool(const char *name, JsonObject *args, NotionResult cb, gpointer data) {
    Call *c = g_new0(Call, 1);
    c->tool = g_strdup(name);
    c->args = args;
    c->cb = cb;
    c->data = data;
    g_queue_push_tail(&calls, c);
    pump();
}

/* Whether the tool's arguments are wrapped in a "data" object (older versions of the server did this). */
static gboolean wants_data(const char *tool) {
    if (!tool_schemas || !json_object_has_member(tool_schemas, tool)) return FALSE;
    JsonObject *s = json_object_get_object_member(tool_schemas, tool);
    JsonObject *props = s && json_object_has_member(s, "properties") ? json_object_get_object_member(s, "properties") : NULL;
    return props && json_object_has_member(props, "data") && !json_object_has_member(props, "page_id") &&
           !json_object_has_member(props, "pages");
}

gboolean notion_has_tool(const char *tool) {
    return !tool_schemas || json_object_has_member(tool_schemas, tool);
}

/* The name of the first array property of a tool's arguments ("page_ids" or whatever this server calls it). */
static char *array_arg(const char *tool, const char *fallback) {
    if (tool_schemas && json_object_has_member(tool_schemas, tool)) {
        JsonObject *s = json_object_get_object_member(tool_schemas, tool);
        if (s && json_object_has_member(s, "properties") && json_object_has_member(s, "data") == FALSE) {
            JsonObject *props = json_object_get_object_member(s, "properties");
            g_autoptr(GList) names = json_object_get_members(props);
            for (GList *l = names; l; l = l->next) {
                JsonObject *p = json_object_get_object_member(props, l->data);
                if (p && g_strcmp0(json_object_get_string_member_with_default(p, "type", ""), "array") == 0)
                    return g_strdup(l->data);
            }
        }
    }
    return g_strdup(fallback);
}

JsonObject *notion_args(const char *tool, JsonObject *inner) {
    if (!wants_data(tool)) return inner;
    JsonObject *outer = json_object_new();
    json_object_set_object_member(outer, "data", inner);
    return outer;
}

/* ---------------------------------------------------------------- pages */

void notion_page_free(NotionPage *p) {
    if (!p) return;
    g_free(p->id); g_free(p->title); g_free(p->url); g_free(p->when); g_free(p->content);
    if (p->children) g_ptr_array_unref(p->children);
    g_free(p);
}

/* A page id from an id or a notion.so URL: the last 32 hex digits, in the dashed form. */
char *notion_page_id(const char *s) {
    if (!s) return NULL;
    char hex[33];
    int n = 0;
    for (const char *p = s + strlen(s); p > s && n < 32;) {
        p--;
        if (g_ascii_isxdigit(*p)) hex[31 - n++] = g_ascii_tolower(*p);
        else if (*p == '-') continue;
        else if (n) break;
        else if (*p == '?' || *p == '#') { n = 0; continue; }
        else break;
    }
    if (n != 32) return NULL;
    hex[32] = 0;
    return g_strdup_printf("%.8s-%.4s-%.4s-%.4s-%.12s", hex, hex + 8, hex + 12, hex + 16, hex + 20);
}

static NotionPage *page_from(JsonObject *o) {
    NotionPage *p = g_new0(NotionPage, 1);
    const char *id = json_object_get_string_member_with_default(o, "id", NULL);
    const char *url = json_object_get_string_member_with_default(o, "url", NULL);
    p->id = notion_page_id(id ? id : url);
    p->url = g_strdup(url);
    const char *title = json_object_get_string_member_with_default(o, "title", NULL);
    p->title = g_strdup(title && *title ? title : "Untitled");
    p->when = g_strdup(json_object_get_string_member_with_default(o, "timestamp", NULL));
    if (!p->id) {
        notion_page_free(p);
        return NULL;
    }
    return p;
}

typedef struct {
    NotionPages cb;
    NotionPageDone page_cb;
    NotionDone done;
    gpointer data;
} Wrap;

static void search_answer(JsonNode *result, const char *text, const char *error, gpointer data) {
    (void)text;
    Wrap *w = data;
    GPtrArray *pages = g_ptr_array_new_with_free_func((GDestroyNotify)notion_page_free);
    JsonObject *o = result && JSON_NODE_HOLDS_OBJECT(result) ? json_node_get_object(result) : NULL;
    JsonArray *list = o && json_object_has_member(o, "results") ? json_object_get_array_member(o, "results")
                    : o && json_object_has_member(o, "pages") ? json_object_get_array_member(o, "pages") : NULL;
    for (guint i = 0; list && i < json_array_get_length(list); i++) {
        JsonObject *e = json_array_get_object_element(list, i);
        if (!e) continue;
        const char *type = json_object_get_string_member_with_default(e, "type", "page");
        if (!g_str_equal(type, "page")) continue;
        NotionPage *p = page_from(e);
        if (p) g_ptr_array_add(pages, p);
    }
    w->cb(error ? NULL : pages, error, w->data);
    g_ptr_array_unref(pages);
    g_free(w);
}

void notion_search(const char *query, NotionPages cb, gpointer data) {
    Wrap *w = g_new0(Wrap, 1);
    w->cb = cb;
    w->data = data;
    JsonObject *a = json_object_new();
    if (query && *query) {
        json_object_set_string_member(a, "query", query);
        notion_tool("notion-search", notion_args("notion-search", a), search_answer, w);
    } else if (notion_has_tool("notion-list-pages")) {
        json_object_set_string_member(a, "source", "recent");
        json_object_set_int_member(a, "limit", 50);
        notion_tool("notion-list-pages", notion_args("notion-list-pages", a), search_answer, w);
    } else {
        json_object_set_string_member(a, "query", "");
        notion_tool("notion-search", notion_args("notion-search", a), search_answer, w);
    }
}

/* Text between <tag…> and </tag>, or NULL. */
static char *between(const char *text, const char *tag) {
    g_autofree char *open = g_strdup_printf("<%s", tag), *close = g_strdup_printf("</%s>", tag);
    const char *a = strstr(text, open);
    if (!a) return NULL;
    a = strchr(a, '>');
    if (!a) return NULL;
    a++;
    const char *b = strstr(a, close);
    if (!b) return NULL;
    if (*a == '\n') a++;
    while (b > a && b[-1] == '\n') b--;
    return g_strndup(a, b - a);
}

/* Unescapes the few entities Notion uses in tag text. */
static char *unescape(const char *s) {
    GString *o = g_string_new(NULL);
    for (const char *p = s; *p; p++) {
        if (*p == '&') {
            if (g_str_has_prefix(p, "&amp;")) { g_string_append_c(o, '&'); p += 4; continue; }
            if (g_str_has_prefix(p, "&lt;")) { g_string_append_c(o, '<'); p += 3; continue; }
            if (g_str_has_prefix(p, "&gt;")) { g_string_append_c(o, '>'); p += 3; continue; }
            if (g_str_has_prefix(p, "&quot;")) { g_string_append_c(o, '"'); p += 5; continue; }
        }
        g_string_append_c(o, *p);
    }
    return g_string_free(o, FALSE);
}

static void fetch_answer(JsonNode *result, const char *text, const char *error, gpointer data) {
    Wrap *w = data;
    if (error) {
        w->page_cb(NULL, error, w->data);
        g_free(w);
        return;
    }
    JsonObject *o = result && JSON_NODE_HOLDS_OBJECT(result) ? json_node_get_object(result) : NULL;
    const char *body = o && json_object_has_member(o, "text") ? json_object_get_string_member(o, "text") : text;
    NotionPage *p = g_new0(NotionPage, 1);
    const char *url = o ? json_object_get_string_member_with_default(o, "url", NULL) : NULL;
    p->url = g_strdup(url);
    p->title = g_strdup(o ? json_object_get_string_member_with_default(o, "title", NULL) : NULL);
    /* <page url="…"> … <properties>{"title":"…"}</properties> <content>Markdown</content> </page> */
    const char *page_tag = body ? strstr(body, "<page url=\"") : NULL;
    if (!p->url && page_tag) {
        const char *a = page_tag + 11, *b = strchr(a, '"');
        if (b) p->url = g_strndup(a, b - a);
    }
    p->id = notion_page_id(p->url);
    if (!p->title && body) {
        g_autofree char *props = between(body, "properties");
        g_autoptr(JsonParser) jp = json_parser_new();
        if (props && json_parser_load_from_data(jp, props, -1, NULL) && JSON_NODE_HOLDS_OBJECT(json_parser_get_root(jp)))
            p->title = g_strdup(json_object_get_string_member_with_default(json_node_get_object(json_parser_get_root(jp)), "title", NULL));
    }
    if (!p->title) p->title = g_strdup("Untitled");
    g_autofree char *content = body ? between(body, "content") : NULL;
    p->content = content ? g_steal_pointer(&content) : g_strdup(body && !page_tag ? body : "");
    /* Child pages appear as <page url="…">Title</page> lines in the content. */
    p->children = g_ptr_array_new_with_free_func((GDestroyNotify)notion_page_free);
    for (const char *s = p->content; (s = strstr(s, "<page url=\""));) {
        const char *a = s + 11, *b = strchr(a, '"');
        const char *gt = b ? strchr(b, '>') : NULL;
        const char *close = gt ? strstr(gt, "</page>") : NULL;
        if (!close) break;
        NotionPage *child = g_new0(NotionPage, 1);
        child->url = g_strndup(a, b - a);
        child->id = notion_page_id(child->url);
        g_autofree char *raw = g_strndup(gt + 1, close - gt - 1);
        child->title = unescape(raw);
        if (child->id) g_ptr_array_add(p->children, child);
        else notion_page_free(child);
        s = close + 7;
    }
    w->page_cb(p->id || p->content ? p : NULL, p->id || p->content ? NULL : "Notion sent a page Stillo Notes can’t read.", w->data);
    notion_page_free(p);
    g_free(w);
}

void notion_fetch(const char *id, NotionPageDone cb, gpointer data) {
    Wrap *w = g_new0(Wrap, 1);
    w->page_cb = cb;
    w->data = data;
    JsonObject *a = json_object_new();
    json_object_set_string_member(a, "id", id);
    notion_tool("notion-fetch", notion_args("notion-fetch", a), fetch_answer, w);
}

/* The id of the first page in an answer: {"pages":[{"id"|"url"}]} or any notion.so URL in the text. */
static char *first_page_id(JsonNode *result, const char *text) {
    JsonObject *o = result && JSON_NODE_HOLDS_OBJECT(result) ? json_node_get_object(result) : NULL;
    JsonArray *pages = o && json_object_has_member(o, "pages") ? json_object_get_array_member(o, "pages") : NULL;
    if (pages && json_array_get_length(pages)) {
        JsonObject *e = json_array_get_object_element(pages, 0);
        const char *id = e ? json_object_get_string_member_with_default(e, "id", NULL) : NULL;
        const char *url = e ? json_object_get_string_member_with_default(e, "url", NULL) : NULL;
        char *found = notion_page_id(id ? id : url);
        if (found) return found;
    }
    if (o && json_object_has_member(o, "id")) {
        char *found = notion_page_id(json_object_get_string_member_with_default(o, "id", NULL));
        if (found) return found;
    }
    /* any 32-hex run in the text */
    g_autoptr(GRegex) re = g_regex_new("[0-9a-f]{8}-?[0-9a-f]{4}-?[0-9a-f]{4}-?[0-9a-f]{4}-?[0-9a-f]{12}", G_REGEX_CASELESS, 0, NULL);
    g_autoptr(GMatchInfo) m = NULL;
    if (text && g_regex_match(re, text, 0, &m)) {
        g_autofree char *hit = g_match_info_fetch(m, 0);
        return notion_page_id(hit);
    }
    return NULL;
}

static void create_answer(JsonNode *result, const char *text, const char *error, gpointer data) {
    Wrap *w = data;
    g_autofree char *id = error ? NULL : first_page_id(result, text);
    NotionPage p = {.id = id};
    w->page_cb(id ? &p : NULL, error ? error : id ? NULL : "Notion did not say which page it made.", w->data);
    g_free(w);
}

void notion_create(const char *parent, const char *title, const char *content, NotionPageDone cb, gpointer data) {
    Wrap *w = g_new0(Wrap, 1);
    w->page_cb = cb;
    w->data = data;
    JsonObject *a = json_object_new();
    JsonObject *page = json_object_new();
    JsonObject *props = json_object_new();
    json_object_set_string_member(props, "title", title && *title ? title : "Untitled");
    json_object_set_object_member(page, "properties", props);
    json_object_set_string_member(page, "content", content ? content : "");
    JsonArray *pages = json_array_new();
    json_array_add_object_element(pages, page);
    json_object_set_array_member(a, "pages", pages);
    if (parent) {
        JsonObject *par = json_object_new();
        json_object_set_string_member(par, "page_id", parent);
        json_object_set_object_member(a, "parent", par);
    }
    notion_tool("notion-create-pages", notion_args("notion-create-pages", a), create_answer, w);
}

static void done_answer(JsonNode *result, const char *text, const char *error, gpointer data) {
    (void)result; (void)text;
    Wrap *w = data;
    if (w->done) w->done(error == NULL, error, w->data);
    g_free(w);
}

static void update_page(const char *id, JsonObject *a, NotionDone cb, gpointer data) {
    Wrap *w = g_new0(Wrap, 1);
    w->done = cb;
    w->data = data;
    json_object_set_string_member(a, "page_id", id);
    notion_tool("notion-update-page", notion_args("notion-update-page", a), done_answer, w);
}

void notion_update(const char *id, const char *title, const char *content, NotionDone cb, gpointer data) {
    if (title) {
        JsonObject *a = json_object_new();
        json_object_set_string_member(a, "command", "update_properties");
        JsonObject *props = json_object_new();
        json_object_set_string_member(props, "title", *title ? title : "Untitled");
        json_object_set_object_member(a, "properties", props);
        update_page(id, a, content ? NULL : cb, content ? NULL : data);
    }
    if (content) {
        JsonObject *a = json_object_new();
        json_object_set_string_member(a, "command", "replace_content");
        json_object_set_string_member(a, "new_str", content);
        update_page(id, a, cb, data);
    }
}

static void pages_call(const char *tool, const char *fallback, const char *id, const char *parent, NotionDone cb, gpointer data) {
    Wrap *w = g_new0(Wrap, 1);
    w->done = cb;
    w->data = data;
    JsonObject *a = json_object_new();
    g_autofree char *key = array_arg(tool, fallback);
    JsonArray *ids = json_array_new();
    json_array_add_string_element(ids, id);
    json_object_set_array_member(a, key, ids);
    if (g_str_equal(tool, "notion-delete-pages")) json_object_set_boolean_member(a, "user_confirmed", TRUE);
    if (parent) {
        JsonObject *par = json_object_new();
        json_object_set_string_member(par, "page_id", parent);
        json_object_set_object_member(a, "new_parent", par);
    }
    notion_tool(tool, notion_args(tool, a), done_answer, w);
}

void notion_trash(const char *id, gboolean trash, NotionDone cb, gpointer data) {
    /* Notion keeps deleted pages in its own Trash for 30 days, like Recently Deleted. */
    pages_call(trash ? "notion-delete-pages" : "notion-restore-pages", "page_ids", id, NULL, cb, data);
}

void notion_move(const char *id, const char *parent, NotionDone cb, gpointer data) {
    pages_call("notion-move-pages", "page_or_database_ids", id, parent, cb, data);
}

gboolean notion_busy(void) {
    return busy || calls.length > 0;
}
