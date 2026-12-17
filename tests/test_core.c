/* Unit tests: wire framing, byte-swapped GVariants, device arg parsing, record encoding. */
#include "ewd.h"
#include "wire.h"

#include <math.h>
#include <string.h>

static void test_roundtrip(void)
{
    g_autoptr(GBytes) b = wire_encode("SendMessageToFrontend", g_variant_new("(tts)", (guint64)7, (guint64)42, "{\"a\":1}"));
    WireReader r;
    wire_reader_init(&r);
    gsize len;
    const guint8 *d = g_bytes_get_data(b, &len);
    /* feed byte by byte to exercise partial reads */
    char *name = NULL;
    GVariant *p = NULL;
    for (gsize i = 0; i < len - 1; i++) {
        wire_reader_feed(&r, d + i, 1);
        g_assert_cmpint(wire_reader_next(&r, wire_client_type_for, &name, &p, NULL), ==, WIRE_NEED_MORE);
    }
    wire_reader_feed(&r, d + len - 1, 1);
    g_assert_cmpint(wire_reader_next(&r, wire_client_type_for, &name, &p, NULL), ==, WIRE_MESSAGE);
    g_assert_cmpstr(name, ==, "SendMessageToFrontend");
    guint64 a, t;
    const char *s;
    g_variant_get(p, "(tt&s)", &a, &t, &s);
    g_assert_cmpuint(a, ==, 7);
    g_assert_cmpuint(t, ==, 42);
    g_assert_cmpstr(s, ==, "{\"a\":1}");
    g_free(name);
    g_variant_unref(p);
    g_assert_cmpuint(r.buf->len, ==, 0);
    wire_reader_clear(&r);
}

static void test_byteswapped(void)
{
    /* Build a message as a big-endian peer would: flags=0 and BE GVariant data. */
    GVariant *v = g_variant_ref_sink(g_variant_new("(tts)", (guint64)1, (guint64)0x0102030405060708ULL, "x"));
    GVariant *be = G_BYTE_ORDER == G_LITTLE_ENDIAN ? g_variant_byteswap(v) : g_variant_ref(v);
    gsize plen = g_variant_get_size(be);
    const char *name = "SendMessageToFrontend";
    gsize nlen = strlen(name) + 1;
    guint32 body = GUINT32_TO_BE((guint32)(nlen + plen));
    GByteArray *msg = g_byte_array_new();
    g_byte_array_append(msg, (guint8 *)&body, 4);
    guint8 flags = 0;
    g_byte_array_append(msg, &flags, 1);
    g_byte_array_append(msg, (const guint8 *)name, nlen);
    g_byte_array_append(msg, g_variant_get_data(be), plen);

    WireReader r;
    wire_reader_init(&r);
    wire_reader_feed(&r, msg->data, msg->len);
    char *n;
    GVariant *p;
    g_assert_cmpint(wire_reader_next(&r, wire_client_type_for, &n, &p, NULL), ==, WIRE_MESSAGE);
    guint64 a, t;
    const char *s;
    g_variant_get(p, "(tt&s)", &a, &t, &s);
    g_assert_cmpuint(t, ==, 0x0102030405060708ULL);
    g_assert_cmpstr(s, ==, "x");
    g_free(n);
    g_variant_unref(p);
    g_variant_unref(be);
    g_variant_unref(v);
    g_byte_array_unref(msg);
    wire_reader_clear(&r);
}

static void test_target_list(void)
{
    GVariantBuilder vb;
    g_variant_builder_init(&vb, G_VARIANT_TYPE("a(tsssb)"));
    g_variant_builder_add(&vb, "(tsssb)", (guint64)3, "WebPage", "App", "http://x/", FALSE);
    g_autoptr(GBytes) b = wire_encode("SetTargetList", g_variant_new("(t@a(tsssb))", (guint64)9, g_variant_builder_end(&vb)));
    WireReader r;
    wire_reader_init(&r);
    gsize len;
    const guint8 *d = g_bytes_get_data(b, &len);
    wire_reader_feed(&r, d, len);
    wire_reader_feed(&r, d, len);  /* two messages back to back */
    for (int i = 0; i < 2; i++) {
        char *n;
        GVariant *p;
        g_assert_cmpint(wire_reader_next(&r, wire_client_type_for, &n, &p, NULL), ==, WIRE_MESSAGE);
        guint64 conn;
        GVariantIter *it;
        g_variant_get(p, "(ta(tsssb))", &conn, &it);
        g_assert_cmpuint(conn, ==, 9);
        g_assert_cmpuint(g_variant_iter_n_children(it), ==, 1);
        g_variant_iter_free(it);
        g_free(n);
        g_variant_unref(p);
    }
    wire_reader_clear(&r);
}

static void test_bad_size(void)
{
    guint8 junk[8] = { 0xff, 0xff, 0xff, 0xff, 0, 'x', 0, 0 };
    WireReader r;
    wire_reader_init(&r);
    wire_reader_feed(&r, junk, sizeof junk);
    char *n;
    GVariant *p;
    GError *e = NULL;
    g_assert_cmpint(wire_reader_next(&r, wire_client_type_for, &n, &p, &e), ==, WIRE_ERROR);
    g_assert_nonnull(e);
    g_error_free(e);
    wire_reader_clear(&r);
}

