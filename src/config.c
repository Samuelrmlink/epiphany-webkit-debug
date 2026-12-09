#include "ewd.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define DEFAULT_CONFIG "/etc/epiphany-webkit-debug/epiphany-webkit-debug.conf"
#define DEFAULT_INSPECTOR_PORT 9222

static Config config_storage;
Config *cfg = &config_storage;

/* CLI values (sentinels: NULL / -1 / FALSE = not given) */
static char *o_config, *o_bind, *o_data_dir, *o_target_match, *o_pidfile, *o_log_level, *o_auth,
            *o_web_dir;
static char **o_devices;
static int o_http_port = -1, o_max_backoff = -1, o_stall = -1, o_ping = -1, o_retention = -1,
           o_connect_timeout = -1, o_cache_mb = -1;
static gboolean o_record_payloads, o_ws_frames, o_network, o_no_network, o_script_profiler,
                o_start_paused, o_daemonize, o_version, o_no_auto_record;
static int o_auto_resume = -1;

static GOptionEntry entries[] = {
    { "device", 'd', 0, G_OPTION_ARG_STRING_ARRAY, &o_devices,
      "Device to monitor (repeatable). Inspector port defaults to 9222", "[NAME=]HOST[:PORT]" },
    { "config", 'c', 0, G_OPTION_ARG_FILENAME, &o_config,
      "Config file (default " DEFAULT_CONFIG " if it exists)", "FILE" },
    { "http-port", 'p', 0, G_OPTION_ARG_INT, &o_http_port, "Web UI port (default 9480)", "PORT" },
    { "bind", 'b', 0, G_OPTION_ARG_STRING, &o_bind, "Web UI bind address (default 0.0.0.0)", "ADDR" },
    { "data-dir", 'D', 0, G_OPTION_ARG_FILENAME, &o_data_dir,
      "Data directory (default $STATE_DIRECTORY, /var/lib/epiphany-webkit-debug as root, else ./data)", "DIR" },
    { "target-match", 'm', 0, G_OPTION_ARG_STRING, &o_target_match,
      "Only attach to WebPage targets whose name or URL contains STR (default: all)", "STR" },
    { "record-payloads", 0, 0, G_OPTION_ARG_NONE, &o_record_payloads,
      "Record WebSocket frame payloads (implies --ws-frames)", NULL },
    { "ws-frames", 0, 0, G_OPTION_ARG_NONE, &o_ws_frames,
      "Record every WebSocket frame instead of per-second aggregates", NULL },
    { "network", 0, 0, G_OPTION_ARG_NONE, &o_network, "Enable the Network domain (default)", NULL },
    { "no-network", 0, 0, G_OPTION_ARG_NONE, &o_no_network,
      "Disable the Network domain (no WebSocket/request data, less overhead on the device)", NULL },
    { "script-profiler", 0, 0, G_OPTION_ARG_NONE, &o_script_profiler,
      "Enable ScriptProfiler (JS busy time per second)", NULL },
    { "max-backoff", 0, 0, G_OPTION_ARG_INT, &o_max_backoff, "Maximum reconnect backoff, s (default 30)", "S" },
    { "connect-timeout", 0, 0, G_OPTION_ARG_INT, &o_connect_timeout, "TCP connect/handshake timeout, s (default 10)", "S" },
    { "stall-timeout", 0, 0, G_OPTION_ARG_INT, &o_stall,
      "Unanswered ping time before a 'stall' event, s; reconnect at 3x (default 10)", "S" },
    { "ping-interval", 0, 0, G_OPTION_ARG_INT, &o_ping,
      "Main-thread latency ping interval, s; 0 disables (default 2)", "S" },
    { "retention-days", 0, 0, G_OPTION_ARG_INT, &o_retention, "Delete sessions older than N days (default 0 = never)", "N" },
    { "cache-mb", 0, 0, G_OPTION_ARG_INT, &o_cache_mb, "Memory budget for sessions loaded for the UI (default 256)", "MB" },
    { "start-paused", 0, 0, G_OPTION_ARG_NONE, &o_start_paused, "Start with all devices paused", NULL },
    { "no-auto-record", 0, 0, G_OPTION_ARG_NONE, &o_no_auto_record, "Don't record devices automatically; restore each one's last Record/Pause state instead", NULL },
    { "auto-resume", 0, 0, G_OPTION_ARG_INT, &o_auto_resume, "Resume recording a paused device after MIN minutes (default 0 = never)", "MIN" },
    { "daemonize", 0, 0, G_OPTION_ARG_NONE, &o_daemonize, "Fork into the background (for init.d); logs go to syslog", NULL },
    { "pidfile", 0, 0, G_OPTION_ARG_FILENAME, &o_pidfile, "Write PID to FILE", "FILE" },
    { "log-level", 'l', 0, G_OPTION_ARG_STRING, &o_log_level, "error|warning|message|info|debug (default message)", "LVL" },
    { "auth-token", 0, 0, G_OPTION_ARG_STRING, &o_auth, "Require this token for the web UI/API", "TOKEN" },
    { "web-dir", 0, 0, G_OPTION_ARG_FILENAME, &o_web_dir,
      "Serve the web UI from DIR (falls back to the bundled copy)", "DIR" },
    { "version", 'V', 0, G_OPTION_ARG_NONE, &o_version, "Print version and exit", NULL },
    { NULL }
};

