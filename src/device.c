/* One monitored device: TCP connection to a WebKit remote inspector server, handshake,
 * target list handling, reconnect with exponential backoff, pause/resume. */
#include "ewd.h"
#include "wire.h"

#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string.h>
#include <sys/socket.h>

/* Any non-matching hash makes the server send back its full InspectorBackendCommands.js,
 * which we use to detect available domains. */
#define CLIENT_BACKEND_HASH "ewd-capability-probe"

typedef struct Conn {
    gint ref;
    Device *dev;          /* NULL once dead */
    gboolean dead;
    GSocketConnection *sc;
    GCancellable *cancel;
    WireReader rd;
    guint8 rbuf[64 * 1024];
    GQueue wq;            /* GBytes* */
    gboolean writing;
} Conn;

struct Device {
    DeviceSpec spec;
    DeviceState state;
    gboolean paused;
    gboolean shut;
    guint resume_id;      /* auto-resume timer while paused */
    double resume_at;
    char *last_error;
    double state_since;
    int backoff_s;
    int reconnects;
    guint retry_id, handshake_id, tick_id, reconnect_idle_id;
    char *pending_reconnect_reason;
    GSocketClient *client;
    Conn *conn;
    char *caps_js;
    GHashTable *targets;  /* "conn:target" -> Target* */
    guint64 rx_msgs, rx_bytes;
};

static void connect_now(Device *d);
static void teardown(Device *d, const char *reason, gboolean graceful);

const char *device_state_str(DeviceState s)
{
    switch (s) {
    case DEV_DISABLED: return "disabled";
    case DEV_PAUSED: return "paused";
    case DEV_WAITING: return "waiting";
    case DEV_CONNECTING: return "connecting";
    case DEV_HANDSHAKE: return "handshake";
    case DEV_CONNECTED: return "connected";
    case DEV_ATTACHED: return "attached";
    }
    return "?";
}

static void set_state(Device *d, DeviceState s)
{
    if (d->state == s)
        return;
    g_info("[%s] state %s -> %s", d->spec.name, device_state_str(d->state), device_state_str(s));
    d->state = s;
    d->state_since = now_wall();
    device_notify_changed(d);
}

void device_notify_changed(Device *d)
{
    web_schedule_status();
}

static void set_error(Device *d, const char *msg)
{
    g_free(d->last_error);
    d->last_error = g_strdup(msg);
}

/* ---- connection object -------------------------------------------------- */

static Conn *conn_ref(Conn *c)
{
    g_atomic_int_inc(&c->ref);
    return c;
}

static void conn_unref(Conn *c)
{
    if (!g_atomic_int_dec_and_test(&c->ref))
        return;
    g_clear_object(&c->sc);
    g_clear_object(&c->cancel);
    wire_reader_clear(&c->rd);
    g_queue_clear_full(&c->wq, (GDestroyNotify)g_bytes_unref);
    g_free(c);
}

static Conn *conn_new(Device *d)
{
    Conn *c = g_new0(Conn, 1);
    c->ref = 1;
    c->dev = d;
    c->cancel = g_cancellable_new();
    wire_reader_init(&c->rd);
    g_queue_init(&c->wq);
    return c;
}

static void conn_kill(Conn *c)
{
    if (c->dead)
        return;
    c->dead = TRUE;
    c->dev = NULL;
    g_cancellable_cancel(c->cancel);
    if (c->sc)
        g_io_stream_close(G_IO_STREAM(c->sc), NULL, NULL);
    conn_unref(c);  /* the device's reference */
}

static void write_next(Conn *c);

static void on_written(GObject *src, GAsyncResult *res, gpointer user_data)
{
    Conn *c = user_data;
    GError *err = NULL;
    gboolean ok = g_output_stream_write_all_finish(G_OUTPUT_STREAM(src), res, NULL, &err);
    GBytes *b = g_queue_pop_head(&c->wq);
    if (b)
        g_bytes_unref(b);
    c->writing = FALSE;
    if (!c->dead) {
        if (!ok) {
            Device *d = c->dev;
            g_autofree char *m = g_strdup_printf("write failed: %s", err->message);
            device_request_reconnect(d, m);
        } else {
            write_next(c);
        }
    }
    g_clear_error(&err);
    conn_unref(c);
}

