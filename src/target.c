/* One attached inspector target (a WebPage): Target-domain multiplexing, enabling
 * monitoring domains, translating protocol events into session records. */
#include "ewd.h"

#include <math.h>
#include <string.h>

#define DIRECT_FALLBACK_S 3        /* no Target.targetCreated after this => talk to target directly */
#define MAX_PAYLOAD (1024 * 1024)  /* cap for recorded WebSocket payloads */
#define MAX_TEXT 4000              /* cap for console text */
#define HARD_STALL_FACTOR 3

typedef enum { CMD_PLAIN, CMD_ENABLE, CMD_PING, CMD_SNAPSHOT, CMD_GC } CmdKind;

typedef struct {
    char *method;
    CmdKind kind;
    gint64 sent_us;
} Pending;

struct Target {
    Device *dev;
    guint64 conn_id, tid;
    char *type, *name, *url;
    char *caps_js;
    Session *session;     /* opened when tracking starts */
    char *sess_addr, *sess_caps;

    char *inner;        /* page target id (Target multiplexing) */
    char *provisional;
    gboolean direct;    /* fallback: no multiplexing */
    gboolean saw_target_domain;
    guint direct_timer;
    gint64 outer_id, inner_id;
    GHashTable *pending;  /* gint64 id -> Pending */
    GHashTable *missing;  /* domain names reported unavailable */
    gboolean tracking;

    double attached_at;
    gint64 last_rx_us;

    /* liveness ping */
    gint64 ping_id;
    gint64 ping_sent_us;
    gboolean stall_reported;
    int ticks;

    /* latest values for status */
    gint64 last_mem;
    double last_cpu;
    double last_lat;
    gint64 peak_mem;

    /* WebSocket aggregates (per second) */
    guint ws_rx_n, ws_tx_n;
    guint64 ws_rx_b, ws_tx_b;
    gboolean ws_had_activity;
    GHashTable *ws_urls;  /* requestId -> url */

    /* ScriptProfiler aggregates */
    double sp_busy_ms;
    guint sp_count;
};

static void pending_free(Pending *p)
{
    g_free(p->method);
    g_free(p);
}

static gboolean cap(Target *t, const char *method)
{
    if (!t->caps_js || !*t->caps_js)
        return TRUE;
    g_autofree char *q = g_strdup_printf("\"%s\"", method);
    return strstr(t->caps_js, q) != NULL;
}

static void emit(Target *t, char *line)
{
    if (t->session)
        session_write(t->session, line);
    else
        g_free(line);
}

static void note(Target *t, const char *fmt, ...) G_GNUC_PRINTF(2, 3);
static void note(Target *t, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    g_autofree char *msg = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    g_info("[%s] %s", device_name(t->dev), msg);
    Rec r;
    rec_begin(&r, "note", now_wall());
    rec_str(&r, "msg", msg);
    emit(t, rec_end(&r));
}

/* ---- sending ------------------------------------------------------------ */

static gint64 send_inner(Target *t, const char *method, const char *params_json, CmdKind kind)
{
    gint64 id = ++t->inner_id;
    GString *m = g_string_new(NULL);
    g_string_append_printf(m, "{\"id\":%" G_GINT64_FORMAT ",\"method\":", id);
    json_escape_append(m, method);
    if (params_json)
        g_string_append_printf(m, ",\"params\":%s", params_json);
    g_string_append_c(m, '}');

    if (t->direct) {
        device_send_to_backend(t->dev, t->conn_id, t->tid, m->str);
    } else {
        if (!t->inner) {
            g_string_free(m, TRUE);
            return 0;
        }
        GString *o = g_string_new(NULL);
        g_string_append_printf(o, "{\"id\":%" G_GINT64_FORMAT ",\"method\":\"Target.sendMessageToTarget\",\"params\":{\"targetId\":",
                               ++t->outer_id);
        json_escape_append(o, t->inner);
        g_string_append(o, ",\"message\":");
        json_escape_append(o, m->str);
        g_string_append(o, "}}");
        device_send_to_backend(t->dev, t->conn_id, t->tid, o->str);
        g_string_free(o, TRUE);
    }
    g_string_free(m, TRUE);

    Pending *p = g_new0(Pending, 1);
    p->method = g_strdup(method);
    p->kind = kind;
    p->sent_us = g_get_monotonic_time();
    g_hash_table_insert(t->pending, g_memdup2(&id, sizeof id), p);
    return id;
}

static void ensure_session(Target *t)
{
    if (t->session)
        return;
    t->session = session_open(device_name(t->dev), t->sess_addr, t->conn_id, t->tid, t->name, t->url, t->sess_caps);
    device_notify_changed(t->dev);
}

