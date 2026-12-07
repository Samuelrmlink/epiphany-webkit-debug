#include "ewd.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

double now_wall(void)
{
    return g_get_real_time() / 1e6;
}

void json_escape_append(GString *s, const char *str)
{
    g_string_append_c(s, '"');
    if (str) {
        g_autofree char *valid = NULL;
        if (!g_utf8_validate(str, -1, NULL))
            str = valid = g_utf8_make_valid(str, -1);
        for (const unsigned char *p = (const unsigned char *)str; *p; p++) {
            switch (*p) {
            case '"': g_string_append(s, "\\\""); break;
            case '\\': g_string_append(s, "\\\\"); break;
            case '\n': g_string_append(s, "\\n"); break;
            case '\r': g_string_append(s, "\\r"); break;
            case '\t': g_string_append(s, "\\t"); break;
            default:
                if (*p < 0x20)
                    g_string_append_printf(s, "\\u%04x", *p);
                else
                    g_string_append_c(s, (char)*p);
            }
        }
    }
    g_string_append_c(s, '"');
}

void json_append_double(GString *s, double v, int decimals)
{
    if (!isfinite(v)) {
        g_string_append(s, "null");
        return;
    }
    char fmt[8], buf[G_ASCII_DTOSTR_BUF_SIZE];
    g_snprintf(fmt, sizeof fmt, "%%.%df", CLAMP(decimals, 0, 9));
    g_ascii_formatd(buf, sizeof buf, fmt, v);
    /* trim trailing zeros for compactness */
    if (strchr(buf, '.')) {
        char *e = buf + strlen(buf) - 1;
        while (*e == '0')
            *e-- = '\0';
        if (*e == '.')
            *e = '\0';
    }
    if (strcmp(buf, "-0") == 0)
        strcpy(buf, "0");
    g_string_append(s, buf);
}

char *json_node_to_compact(JsonNode *node)
{
    g_autoptr(JsonGenerator) gen = json_generator_new();
    json_generator_set_root(gen, node);
    return json_generator_to_data(gen, NULL);
}

JsonNode *json_parse_string(const char *text, gssize len, GError **error)
{
    g_autoptr(JsonParser) p = json_parser_new_immutable();
    if (!json_parser_load_from_data(p, text, len, error))
        return NULL;
    JsonNode *root = json_parser_get_root(p);
    return root ? json_node_copy(root) : NULL;
}

const char *jobj_str(JsonObject *o, const char *member)
{
    if (!o)
        return NULL;
    JsonNode *n = json_object_get_member(o, member);
    if (!n || JSON_NODE_TYPE(n) != JSON_NODE_VALUE || json_node_get_value_type(n) != G_TYPE_STRING)
        return NULL;
    return json_node_get_string(n);
}

double jobj_num(JsonObject *o, const char *member, double def)
{
    if (!o)
        return def;
    JsonNode *n = json_object_get_member(o, member);
    if (!n || JSON_NODE_TYPE(n) != JSON_NODE_VALUE)
        return def;
    GType t = json_node_get_value_type(n);
    if (t == G_TYPE_INT64)
        return (double)json_node_get_int(n);
    if (t == G_TYPE_DOUBLE)
        return json_node_get_double(n);
    if (t == G_TYPE_BOOLEAN)
        return json_node_get_boolean(n) ? 1 : 0;
    if (t == G_TYPE_STRING) {
        char *end = NULL;
        const char *str = json_node_get_string(n);
        double v = g_ascii_strtod(str, &end);
        return (end && end != str) ? v : def;
    }
    return def;
}

gboolean jobj_bool(JsonObject *o, const char *member, gboolean def)
{
    if (!o)
        return def;
    JsonNode *n = json_object_get_member(o, member);
    if (!n || JSON_NODE_TYPE(n) != JSON_NODE_VALUE)
        return def;
    if (json_node_get_value_type(n) == G_TYPE_BOOLEAN)
        return json_node_get_boolean(n);
    return def;
}

JsonObject *jobj_obj(JsonObject *o, const char *member)
{
    if (!o)
        return NULL;
    JsonNode *n = json_object_get_member(o, member);
    return (n && JSON_NODE_HOLDS_OBJECT(n)) ? json_node_get_object(n) : NULL;
}

JsonArray *jobj_arr(JsonObject *o, const char *member)
{
    if (!o)
        return NULL;
    JsonNode *n = json_object_get_member(o, member);
    return (n && JSON_NODE_HOLDS_ARRAY(n)) ? json_node_get_array(n) : NULL;
}

/* ---- records ------------------------------------------------------------ */

