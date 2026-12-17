/* Fake WebKit remote-inspector server for testing epiphany-webkit-debug without a device.
 *
 *   mock_device [--port 9222] [--no-memory] [--hang-after S] [--drop-after S]
 *               [--crash-every S] [--nav-after S] [--ws-rate HZ]
 *
 * Implements the GLib SocketConnection framing and enough of the Target / Memory /
 * CPUProfiler / Heap / Network / Console / Runtime domains to drive epiphany-webkit-debug.
 * SIGUSR1: simulate a web-process crash (empty target list, then a new target 2 s later).
 * Like WebKit >= 2.56, a second concurrent client gets no handshake reply. */
#include "wire.h"

#include <gio/gio.h>
#include <glib-unix.h>
#include <json-glib/json-glib.h>
#include <math.h>
#include <string.h>

static int opt_silent_setups = 0, n_setups = 0;
static int opt_port = 9222, opt_hang_after = 0, opt_drop_after = 0, opt_crash_every = 0, opt_nav_after = 0;
static double opt_ws_rate = 20;
static gboolean opt_no_memory;

typedef struct {
    GSocketConnection *sc;
    WireReader rd;
    guint8 buf[65536];
    gboolean is_client;  /* holds the inspector-client slot */
    gboolean setup;
    guint64 target_id;
    char *page_id;
    gboolean tracking, network;
    guint timer, ws_timer, drop_timer;
    double mem_js, t0;
    int tick, page_gen;
    gboolean hung;
    gboolean dead;
} Client;

static Client *active;  /* the current inspector client */
static guint64 next_target = 1;

static void send_raw(Client *c, const char *name, GVariant *params)
{
    if (c->dead)
        return;
    g_autoptr(GBytes) b = wire_encode(name, params);
    gsize len;
    const void *d = g_bytes_get_data(b, &len);
    GOutputStream *out = g_io_stream_get_output_stream(G_IO_STREAM(c->sc));
    g_output_stream_write_all(out, d, len, NULL, NULL, NULL);
}

static void to_frontend(Client *c, const char *json)
{
    if (c->hung)
        return;
    send_raw(c, "SendMessageToFrontend", g_variant_new("(tts)", (guint64)1, c->target_id, json));
}

/* send an inner (page target) message wrapped in Target.dispatchMessageFromTarget */
static void to_page(Client *c, const char *inner)
{
    if (!c->page_id)
        return;
    g_autoptr(JsonBuilder) b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "method");
    json_builder_add_string_value(b, "Target.dispatchMessageFromTarget");
    json_builder_set_member_name(b, "params");
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "targetId");
    json_builder_add_string_value(b, c->page_id);
    json_builder_set_member_name(b, "message");
    json_builder_add_string_value(b, inner);
    json_builder_end_object(b);
    json_builder_end_object(b);
    g_autoptr(JsonNode) n = json_builder_get_root(b);
    g_autofree char *s = json_to_string(n, FALSE);
    to_frontend(c, s);
}

static void send_target_list(Client *c, gboolean empty)
{
    GVariantBuilder vb;
    g_variant_builder_init(&vb, G_VARIANT_TYPE("a(tsssb)"));
    if (!empty) {
        g_variant_builder_add(&vb, "(tsssb)", c->target_id, "WebPage", "Mock Web App",
                              "http://127.0.0.1/mock-app/index.html", FALSE);
        g_variant_builder_add(&vb, "(tsssb)", (guint64)999, "JavaScript", "jsc context", "", FALSE);
    }
    send_raw(c, "SetTargetList", g_variant_new("(t@a(tsssb))", (guint64)1, g_variant_builder_end(&vb)));
}

static void announce_page(Client *c)
{
    g_free(c->page_id);
    c->page_id = g_strdup_printf("page-%d", ++c->page_gen);
    g_autofree char *m = g_strdup_printf(
        "{\"method\":\"Target.targetCreated\",\"params\":{\"targetInfo\":{\"targetId\":\"%s\",\"type\":\"page\"}}}", c->page_id);
    to_frontend(c, m);
}