static void start_tracking(Target *t)
{
    ensure_session(t);
    device_mark_healthy(t->dev);
    g_hash_table_remove_all(t->pending);
    g_hash_table_remove_all(t->missing);
    t->ping_id = 0;
    t->stall_reported = FALSE;
    t->tracking = TRUE;
    GString *list = g_string_new(NULL);
#define ENABLE(method, params) \
    do { \
        if (cap(t, method)) { \
            send_inner(t, method, params, CMD_ENABLE); \
            g_string_append_printf(list, "%s%s", list->len ? " " : "", method); \
        } \
    } while (0)
    ENABLE("Memory.enable", NULL);
    ENABLE("Memory.startTracking", NULL);
    ENABLE("CPUProfiler.startTracking", NULL);
    ENABLE("Heap.enable", NULL);
    ENABLE("Console.enable", NULL);
    if (cfg->network)
        ENABLE("Network.enable", NULL);
    if (cfg->script_profiler)
        ENABLE("ScriptProfiler.startTracking", "{\"includeSamples\":false}");
#undef ENABLE
    note(t, "tracking %s target %s: %s", t->direct ? "direct" : "page", t->direct ? "-" : t->inner, list->str);
    g_string_free(list, TRUE);
}

/* ---- incoming ----------------------------------------------------------- */

static const char *domain_of(const char *method, char *buf, gsize n)
{
    const char *dot = strchr(method, '.');
    gsize len = dot ? (gsize)(dot - method) : strlen(method);
    len = MIN(len, n - 1);
    memcpy(buf, method, len);
    buf[len] = 0;
    return buf;
}

static void handle_snapshot(Target *t, JsonObject *result);

static void handle_response(Target *t, gint64 id, JsonObject *o)
{
    Pending *p = g_hash_table_lookup(t->pending, &id);
    if (!p)
        return;
    JsonObject *err = jobj_obj(o, "error");
    double ms = (g_get_monotonic_time() - p->sent_us) / 1000.0;
    if (err) {
        const char *msg = jobj_str(err, "message");
        char dom[64];
        domain_of(p->method, dom, sizeof dom);
        if (p->kind == CMD_ENABLE && !g_hash_table_contains(t->missing, dom)) {
            g_hash_table_add(t->missing, g_strdup(dom));
            note(t, "%s unavailable: %s", p->method, msg ? msg : "error");
            device_notify_changed(t->dev);
        } else if (p->kind != CMD_ENABLE) {
            note(t, "%s failed: %s", p->method, msg ? msg : "error");
        }
        if (p->kind == CMD_PING) {
            t->ping_id = 0;
        }
    } else if (p->kind == CMD_PING) {
        double now = now_wall();
        if (t->stall_reported) {
            Rec r;
            rec_begin(&r, "stall_end", now);
            rec_num(&r, "ms", ms, 1);
            emit(t, rec_end(&r));
            t->stall_reported = FALSE;
        }
        t->ping_id = 0;
        t->last_lat = ms;
        Rec r;
        rec_begin(&r, "lat", now);
        rec_num(&r, "ms", ms, 2);
        emit(t, rec_end(&r));
    } else if (p->kind == CMD_SNAPSHOT) {
        JsonObject *res = jobj_obj(o, "result");
        handle_snapshot(t, res);
    } else if (p->kind == CMD_GC) {
        note(t, "Heap.gc completed in %.1f ms", ms);
    }
    g_hash_table_remove(t->pending, &id);
}

static void ev_memory(Target *t, double now, JsonObject *params)
{
    JsonObject *ev = jobj_obj(params, "event");
    JsonArray *cats = jobj_arr(ev, "categories");
    if (!cats)
        return;
    gint64 v[6] = { 0 };
    static const char *names[6] = { "javascript", "jit", "images", "layers", "page", "other" };
    static const char *keys[6] = { "js", "jit", "images", "layers", "page", "other" };
    gint64 total = 0;
    for (guint i = 0; i < json_array_get_length(cats); i++) {
        JsonObject *c = json_array_get_object_element(cats, i);
        const char *type = jobj_str(c, "type");
        gint64 size = (gint64)jobj_num(c, "size", 0);
        total += size;
        for (int k = 0; k < 6; k++)
            if (!g_strcmp0(type, names[k]))
                v[k] += size;
    }
    Rec r;
    rec_begin(&r, "mem", now);
    for (int k = 0; k < 6; k++)
        rec_int(&r, keys[k], v[k]);
    rec_int(&r, "total", total);
    emit(t, rec_end(&r));
    t->last_mem = total;
    if (total > t->peak_mem) {
        t->peak_mem = total;
        if (t->session)
            session_set_peak_mem(t->session, total);
    }
}

