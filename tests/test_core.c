/* Unit tests: wire framing, byte-swapped GVariants, device arg parsing, record encoding. */
#include "garmon.h"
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
    g_assert_true(config_parse_device_arg("helm=192.168.1.20:9333", &s, NULL));
    g_assert_cmpstr(s.name, ==, "helm");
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

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/wire/roundtrip", test_roundtrip);
    g_test_add_func("/wire/byteswapped", test_byteswapped);
    g_test_add_func("/wire/target-list", test_target_list);
    g_test_add_func("/wire/bad-size", test_bad_size);
    g_test_add_func("/config/device-arg", test_device_arg);
    g_test_add_func("/util/rec", test_rec);
    return g_test_run();
}
