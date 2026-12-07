/* HTTP + WebSocket server: static UI (GResource), REST API, live push over /ws. */
#include "ewd.h"

#include <libsoup/soup.h>
#include <math.h>
#include <string.h>

static SoupServer *server;
static GList *ws_clients;  /* SoupWebsocketConnection* */
static guint status_id, status_periodic_id;

/* ---- helpers ------------------------------------------------------------ */

static void reply_text(SoupServerMessage *msg, guint status, const char *ctype, char *body_take)
{
    soup_server_message_set_status(msg, status, NULL);
    SoupMessageHeaders *h = soup_server_message_get_response_headers(msg);
    soup_message_headers_replace(h, "Cache-Control", "no-store");
    soup_server_message_set_response(msg, ctype, SOUP_MEMORY_TAKE, body_take, strlen(body_take));
}

static void reply_json(SoupServerMessage *msg, guint status, JsonNode *node)
{
    reply_text(msg, status, "application/json", json_node_to_compact(node));
}

static void reply_error(SoupServerMessage *msg, guint status, const char *message)
{
    GString *s = g_string_new("{\"error\":");
    json_escape_append(s, message);
    g_string_append_c(s, '}');
    reply_text(msg, status, "application/json", g_string_free(s, FALSE));
}

static void reply_ok(SoupServerMessage *msg)
{
    reply_text(msg, 200, "application/json", g_strdup("{\"ok\":true}"));
}

static guint status_for_error(GError *e)
{
    if (e->domain != G_IO_ERROR)
        return 400;
    switch (e->code) {
    case G_IO_ERROR_NOT_FOUND: return 404;
    case G_IO_ERROR_EXISTS: return 409;
    case G_IO_ERROR_PERMISSION_DENIED: return 403;
    case G_IO_ERROR_NOT_CONNECTED: return 409;
    default: return 400;
    }
}

static JsonObject *request_object(SoupServerMessage *msg, JsonNode **keep, GError **error)
{
    SoupMessageBody *body = soup_server_message_get_request_body(msg);
    g_autoptr(GBytes) bytes = soup_message_body_flatten(body);
    gsize len;
    const char *data = g_bytes_get_data(bytes, &len);
    if (!len) {
        *keep = json_node_new(JSON_NODE_OBJECT);
        json_node_take_object(*keep, json_object_new());
        return json_node_get_object(*keep);
    }
    *keep = json_parse_string(data, len, error);
    if (!*keep)
        return NULL;
    if (!JSON_NODE_HOLDS_OBJECT(*keep)) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "expected a JSON object");
        return NULL;
    }
    return json_node_get_object(*keep);
}

static double query_num(GHashTable *q, const char *k, double def)
{
    const char *v = q ? g_hash_table_lookup(q, k) : NULL;
    if (!v || !*v)
        return def;
    char *end;
    double d = g_ascii_strtod(v, &end);
    return end != v ? d : def;
}

/* ---- auth --------------------------------------------------------------- */

static gboolean token_ok(SoupServerMessage *msg)
{
    if (!cfg->auth_token)
        return TRUE;
    GUri *uri = soup_server_message_get_uri(msg);
    const char *q = g_uri_get_query(uri);
    if (q) {
        g_autoptr(GHashTable) qt = g_uri_parse_params(q, -1, "&", G_URI_PARAMS_NONE, NULL);
        const char *t = qt ? g_hash_table_lookup(qt, "token") : NULL;
        if (t && !strcmp(t, cfg->auth_token))
            return TRUE;
    }
    SoupMessageHeaders *h = soup_server_message_get_request_headers(msg);
    const char *auth = soup_message_headers_get_one(h, "Authorization");
    if (auth && g_str_has_prefix(auth, "Bearer ") && !strcmp(auth + 7, cfg->auth_token))
        return TRUE;
    const char *cookie = soup_message_headers_get_one(h, "Cookie");
    if (cookie) {
        g_auto(GStrv) parts = g_strsplit(cookie, ";", -1);
        for (char **p = parts; *p; p++) {
            char *c = g_strstrip(*p);
            if (g_str_has_prefix(c, "ewd_token=") && !strcmp(c + 13, cfg->auth_token))
                return TRUE;
        }
    }
    return FALSE;
}