static void ev_cpu(Target *t, double now, JsonObject *params)
{
    JsonObject *ev = jobj_obj(params, "event");
    if (!ev)
        return;
    double usage = jobj_num(ev, "usage", NAN);
    Rec r;
    rec_begin(&r, "cpu", now);
    rec_num(&r, "usage", usage, 2);
    JsonArray *threads = jobj_arr(ev, "threads");
    if (threads) {
        GString *ts = g_string_new("[");
        gboolean first = TRUE;
        for (guint i = 0; i < json_array_get_length(threads); i++) {
            JsonObject *th = json_array_get_object_element(threads, i);
            double u = jobj_num(th, "usage", 0);
            if (u < 0.05)
                continue;
            if (!first)
                g_string_append_c(ts, ',');
            first = FALSE;
            g_string_append(ts, "{\"n\":");
            json_escape_append(ts, jobj_str(th, "name") ? jobj_str(th, "name") : "?");
            g_string_append(ts, ",\"u\":");
            json_append_double(ts, u, 2);
            if (jobj_str(th, "type")) {
                g_string_append(ts, ",\"type\":");
                json_escape_append(ts, jobj_str(th, "type"));
            }
            g_string_append_c(ts, '}');
        }
        g_string_append_c(ts, ']');
        rec_raw(&r, "threads", ts->str);
        g_string_free(ts, TRUE);
    }
    emit(t, rec_end(&r));
    t->last_cpu = usage;
}

static void ev_ws_frame(Target *t, double now, JsonObject *params, gboolean rx)
{
    JsonObject *resp = jobj_obj(params, "response");
    const char *payload = jobj_str(resp, "payloadData");
    gint64 len = (gint64)jobj_num(resp, "payloadLength", payload ? (double)strlen(payload) : 0);
    if (rx) {
        t->ws_rx_n++;
        t->ws_rx_b += len;
    } else {
        t->ws_tx_n++;
        t->ws_tx_b += len;
    }
    if (!cfg->ws_frames)
        return;
    Rec r;
    rec_begin(&r, "ws", now);
    rec_str(&r, "dir", rx ? "rx" : "tx");
    rec_str(&r, "req", jobj_str(params, "requestId"));
    rec_int(&r, "op", (gint64)jobj_num(resp, "opcode", -1));
    rec_int(&r, "len", len);
    if (cfg->record_payloads && payload) {
        if (strlen(payload) > MAX_PAYLOAD) {
            g_autofree char *cut = g_strndup(payload, MAX_PAYLOAD);
            rec_str(&r, "data", cut);
            rec_bool(&r, "truncated", TRUE);
        } else {
            rec_str(&r, "data", payload);
        }
    }
    emit(t, rec_end(&r));
}