static char *kf_str(GKeyFile *kf, const char *key, const char *def)
{
    if (kf && g_key_file_has_key(kf, "epiphany-webkit-debug", key, NULL)) {
        char *v = g_key_file_get_string(kf, "epiphany-webkit-debug", key, NULL);
        if (v) {
            g_strstrip(v);
            return v;
        }
    }
    return g_strdup(def);
}

static int kf_int(GKeyFile *kf, const char *key, int def)
{
    if (kf && g_key_file_has_key(kf, "epiphany-webkit-debug", key, NULL)) {
        GError *e = NULL;
        int v = g_key_file_get_integer(kf, "epiphany-webkit-debug", key, &e);
        if (!e)
            return v;
        g_warning("config: [epiphany-webkit-debug] %s: %s", key, e->message);
        g_error_free(e);
    }
    return def;
}

static gboolean kf_bool(GKeyFile *kf, const char *key, gboolean def)
{
    if (kf && g_key_file_has_key(kf, "epiphany-webkit-debug", key, NULL)) {
        GError *e = NULL;
        gboolean v = g_key_file_get_boolean(kf, "epiphany-webkit-debug", key, &e);
        if (!e)
            return v;
        g_warning("config: [epiphany-webkit-debug] %s: %s", key, e->message);
        g_error_free(e);
    }
    return def;
}

static GKeyFile *load_keyfile(GError **error)
{
    if (!cfg->config_file)
        return NULL;
    GKeyFile *kf = g_key_file_new();
    if (!g_key_file_load_from_file(kf, cfg->config_file, G_KEY_FILE_NONE, error)) {
        g_key_file_free(kf);
        return NULL;
    }
    return kf;
}