static void write_next(Conn *c)
{
    if (c->dead || c->writing || g_queue_is_empty(&c->wq) || !c->sc)
        return;
    GBytes *b = g_queue_peek_head(&c->wq);
    gsize len;
    const void *data = g_bytes_get_data(b, &len);
    c->writing = TRUE;
    g_output_stream_write_all_async(g_io_stream_get_output_stream(G_IO_STREAM(c->sc)), data, len,
                                    G_PRIORITY_DEFAULT, c->cancel, on_written, conn_ref(c));
}

static void send_msg(Device *d, const char *name, GVariant *params)
{
    GBytes *b = wire_encode(name, params);
    if (!d->conn || d->conn->dead || !d->conn->sc) {
        g_bytes_unref(b);
        return;
    }
    g_queue_push_tail(&d->conn->wq, b);
    write_next(d->conn);
}

void device_send_to_backend(Device *d, guint64 conn_id, guint64 target_id, const char *json)
{
    g_debug("[%s] -> %" G_GUINT64_FORMAT ":%" G_GUINT64_FORMAT " %.300s", d->spec.name, conn_id, target_id, json);
    send_msg(d, "SendMessageToBackend", g_variant_new("(tts)", conn_id, target_id, json));
}

/* ---- capabilities ------------------------------------------------------- */

static const struct {
    const char *key, *probe;
} cap_probes[] = {
    { "memory", "\"Memory.startTracking\"" },
    { "cpu", "\"CPUProfiler.startTracking\"" },
    { "heap", "\"Heap.enable\"" },
    { "network", "\"Network.enable\"" },
    { "console", "\"Console.enable\"" },
    { "scriptprofiler", "\"ScriptProfiler.startTracking\"" },
    { "runtime", "\"Runtime.evaluate\"" },
    { "target", "\"Target.sendMessageToTarget\"" },
};

static JsonNode *caps_json(const char *js)
{
    JsonArray *a = json_array_new();
    for (guint i = 0; i < G_N_ELEMENTS(cap_probes); i++)
        if (!js || !*js || strstr(js, cap_probes[i].probe))
            json_array_add_string_element(a, cap_probes[i].key);
    JsonNode *n = json_node_new(JSON_NODE_ARRAY);
    json_node_take_array(n, a);
    return n;
}

/* ---- message handling --------------------------------------------------- */

static char *target_key(guint64 conn, guint64 tid)
{
    return g_strdup_printf("%" G_GUINT64_FORMAT ":%" G_GUINT64_FORMAT, conn, tid);
}

static gboolean target_matches(Device *d, const char *name, const char *url)
{
    const char *m = (d->spec.target_match && *d->spec.target_match) ? d->spec.target_match : cfg->target_match;
    if (!m || !*m)
        return TRUE;
    return (name && strstr(name, m)) || (url && strstr(url, m));
}

static void update_attached_state(Device *d)
{
    if (d->state == DEV_CONNECTED || d->state == DEV_ATTACHED)
        set_state(d, g_hash_table_size(d->targets) ? DEV_ATTACHED : DEV_CONNECTED);
}