static gboolean on_ws_frame(gpointer data)
{
    Client *c = data;
    if (!c->tracking || !c->network)
        return G_SOURCE_CONTINUE;
    int len = 200 + g_random_int_range(0, 1800);
    g_autofree char *m = g_strdup_printf(
        "{\"method\":\"Network.webSocketFrameReceived\",\"params\":{\"requestId\":\"ws-1\",\"timestamp\":%.3f,"
        "\"response\":{\"opcode\":1,\"mask\":false,\"payloadData\":\"{\\\"event\\\":\\\"tick\\\"}\",\"payloadLength\":%d}}}",
        g_get_monotonic_time() / 1e6, len);
    to_page(c, m);
    if (g_random_int_range(0, 10) == 0) {
        g_autofree char *tx = g_strdup_printf(
            "{\"method\":\"Network.webSocketFrameSent\",\"params\":{\"requestId\":\"ws-1\",\"timestamp\":1,"
            "\"response\":{\"opcode\":1,\"mask\":true,\"payloadData\":\"ping\",\"payloadLength\":4}}}");
        to_page(c, tx);
    }
    return G_SOURCE_CONTINUE;
}

static gboolean on_tick(gpointer data)
{
    Client *c = data;
    if (!c->tracking)
        return G_SOURCE_CONTINUE;
    c->tick++;
    double el = (g_get_monotonic_time() / 1e6) - c->t0;
    /* JS heap: sawtooth growth with periodic full GC */
    c->mem_js += 150000 + g_random_double_range(0, 100000);
    if (c->tick % 40 == 0) {
        double before = c->mem_js;
        c->mem_js *= 0.55;
        g_autofree char *gc = g_strdup_printf(
            "{\"method\":\"Heap.garbageCollected\",\"params\":{\"collection\":{\"type\":\"full\",\"startTime\":%.4f,\"endTime\":%.4f}}}",
            el, el + 0.004 + g_random_double_range(0, 0.01));
        to_page(c, gc);
        (void)before;
    } else if (c->tick % 7 == 0) {
        g_autofree char *gc = g_strdup_printf(
            "{\"method\":\"Heap.garbageCollected\",\"params\":{\"collection\":{\"type\":\"partial\",\"startTime\":%.4f,\"endTime\":%.4f}}}",
            el, el + 0.0008);
        to_page(c, gc);
    }
    if (!opt_no_memory) {
        g_autofree char *mem = g_strdup_printf(
            "{\"method\":\"Memory.trackingUpdate\",\"params\":{\"event\":{\"timestamp\":%.3f,\"categories\":["
            "{\"type\":\"javascript\",\"size\":%.0f},{\"type\":\"jit\",\"size\":0},{\"type\":\"images\",\"size\":%d},"
            "{\"type\":\"layers\",\"size\":%d},{\"type\":\"page\",\"size\":0},{\"type\":\"other\",\"size\":%d}]}}}",
            el, c->mem_js, 12000000 + (c->tick % 100) * 10000, 4000000, 48000000 + c->tick * 2000);
        to_page(c, mem);
        double base = 15 + 10 * sin(el / 10.0) + g_random_double_range(0, 8);
        g_autofree char *cpu = g_strdup_printf(
            "{\"method\":\"CPUProfiler.trackingUpdate\",\"params\":{\"event\":{\"timestamp\":%.3f,\"usage\":%.2f,\"threads\":["
            "{\"name\":\"Main Thread\",\"usage\":%.2f,\"type\":\"main\"},"
            "{\"name\":\"JavaScriptCore libpas scavenger\",\"usage\":%.2f,\"type\":\"webkit\"},"
            "{\"name\":\"Heap Helper Thread\",\"usage\":%.2f,\"type\":\"webkit\"},"
            "{\"name\":\"Compositing\",\"usage\":%.2f}]}}}",
            el, base * 1.6, base, 1.0 + g_random_double_range(0, 1), base * 0.3, base * 0.25);
        to_page(c, cpu);
    }
    if (c->tick % 23 == 0) {
        g_autofree char *con = g_strdup_printf(
            "{\"method\":\"Console.messageAdded\",\"params\":{\"message\":{\"source\":\"console-api\",\"level\":\"%s\","
            "\"text\":\"mock message %d\",\"url\":\"http://127.0.0.1/mock-app/app.js\",\"line\":42}}}",
            c->tick % 69 == 0 ? "error" : "warning", c->tick);
        to_page(c, con);
    }
    if (c->tick == 1 && c->network) {
        to_page(c, "{\"method\":\"Network.webSocketCreated\",\"params\":{\"requestId\":\"ws-1\",\"url\":\"ws://127.0.0.1:8080/events\"}}");
    }
    if (opt_hang_after && el > opt_hang_after && !c->hung) {
        g_print("mock: hanging (socket stays open)\n");
        c->hung = TRUE;
    }
    if (opt_nav_after && c->tick == opt_nav_after * 2) {
        g_autofree char *old = g_strdup(c->page_id);
        g_autofree char *nid = g_strdup_printf("page-%d", c->page_gen + 1);
        g_autofree char *m1 = g_strdup_printf(
            "{\"method\":\"Target.targetCreated\",\"params\":{\"targetInfo\":{\"targetId\":\"%s\",\"type\":\"page\",\"isProvisional\":true}}}", nid);
        to_frontend(c, m1);
        c->page_gen++;
        g_free(c->page_id);
        c->page_id = g_strdup(nid);
        c->tracking = FALSE;
        g_autofree char *m2 = g_strdup_printf(
            "{\"method\":\"Target.didCommitProvisionalTarget\",\"params\":{\"oldTargetId\":\"%s\",\"newTargetId\":\"%s\"}}", old, nid);
        to_frontend(c, m2);
        g_print("mock: navigated %s -> %s\n", old, nid);
    }
    return G_SOURCE_CONTINUE;
}