gboolean config_parse(int *argc, char ***argv, GError **error)
{
    g_autoptr(GOptionContext) ctx = g_option_context_new("- WebKit remote-inspector monitor daemon");
    g_option_context_set_summary(ctx,
        "Attaches to WebKit (WebKitGTK/WPE) remote inspector servers (the protocol behind\n"
        "Epiphany's inspector://HOST:PORT), records memory/CPU/GC/WebSocket activity to\n"
        "per-session NDJSON files and serves a live web UI.");
    g_option_context_add_main_entries(ctx, entries, NULL);
    if (!g_option_context_parse(ctx, argc, argv, error))
        return FALSE;
    if (o_version) {
        g_print("epiphany-webkit-debug %s\n", EWD_VERSION);
        exit(0);
    }

    if (o_config)
        cfg->config_file = g_canonicalize_filename(o_config, NULL);
    else if (g_file_test(DEFAULT_CONFIG, G_FILE_TEST_EXISTS))
        cfg->config_file = g_strdup(DEFAULT_CONFIG);

    g_autoptr(GKeyFile) kf = NULL;
    if (cfg->config_file) {
        kf = load_keyfile(error);
        if (!kf) {
            g_prefix_error(error, "%s: ", cfg->config_file);
            return FALSE;
        }
    }

    const char *state_dir = g_getenv("STATE_DIRECTORY");
    g_autofree char *def_data = NULL;
    if (state_dir && *state_dir) {
        /* systemd may pass several, colon-separated */
        g_auto(GStrv) parts = g_strsplit(state_dir, ":", 2);
        def_data = g_strdup(parts[0]);
    } else if (geteuid() == 0) {
        def_data = g_strdup("/var/lib/epiphany-webkit-debug");
    } else {
        def_data = g_canonicalize_filename("data", NULL);
    }

    cfg->bind = o_bind ? g_strdup(o_bind) : kf_str(kf, "bind", "0.0.0.0");
    cfg->http_port = o_http_port >= 0 ? o_http_port : kf_int(kf, "http-port", 9480);
    g_autofree char *dd = o_data_dir ? g_strdup(o_data_dir) : kf_str(kf, "data-dir", def_data);
    cfg->data_dir = g_canonicalize_filename(dd, NULL);
    cfg->target_match = o_target_match ? g_strdup(o_target_match) : kf_str(kf, "target-match", "");
    cfg->record_payloads = o_record_payloads || kf_bool(kf, "record-payloads", FALSE);
    cfg->ws_frames = cfg->record_payloads || o_ws_frames || kf_bool(kf, "ws-frames", FALSE);
    cfg->network = o_no_network ? FALSE : (o_network ? TRUE : kf_bool(kf, "network", TRUE));
    cfg->script_profiler = o_script_profiler || kf_bool(kf, "script-profiler", FALSE);
    cfg->start_paused = o_start_paused || kf_bool(kf, "start-paused", FALSE);
    cfg->auto_record = o_no_auto_record ? FALSE : kf_bool(kf, "auto-record", TRUE);
    cfg->auto_resume_min = MAX(0, o_auto_resume >= 0 ? o_auto_resume : kf_int(kf, "auto-resume", 0));
    cfg->max_backoff = o_max_backoff >= 0 ? o_max_backoff : kf_int(kf, "max-backoff", 30);
    cfg->connect_timeout = o_connect_timeout >= 0 ? o_connect_timeout : kf_int(kf, "connect-timeout", 10);
    cfg->stall_timeout = o_stall >= 0 ? o_stall : kf_int(kf, "stall-timeout", 10);
    cfg->ping_interval = o_ping >= 0 ? o_ping : kf_int(kf, "ping-interval", 2);
    cfg->retention_days = o_retention >= 0 ? o_retention : kf_int(kf, "retention-days", 0);
    cfg->cache_mb = o_cache_mb >= 0 ? o_cache_mb : kf_int(kf, "cache-mb", 256);
    if (cfg->cache_mb < 16)
        cfg->cache_mb = 16;
    cfg->daemonize = o_daemonize;
    cfg->pidfile = o_pidfile ? g_strdup(o_pidfile) : kf_str(kf, "pidfile", NULL);
    cfg->log_level = o_log_level ? g_strdup(o_log_level) : kf_str(kf, "log-level", "message");
    cfg->auth_token = o_auth ? g_strdup(o_auth) : kf_str(kf, "auth-token", NULL);
    if (cfg->auth_token && !*cfg->auth_token)
        g_clear_pointer(&cfg->auth_token, g_free);
    g_autofree char *wd = o_web_dir ? g_strdup(o_web_dir) : kf_str(kf, "web-dir", NULL);
    cfg->web_dir = (wd && *wd) ? g_canonicalize_filename(wd, NULL) : NULL;
    cfg->cli_devices = g_strdupv(o_devices);

    if (cfg->http_port <= 0 || cfg->http_port > 65535) {
        g_set_error(error, G_OPTION_ERROR, G_OPTION_ERROR_BAD_VALUE, "invalid http-port %d", cfg->http_port);
        return FALSE;
    }
    if (cfg->max_backoff < 1)
        cfg->max_backoff = 1;
    if (cfg->connect_timeout < 1)
        cfg->connect_timeout = 1;
    if (cfg->stall_timeout < 2)
        cfg->stall_timeout = 2;
    return TRUE;
}