static void handle_target_list(Device *d, GVariant *params)
{
    guint64 conn_id;
    GVariantIter *iter;
    g_variant_get(params, "(ta(tsssb))", &conn_id, &iter);
    GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    guint64 tid;
    const char *type, *name, *url;
    gboolean has_local;
    while (g_variant_iter_loop(iter, "(t&s&s&sb)", &tid, &type, &name, &url, &has_local)) {
        g_debug("[%s] target %" G_GUINT64_FORMAT ":%" G_GUINT64_FORMAT " type=%s name=%s url=%s local=%d",
                d->spec.name, conn_id, tid, type, name, url, has_local);
        if (g_strcmp0(type, "WebPage") || !target_matches(d, name, url))
            continue;
        char *key = target_key(conn_id, tid);
        Target *t = g_hash_table_lookup(d->targets, key);
        if (t) {
            target_update_info(t, name, url);
        } else {
            g_message("[%s] attaching to target %s \"%s\" %s", d->spec.name, key, name, url);
            send_msg(d, "Setup", g_variant_new("(tt)", conn_id, tid));
            t = target_new(d, conn_id, tid, type, name, url, d->caps_js);
            g_hash_table_insert(d->targets, g_strdup(key), t);
        }
        g_hash_table_add(seen, key);
    }
    g_variant_iter_free(iter);

    GHashTableIter hi;
    gpointer k, v;
    GPtrArray *gone = g_ptr_array_new();
    g_hash_table_iter_init(&hi, d->targets);
    while (g_hash_table_iter_next(&hi, &k, &v))
        if (target_conn_id(v) == conn_id && !g_hash_table_contains(seen, k))
            g_ptr_array_add(gone, k);
    for (guint i = 0; i < gone->len; i++) {
        Target *t = g_hash_table_lookup(d->targets, gone->pdata[i]);
        g_message("[%s] target %s went away", d->spec.name, (char *)gone->pdata[i]);
        g_hash_table_steal(d->targets, gone->pdata[i]);
        g_free(gone->pdata[i]);
        target_free(t, "target-closed");
    }
    g_ptr_array_free(gone, TRUE);
    g_hash_table_unref(seen);
    update_attached_state(d);
    device_notify_changed(d);
}

static void handle_message(Device *d, const char *name, GVariant *params)
{
    d->rx_msgs++;
    if (!strcmp(name, "DidSetupInspectorClient")) {
        g_clear_handle_id(&d->handshake_id, g_source_remove);
        g_autoptr(GVariant) ay = g_variant_get_child_value(params, 0);
        g_free(d->caps_js);
        d->caps_js = g_strdup(g_variant_get_bytestring(ay));
        g_autoptr(JsonNode) caps = caps_json(d->caps_js);
        g_autofree char *cs = json_node_to_compact(caps);
        g_message("[%s] connected to %s:%u (backend commands %zu bytes, caps %s)", d->spec.name, d->spec.host,
                  d->spec.port, strlen(d->caps_js), cs);
        /* backoff is reset by device_mark_healthy() once a target is actually being tracked */
        set_error(d, NULL);
        set_state(d, DEV_CONNECTED);
    } else if (!strcmp(name, "SetTargetList") && params) {
        handle_target_list(d, params);
    } else if (!strcmp(name, "SendMessageToFrontend") && params) {
        guint64 conn_id, tid;
        const char *msg;
        g_variant_get(params, "(tt&s)", &conn_id, &tid, &msg);
        g_autofree char *key = target_key(conn_id, tid);
        Target *t = g_hash_table_lookup(d->targets, key);
        g_debug("[%s] <- %s %.300s", d->spec.name, key, msg);
        if (t)
            target_handle_frontend_message(t, msg);
    } else {
        g_debug("[%s] ignoring message %s", d->spec.name, name);
    }
}

static void read_more(Conn *c);

static void on_read(GObject *src, GAsyncResult *res, gpointer user_data)
{
    Conn *c = user_data;
    GError *err = NULL;
    gssize n = g_input_stream_read_finish(G_INPUT_STREAM(src), res, &err);
    if (c->dead) {
        g_clear_error(&err);
        conn_unref(c);
        return;
    }
    Device *d = c->dev;
    if (n <= 0) {
        g_autofree char *m = n < 0 ? g_strdup_printf("read error: %s", err->message)
                                   : g_strdup("connection closed by device");
        g_clear_error(&err);
        conn_unref(c);
        device_request_reconnect(d, m);
        return;
    }
    d->rx_bytes += n;
    wire_reader_feed(&c->rd, c->rbuf, n);
    for (;;) {
        char *name = NULL;
        GVariant *params = NULL;
        WireResult r = wire_reader_next(&c->rd, wire_client_type_for, &name, &params, &err);
        if (r == WIRE_NEED_MORE)
            break;
        if (r == WIRE_ERROR) {
            g_autofree char *m = g_strdup_printf("protocol error: %s", err->message);
            g_clear_error(&err);
            conn_unref(c);
            device_request_reconnect(d, m);
            return;
        }
        handle_message(d, name, params);
        g_free(name);
        if (params)
            g_variant_unref(params);
        if (c->dead) {  /* torn down while handling */
            conn_unref(c);
            return;
        }
    }
    read_more(c);
    conn_unref(c);
}