static void handle_event(Target *t, const char *method, JsonObject *params)
{
    double now = now_wall();
    Rec r;
    if (!strcmp(method, "Memory.trackingUpdate")) {
        ev_memory(t, now, params);
    } else if (!strcmp(method, "CPUProfiler.trackingUpdate")) {
        ev_cpu(t, now, params);
    } else if (!strcmp(method, "Memory.memoryPressure")) {
        rec_begin(&r, "pressure", now);
        rec_str(&r, "severity", jobj_str(params, "severity"));
        emit(t, rec_end(&r));
    } else if (!strcmp(method, "Heap.garbageCollected")) {
        JsonObject *c = jobj_obj(params, "collection");
        double st = jobj_num(c, "startTime", NAN), et = jobj_num(c, "endTime", NAN);
        rec_begin(&r, "gc", now);
        rec_str(&r, "type", jobj_str(c, "type"));
        rec_num(&r, "dur_ms", (et - st) * 1000.0, 3);
        emit(t, rec_end(&r));
    } else if (!strcmp(method, "Network.webSocketFrameReceived")) {
        ev_ws_frame(t, now, params, TRUE);
    } else if (!strcmp(method, "Network.webSocketFrameSent")) {
        ev_ws_frame(t, now, params, FALSE);
    } else if (!strcmp(method, "Network.webSocketCreated")) {
        const char *req = jobj_str(params, "requestId"), *url = jobj_str(params, "url");
        if (req)
            g_hash_table_replace(t->ws_urls, g_strdup(req), g_strdup(url ? url : ""));
        rec_begin(&r, "ws_open", now);
        rec_str(&r, "req", req);
        rec_str(&r, "url", url);
        emit(t, rec_end(&r));
    } else if (!strcmp(method, "Network.webSocketHandshakeResponseReceived")) {
        JsonObject *resp = jobj_obj(params, "response");
        rec_begin(&r, "ws_hs", now);
        rec_str(&r, "req", jobj_str(params, "requestId"));
        rec_int(&r, "status", (gint64)jobj_num(resp, "status", 0));
        emit(t, rec_end(&r));
    } else if (!strcmp(method, "Network.webSocketFrameError")) {
        rec_begin(&r, "ws_err", now);
        rec_str(&r, "req", jobj_str(params, "requestId"));
        rec_str(&r, "err", jobj_str(params, "errorMessage"));
        emit(t, rec_end(&r));
    } else if (!strcmp(method, "Network.webSocketClosed")) {
        const char *req = jobj_str(params, "requestId");
        rec_begin(&r, "ws_close", now);
        rec_str(&r, "req", req);
        if (req)
            rec_str(&r, "url", g_hash_table_lookup(t->ws_urls, req));
        emit(t, rec_end(&r));
        if (req)
            g_hash_table_remove(t->ws_urls, req);
    } else if (!strcmp(method, "Network.requestWillBeSent")) {
        JsonObject *req = jobj_obj(params, "request");
        rec_begin(&r, "net", now);
        rec_str(&r, "ph", "start");
        rec_str(&r, "req", jobj_str(params, "requestId"));
        rec_str(&r, "method", jobj_str(req, "method"));
        rec_str(&r, "url", jobj_str(req, "url"));
        rec_str(&r, "type", jobj_str(params, "type"));
        emit(t, rec_end(&r));
    } else if (!strcmp(method, "Network.responseReceived")) {
        JsonObject *resp = jobj_obj(params, "response");
        rec_begin(&r, "net", now);
        rec_str(&r, "ph", "resp");
        rec_str(&r, "req", jobj_str(params, "requestId"));
        rec_int(&r, "status", (gint64)jobj_num(resp, "status", 0));
        rec_str(&r, "mime", jobj_str(resp, "mimeType"));
        emit(t, rec_end(&r));
    } else if (!strcmp(method, "Network.loadingFinished")) {
        JsonObject *m = jobj_obj(params, "metrics");
        rec_begin(&r, "net", now);
        rec_str(&r, "ph", "done");
        rec_str(&r, "req", jobj_str(params, "requestId"));
        double sz = jobj_num(m, "responseBodyBytesReceived", NAN);
        if (isfinite(sz))
            rec_int(&r, "size", (gint64)sz);
        emit(t, rec_end(&r));
    } else if (!strcmp(method, "Network.loadingFailed")) {
        rec_begin(&r, "net", now);
        rec_str(&r, "ph", "fail");
        rec_str(&r, "req", jobj_str(params, "requestId"));
        rec_str(&r, "err", jobj_str(params, "errorText"));
        rec_bool(&r, "canceled", jobj_bool(params, "canceled", FALSE));
        emit(t, rec_end(&r));
    } else if (!strcmp(method, "Console.messageAdded")) {
        JsonObject *m = jobj_obj(params, "message");
        const char *text = jobj_str(m, "text");
        g_autofree char *cut = (text && strlen(text) > MAX_TEXT) ? g_strndup(text, MAX_TEXT) : NULL;
        rec_begin(&r, "console", now);
        rec_str(&r, "level", jobj_str(m, "level"));
        rec_str(&r, "source", jobj_str(m, "source"));
        rec_str(&r, "text", cut ? cut : text);
        rec_str(&r, "url", jobj_str(m, "url"));
        if (json_object_has_member(m, "line"))
            rec_int(&r, "line", (gint64)jobj_num(m, "line", 0));
        int rc = (int)jobj_num(m, "repeatCount", 1);
        if (rc > 1)
            rec_int(&r, "repeat", rc);
        emit(t, rec_end(&r));
    } else if (!strcmp(method, "ScriptProfiler.trackingUpdate")) {
        JsonObject *ev = jobj_obj(params, "event");
        double st = jobj_num(ev, "startTime", NAN), et = jobj_num(ev, "endTime", NAN);
        if (isfinite(st) && isfinite(et) && et >= st) {
            t->sp_busy_ms += (et - st) * 1000.0;
            t->sp_count++;
        }
    } else if (!strcmp(method, "Memory.trackingStart") || !strcmp(method, "CPUProfiler.trackingStart") ||
               !strcmp(method, "Memory.trackingComplete") || !strcmp(method, "CPUProfiler.trackingComplete") ||
               !strcmp(method, "ScriptProfiler.trackingStart") || !strcmp(method, "ScriptProfiler.trackingComplete") ||
               !strcmp(method, "Console.messagesCleared") || !strcmp(method, "Console.messageRepeatCountUpdated") ||
               !strcmp(method, "Network.dataReceived") || !strcmp(method, "Network.requestServedFromMemoryCache") ||
               !strcmp(method, "Network.webSocketWillSendHandshakeRequest") ||
               !strcmp(method, "Console.heapSnapshot") || g_str_has_prefix(method, "Heap.tracking")) {
        /* not recorded */
    } else {
        g_debug("[%s] unhandled event %s", device_name(t->dev), method);
    }
}