static void test_device_arg(void)
{
    DeviceSpec s;
    g_assert_true(config_parse_device_arg("10.0.0.5", &s, NULL));
    g_assert_cmpstr(s.host, ==, "10.0.0.5");
    g_assert_cmpuint(s.port, ==, 9222);
    g_assert_cmpstr(s.name, ==, "10-0-0-5");
    device_spec_clear(&s);
    g_assert_true(config_parse_device_arg("dev1=192.168.1.20:9333", &s, NULL));
    g_assert_cmpstr(s.name, ==, "dev1");
    g_assert_cmpstr(s.host, ==, "192.168.1.20");
    g_assert_cmpuint(s.port, ==, 9333);
    device_spec_clear(&s);
    g_assert_true(config_parse_device_arg("v6=[fe80::1]:1234", &s, NULL));
    g_assert_cmpstr(s.host, ==, "fe80::1");
    g_assert_cmpuint(s.port, ==, 1234);
    device_spec_clear(&s);
    g_assert_false(config_parse_device_arg("bad name=1.2.3.4", &s, NULL));
    g_assert_false(config_parse_device_arg("x=1.2.3.4:99999", &s, NULL));
}

static void test_rec(void)
{
    Rec r;
    rec_begin(&r, "console", 1700000000.1234);
    rec_str(&r, "text", "quote\" nl\n ctl\x01");
    rec_num(&r, "u", 12.5, 2);
    rec_num(&r, "nan", NAN, 2);
    rec_int(&r, "n", -3);
    char *s = rec_end(&r);
    g_assert_cmpstr(s, ==, "{\"k\":\"console\",\"t\":1700000000.123,\"text\":\"quote\\\" nl\\n ctl\\u0001\",\"u\":12.5,\"nan\":null,\"n\":-3}");
    g_autoptr(JsonNode) n = json_parse_string(s, -1, NULL);
    g_assert_nonnull(n);
    g_free(s);
}

static void test_session_notes(void)
{
    g_autoptr(GError) err = NULL;
    g_autofree char *dir = g_dir_make_tmp("ewd-notes-XXXXXX", &err);
    g_assert_no_error(err);
    cfg->data_dir = dir;
    sessions_init();
    Session *s = session_open("dev1", "127.0.0.1:9222", 1, 1, "App", "http://x/", "[]");
    const char *id = session_id(s);

    g_assert_true(sessions_set_title(id, "  Memory spike  ", NULL));
    g_assert_true(sessions_set_comment(id, "looked at memory", NULL));
    g_autofree char *mid = NULL;
    g_assert_true(sessions_add_marker(id, 1700000000.25, "  tapped  ", &mid, NULL));
    g_assert_nonnull(mid);
    for (int i = 0; i < 8; i++)
        g_assert_true(sessions_add_marker(id, 1700000000.25 + i + 1, "n", NULL, NULL));

    g_autoptr(JsonNode) n = sessions_get_json(id);
    JsonObject *o = json_node_get_object(n);
    g_assert_cmpstr(jobj_str(o, "title"), ==, "Memory spike");
    g_assert_cmpstr(jobj_str(o, "comment"), ==, "looked at memory");
    JsonArray *ms = jobj_arr(o, "markers");
    g_assert_cmpuint(json_array_get_length(ms), ==, 9);
    JsonObject *m = json_array_get_object_element(ms, 0);
    g_assert_cmpstr(jobj_str(m, "id"), ==, mid);
    g_assert_cmpstr(jobj_str(m, "text"), ==, "tapped");
    g_assert_cmpfloat(jobj_num(m, "at", 0), ==, 1700000000.25);

    g_assert_true(sessions_update_marker(id, mid, 1700000100, "moved here", NULL));
    g_autoptr(JsonNode) n1 = sessions_get_json(id);
    JsonObject *m1 = json_array_get_object_element(jobj_arr(json_node_get_object(n1), "markers"), 0);
    g_assert_cmpstr(jobj_str(m1, "text"), ==, "moved here");
    g_assert_cmpfloat(jobj_num(m1, "at", 0), ==, 1700000100);

    g_assert_false(sessions_update_marker(id, "missing", NAN, "x", NULL));
    g_assert_false(sessions_add_marker(id, NAN, "x", NULL, NULL));
    g_assert_false(sessions_add_marker(id, 1, "   ", NULL, NULL));
    g_assert_false(sessions_set_title("no-such", "x", NULL));

    g_assert_true(sessions_set_title(id, "  ", NULL));
    g_autoptr(JsonNode) n2 = sessions_get_json(id);
    g_assert_null(jobj_str(json_node_get_object(n2), "title"));

    g_autofree char *path = sessions_path_for_id(id);
    g_assert_true(g_str_has_suffix(path, ".ndjson"));
    g_autofree char *notes = g_strdup_printf("%.*s.notes.json", (int)(strlen(path) - 7), path);
    g_assert_true(g_file_test(notes, G_FILE_TEST_EXISTS));

    g_assert_true(sessions_delete_marker(id, mid, NULL));
    g_autoptr(JsonNode) n3 = sessions_get_json(id);
    g_assert_cmpuint(json_array_get_length(jobj_arr(json_node_get_object(n3), "markers")), ==, 8);

    session_close(s, "test");
    sessions_shutdown();
    cfg->data_dir = NULL;
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/wire/roundtrip", test_roundtrip);
    g_test_add_func("/wire/byteswapped", test_byteswapped);
    g_test_add_func("/wire/target-list", test_target_list);
    g_test_add_func("/wire/bad-size", test_bad_size);
    g_test_add_func("/config/device-arg", test_device_arg);
    g_test_add_func("/util/rec", test_rec);
    g_test_add_func("/sessions/notes", test_session_notes);
    return g_test_run();
}