static void read_more(Conn *c)
{
    g_input_stream_read_async(g_io_stream_get_input_stream(G_IO_STREAM(c->sc)), c->rbuf, sizeof c->rbuf,
                              G_PRIORITY_DEFAULT, c->cancel, on_read, conn_ref(c));
}

static void set_keepalive(GSocket *sock)
{
    g_socket_set_keepalive(sock, TRUE);
    g_socket_set_option(sock, IPPROTO_TCP, TCP_KEEPIDLE, 10, NULL);
    g_socket_set_option(sock, IPPROTO_TCP, TCP_KEEPINTVL, 5, NULL);
    g_socket_set_option(sock, IPPROTO_TCP, TCP_KEEPCNT, 3, NULL);
    g_socket_set_option(sock, IPPROTO_TCP, TCP_NODELAY, 1, NULL);
#ifdef TCP_USER_TIMEOUT
    g_socket_set_option(sock, IPPROTO_TCP, TCP_USER_TIMEOUT, 30000, NULL);
#endif
}

static void on_connected(GObject *src, GAsyncResult *res, gpointer user_data)
{
    Conn *c = user_data;
    GError *err = NULL;
    GSocketConnection *sc = g_socket_client_connect_to_host_finish(G_SOCKET_CLIENT(src), res, &err);
    if (c->dead) {
        g_clear_object(&sc);
        g_clear_error(&err);
        conn_unref(c);
        return;
    }
    Device *d = c->dev;
    if (!sc) {
        g_autofree char *m = g_strdup_printf("connect failed: %s", err->message);
        g_clear_error(&err);
        conn_unref(c);
        device_request_reconnect(d, m);
        return;
    }
    c->sc = sc;
    set_keepalive(g_socket_connection_get_socket(sc));
    set_state(d, DEV_HANDSHAKE);
    read_more(c);
    send_msg(d, "SetupInspectorClient", g_variant_new("(@ay)", g_variant_new_bytestring(CLIENT_BACKEND_HASH)));
    conn_unref(c);
}

static gboolean on_handshake_timeout(gpointer data)
{
    Device *d = data;
    d->handshake_id = 0;
    const char *m = d->state == DEV_HANDSHAKE
        ? "no handshake reply: another inspector client (e.g. Epiphany) is probably attached"
        : "connect timed out";
    device_request_reconnect(d, m);
    return G_SOURCE_REMOVE;
}

static void connect_now(Device *d)
{
    g_clear_handle_id(&d->retry_id, g_source_remove);
    if (d->conn)
        teardown(d, "reconnect", FALSE);
    d->conn = conn_new(d);
    set_state(d, DEV_CONNECTING);
    g_debug("[%s] connecting to %s:%u", d->spec.name, d->spec.host, d->spec.port);
    g_socket_client_connect_to_host_async(d->client, d->spec.host, d->spec.port, d->conn->cancel,
                                          on_connected, conn_ref(d->conn));
    g_clear_handle_id(&d->handshake_id, g_source_remove);
    d->handshake_id = g_timeout_add_seconds(cfg->connect_timeout, on_handshake_timeout, d);
}

static gboolean on_retry(gpointer data)
{
    Device *d = data;
    d->retry_id = 0;
    d->reconnects++;
    connect_now(d);
    return G_SOURCE_REMOVE;
}

/* End all target sessions and drop the connection. */
static void teardown(Device *d, const char *reason, gboolean graceful)
{
    g_clear_handle_id(&d->handshake_id, g_source_remove);
    if (d->conn && graceful && d->conn->sc && !d->conn->writing) {
        /* Best effort, non-blocking: tell the server we're closing each frontend. */
        GSocket *sock = g_socket_connection_get_socket(d->conn->sc);
        g_socket_set_blocking(sock, FALSE);
        GHashTableIter hi;
        gpointer k, v;
        g_hash_table_iter_init(&hi, d->targets);
        while (g_hash_table_iter_next(&hi, &k, &v)) {
            g_autoptr(GBytes) b = wire_encode("FrontendDidClose", g_variant_new("(tt)", target_conn_id(v), target_id(v)));
            gsize len;
            const char *data = g_bytes_get_data(b, &len);
            g_socket_send(sock, data, len, NULL, NULL);
        }
    }
    GHashTableIter hi;
    gpointer k, v;
    g_hash_table_iter_init(&hi, d->targets);
    while (g_hash_table_iter_next(&hi, &k, &v)) {
        g_hash_table_iter_steal(&hi);
        g_free(k);
        target_free(v, reason);
    }
    if (d->conn) {
        conn_kill(d->conn);
        d->conn = NULL;
    }
}