static void early_handler(SoupServer *srv, SoupServerMessage *msg, const char *path, GHashTable *query, gpointer ud)
{
    if (!token_ok(msg))
        reply_error(msg, 401, "missing or invalid token (open the UI as /?token=...)");
}

/* ---- static files --------------------------------------------------------- */

static const char *content_type(const char *path)
{
    if (g_str_has_suffix(path, ".html")) return "text/html; charset=utf-8";
    if (g_str_has_suffix(path, ".js")) return "text/javascript; charset=utf-8";
    if (g_str_has_suffix(path, ".css")) return "text/css; charset=utf-8";
    if (g_str_has_suffix(path, ".svg")) return "image/svg+xml";
    return "application/octet-stream";
}

static void static_handler(SoupServer *srv, SoupServerMessage *msg, const char *path, GHashTable *query, gpointer ud)
{
    const char *method = soup_server_message_get_method(msg);
    if (method != SOUP_METHOD_GET && method != SOUP_METHOD_HEAD) {
        reply_error(msg, 405, "method not allowed");
        return;
    }
    if (!strcmp(path, "/"))
        path = "/index.html";
    if (strstr(path, "..")) {
        reply_error(msg, 404, "not found");
        return;
    }
    g_autofree char *rpath = g_strconcat("/ewd/web", path, NULL);
    GBytes *bytes = g_resources_lookup_data(rpath, G_RESOURCE_LOOKUP_FLAGS_NONE, NULL);
    if (!bytes) {
        reply_error(msg, 404, "not found");
        return;
    }
    SoupMessageHeaders *h = soup_server_message_get_response_headers(msg);
    if (cfg->auth_token && query && g_hash_table_lookup(query, "token")) {
        g_autofree char *cookie = g_strdup_printf("ewd_token=%s; Path=/; HttpOnly; SameSite=Strict", cfg->auth_token);
        soup_message_headers_append(h, "Set-Cookie", cookie);
    }
    soup_message_headers_replace(h, "Cache-Control", "no-cache");
    soup_message_headers_set_content_type(h, content_type(path), NULL);
    soup_message_body_append_bytes(soup_server_message_get_response_body(msg), bytes);
    soup_server_message_set_status(msg, 200, NULL);
    g_bytes_unref(bytes);
}

/* ---- API ---------------------------------------------------------------- */