static void handle_inner(Target *t, JsonObject *o)
{
    JsonNode *idn = json_object_get_member(o, "id");
    if (idn && JSON_NODE_HOLDS_VALUE(idn)) {
        handle_response(t, (gint64)jobj_num(o, "id", 0), o);
        return;
    }
    const char *method = jobj_str(o, "method");
    if (method)
        handle_event(t, method, jobj_obj(o, "params"));
}

static gboolean on_direct_fallback(gpointer data)
{
    Target *t = data;
    t->direct_timer = 0;
    if (t->saw_target_domain || t->tracking)
        return G_SOURCE_REMOVE;
    if (cap(t, "Target.sendMessageToTarget")) {
        /* The backend multiplexes pages through the Target domain, so talking to it directly
         * cannot work (every domain reports "not found"). The page target was not announced -
         * seen when the web process is wedged - so start over on a fresh connection; the
         * device's backoff spaces out the retries until a page target shows up. */
        device_request_reconnect(t->dev, "page target was not announced (no Target.targetCreated); reconnecting");
        return G_SOURCE_REMOVE;
    }
    t->direct = TRUE;
    note(t, "no Target.targetCreated received; using direct (non-multiplexed) mode");
    start_tracking(t);
    return G_SOURCE_REMOVE;
}

void target_handle_frontend_message(Target *t, const char *json)
{
    t->last_rx_us = g_get_monotonic_time();
    g_autoptr(GError) err = NULL;
    g_autoptr(JsonNode) root = json_parse_string(json, -1, &err);
    if (!root || !JSON_NODE_HOLDS_OBJECT(root)) {
        g_warning("[%s] bad JSON from target: %s", device_name(t->dev), err ? err->message : "not an object");
        return;
    }
    JsonObject *o = json_node_get_object(root);
    if (t->direct) {
        handle_inner(t, o);
        return;
    }
    const char *method = jobj_str(o, "method");
    JsonObject *params = jobj_obj(o, "params");
    if (!method) {
        JsonObject *e = jobj_obj(o, "error");
        if (e)
            g_debug("[%s] outer command error: %s", device_name(t->dev), jobj_str(e, "message"));
        return;
    }
    if (!strcmp(method, "Target.dispatchMessageFromTarget")) {
        const char *id = jobj_str(params, "targetId");
        const char *msg = jobj_str(params, "message");
        if (!msg || g_strcmp0(id, t->inner))
            return;  /* provisional / worker / frame targets are not tracked */
        g_autoptr(JsonNode) inner = json_parse_string(msg, -1, NULL);
        if (inner && JSON_NODE_HOLDS_OBJECT(inner))
            handle_inner(t, json_node_get_object(inner));
        return;
    }
    if (g_str_has_prefix(method, "Target.")) {
        t->saw_target_domain = TRUE;
        g_clear_handle_id(&t->direct_timer, g_source_remove);
    }
    if (!strcmp(method, "Target.targetCreated")) {
        JsonObject *info = jobj_obj(params, "targetInfo");
        const char *id = jobj_str(info, "targetId"), *type = jobj_str(info, "type");
        gboolean prov = jobj_bool(info, "isProvisional", FALSE);
        g_debug("[%s] targetCreated %s type=%s provisional=%d", device_name(t->dev), id, type, prov);
        if (!id || g_strcmp0(type, "page"))
            return;
        if (prov) {
            g_free(t->provisional);
            t->provisional = g_strdup(id);
        } else if (!t->inner) {
            t->inner = g_strdup(id);
            start_tracking(t);
            device_notify_changed(t->dev);
        }
    } else if (!strcmp(method, "Target.didCommitProvisionalTarget")) {
        const char *old_id = jobj_str(params, "oldTargetId"), *new_id = jobj_str(params, "newTargetId");
        if (!new_id || (t->inner && old_id && g_strcmp0(old_id, t->inner)))
            return;
        Rec r;
        rec_begin(&r, "nav", now_wall());
        rec_str(&r, "from", old_id);
        rec_str(&r, "to", new_id);
        emit(t, rec_end(&r));
        g_free(t->inner);
        t->inner = g_strdup(new_id);
        g_clear_pointer(&t->provisional, g_free);
        start_tracking(t);  /* new web process: tracking must be re-enabled */
        device_notify_changed(t->dev);
    } else if (!strcmp(method, "Target.targetDestroyed")) {
        const char *id = jobj_str(params, "targetId");
        if (id && !g_strcmp0(id, t->provisional))
            g_clear_pointer(&t->provisional, g_free);
        if (id && !g_strcmp0(id, t->inner)) {
            note(t, "page target %s destroyed (web process exited or navigated)", id);
            g_clear_pointer(&t->inner, g_free);
            t->tracking = FALSE;
            t->ping_id = 0;
            g_hash_table_remove_all(t->pending);
            device_notify_changed(t->dev);
        }
    }
}