static void schedule_retry(Device *d)
{
    set_state(d, DEV_WAITING);
    g_clear_handle_id(&d->retry_id, g_source_remove);
    int delay = d->backoff_s > 0 ? d->backoff_s : 1;
    d->retry_id = g_timeout_add_seconds(delay, on_retry, d);
    d->backoff_s = MIN(MAX(delay * 2, 1), cfg->max_backoff);
}

static gboolean on_reconnect_idle(gpointer data)
{
    Device *d = data;
    d->reconnect_idle_id = 0;
    g_autofree char *reason = g_steal_pointer(&d->pending_reconnect_reason);
    if (d->shut || d->paused || !d->spec.enabled)
        return G_SOURCE_REMOVE;
    gboolean was_up = d->state == DEV_CONNECTED || d->state == DEV_ATTACHED;
    if (was_up)
        g_warning("[%s] disconnected: %s", d->spec.name, reason);
    else if (g_strcmp0(d->last_error, reason))
        g_message("[%s] %s (retrying with backoff up to %ds)", d->spec.name, reason, cfg->max_backoff);
    set_error(d, reason);
    const char *end_reason = strstr(reason, "stall") ? "stall" : "disconnect";
    teardown(d, end_reason, FALSE);
    schedule_retry(d);
    return G_SOURCE_REMOVE;
}

/* Deferred so it is safe to call from inside message/target handlers. */
void device_request_reconnect(Device *d, const char *reason)
{
    if (!d || d->shut)
        return;
    if (!d->pending_reconnect_reason)
        d->pending_reconnect_reason = g_strdup(reason);
    if (!d->reconnect_idle_id)
        d->reconnect_idle_id = g_idle_add(on_reconnect_idle, d);
}

void device_mark_healthy(Device *d)
{
    d->backoff_s = 1;
}

void device_target_detached(Device *d, Target *t)
{
    device_notify_changed(d);
}

static gboolean on_tick(gpointer data)
{
    Device *d = data;
    GHashTableIter hi;
    gpointer k, v;
    gboolean hard_stall = FALSE;
    g_hash_table_iter_init(&hi, d->targets);
    while (g_hash_table_iter_next(&hi, &k, &v)) {
        target_tick(v);
        if (target_is_stalled_hard(v))
            hard_stall = TRUE;
    }
    if (hard_stall)
        device_request_reconnect(d, "stall: no data from target");
    return G_SOURCE_CONTINUE;
}

/* ---- public API --------------------------------------------------------- */

Device *device_new(const DeviceSpec *spec)
{
    Device *d = g_new0(Device, 1);
    d->spec = *spec;
    d->spec.name = g_strdup(spec->name);
    d->spec.host = g_strdup(spec->host);
    d->spec.target_match = g_strdup(spec->target_match);
    d->paused = spec->start_paused;
    d->backoff_s = 1;
    d->state = DEV_DISABLED;
    d->state_since = now_wall();
    d->client = g_socket_client_new();
    d->targets = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    d->tick_id = g_timeout_add_seconds(1, on_tick, d);
    return d;
}

void device_start(Device *d)
{
    if (!d->spec.enabled) {
        set_state(d, DEV_DISABLED);
        return;
    }
    if (d->paused) {
        set_state(d, DEV_PAUSED);
        return;
    }
    connect_now(d);
}

void device_shutdown(Device *d, const char *reason)
{
    g_clear_handle_id(&d->retry_id, g_source_remove);
    g_clear_handle_id(&d->reconnect_idle_id, g_source_remove);
    g_clear_pointer(&d->pending_reconnect_reason, g_free);
    teardown(d, reason, TRUE);
}

