#include "wire.h"

#include <gio/gio.h>
#include <string.h>

void wire_reader_init(WireReader *r)
{
    r->buf = g_byte_array_new();
}

void wire_reader_clear(WireReader *r)
{
    g_clear_pointer(&r->buf, g_byte_array_unref);
}

void wire_reader_feed(WireReader *r, const guint8 *data, gsize len)
{
    g_byte_array_append(r->buf, data, len);
}

WireResult wire_reader_next(WireReader *r, WireTypeLookup type_for, char **name,
                            GVariant **params, GError **error)
{
    *name = NULL;
    *params = NULL;
    if (r->buf->len < 4)
        return WIRE_NEED_MORE;
    guint32 be;
    memcpy(&be, r->buf->data, 4);
    guint32 body = GUINT32_FROM_BE(be);
    if (body < WIRE_MIN_BODY || body > WIRE_MAX_BODY) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "invalid message body size %u", body);
        return WIRE_ERROR;
    }
    gsize total = 4 + 1 + (gsize)body;
    if (r->buf->len < total)
        return WIRE_NEED_MORE;

    guint8 flags = r->buf->data[4];
    const guint8 *b = r->buf->data + 5;
    const guint8 *nul = memchr(b, '\0', body);
    if (!nul) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "message name delimiter missing");
        return WIRE_ERROR;
    }
    gsize name_len = nul - b;
    *name = g_strndup((const char *)b, name_len);
    const guint8 *pdata = nul + 1;
    gsize plen = body - name_len - 1;

    const char *type = type_for ? type_for(*name) : NULL;
    if (type) {
        /* g_variant_new_from_bytes copies when the data is misaligned; trusted=FALSE
         * makes GLib validate untrusted input lazily and safely. */
        GBytes *bytes = g_bytes_new(pdata, plen);
        GVariant *v = g_variant_new_from_bytes(G_VARIANT_TYPE(type), bytes, FALSE);
        g_bytes_unref(bytes);
        gboolean data_le = (flags & 1) != 0;
        gboolean host_le = G_BYTE_ORDER == G_LITTLE_ENDIAN;
        if (data_le != host_le) {
            GVariant *sw = g_variant_byteswap(v);
            g_variant_unref(g_variant_ref_sink(v));
            v = sw;
        }
        *params = g_variant_ref_sink(v);
    }
    g_byte_array_remove_range(r->buf, 0, total);
    return WIRE_MESSAGE;
}

GBytes *wire_encode(const char *name, GVariant *params)
{
    if (params)
        g_variant_ref_sink(params);
    gsize nlen = strlen(name) + 1;
    gsize plen = params ? g_variant_get_size(params) : 0;
    guint32 body = (guint32)(nlen + plen);
    gsize total = 5 + body;
    guint8 *buf = g_malloc(total);
    guint32 be = GUINT32_TO_BE(body);
    memcpy(buf, &be, 4);
    buf[4] = G_BYTE_ORDER == G_LITTLE_ENDIAN ? 1 : 0;
    memcpy(buf + 5, name, nlen);
    if (params) {
        /* g_variant_store() requires an aligned destination; copy the serialized form. */
        memcpy(buf + 5 + nlen, g_variant_get_data(params), plen);
        g_variant_unref(params);
    }
    return g_bytes_new_take(buf, total);
}

const char *wire_client_type_for(const char *name)
{
    if (!strcmp(name, "DidSetupInspectorClient"))
        return "(ay)";
    if (!strcmp(name, "SetTargetList"))
        return "(ta(tsssb))";
    if (!strcmp(name, "SendMessageToFrontend"))
        return "(tts)";
    if (!strcmp(name, "DidStartAutomationSession"))
        return "(ss)";
    return NULL;
}

const char *wire_server_type_for(const char *name)
{
    if (!strcmp(name, "SetupInspectorClient"))
        return "(ay)";
    if (!strcmp(name, "Setup") || !strcmp(name, "FrontendDidClose"))
        return "(tt)";
    if (!strcmp(name, "SendMessageToBackend"))
        return "(tts)";
    return NULL;
}