/* ---- heap snapshot ------------------------------------------------------ */

typedef struct {
    const char *name;
    gint64 count, size;
} ClassAgg;

static gint cmp_class_size(gconstpointer a, gconstpointer b)
{
    const ClassAgg *x = *(ClassAgg *const *)a, *y = *(ClassAgg *const *)b;
    return (y->size > x->size) - (y->size < x->size);
}

static void handle_snapshot(Target *t, JsonObject *res)
{
    const char *data = jobj_str(res, "snapshotData");
    if (!data) {
        note(t, "heap snapshot returned no data");
        return;
    }
    double now = now_wall();
    g_autofree char *dir = sessions_snapshot_dir();
    g_autoptr(GDateTime) dt = g_date_time_new_now_utc();
    g_autofree char *stamp = g_date_time_format(dt, "%Y%m%dT%H%M%SZ");
    g_autofree char *fname = g_strdup_printf("%s_%s.heapsnapshot.json",
                                             t->session ? session_id(t->session) : device_name(t->dev), stamp);
    g_autofree char *path = g_build_filename(dir, fname, NULL);
    g_autoptr(GError) err = NULL;
    if (!g_file_set_contents(path, data, -1, &err)) {
        note(t, "failed to save heap snapshot: %s", err->message);
        return;
    }

    /* Summarize: JSC snapshot "nodes" is a flat array, 4 ints per node in versions 1/2
     * (id, size, classNameIndex, flags), with class names in "nodeClassNames". */
    Rec r;
    rec_begin(&r, "heap", now);
    rec_str(&r, "file", fname);
    rec_int(&r, "bytes", (gint64)strlen(data));
    g_autoptr(JsonNode) root = json_parse_string(data, -1, NULL);
    JsonObject *o = root && JSON_NODE_HOLDS_OBJECT(root) ? json_node_get_object(root) : NULL;
    JsonArray *nodes = jobj_arr(o, "nodes");
    JsonArray *names = jobj_arr(o, "nodeClassNames");
    if (nodes && names) {
        guint nn = json_array_get_length(nodes), ncls = json_array_get_length(names);
        guint stride = 4;
        ClassAgg *agg = g_new0(ClassAgg, ncls);
        gint64 total = 0, count = 0;
        gboolean ok = nn % stride == 0;
        for (guint i = 0; ok && i + stride <= nn; i += stride) {
            gint64 size = json_array_get_int_element(nodes, i + 1);
            gint64 ci = json_array_get_int_element(nodes, i + 2);
            if (ci < 0 || (guint64)ci >= ncls) {
                ok = FALSE;
                break;
            }
            agg[ci].count++;
            agg[ci].size += size;
            total += size;
            count++;
        }
        if (ok) {
            rec_int(&r, "nodes", count);
            rec_int(&r, "size", total);
            GPtrArray *sorted = g_ptr_array_new();
            for (guint i = 0; i < ncls; i++) {
                agg[i].name = json_array_get_string_element(names, i);
                if (agg[i].count)
                    g_ptr_array_add(sorted, &agg[i]);
            }
            g_ptr_array_sort(sorted, cmp_class_size);
            GString *top = g_string_new("[");
            for (guint i = 0; i < MIN(sorted->len, 25u); i++) {
                ClassAgg *a = sorted->pdata[i];
                if (i)
                    g_string_append_c(top, ',');
                g_string_append(top, "{\"c\":");
                json_escape_append(top, a->name ? a->name : "?");
                g_string_append_printf(top, ",\"n\":%" G_GINT64_FORMAT ",\"s\":%" G_GINT64_FORMAT "}", a->count, a->size);
            }
            g_string_append_c(top, ']');
            rec_raw(&r, "top", top->str);
            g_string_free(top, TRUE);
            g_ptr_array_free(sorted, TRUE);
        }
        g_free(agg);
    }
    emit(t, rec_end(&r));
    g_message("[%s] heap snapshot saved to %s", device_name(t->dev), path);
}