static void api_devices(SoupServerMessage *msg, const char *method, char **parts, int np)
{
    /* parts: ["devices", name?, action?] */
    g_autoptr(GError) err = NULL;
    g_autoptr(JsonNode) body = NULL;
    if (np == 1) {
        if (method == SOUP_METHOD_GET) {
            g_autoptr(JsonNode) st = devmgr_status_json();
            reply_json(msg, 200, json_object_get_member(json_node_get_object(st), "devices"));
            return;
        }
        if (method == SOUP_METHOD_POST) {
            JsonObject *o = request_object(msg, &body, &err);
            DeviceSpec s;
            if (!o || !devmgr_spec_from_json(o, &s, &err)) {
                reply_error(msg, 400, err->message);
                return;
            }
            Device *d = devmgr_add_runtime(&s, &err);
            device_spec_clear(&s);
            if (!d) {
                reply_error(msg, status_for_error(err), err->message);
                return;
            }
            g_autoptr(JsonNode) st = device_status_json(d);
            reply_json(msg, 201, st);
            return;
        }
        reply_error(msg, 405, "method not allowed");
        return;
    }
    const char *name = parts[1];
    Device *d = devmgr_get(name);
    if (!d) {
        reply_error(msg, 404, "no such device");
        return;
    }
    if (np == 2) {
        if (method == SOUP_METHOD_GET) {
            g_autoptr(JsonNode) st = device_status_json(d);
            reply_json(msg, 200, st);
        } else if (method == SOUP_METHOD_PATCH || method == SOUP_METHOD_PUT) {
            JsonObject *o = request_object(msg, &body, &err);
            if (!o || !devmgr_update_runtime(name, o, &err)) {
                reply_error(msg, status_for_error(err), err->message);
                return;
            }
            g_autoptr(JsonNode) st = device_status_json(devmgr_get(name));
            reply_json(msg, 200, st);
        } else if (method == SOUP_METHOD_DELETE) {
            if (!devmgr_remove(name, &err))
                reply_error(msg, status_for_error(err), err->message);
            else
                reply_ok(msg);
        } else {
            reply_error(msg, 405, "method not allowed");
        }
        return;
    }
    if (np == 3 && method == SOUP_METHOD_POST) {
        const char *action = parts[2];
        if (!strcmp(action, "pause")) {
            /* optional body {"minutes": N}: resume automatically after N minutes (0 = never) */
            JsonObject *o = request_object(msg, &body, NULL);
            device_pause(d, o && json_object_has_member(o, "minutes") ? MAX(0, (int)jobj_num(o, "minutes", 0)) : -1);
            reply_ok(msg);
        } else if (!strcmp(action, "resume")) {
            device_resume(d);
            reply_ok(msg);
        } else if (!strcmp(action, "command")) {
            JsonObject *o = request_object(msg, &body, &err);
            if (!o) {
                reply_error(msg, 400, err->message);
                return;
            }
            int n = device_command(d, jobj_str(o, "session"), jobj_str(o, "cmd"), &err);
            if (n < 0 || err)
                reply_error(msg, status_for_error(err), err->message);
            else
                reply_ok(msg);
        } else {
            reply_error(msg, 404, "unknown action");
        }
        return;
    }
    reply_error(msg, 404, "not found");
}

static void api_sessions(SoupServerMessage *msg, const char *method, char **parts, int np, GHashTable *query)
{
    if (method != SOUP_METHOD_GET) {
        reply_error(msg, 405, "method not allowed");
        return;
    }
    if (np == 1) {
        g_autoptr(JsonNode) idx = sessions_index_json(query ? g_hash_table_lookup(query, "device") : NULL);
        reply_json(msg, 200, idx);
        return;
    }
    const char *id = parts[1];
    if (np == 3 && !strcmp(parts[2], "series")) {
        g_autoptr(GError) err = NULL;
        char *json = store_series(id, query_num(query, "from", NAN), query_num(query, "to", NAN),
                                  query_num(query, "last", 0),
                                  (int)query_num(query, "points", 1500), &err);
        if (!json)
            reply_error(msg, status_for_error(err), err->message);
        else
            reply_text(msg, 200, "application/json", json);
        return;
    }
    if (np == 3 && !strcmp(parts[2], "raw")) {
        g_autofree char *path = sessions_path_for_id(id);
        g_autoptr(GError) err = NULL;
        GMappedFile *mf = path ? g_mapped_file_new(path, FALSE, &err) : NULL;
        if (!mf) {
            reply_error(msg, 404, "session file not found");
            return;
        }
        GBytes *bytes = g_mapped_file_get_bytes(mf);
        g_mapped_file_unref(mf);
        SoupMessageHeaders *h = soup_server_message_get_response_headers(msg);
        soup_message_headers_set_content_type(h, "application/x-ndjson", NULL);
        g_autofree char *disp = g_strdup_printf("attachment; filename=\"%s.ndjson\"", id);
        soup_message_headers_replace(h, "Content-Disposition", disp);
        soup_message_body_append_bytes(soup_server_message_get_response_body(msg), bytes);
        g_bytes_unref(bytes);
        soup_server_message_set_status(msg, 200, NULL);
        return;
    }
    reply_error(msg, 404, "not found");
}