/* ---- device specs -------------------------------------------------------- */

const char *device_origin_str(DeviceOrigin o)
{
    switch (o) {
    case DEV_ORIGIN_CLI: return "cli";
    case DEV_ORIGIN_CONFIG: return "config";
    default: return "runtime";
    }
}

gboolean device_name_valid(const char *name)
{
    if (!name || !*name || strlen(name) > 64)
        return FALSE;
    for (const char *p = name; *p; p++)
        if (!g_ascii_isalnum(*p) && *p != '-' && *p != '_')
            return FALSE;
    return TRUE;
}

char *device_name_from_host(const char *host)
{
    GString *s = g_string_new(NULL);
    for (const char *p = host; *p; p++)
        g_string_append_c(s, (g_ascii_isalnum(*p) || *p == '_' || *p == '-') ? *p : '-');
    while (s->len && s->str[0] == '-')
        g_string_erase(s, 0, 1);
    if (!s->len)
        g_string_append(s, "device");
    if (s->len > 64)
        g_string_truncate(s, 64);
    return g_string_free(s, FALSE);
}

void device_spec_clear(DeviceSpec *s)
{
    g_clear_pointer(&s->name, g_free);
    g_clear_pointer(&s->host, g_free);
    g_clear_pointer(&s->target_match, g_free);
}

DeviceSpec *device_spec_copy(const DeviceSpec *s)
{
    DeviceSpec *c = g_new0(DeviceSpec, 1);
    *c = *s;
    c->name = g_strdup(s->name);
    c->host = g_strdup(s->host);
    c->target_match = g_strdup(s->target_match);
    return c;
}

void device_spec_free(DeviceSpec *s)
{
    if (!s)
        return;
    device_spec_clear(s);
    g_free(s);
}

/* "[NAME=]HOST[:PORT]" with HOST possibly "[v6addr]" */
gboolean config_parse_device_arg(const char *arg, DeviceSpec *out, GError **error)
{
    memset(out, 0, sizeof *out);
    out->enabled = TRUE;
    out->port = DEFAULT_INSPECTOR_PORT;
    out->auto_record = cfg ? cfg->auto_record : TRUE;
    out->auto_resume_min = cfg ? cfg->auto_resume_min : 0;
    const char *eq = strchr(arg, '=');
    const char *hp = arg;
    if (eq) {
        out->name = g_strndup(arg, eq - arg);
        hp = eq + 1;
    }
    const char *port_str = NULL;
    if (hp[0] == '[') {
        const char *rb = strchr(hp, ']');
        if (!rb)
            goto bad;
        out->host = g_strndup(hp + 1, rb - hp - 1);
        if (rb[1] == ':')
            port_str = rb + 2;
        else if (rb[1])
            goto bad;
    } else {
        const char *c = strchr(hp, ':');
        if (c && strchr(c + 1, ':'))  /* bare IPv6 without port */
            c = NULL;
        out->host = c ? g_strndup(hp, c - hp) : g_strdup(hp);
        if (c)
            port_str = c + 1;
    }
    if (!out->host || !*out->host)
        goto bad;
    if (port_str) {
        guint64 p;
        if (!g_ascii_string_to_unsigned(port_str, 10, 1, 65535, &p, NULL))
            goto bad;
        out->port = (guint16)p;
    }
    if (!out->name)
        out->name = device_name_from_host(out->host);
    if (!device_name_valid(out->name)) {
        g_set_error(error, G_OPTION_ERROR, G_OPTION_ERROR_BAD_VALUE,
                    "invalid device name '%s' (use letters, digits, '-' and '_')", out->name);
        device_spec_clear(out);
        return FALSE;
    }
    return TRUE;
bad:
    g_set_error(error, G_OPTION_ERROR, G_OPTION_ERROR_BAD_VALUE, "invalid device '%s', expected [NAME=]HOST[:PORT]", arg);
    device_spec_clear(out);
    return FALSE;
}