/* ---- lifecycle ---------------------------------------------------------- */

Target *target_new(Device *d, guint64 conn_id, guint64 target_id, const char *type, const char *name,
                   const char *url, const char *caps_js)
{
    Target *t = g_new0(Target, 1);
    t->dev = d;
    t->conn_id = conn_id;
    t->tid = target_id;
    t->type = g_strdup(type);
    t->name = g_strdup(name);
    t->url = g_strdup(url);
    t->caps_js = g_strdup(caps_js);
    t->pending = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, (GDestroyNotify)pending_free);
    t->missing = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    t->ws_urls = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    t->attached_at = now_wall();
    t->last_rx_us = g_get_monotonic_time();
    t->last_cpu = NAN;
    t->last_lat = NAN;

    const DeviceSpec *spec = device_spec(d);
    g_autofree char *addr = g_strdup_printf("%s:%u", spec->host, spec->port);
    GString *caps = g_string_new("[");
    static const char *probe[] = { "Memory.startTracking", "CPUProfiler.startTracking", "Heap.enable",
                                   "Network.enable", "Console.enable", "ScriptProfiler.startTracking",
                                   "Runtime.evaluate", "Target.sendMessageToTarget" };
    for (guint i = 0; i < G_N_ELEMENTS(probe); i++)
        if (cap(t, probe[i])) {
            if (caps->len > 1)
                g_string_append_c(caps, ',');
            json_escape_append(caps, probe[i]);
        }
    g_string_append_c(caps, ']');
    /* The session file is created by start_tracking(), so attaches that never get as far as
     * tracking (e.g. the page target is not announced and we reconnect) leave no empty sessions. */
    t->sess_addr = g_strdup(addr);
    t->sess_caps = g_string_free(caps, FALSE);

    /* Modern WebKit announces the page target via Target.targetCreated right after Setup. */
    t->direct_timer = g_timeout_add_seconds(DIRECT_FALLBACK_S, on_direct_fallback, t);
    return t;
}

void target_free(Target *t, const char *end_reason)
{
    if (!t)
        return;
    g_clear_handle_id(&t->direct_timer, g_source_remove);
    if (t->session) {
        session_close(t->session, end_reason);
        t->session = NULL;
    }
    g_hash_table_unref(t->pending);
    g_hash_table_unref(t->missing);
    g_hash_table_unref(t->ws_urls);
    g_free(t->type);
    g_free(t->name);
    g_free(t->url);
    g_free(t->caps_js);
    g_free(t->sess_addr);
    g_free(t->sess_caps);
    g_free(t->inner);
    g_free(t->provisional);
    Device *d = t->dev;
    g_free(t);
    device_target_detached(d, NULL);
}

void target_update_info(Target *t, const char *name, const char *url)
{
    if (!g_strcmp0(t->name, name) && !g_strcmp0(t->url, url))
        return;
    Rec r;
    rec_begin(&r, "info", now_wall());
    rec_str(&r, "name", name);
    rec_str(&r, "url", url);
    emit(t, rec_end(&r));
    g_free(t->name);
    g_free(t->url);
    t->name = g_strdup(name);
    t->url = g_strdup(url);
    device_notify_changed(t->dev);
}

void target_tick(Target *t)
{
    double now = now_wall();
    t->ticks++;
    gint64 mono = g_get_monotonic_time();

    /* per-second WebSocket aggregate */
    gboolean active = t->ws_rx_n || t->ws_tx_n;
    if (active || t->ws_had_activity || g_hash_table_size(t->ws_urls)) {
        Rec r;
        rec_begin(&r, "wsr", now);
        rec_int(&r, "rx_n", t->ws_rx_n);
        rec_int(&r, "rx_b", (gint64)t->ws_rx_b);
        rec_int(&r, "tx_n", t->ws_tx_n);
        rec_int(&r, "tx_b", (gint64)t->ws_tx_b);
        emit(t, rec_end(&r));
    }
    t->ws_had_activity = active;
    t->ws_rx_n = t->ws_tx_n = 0;
    t->ws_rx_b = t->ws_tx_b = 0;

    if (cfg->script_profiler && t->tracking && !g_hash_table_contains(t->missing, "ScriptProfiler")) {
        Rec r;
        rec_begin(&r, "script", now);
        rec_num(&r, "busy_ms", t->sp_busy_ms, 2);
        rec_int(&r, "n", t->sp_count);
        emit(t, rec_end(&r));
        t->sp_busy_ms = 0;
        t->sp_count = 0;
    }

    if (!t->tracking || !cap(t, "Runtime.evaluate"))
        return;
    if (t->ping_id) {
        double age = (mono - t->ping_sent_us) / 1e6;
        if (age > cfg->stall_timeout && !t->stall_reported) {
            t->stall_reported = TRUE;
            Rec r;
            rec_begin(&r, "stall", now);
            rec_num(&r, "after_s", age, 1);
            emit(t, rec_end(&r));
            g_warning("[%s] target %s main thread not responding for %.0f s", device_name(t->dev),
                      t->name ? t->name : "?", age);
        }
    } else if (cfg->ping_interval > 0 && t->ticks % cfg->ping_interval == 0) {
        t->ping_sent_us = mono;
        t->ping_id = send_inner(t, "Runtime.evaluate",
                                "{\"expression\":\"0\",\"doNotPauseOnExceptionsAndMuteConsole\":true}", CMD_PING);
    }
}