static void reply_inner(Client *c, gint64 id, const char *method, JsonObject *params)
{
    if (opt_no_memory && (g_str_has_prefix(method, "Memory.") || g_str_has_prefix(method, "CPUProfiler."))) {
        g_autofree char *dom = g_strndup(method, strchr(method, '.') - method);
        g_autofree char *e = g_strdup_printf(
            "{\"id\":%" G_GINT64_FORMAT ",\"error\":{\"code\":-32601,\"message\":\"'%s' domain was not found\"}}", id, dom);
        to_page(c, e);
        return;
    }
    if (!strcmp(method, "Memory.startTracking") || !strcmp(method, "CPUProfiler.startTracking") ||
        !strcmp(method, "Heap.enable")) {
        c->tracking = TRUE;
    }
    if (!strcmp(method, "Network.enable"))
        c->network = TRUE;
    if (!strcmp(method, "Runtime.evaluate")) {
        g_autofree char *r = g_strdup_printf(
            "{\"id\":%" G_GINT64_FORMAT ",\"result\":{\"result\":{\"type\":\"number\",\"value\":0,\"description\":\"0\"},\"wasThrown\":false}}", id);
        to_page(c, r);
        return;
    }
    if (!strcmp(method, "Heap.snapshot")) {
        g_autofree char *r = g_strdup_printf(
            "{\"id\":%" G_GINT64_FORMAT ",\"result\":{\"timestamp\":1,\"snapshotData\":\"{\\\"version\\\":2,\\\"type\\\":\\\"Inspector\\\","
            "\\\"nodes\\\":[1,100,0,0,2,250,1,0,3,40,0,0],\\\"nodeClassNames\\\":[\\\"Object\\\",\\\"Array\\\"],\\\"edges\\\":[]}\"}}", id);
        to_page(c, r);
        return;
    }
    g_autofree char *r = g_strdup_printf("{\"id\":%" G_GINT64_FORMAT ",\"result\":{}}", id);
    to_page(c, r);
}

static const char *obj_str(JsonObject *o, const char *member, const char *def)
{
    if (!o || !json_object_has_member(o, member))
        return def;
    JsonNode *n = json_object_get_member(o, member);
    if (!n || !JSON_NODE_HOLDS_VALUE(n) || json_node_get_value_type(n) != G_TYPE_STRING)
        return def;
    return json_node_get_string(n);
}

static gint64 obj_int(JsonObject *o, const char *member, gint64 def)
{
    if (!o || !json_object_has_member(o, member))
        return def;
    JsonNode *n = json_object_get_member(o, member);
    if (!n || !JSON_NODE_HOLDS_VALUE(n))
        return def;
    GType t = json_node_get_value_type(n);
    if (t == G_TYPE_INT64)
        return json_node_get_int(n);
    if (t == G_TYPE_DOUBLE)
        return (gint64)json_node_get_double(n);
    return def;
}