GPtrArray *config_load_device_specs(GError **error)
{
    GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)device_spec_free);
    for (char **d = cfg->cli_devices; d && *d; d++) {
        DeviceSpec s;
        if (!config_parse_device_arg(*d, &s, error)) {
            g_ptr_array_unref(out);
            return NULL;
        }
        s.origin = DEV_ORIGIN_CLI;
        s.start_paused = cfg->start_paused;
        g_ptr_array_add(out, device_spec_copy(&s));
        device_spec_clear(&s);
    }
    if (!cfg->config_file)
        return out;

    g_autoptr(GKeyFile) kf = load_keyfile(error);
    if (!kf) {
        g_prefix_error(error, "%s: ", cfg->config_file);
        g_ptr_array_unref(out);
        return NULL;
    }
    g_auto(GStrv) groups = g_key_file_get_groups(kf, NULL);
    for (char **g = groups; *g; g++) {
        if (!g_str_has_prefix(*g, "device:"))
            continue;
        const char *name = *g + strlen("device:");
        g_autofree char *host = g_key_file_get_string(kf, *g, "host", NULL);
        if (!device_name_valid(name) || !host || !*g_strstrip(host)) {
            g_warning("config: skipping [%s]: needs a valid name and host=", *g);
            continue;
        }
        DeviceSpec s = { 0 };
        s.name = g_strdup(name);
        s.host = g_strdup(host);
        int port = g_key_file_has_key(kf, *g, "port", NULL) ? g_key_file_get_integer(kf, *g, "port", NULL)
                                                             : DEFAULT_INSPECTOR_PORT;
        s.port = (port > 0 && port < 65536) ? port : DEFAULT_INSPECTOR_PORT;
        s.target_match = g_key_file_get_string(kf, *g, "target-match", NULL);
        s.enabled = g_key_file_has_key(kf, *g, "enabled", NULL) ? g_key_file_get_boolean(kf, *g, "enabled", NULL) : TRUE;
        s.start_paused = cfg->start_paused;
        s.auto_record = g_key_file_has_key(kf, *g, "auto-record", NULL) ? g_key_file_get_boolean(kf, *g, "auto-record", NULL)
                                                                       : cfg->auto_record;
        /* legacy: start-paused=true on a device == auto-record=false */
        if (g_key_file_has_key(kf, *g, "start-paused", NULL) && g_key_file_get_boolean(kf, *g, "start-paused", NULL))
            s.auto_record = FALSE;
        s.auto_resume_min = g_key_file_has_key(kf, *g, "auto-resume", NULL)
                                ? MAX(0, g_key_file_get_integer(kf, *g, "auto-resume", NULL))
                                : cfg->auto_resume_min;
        s.origin = DEV_ORIGIN_CONFIG;
        gboolean dup = FALSE;
        for (guint i = 0; i < out->len; i++)
            if (!g_strcmp0(((DeviceSpec *)out->pdata[i])->name, s.name))
                dup = TRUE;
        if (dup) {
            g_warning("config: device '%s' already given on the command line; ignoring [%s]", s.name, *g);
            device_spec_clear(&s);
            continue;
        }
        g_ptr_array_add(out, device_spec_copy(&s));
        device_spec_clear(&s);
    }
    return out;
}