void device_free(Device *d)
{
    if (!d)
        return;
    d->shut = TRUE;
    device_shutdown(d, "removed");
    g_clear_handle_id(&d->tick_id, g_source_remove);
    g_clear_handle_id(&d->resume_id, g_source_remove);
    g_clear_object(&d->client);
    g_hash_table_unref(d->targets);
    g_free(d->caps_js);
    g_free(d->last_error);
    device_spec_clear(&d->spec);
    g_free(d);
}

static gboolean on_auto_resume(gpointer data)
{
    Device *d = data;
    d->resume_id = 0;
    g_message("[%s] auto-resume: pause time is up", d->spec.name);
    device_resume(d);
    return G_SOURCE_REMOVE;
}

void device_pause(Device *d, int minutes)
{
    if (minutes < 0)
        minutes = d->spec.auto_resume_min;
    g_clear_handle_id(&d->resume_id, g_source_remove);
    d->resume_at = 0;
    if (minutes > 0) {
        d->resume_at = now_wall() + minutes * 60.0;
        d->resume_id = g_timeout_add_seconds((guint)minutes * 60, on_auto_resume, d);
    }
    if (d->paused) {  /* already paused: only the resume time changed */
        device_notify_changed(d);
        return;
    }
    d->paused = TRUE;
    if (minutes > 0)
        g_message("[%s] paused for %d min: releasing the inspector connection", d->spec.name, minutes);
    else
        g_message("[%s] paused: releasing the inspector connection", d->spec.name);
    device_shutdown(d, "paused");
    set_error(d, NULL);
    set_state(d, d->spec.enabled ? DEV_PAUSED : DEV_DISABLED);
    devmgr_recording_changed(d);
}

void device_resume(Device *d)
{
    g_clear_handle_id(&d->resume_id, g_source_remove);
    d->resume_at = 0;
    if (!d->paused)
        return;
    d->paused = FALSE;
    d->backoff_s = 1;
    g_message("[%s] recording resumed", d->spec.name);
    device_start(d);
    devmgr_recording_changed(d);
}

gboolean device_is_paused(Device *d)
{
    return d->paused;
}

const DeviceSpec *device_spec(Device *d)
{
    return &d->spec;
}

const char *device_name(Device *d)
{
    return d->spec.name;
}

void device_set_spec(Device *d, const DeviceSpec *spec)
{
    /* recording policy changes need no reconnect */
    if (d->spec.auto_record != spec->auto_record || d->spec.auto_resume_min != spec->auto_resume_min) {
        d->spec.auto_record = spec->auto_record;
        d->spec.auto_resume_min = spec->auto_resume_min;
        device_notify_changed(d);
    }
    gboolean changed = g_strcmp0(d->spec.host, spec->host) || d->spec.port != spec->port ||
                       g_strcmp0(d->spec.target_match ? d->spec.target_match : "",
                                 spec->target_match ? spec->target_match : "") ||
                       d->spec.enabled != spec->enabled;
    if (!changed)
        return;
    g_message("[%s] configuration changed; restarting", d->spec.name);
    device_shutdown(d, "reconfigured");
    char *name = g_strdup(d->spec.name);
    DeviceOrigin origin = d->spec.origin;
    device_spec_clear(&d->spec);
    d->spec = *spec;
    d->spec.name = name;
    d->spec.origin = origin;
    d->spec.host = g_strdup(spec->host);
    d->spec.target_match = g_strdup(spec->target_match);
    d->backoff_s = 1;
    set_error(d, NULL);
    device_start(d);
}

int device_command(Device *d, const char *sid, const char *what, GError **error)
{
    int n = 0;
    GHashTableIter hi;
    gpointer k, v;
    g_hash_table_iter_init(&hi, d->targets);
    while (g_hash_table_iter_next(&hi, &k, &v)) {
        Session *s = target_session(v);
        if (sid && *sid && (!s || g_strcmp0(session_id(s), sid)))
            continue;
        if (target_command(v, what, error))
            n++;
        else
            return -1;
    }
    if (n == 0)
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "no attached target%s", sid ? " for that session" : "");
    return n;
}