static void handle_backend(Client *c, const char *json)
{
    g_autoptr(JsonParser) p = json_parser_new();
    if (!json_parser_load_from_data(p, json, -1, NULL))
        return;
    JsonObject *o = json_node_get_object(json_parser_get_root(p));
    const char *method = obj_str(o, "method", "");
    gint64 oid = obj_int(o, "id", 0);
    if (!strcmp(method, "Target.sendMessageToTarget")) {
        JsonObject *params = json_object_get_object_member(o, "params");
        const char *tid = obj_str(params, "targetId", "");
        const char *msg = obj_str(params, "message", "{}");
        g_autofree char *ok = g_strdup_printf("{\"id\":%" G_GINT64_FORMAT ",\"result\":{}}", oid);
        if (g_strcmp0(tid, c->page_id)) {
            g_autofree char *e = g_strdup_printf("{\"id\":%" G_GINT64_FORMAT ",\"error\":{\"code\":-32000,\"message\":\"Unknown target\"}}", oid);
            to_frontend(c, e);
            return;
        }
        to_frontend(c, ok);
        g_autoptr(JsonParser) ip = json_parser_new();
        if (!json_parser_load_from_data(ip, msg, -1, NULL))
            return;
        JsonObject *io = json_node_get_object(json_parser_get_root(ip));
        reply_inner(c, obj_int(io, "id", 0),
                    obj_str(io, "method", ""), NULL);
    }
}

static void client_free(Client *c)
{
    c->dead = TRUE;
    g_clear_handle_id(&c->timer, g_source_remove);
    g_clear_handle_id(&c->ws_timer, g_source_remove);
    g_clear_handle_id(&c->drop_timer, g_source_remove);
    if (active == c)
        active = NULL;
    g_io_stream_close(G_IO_STREAM(c->sc), NULL, NULL);
    g_object_unref(c->sc);
    wire_reader_clear(&c->rd);
    g_free(c->page_id);
    g_free(c);
}

static void on_read(GObject *src, GAsyncResult *res, gpointer data);

static void read_more(Client *c)
{
    g_input_stream_read_async(g_io_stream_get_input_stream(G_IO_STREAM(c->sc)), c->buf, sizeof c->buf,
                              G_PRIORITY_DEFAULT, NULL, on_read, c);
}

static gboolean on_drop(gpointer data)
{
    Client *c = data;
    c->drop_timer = 0;
    g_print("mock: dropping connection\n");
    g_io_stream_close(G_IO_STREAM(c->sc), NULL, NULL);
    return G_SOURCE_REMOVE;
}

static void on_read(GObject *src, GAsyncResult *res, gpointer data)
{
    Client *c = data;
    gssize n = g_input_stream_read_finish(G_INPUT_STREAM(src), res, NULL);
    if (n <= 0) {
        g_print("mock: client disconnected\n");
        client_free(c);
        return;
    }
    wire_reader_feed(&c->rd, c->buf, n);
    for (;;) {
        char *name;
        GVariant *params;
        WireResult r = wire_reader_next(&c->rd, wire_server_type_for, &name, &params, NULL);
        if (r != WIRE_MESSAGE)
            break;
        if (!strcmp(name, "SetupInspectorClient")) {
            if (active && active != c) {
                g_print("mock: refusing second inspector client\n");
            } else {
                active = c;
                c->is_client = TRUE;
                const char *cmds = opt_no_memory
                    ? "InspectorBackend.registerCommand(\"Heap.enable\", [], []);\n"
                      "InspectorBackend.registerCommand(\"Console.enable\", [], []);\n"
                      "InspectorBackend.registerCommand(\"Network.enable\", [], []);\n"
                      "InspectorBackend.registerCommand(\"Runtime.evaluate\", [], []);\n"
                      "InspectorBackend.registerCommand(\"Target.sendMessageToTarget\", [], []);\n"
                    : "";  /* empty == hash matched: client assumes everything */
                send_raw(c, "DidSetupInspectorClient", g_variant_new("(@ay)", g_variant_new_bytestring(cmds)));
                c->target_id = next_target++;
                send_target_list(c, FALSE);
                if (opt_drop_after && !c->drop_timer)
                    c->drop_timer = g_timeout_add_seconds(opt_drop_after, on_drop, c);
            }
        } else if (!strcmp(name, "Setup") && c->is_client) {
            guint64 conn, tid;
            g_variant_get(params, "(tt)", &conn, &tid);
            g_print("mock: Setup %" G_GUINT64_FORMAT ":%" G_GUINT64_FORMAT "\n", conn, tid);
            c->setup = TRUE;
            c->t0 = g_get_monotonic_time() / 1e6;
            c->mem_js = 8e6;
            if (++n_setups > opt_silent_setups)
                announce_page(c);
            else
                g_print("mock: not announcing the page target (setup %d of %d silent)\n", n_setups, opt_silent_setups);
            if (!c->timer)
                c->timer = g_timeout_add(500, on_tick, c);
            if (!c->ws_timer && opt_ws_rate > 0)
                c->ws_timer = g_timeout_add((guint)(1000 / opt_ws_rate), on_ws_frame, c);
        } else if (!strcmp(name, "SendMessageToBackend") && c->is_client) {
            guint64 conn, tid;
            const char *json;
            g_variant_get(params, "(tt&s)", &conn, &tid, &json);
            if (tid == c->target_id)
                handle_backend(c, json);
        } else if (!strcmp(name, "FrontendDidClose")) {
            g_print("mock: FrontendDidClose\n");
            c->tracking = FALSE;
        }
        g_free(name);
        if (params)
            g_variant_unref(params);
    }
    read_more(c);
}

