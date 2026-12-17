/* HTTP + WebSocket server: static UI (GResource), REST API, live push over /ws. */
#include "ewd.h"

#include <libsoup/soup.h>
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef EWD_HAVE_LIBSOUP3
#define EWD_HAVE_LIBSOUP3 1
#endif

#if EWD_HAVE_LIBSOUP3
typedef SoupServerMessage EwdHttpMsg;
#define EWD_HANDLER_ARGS SoupServer *srv, EwdHttpMsg *msg, const char *path, GHashTable *query, gpointer ud
#define ewd_msg_set_status(m, s)         soup_server_message_set_status((m), (s), NULL)
#define ewd_msg_req_headers(m)           soup_server_message_get_request_headers(m)
#define ewd_msg_resp_headers(m)          soup_server_message_get_response_headers(m)
#define ewd_msg_req_body(m)              soup_server_message_get_request_body(m)
#define ewd_msg_resp_body(m)             soup_server_message_get_response_body(m)
#define ewd_msg_method(m)                soup_server_message_get_method(m)
#define ewd_msg_set_response(m, c, b, l) soup_server_message_set_response((m), (c), SOUP_MEMORY_TAKE, (b), (l))
#else
typedef SoupMessage EwdHttpMsg;
#define EWD_HANDLER_ARGS SoupServer *srv, EwdHttpMsg *msg, const char *path, GHashTable *query, SoupClientContext *client, gpointer ud
#define ewd_msg_set_status(m, s)         soup_message_set_status((m), (s))
#define ewd_msg_req_headers(m)           ((m)->request_headers)
#define ewd_msg_resp_headers(m)          ((m)->response_headers)
#define ewd_msg_req_body(m)              ((m)->request_body)
#define ewd_msg_resp_body(m)             ((m)->response_body)
#define ewd_msg_method(m)                ((m)->method)
#define ewd_msg_set_response(m, c, b, l) soup_message_set_response((m), (c), SOUP_MEMORY_TAKE, (b), (l))
#endif

static gboolean method_is(const char *method, const char *want)
{
    return g_strcmp0(method, want) == 0;
}

static GBytes *ewd_body_flatten(SoupMessageBody *body)
{
#if EWD_HAVE_LIBSOUP3
    return soup_message_body_flatten(body);
#else
    SoupBuffer *buf = soup_message_body_flatten(body);
    GBytes *bytes = soup_buffer_get_as_bytes(buf);
    soup_buffer_free(buf);
    return bytes;
#endif
}

static void ewd_body_append_bytes(SoupMessageBody *body, GBytes *bytes)
{
#if EWD_HAVE_LIBSOUP3
    soup_message_body_append_bytes(body, bytes);
#else
    gsize len = 0;
    const void *data = g_bytes_get_data(bytes, &len);
    SoupBuffer *buf = soup_buffer_new_with_owner(data, len, g_bytes_ref(bytes), (GDestroyNotify)g_bytes_unref);
    soup_message_body_append_buffer(body, buf);
    soup_buffer_free(buf);
#endif
}

static SoupServer *server;
/* One per /ws connection. `sub` is the session whose records are streamed to it. Pending
 * history replies hold a reference, so the struct outlives a closed connection briefly. */
typedef struct {
    SoupWebsocketConnection *conn;
    char *sub;
    int refs;
} WsClient;
static GList *ws_clients;  /* WsClient* */

static WsClient *ws_client_ref(WsClient *wc)
{
    wc->refs++;
    return wc;
}

static void ws_client_unref(WsClient *wc)
{
    if (--wc->refs > 0)
        return;
    g_object_unref(wc->conn);
    g_free(wc->sub);
    g_free(wc);
}
static guint status_id, status_periodic_id;

/* ---- helpers ------------------------------------------------------------ */

static void reply_text(EwdHttpMsg *msg, guint status, const char *ctype, char *body_take)
{
    ewd_msg_set_status(msg, status);
    SoupMessageHeaders *h = ewd_msg_resp_headers(msg);
    soup_message_headers_replace(h, "Cache-Control", "no-store");
    ewd_msg_set_response(msg, ctype, body_take, strlen(body_take));
}