static void api_handler(SoupServer *srv, SoupServerMessage *msg, const char *path, GHashTable *query, gpointer ud)
{
    const char *method = soup_server_message_get_method(msg);
    g_auto(GStrv) raw = g_strsplit(path + strlen("/api/"), "/", 8);
    char *parts[8] = { 0 };
    int np = 0;
    for (char **p = raw; *p && np < 8; p++)
        if (**p)
            parts[np++] = g_uri_unescape_string(*p, NULL);
    if (np == 0) {
        reply_error(msg, 404, "not found");
    } else if (!strcmp(parts[0], "status") && np == 1) {
        g_autoptr(JsonNode) st = devmgr_status_json();
        reply_json(msg, 200, st);
    } else if (!strcmp(parts[0], "devices")) {
        api_devices(msg, method, parts, np);
    } else if (!strcmp(parts[0], "sessions")) {
        api_sessions(msg, method, parts, np, query);
    } else {
        reply_error(msg, 404, "not found");
    }
    for (int i = 0; i < np; i++)
        g_free(parts[i]);
}

/* ---- WebSocket ---------------------------------------------------------- */

static void ws_send(SoupWebsocketConnection *c, const char *text)
{
    if (soup_websocket_connection_get_state(c) == SOUP_WEBSOCKET_STATE_OPEN)
        soup_websocket_connection_send_text(c, text);
}

void web_broadcast(const char *json)
{
    for (GList *l = ws_clients; l; l = l->next)
        ws_send(l->data, json);
}

void web_broadcast_record(const char *device, const char *session, const char *rec_json)
{
    if (!ws_clients)
        return;
    GString *s = g_string_new("{\"type\":\"rec\",\"device\":");
    json_escape_append(s, device);
    g_string_append(s, ",\"session\":");
    json_escape_append(s, session);
    g_string_append(s, ",\"rec\":");
    g_string_append(s, rec_json);
    g_string_append_c(s, '}');
    web_broadcast(s->str);
    g_string_free(s, TRUE);
}

static gboolean push_status(gpointer data)
{
    status_id = 0;
    if (!ws_clients)
        return G_SOURCE_REMOVE;
    g_autoptr(JsonNode) st = devmgr_status_json();
    g_autofree char *s = json_node_to_compact(st);
    web_broadcast(s);
    return G_SOURCE_REMOVE;
}

void web_schedule_status(void)
{
    if (!status_id && server)
        status_id = g_timeout_add(200, push_status, NULL);
}

static gboolean periodic_status(gpointer data)
{
    push_status(NULL);
    return G_SOURCE_CONTINUE;
}

static void ws_reply(SoupWebsocketConnection *c, JsonNode *req_id, gboolean ok, const char *error)
{
    GString *s = g_string_new("{\"type\":\"ack\",\"ok\":");
    g_string_append(s, ok ? "true" : "false");
    if (error) {
        g_string_append(s, ",\"error\":");
        json_escape_append(s, error);
    }
    if (req_id) {
        g_autofree char *rid = json_node_to_compact(req_id);
        g_string_append_printf(s, ",\"req\":%s", rid);
    }
    g_string_append_c(s, '}');
    ws_send(c, s->str);
    g_string_free(s, TRUE);
}

static void on_ws_message(SoupWebsocketConnection *c, gint type, GBytes *message, gpointer ud)
{
    if (type != SOUP_WEBSOCKET_DATA_TEXT)
        return;
    gsize len;
    const char *data = g_bytes_get_data(message, &len);
    g_autoptr(JsonNode) n = json_parse_string(data, len, NULL);
    if (!n || !JSON_NODE_HOLDS_OBJECT(n))
        return;
    JsonObject *o = json_node_get_object(n);
    JsonNode *rid = json_object_get_member(o, "req");
    const char *cmd = jobj_str(o, "cmd");
    const char *dev = jobj_str(o, "device");
    Device *d = devmgr_get(dev);
    g_autoptr(GError) err = NULL;
    if (!g_strcmp0(cmd, "status")) {
        g_autoptr(JsonNode) st = devmgr_status_json();
        g_autofree char *s = json_node_to_compact(st);
        ws_send(c, s);
        return;
    }
    if (!g_strcmp0(cmd, "pause-all") || !g_strcmp0(cmd, "resume-all")) {
        GList *list = devmgr_devices();
        for (GList *l = list; l; l = l->next) {
            if (!g_strcmp0(cmd, "pause-all"))
                device_pause(l->data, -1);
            else
                device_resume(l->data);
        }
        g_list_free(list);
        ws_reply(c, rid, TRUE, NULL);
        return;
    }
    if (!d) {
        ws_reply(c, rid, FALSE, "unknown device");
        return;
    }
    if (!g_strcmp0(cmd, "pause")) {
        device_pause(d, json_object_has_member(o, "minutes") ? MAX(0, (int)jobj_num(o, "minutes", 0)) : -1);
    } else if (!g_strcmp0(cmd, "resume")) {
        device_resume(d);
    } else if (!g_strcmp0(cmd, "gc") || !g_strcmp0(cmd, "heap-snapshot")) {
        if (device_command(d, jobj_str(o, "session"), cmd, &err) < 0 || err) {
            ws_reply(c, rid, FALSE, err->message);
            return;
        }
    } else {
        ws_reply(c, rid, FALSE, "unknown command");
        return;
    }
    ws_reply(c, rid, TRUE, NULL);
}