static gboolean on_respawn(gpointer data)
{
    Client *c = active;
    if (!c)
        return G_SOURCE_REMOVE;
    c->target_id = next_target++;
    c->tracking = FALSE;
    c->network = FALSE;
    g_clear_pointer(&c->page_id, g_free);
    g_print("mock: web process restarted as target %" G_GUINT64_FORMAT "\n", c->target_id);
    send_target_list(c, FALSE);
    return G_SOURCE_REMOVE;
}

static gboolean on_crash(gpointer data)
{
    if (!active)
        return G_SOURCE_CONTINUE;
    g_print("mock: simulating web process crash\n");
    active->tracking = FALSE;
    send_target_list(active, TRUE);
    g_timeout_add_seconds(2, on_respawn, NULL);
    return G_SOURCE_CONTINUE;
}

static gboolean on_incoming(GSocketService *svc, GSocketConnection *sc, GObject *src, gpointer data)
{
    Client *c = g_new0(Client, 1);
    c->sc = g_object_ref(sc);
    wire_reader_init(&c->rd);
    g_print("mock: client connected\n");
    read_more(c);
    return TRUE;
}

int main(int argc, char **argv)
{
    GOptionEntry entries[] = {
        { "port", 'p', 0, G_OPTION_ARG_INT, &opt_port, "Listen port", "PORT" },
        { "no-memory", 0, 0, G_OPTION_ARG_NONE, &opt_no_memory, "Pretend ENABLE_RESOURCE_USAGE is off", NULL },
        { "hang-after", 0, 0, G_OPTION_ARG_INT, &opt_hang_after, "Stop sending after S seconds (socket stays open)", "S" },
        { "silent-setups", 0, 0, G_OPTION_ARG_INT, &opt_silent_setups, "Don't send Target.targetCreated for the first N Setups (wedged web process)", "N" },
        { "drop-after", 0, 0, G_OPTION_ARG_INT, &opt_drop_after, "Close the connection S seconds after handshake", "S" },
        { "crash-every", 0, 0, G_OPTION_ARG_INT, &opt_crash_every, "Simulate a web-process crash every S seconds", "S" },
        { "nav-after", 0, 0, G_OPTION_ARG_INT, &opt_nav_after, "Provisional navigation after S seconds", "S" },
        { "ws-rate", 0, 0, G_OPTION_ARG_DOUBLE, &opt_ws_rate, "WebSocket frames per second (0=off)", "HZ" },
        { NULL }
    };
    g_autoptr(GOptionContext) ctx = g_option_context_new("- fake WebKit remote inspector server");
    g_option_context_add_main_entries(ctx, entries, NULL);
    GError *err = NULL;
    if (!g_option_context_parse(ctx, &argc, &argv, &err)) {
        g_printerr("%s\n", err->message);
        return 2;
    }
    GSocketService *svc = g_socket_service_new();
    if (!g_socket_listener_add_inet_port(G_SOCKET_LISTENER(svc), opt_port, NULL, &err)) {
        g_printerr("listen: %s\n", err->message);
        return 1;
    }
    g_signal_connect(svc, "incoming", G_CALLBACK(on_incoming), NULL);
    g_unix_signal_add(SIGUSR1, on_crash, NULL);
    if (opt_crash_every)
        g_timeout_add_seconds(opt_crash_every, on_crash, NULL);
    g_print("mock: listening on port %d\n", opt_port);
    g_main_loop_run(g_main_loop_new(NULL, FALSE));
    return 0;
}