gboolean device_stop_session(Device *d, const char *sid, GError **error)
{
    if (!d || !sid || !*sid) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "missing session");
        return FALSE;
    }
    GHashTableIter hi;
    gpointer k, v;
    g_hash_table_iter_init(&hi, d->targets);
    while (g_hash_table_iter_next(&hi, &k, &v)) {
        Session *s = target_session(v);
        if (!s || g_strcmp0(session_id(s), sid))
            continue;
        target_stop_session(v, "stopped");
        return TRUE;
    }
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "session is not live on this device");
    return FALSE;
}

gboolean device_restart_session(Device *d, const char *sid, GError **error)
{
    if (!d) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "unknown device");
        return FALSE;
    }
    if (device_is_paused(d)) {
        device_resume(d);
        return TRUE;
    }
    int n = 0;
    GHashTableIter hi;
    gpointer k, v;
    if (sid && *sid) {
        g_hash_table_iter_init(&hi, d->targets);
        while (g_hash_table_iter_next(&hi, &k, &v)) {
            Session *s = target_session(v);
            if (s && !g_strcmp0(session_id(s), sid))
                return target_restart_session(v, error);
        }
    }
    g_hash_table_iter_init(&hi, d->targets);
    while (g_hash_table_iter_next(&hi, &k, &v)) {
        if (target_restart_session(v, error))
            n++;
        else
            return FALSE;
    }
    if (n > 0)
        return TRUE;
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
                "device is not attached; wait for a reconnect or use Record");
    return FALSE;
}

JsonNode *device_status_json(Device *d)
{
    g_autoptr(JsonBuilder) b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "name");
    json_builder_add_string_value(b, d->spec.name);
    json_builder_set_member_name(b, "host");
    json_builder_add_string_value(b, d->spec.host);
    json_builder_set_member_name(b, "port");
    json_builder_add_int_value(b, d->spec.port);
    json_builder_set_member_name(b, "target_match");
    json_builder_add_string_value(b, d->spec.target_match ? d->spec.target_match : "");
    json_builder_set_member_name(b, "origin");
    json_builder_add_string_value(b, device_origin_str(d->spec.origin));
    json_builder_set_member_name(b, "enabled");
    json_builder_add_boolean_value(b, d->spec.enabled);
    json_builder_set_member_name(b, "paused");
    json_builder_add_boolean_value(b, d->paused);
    json_builder_set_member_name(b, "recording");
    json_builder_add_boolean_value(b, d->spec.enabled && !d->paused);
    json_builder_set_member_name(b, "resume_at");
    if (d->paused && d->resume_at > 0)
        json_builder_add_double_value(b, d->resume_at);
    else
        json_builder_add_null_value(b);
    json_builder_set_member_name(b, "auto_record");
    json_builder_add_boolean_value(b, d->spec.auto_record);
    json_builder_set_member_name(b, "auto_resume");
    json_builder_add_int_value(b, d->spec.auto_resume_min);
    json_builder_set_member_name(b, "state");
    json_builder_add_string_value(b, device_state_str(d->state));
    json_builder_set_member_name(b, "since");
    json_builder_add_double_value(b, d->state_since);
    json_builder_set_member_name(b, "last_error");
    if (d->last_error)
        json_builder_add_string_value(b, d->last_error);
    else
        json_builder_add_null_value(b);
    json_builder_set_member_name(b, "reconnects");
    json_builder_add_int_value(b, d->reconnects);
    json_builder_set_member_name(b, "next_retry_s");
    json_builder_add_int_value(b, d->state == DEV_WAITING ? d->backoff_s : 0);
    json_builder_set_member_name(b, "rx_bytes");
    json_builder_add_int_value(b, (gint64)d->rx_bytes);
    json_builder_set_member_name(b, "caps");
    if (d->caps_js)
        json_builder_add_value(b, caps_json(d->caps_js));
    else
        json_builder_add_null_value(b);
    json_builder_set_member_name(b, "targets");
    json_builder_begin_array(b);
    GList *vals = g_hash_table_get_values(d->targets);
    for (GList *l = vals; l; l = l->next)
        json_builder_add_value(b, target_status_json(l->data));
    g_list_free(vals);
    json_builder_end_array(b);
    json_builder_end_object(b);
    return json_builder_get_root(b);
}