static void on_ws_closed(SoupWebsocketConnection *c, gpointer ud)
{
    ws_clients = g_list_remove(ws_clients, c);
    g_object_unref(c);
}

static void ws_handler(SoupServer *srv, SoupServerMessage *msg, const char *path, SoupWebsocketConnection *c, gpointer ud)
{
    ws_clients = g_list_prepend(ws_clients, g_object_ref(c));
    soup_websocket_connection_set_keepalive_interval(c, 15);
    g_signal_connect(c, "message", G_CALLBACK(on_ws_message), NULL);
    g_signal_connect(c, "closed", G_CALLBACK(on_ws_closed), NULL);
    g_autoptr(JsonNode) st = devmgr_status_json();
    g_autofree char *s = json_node_to_compact(st);
    ws_send(c, s);
}

/* ---- lifecycle ---------------------------------------------------------- */

gboolean web_start(GError **error)
{
    server = soup_server_new("server-header", "epiphany-webkit-debug/" EWD_VERSION, NULL);
    soup_server_add_handler(server, "/api", api_handler, NULL, NULL);
    soup_server_add_websocket_handler(server, "/ws", NULL, NULL, ws_handler, NULL, NULL);
    soup_server_add_handler(server, NULL, static_handler, NULL, NULL);
    /* Early handlers belong to the most specific registered path, so add one per path.
     * Setting a status there rejects the request (incl. the WebSocket handshake). */
    soup_server_add_early_handler(server, NULL, early_handler, NULL, NULL);
    soup_server_add_early_handler(server, "/api", early_handler, NULL, NULL);
    soup_server_add_early_handler(server, "/ws", early_handler, NULL, NULL);

    g_autoptr(GInetAddress) ia = g_inet_address_new_from_string(cfg->bind);
    if (!ia) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "invalid bind address '%s'", cfg->bind);
        return FALSE;
    }
    g_autoptr(GSocketAddress) sa = g_inet_socket_address_new(ia, cfg->http_port);
    if (!soup_server_listen(server, sa, 0, error))
        return FALSE;
    g_message("web UI on http://%s:%d/%s", cfg->bind, cfg->http_port, cfg->auth_token ? "?token=..." : "");
    status_periodic_id = g_timeout_add_seconds(2, periodic_status, NULL);
    return TRUE;
}

void web_stop(void)
{
    g_clear_handle_id(&status_id, g_source_remove);
    g_clear_handle_id(&status_periodic_id, g_source_remove);
    for (GList *l = ws_clients; l; l = l->next) {
        g_signal_handlers_disconnect_by_func(l->data, on_ws_closed, NULL);
        soup_websocket_connection_close(l->data, SOUP_WEBSOCKET_CLOSE_GOING_AWAY, "shutdown");
        g_object_unref(l->data);
    }
    g_clear_pointer(&ws_clients, g_list_free);
    if (server) {
        soup_server_disconnect(server);
        g_clear_object(&server);
    }
}