void rec_begin(Rec *r, const char *kind, double t)
{
    r->s = g_string_sized_new(128);
    g_string_append(r->s, "{\"k\":");
    json_escape_append(r->s, kind);
    g_string_append(r->s, ",\"t\":");
    json_append_double(r->s, t, 3);
}

static void rec_key(Rec *r, const char *key)
{
    g_string_append_c(r->s, ',');
    json_escape_append(r->s, key);
    g_string_append_c(r->s, ':');
}

void rec_str(Rec *r, const char *key, const char *val)
{
    if (!val)
        return;
    rec_key(r, key);
    json_escape_append(r->s, val);
}

void rec_num(Rec *r, const char *key, double v, int decimals)
{
    rec_key(r, key);
    json_append_double(r->s, v, decimals);
}

void rec_int(Rec *r, const char *key, gint64 v)
{
    rec_key(r, key);
    g_string_append_printf(r->s, "%" G_GINT64_FORMAT, v);
}

void rec_bool(Rec *r, const char *key, gboolean v)
{
    rec_key(r, key);
    g_string_append(r->s, v ? "true" : "false");
}

void rec_raw(Rec *r, const char *key, const char *json)
{
    if (!json)
        return;
    rec_key(r, key);
    g_string_append(r->s, json);
}

char *rec_end(Rec *r)
{
    g_string_append_c(r->s, '}');
    char *out = g_string_free(r->s, FALSE);
    r->s = NULL;
    return out;
}

/* ---- logging ------------------------------------------------------------ */

static GLogLevelFlags max_level = G_LOG_LEVEL_MESSAGE;
static gboolean log_syslog;

void ewd_log_set_level(const char *level)
{
    if (!level || !*level)
        return;
    if (!g_ascii_strcasecmp(level, "debug"))
        max_level = G_LOG_LEVEL_DEBUG;
    else if (!g_ascii_strcasecmp(level, "info"))
        max_level = G_LOG_LEVEL_INFO;
    else if (!g_ascii_strcasecmp(level, "message") || !g_ascii_strcasecmp(level, "notice"))
        max_level = G_LOG_LEVEL_MESSAGE;
    else if (!g_ascii_strcasecmp(level, "warning"))
        max_level = G_LOG_LEVEL_WARNING;
    else if (!g_ascii_strcasecmp(level, "error"))
        max_level = G_LOG_LEVEL_CRITICAL;
}

static GLogWriterOutput log_writer(GLogLevelFlags level, const GLogField *fields, gsize n,
                                   gpointer user_data)
{
    GLogLevelFlags lv = level & G_LOG_LEVEL_MASK;
    if (lv > max_level && !(level & G_LOG_FLAG_FATAL))
        return G_LOG_WRITER_HANDLED;
    const char *msg = "";
    for (gsize i = 0; i < n; i++)
        if (!strcmp(fields[i].key, "MESSAGE"))
            msg = fields[i].value;

    if (log_syslog) {
        int pri = LOG_INFO;
        switch (lv) {
        case G_LOG_LEVEL_ERROR: pri = LOG_ERR; break;
        case G_LOG_LEVEL_CRITICAL: pri = LOG_CRIT; break;
        case G_LOG_LEVEL_WARNING: pri = LOG_WARNING; break;
        case G_LOG_LEVEL_MESSAGE: pri = LOG_NOTICE; break;
        case G_LOG_LEVEL_INFO: pri = LOG_INFO; break;
        default: pri = LOG_DEBUG;
        }
        syslog(pri, "%s", msg);
        return G_LOG_WRITER_HANDLED;
    }
    if (g_log_writer_is_journald(fileno(stderr)))
        return g_log_writer_journald(level, fields, n, user_data);

    const char *tag = "INFO";
    switch (lv) {
    case G_LOG_LEVEL_ERROR: tag = "ERROR"; break;
    case G_LOG_LEVEL_CRITICAL: tag = "CRIT"; break;
    case G_LOG_LEVEL_WARNING: tag = "WARN"; break;
    case G_LOG_LEVEL_MESSAGE: tag = "NOTE"; break;
    case G_LOG_LEVEL_INFO: tag = "INFO"; break;
    default: tag = "DEBUG";
    }
    g_autoptr(GDateTime) dt = g_date_time_new_now_local();
    g_autofree char *ts = g_date_time_format(dt, "%F %T");
    fprintf(stderr, "%s.%03d %-5s %s\n", ts, g_date_time_get_microsecond(dt) / 1000, tag, msg);
    return G_LOG_WRITER_HANDLED;
}

void ewd_log_init(gboolean use_syslog, const char *level)
{
    log_syslog = use_syslog;
    if (use_syslog)
        openlog("epiphany-webkit-debug", LOG_PID, LOG_DAEMON);
    ewd_log_set_level(level);
    g_log_set_writer_func(log_writer, NULL, NULL);
}