static void reply_json(EwdHttpMsg *msg, guint status, JsonNode *node)
{
    reply_text(msg, status, "application/json", json_node_to_compact(node));
}

static void reply_error(EwdHttpMsg *msg, guint status, const char *message)
{
    GString *s = g_string_new("{\"error\":");
    json_escape_append(s, message);
    g_string_append_c(s, '}');
    reply_text(msg, status, "application/json", g_string_free(s, FALSE));
}

static void reply_ok(EwdHttpMsg *msg)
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

static JsonObject *request_object(EwdHttpMsg *msg, JsonNode **keep, GError **error)
{
    SoupMessageBody *body = ewd_msg_req_body(msg);
    g_autoptr(GBytes) bytes = ewd_body_flatten(body);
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

static gboolean token_ok(EwdHttpMsg *msg, GHashTable *query)
{
    if (!cfg->auth_token)
        return TRUE;
    const char *t = query ? g_hash_table_lookup(query, "token") : NULL;
    if (t && !strcmp(t, cfg->auth_token))
        return TRUE;
    SoupMessageHeaders *h = ewd_msg_req_headers(msg);
    const char *auth = soup_message_headers_get_one(h, "Authorization");
    if (auth && g_str_has_prefix(auth, "Bearer ") && !strcmp(auth + 7, cfg->auth_token))
        return TRUE;
    const char *cookie = soup_message_headers_get_one(h, "Cookie");
    if (cookie) {
        g_auto(GStrv) parts = g_strsplit(cookie, ";", -1);
        for (char **p = parts; *p; p++) {
            char *c = g_strstrip(*p);
            if (g_str_has_prefix(c, "ewd_token=") && !strcmp(c + strlen("ewd_token="), cfg->auth_token))
                return TRUE;
        }
    }
    return FALSE;
}

static void early_handler(EWD_HANDLER_ARGS)
{
    if (!token_ok(msg, query))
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

static void static_handler(EWD_HANDLER_ARGS)
{
    const char *method = ewd_msg_method(msg);
    if (!method_is(method, "GET") && !method_is(method, "HEAD")) {
        reply_error(msg, 405, "method not allowed");
        return;
    }
    if (!strcmp(path, "/"))
        path = "/index.html";
    if (strstr(path, "..")) {
        reply_error(msg, 404, "not found");
        return;
    }
    GBytes *bytes = NULL;
    if (cfg->web_dir && *cfg->web_dir) {
        const char *rel = path[0] == '/' ? path + 1 : path;
        g_autofree char *fp = g_build_filename(cfg->web_dir, rel, NULL);
        g_autofree char *canon = g_canonicalize_filename(fp, NULL);
        g_autofree char *root = g_strdup_printf("%s/", cfg->web_dir);
        if (g_str_has_prefix(canon, root) && g_file_test(canon, G_FILE_TEST_IS_REGULAR)) {
            gchar *data = NULL;
            gsize len = 0;
            if (g_file_get_contents(canon, &data, &len, NULL))
                bytes = g_bytes_new_take(data, len);
        }
    }
    if (!bytes) {
        g_autofree char *rpath = g_strconcat("/ewd/web", path, NULL);
        bytes = g_resources_lookup_data(rpath, G_RESOURCE_LOOKUP_FLAGS_NONE, NULL);
    }
    if (!bytes) {
        reply_error(msg, 404, "not found");
        return;
    }
    SoupMessageHeaders *h = ewd_msg_resp_headers(msg);
    if (cfg->auth_token && query && g_hash_table_lookup(query, "token")) {
        g_autofree char *cookie = g_strdup_printf("ewd_token=%s; Path=/; HttpOnly; SameSite=Strict", cfg->auth_token);
        soup_message_headers_append(h, "Set-Cookie", cookie);
    }
    soup_message_headers_replace(h, "Cache-Control", "no-cache");
    soup_message_headers_set_content_type(h, content_type(path), NULL);
    ewd_body_append_bytes(ewd_msg_resp_body(msg), bytes);
    ewd_msg_set_status(msg, 200);
    g_bytes_unref(bytes);
}

/* ---- API ---------------------------------------------------------------- */

static void api_devices(EwdHttpMsg *msg, const char *method, char **parts, int np)
{
    /* parts: ["devices", name?, action?] */
    g_autoptr(GError) err = NULL;
    g_autoptr(JsonNode) body = NULL;
    if (np == 1) {
        if (method_is(method, "GET")) {
            g_autoptr(JsonNode) st = devmgr_status_json();
            reply_json(msg, 200, json_object_get_member(json_node_get_object(st), "devices"));
            return;
        }
        if (method_is(method, "POST")) {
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
        if (method_is(method, "GET")) {
            g_autoptr(JsonNode) st = device_status_json(d);
            reply_json(msg, 200, st);
        } else if (method_is(method, "PATCH") || method_is(method, "PUT")) {
            JsonObject *o = request_object(msg, &body, &err);
            if (!o || !devmgr_update_runtime(name, o, &err)) {
                reply_error(msg, status_for_error(err), err->message);
                return;
            }
            g_autoptr(JsonNode) st = device_status_json(devmgr_get(name));
            reply_json(msg, 200, st);
        } else if (method_is(method, "DELETE")) {
            if (!devmgr_remove(name, &err))
                reply_error(msg, status_for_error(err), err->message);
            else
                reply_ok(msg);
        } else {
            reply_error(msg, 405, "method not allowed");
        }
        return;
    }
    if (np == 3 && method_is(method, "POST")) {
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

static void api_sessions(EwdHttpMsg *msg, const char *method, char **parts, int np, GHashTable *query)
{
    g_autoptr(GError) err = NULL;
    if (np == 1) {
        if (!method_is(method, "GET")) {
            reply_error(msg, 405, "method not allowed");
            return;
        }
        g_autoptr(JsonNode) idx = sessions_index_json(query ? g_hash_table_lookup(query, "device") : NULL);
        reply_json(msg, 200, idx);
        return;
    }
    const char *id = parts[1];
    if (np == 2) {
        if (method_is(method, "GET")) {
            g_autoptr(JsonNode) n = sessions_get_json(id);
            if (!n)
                reply_error(msg, 404, "unknown session");
            else
                reply_json(msg, 200, n);
            return;
        }
        if (method_is(method, "PATCH")) {
            g_autoptr(JsonNode) body = NULL;
            JsonObject *o = request_object(msg, &body, &err);
            if (!o) {
                reply_error(msg, 400, err->message);
                return;
            }
            if (json_object_has_member(o, "title") &&
                !sessions_set_title(id, jobj_str(o, "title"), &err)) {
                reply_error(msg, status_for_error(err), err->message);
                return;
            }
            if (json_object_has_member(o, "comment") &&
                !sessions_set_comment(id, jobj_str(o, "comment"), &err)) {
                reply_error(msg, status_for_error(err), err->message);
                return;
            }
            g_autoptr(JsonNode) n = sessions_get_json(id);
            if (!n)
                reply_error(msg, 404, "unknown session");
            else
                reply_json(msg, 200, n);
            return;
        }
        reply_error(msg, 405, "method not allowed");
        return;
    }
    if (np == 3 && !strcmp(parts[2], "series")) {
        if (!method_is(method, "GET")) {
            reply_error(msg, 405, "method not allowed");
            return;
        }
        char *json = store_series(id, query_num(query, "from", NAN), query_num(query, "to", NAN),
                                  query_num(query, "last", 0),
                                  (int)query_num(query, "points", 1500), NULL, &err);
        if (!json)
            reply_error(msg, status_for_error(err), err->message);
        else
            reply_text(msg, 200, "application/json", json);
        return;
    }
    if (np == 3 && !strcmp(parts[2], "raw")) {
        if (!method_is(method, "GET")) {
            reply_error(msg, 405, "method not allowed");
            return;
        }
        g_autofree char *path = sessions_path_for_id(id);
        GMappedFile *mf = path ? g_mapped_file_new(path, FALSE, &err) : NULL;
        if (!mf) {
            reply_error(msg, 404, "session file not found");
            return;
        }
        GBytes *bytes = g_mapped_file_get_bytes(mf);
        g_mapped_file_unref(mf);
        SoupMessageHeaders *h = ewd_msg_resp_headers(msg);
        soup_message_headers_set_content_type(h, "application/x-ndjson", NULL);
        g_autofree char *disp = g_strdup_printf("attachment; filename=\"%s.ndjson\"", id);
        soup_message_headers_replace(h, "Content-Disposition", disp);
        ewd_body_append_bytes(ewd_msg_resp_body(msg), bytes);
        g_bytes_unref(bytes);
        ewd_msg_set_status(msg, 200);
        return;
    }
    if (np == 3 && !strcmp(parts[2], "comments")) {
        if (!method_is(method, "POST")) {
            reply_error(msg, 405, "method not allowed");
            return;
        }
        g_autoptr(JsonNode) body = NULL;
        JsonObject *o = request_object(msg, &body, &err);
        if (!o) {
            reply_error(msg, 400, err->message);
            return;
        }
        g_autofree char *mid = NULL;
        if (!sessions_add_marker(id, jobj_num(o, "at", NAN), jobj_str(o, "text"), &mid, &err)) {
            reply_error(msg, status_for_error(err), err->message);
            return;
        }
        g_autoptr(JsonNode) n = sessions_get_json(id);
        reply_json(msg, 201, n);
        return;
    }
    if (np == 4 && !strcmp(parts[2], "comments")) {
        const char *cid = parts[3];
        if (method_is(method, "PATCH") || method_is(method, "PUT")) {
            g_autoptr(JsonNode) body = NULL;
            JsonObject *o = request_object(msg, &body, &err);
            if (!o) {
                reply_error(msg, 400, err->message);
                return;
            }
            double at = json_object_has_member(o, "at") ? jobj_num(o, "at", NAN) : NAN;
            const char *text = json_object_has_member(o, "text") ? jobj_str(o, "text") : NULL;
            if (!sessions_update_marker(id, cid, at, text, &err)) {
                reply_error(msg, status_for_error(err), err->message);
                return;
            }
            g_autoptr(JsonNode) n = sessions_get_json(id);
            reply_json(msg, 200, n);
            return;
        }
        if (method_is(method, "DELETE")) {
            if (!sessions_delete_marker(id, cid, &err)) {
                reply_error(msg, status_for_error(err), err->message);
                return;
            }
            reply_ok(msg);
            return;
        }
        reply_error(msg, 405, "method not allowed");
        return;
    }
    if (np == 3 && (!strcmp(parts[2], "stop") || !strcmp(parts[2], "restart"))) {
        if (!method_is(method, "POST")) {
            reply_error(msg, 405, "method not allowed");
            return;
        }
        g_autoptr(JsonNode) n = sessions_get_json(id);
        if (!n) {
            reply_error(msg, 404, "unknown session");
            return;
        }
        JsonObject *o = json_node_get_object(n);
        Device *d = devmgr_get(jobj_str(o, "device"));
        if (!d) {
            reply_error(msg, 404, "device is no longer configured");
            return;
        }
        gboolean ok = !strcmp(parts[2], "stop")
            ? device_stop_session(d, id, &err)
            : device_restart_session(d, id, &err);
        if (!ok)
            reply_error(msg, status_for_error(err), err->message);
        else
            reply_ok(msg);
        return;
    }
    reply_error(msg, 404, "not found");
}

static void api_handler(EWD_HANDLER_ARGS)
{
    const char *method = ewd_msg_method(msg);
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
    } else if (!strcmp(parts[0], "reload") && np == 1) {
        if (!method_is(method, "POST")) {
            reply_error(msg, 405, "method not allowed");
        } else {
            reply_ok(msg);
            ewd_request_reload();
        }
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
        ws_send(((WsClient *)l->data)->conn, json);
}

/* Live records go only to the clients viewing that session, as soon as they are written. */
void web_broadcast_record(const char *device, const char *session, const char *rec_json)
{
    GString *s = NULL;
    for (GList *l = ws_clients; l; l = l->next) {
        WsClient *wc = l->data;
        if (g_strcmp0(wc->sub, session))
            continue;
        if (!s) {
            s = g_string_new("{\"type\":\"rec\",\"device\":");
            json_escape_append(s, device);
            g_string_append(s, ",\"session\":");
            json_escape_append(s, session);
            g_string_append(s, ",\"rec\":");
            g_string_append(s, rec_json);
            g_string_append_c(s, '}');
        }
        ws_send(wc->conn, s->str);
    }
    if (s)
        g_string_free(s, TRUE);
}

typedef struct {
    WsClient *wc;
    char *req;  /* request id, JSON-encoded */
    char *session;
} HistReq;

static void on_history_ready(char *json, const char *error, gpointer ud)
{
    HistReq *h = ud;
    GString *s = g_string_new("{\"type\":\"history\",\"req\":");
    g_string_append(s, h->req ? h->req : "null");
    g_string_append(s, ",\"session\":");
    json_escape_append(s, h->session);
    if (json) {
        g_string_append(s, ",\"data\":");
        g_string_append(s, json);
    } else {
        g_string_append(s, ",\"error\":");
        json_escape_append(s, error ? error : "failed");
    }
    g_string_append_c(s, '}');
    ws_send(h->wc->conn, s->str);
    g_string_free(s, TRUE);
    g_free(json);
    ws_client_unref(h->wc);
    g_free(h->req);
    g_free(h->session);
    g_free(h);
}

/* {"cmd":"subscribe","session":ID|null}: stream that session's records to this client.
 * The reply gives the newest record time already on disk ("last"); everything after it
 * arrives as "rec" messages, everything up to it can be fetched with "history". */
static void ws_subscribe(WsClient *wc, JsonNode *rid, const char *session)
{
    g_free(wc->sub);
    wc->sub = g_strdup(session);
    GString *s = g_string_new("{\"type\":\"subscribed\",\"req\":");
    g_autofree char *r = rid ? json_node_to_compact(rid) : g_strdup("null");
    g_string_append(s, r);
    g_string_append(s, ",\"session\":");
    json_escape_append(s, session);
    double start = NAN, last = NAN;
    gboolean live = FALSE;
    if (session && !sessions_bounds(session, &start, &last, &live)) {
        g_string_append(s, ",\"error\":\"unknown session\"");
        g_clear_pointer(&wc->sub, g_free);
    } else if (session) {
        g_string_append_printf(s, ",\"live\":%s,\"start\":", live ? "true" : "false");
        json_append_double(s, start, 3);
        g_string_append(s, ",\"last\":");
        json_append_double(s, last, 3);
    }
    g_string_append_c(s, '}');
    ws_send(wc->conn, s->str);
    g_string_free(s, TRUE);
}

/* {"cmd":"history","session":ID,"from":T,"to":T,"points":N,"threads":[..],"req":R} */
static void ws_history(WsClient *wc, JsonNode *rid, JsonObject *o)
{
    const char *session = jobj_str(o, "session");
    HistReq *h = g_new0(HistReq, 1);
    h->wc = ws_client_ref(wc);
    h->req = rid ? json_node_to_compact(rid) : NULL;
    h->session = g_strdup(session);
    if (!session) {
        on_history_ready(NULL, "missing session", h);
        return;
    }
    JsonArray *ta = jobj_arr(o, "threads");
    g_autoptr(GPtrArray) threads = NULL;
    if (ta) {
        threads = g_ptr_array_new();
        for (guint i = 0; i < json_array_get_length(ta); i++) {
            const char *n = json_node_get_string(json_array_get_element(ta, i));
            if (n)
                g_ptr_array_add(threads, (gpointer)n);
        }
        g_ptr_array_add(threads, NULL);
    }
    store_series_async(session, jobj_num(o, "from", NAN), jobj_num(o, "to", NAN),
                       (int)CLAMP(jobj_num(o, "points", 500), 20, 5000),
                       threads ? (const char *const *)threads->pdata : NULL, on_history_ready, h);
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
    WsClient *wc = ud;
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
    if (!g_strcmp0(cmd, "subscribe")) {
        ws_subscribe(wc, rid, jobj_str(o, "session"));
        return;
    }
    if (!g_strcmp0(cmd, "history")) {
        ws_history(wc, rid, o);
        return;
    }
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
    if (!g_strcmp0(cmd, "reload")) {
        ws_reply(c, rid, TRUE, NULL);
        ewd_request_reload();
        return;
    }
    if (!g_strcmp0(cmd, "stop-session") || !g_strcmp0(cmd, "restart-session")) {
        const char *sid = jobj_str(o, "session");
        Device *sd = d;
        if (!sd && sid) {
            g_autoptr(JsonNode) n = sessions_get_json(sid);
            if (n)
                sd = devmgr_get(jobj_str(json_node_get_object(n), "device"));
        }
        if (!sd) {
            ws_reply(c, rid, FALSE, "unknown session or device");
            return;
        }
        gboolean ok = !g_strcmp0(cmd, "stop-session")
            ? device_stop_session(sd, sid, &err)
            : device_restart_session(sd, sid, &err);
        if (!ok) {
            ws_reply(c, rid, FALSE, err->message);
            return;
        }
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
    WsClient *wc = ud;
    ws_clients = g_list_remove(ws_clients, wc);
    g_clear_pointer(&wc->sub, g_free);
    ws_client_unref(wc);
}

#if EWD_HAVE_LIBSOUP3
static void ws_handler(SoupServer *srv, SoupServerMessage *msg, const char *path, SoupWebsocketConnection *c, gpointer ud)
#else
static void ws_handler(SoupServer *srv, SoupWebsocketConnection *c, const char *path, SoupClientContext *client, gpointer ud)
#endif
{
    WsClient *wc = g_new0(WsClient, 1);
    wc->conn = g_object_ref(c);
    wc->refs = 1;
    ws_clients = g_list_prepend(ws_clients, wc);
    soup_websocket_connection_set_keepalive_interval(c, 15);
    g_signal_connect(c, "message", G_CALLBACK(on_ws_message), wc);
    g_signal_connect(c, "closed", G_CALLBACK(on_ws_closed), wc);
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
    g_message("web UI on http://%s:%d/%s%s%s", cfg->bind, cfg->http_port,
              cfg->auth_token ? "?token=..." : "",
              cfg->web_dir ? ", files from " : "", cfg->web_dir ? cfg->web_dir : "");
    status_periodic_id = g_timeout_add_seconds(2, periodic_status, NULL);
    return TRUE;
}

static char *reload_exe;
static char **reload_argv;
static guint reload_id;

void ewd_reload_init(int argc, char **argv)
{
    reload_argv = g_new0(char *, (gsize)argc + 1);
    for (int i = 0; i < argc; i++)
        reload_argv[i] = g_strdup(argv[i]);
    char buf[4096];
    gssize n = readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n > 0) {
        buf[n] = '\0';
        char *del = strstr(buf, " (deleted)");
        if (del)
            *del = '\0';
        reload_exe = g_strdup(buf);
    } else {
        reload_exe = realpath(argv[0], NULL);
        if (!reload_exe)
            reload_exe = g_strdup(argv[0]);
    }
}

static gboolean do_reload(gpointer data)
{
    reload_id = 0;
    g_message("reload: releasing inspectors and re-exec %s", reload_exe);
    GList *list = devmgr_devices();
    for (GList *l = list; l; l = l->next)
        device_shutdown(l->data, "reload");
    g_list_free(list);
    web_stop();
    execv(reload_exe, reload_argv);
    g_critical("execv(%s): %s", reload_exe, g_strerror(errno));
    _exit(127);
    return G_SOURCE_REMOVE;
}

void ewd_request_reload(void)
{
    if (reload_id)
        return;
    g_message("reload requested");
    reload_id = g_idle_add(do_reload, NULL);
}

void web_stop(void)
{
    g_clear_handle_id(&status_id, g_source_remove);
    g_clear_handle_id(&status_periodic_id, g_source_remove);
    for (GList *l = ws_clients; l; l = l->next) {
        WsClient *wc = l->data;
        g_signal_handlers_disconnect_by_func(wc->conn, on_ws_closed, wc);
        soup_websocket_connection_close(wc->conn, SOUP_WEBSOCKET_CLOSE_GOING_AWAY, "shutdown");
        ws_client_unref(wc);
    }
    g_clear_pointer(&ws_clients, g_list_free);
    if (server) {
        soup_server_disconnect(server);
        g_clear_object(&server);
    }
}