gboolean target_is_stalled_hard(Target *t)
{
    if (!t->ping_id)
        return FALSE;
    gint64 mono = g_get_monotonic_time();
    double since_rx = (mono - t->last_rx_us) / 1e6;
    return since_rx > (double)cfg->stall_timeout * HARD_STALL_FACTOR;
}

void target_stop_session(Target *t, const char *reason)
{
    if (!t || !t->session)
        return;
    session_close(t->session, reason ? reason : "stopped");
    t->session = NULL;
    device_notify_changed(t->dev);
}

gboolean target_restart_session(Target *t, GError **error)
{
    if (!t) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "no target");
        return FALSE;
    }
    if (t->session)
        target_stop_session(t, "restarted");
    if (t->tracking)
        ensure_session(t);
    return TRUE;
}

gboolean target_command(Target *t, const char *what, GError **error)
{
    if (!t->tracking) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED, "target not ready");
        return FALSE;
    }
    if (!g_strcmp0(what, "gc")) {
        send_inner(t, "Heap.gc", NULL, CMD_GC);
        note(t, "garbage collection requested");
    } else if (!g_strcmp0(what, "heap-snapshot")) {
        send_inner(t, "Heap.snapshot", NULL, CMD_SNAPSHOT);
        note(t, "heap snapshot requested");
    } else {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "unknown command '%s'", what);
        return FALSE;
    }
    return TRUE;
}

guint64 target_conn_id(Target *t) { return t->conn_id; }
guint64 target_id(Target *t) { return t->tid; }
Session *target_session(Target *t) { return t->session; }

JsonNode *target_status_json(Target *t)
{
    g_autoptr(JsonBuilder) b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "id");
    g_autofree char *id = g_strdup_printf("%" G_GUINT64_FORMAT ":%" G_GUINT64_FORMAT, t->conn_id, t->tid);
    json_builder_add_string_value(b, id);
    json_builder_set_member_name(b, "name");
    json_builder_add_string_value(b, t->name ? t->name : "");
    json_builder_set_member_name(b, "url");
    json_builder_add_string_value(b, t->url ? t->url : "");
    json_builder_set_member_name(b, "session");
    if (t->session)
        json_builder_add_string_value(b, session_id(t->session));
    else
        json_builder_add_null_value(b);
    json_builder_set_member_name(b, "tracking");
    json_builder_add_boolean_value(b, t->tracking);
    json_builder_set_member_name(b, "mode");
    json_builder_add_string_value(b, t->direct ? "direct" : "multiplexed");
    json_builder_set_member_name(b, "attached_at");
    json_builder_add_double_value(b, t->attached_at);
    json_builder_set_member_name(b, "mem");
    json_builder_add_int_value(b, t->last_mem);
    json_builder_set_member_name(b, "peak_mem");
    json_builder_add_int_value(b, t->peak_mem);
    json_builder_set_member_name(b, "cpu");
    if (isfinite(t->last_cpu))
        json_builder_add_double_value(b, t->last_cpu);
    else
        json_builder_add_null_value(b);
    json_builder_set_member_name(b, "lat_ms");
    if (isfinite(t->last_lat))
        json_builder_add_double_value(b, t->last_lat);
    else
        json_builder_add_null_value(b);
    json_builder_set_member_name(b, "stalled");
    json_builder_add_boolean_value(b, t->stall_reported);
    json_builder_set_member_name(b, "missing");
    json_builder_begin_array(b);
    GList *keys = g_hash_table_get_keys(t->missing);
    for (GList *l = keys; l; l = l->next)
        json_builder_add_string_value(b, l->data);
    g_list_free(keys);
    json_builder_end_array(b);
    json_builder_end_object(b);
    return json_builder_get_root(b);
}
