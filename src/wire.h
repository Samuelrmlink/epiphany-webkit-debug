/* WebKit GLib remote-inspector wire protocol (WTF::SocketConnection framing).
 *
 *   uint32  bodySize   (network byte order; = strlen(name)+1+paramsSize)
 *   uint8   flags      (bit 0: GVariant data is little-endian)
 *   char    name[]     NUL-terminated ASCII message name
 *   bytes   params     serialized GVariant (absent for parameterless messages)
 */
#pragma once
#include <glib.h>

#define WIRE_MIN_BODY 2
#define WIRE_MAX_BODY (512u * 1024u * 1024u)

typedef struct {
    GByteArray *buf;
} WireReader;

typedef enum { WIRE_NEED_MORE, WIRE_MESSAGE, WIRE_ERROR } WireResult;

void wire_reader_init(WireReader *r);
void wire_reader_clear(WireReader *r);
void wire_reader_feed(WireReader *r, const guint8 *data, gsize len);
/* On WIRE_MESSAGE: *name (free), *params (GVariant of type `type_for(name)`, or NULL
 * if the message has no params or an unknown name). */
typedef const char *(*WireTypeLookup)(const char *name);
WireResult wire_reader_next(WireReader *r, WireTypeLookup type_for, char **name,
                            GVariant **params, GError **error);

/* Encode a message. `params` may be floating; it is consumed. */
GBytes *wire_encode(const char *name, GVariant *params);

/* Types of messages exchanged between an inspector client and the server. */
const char *wire_client_type_for(const char *name);  /* messages received by a client */
const char *wire_server_type_for(const char *name);  /* messages received by a server */
