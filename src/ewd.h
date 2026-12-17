/* epiphany-webkit-debug — WebKit remote-inspector monitor daemon. Shared declarations. */
#pragma once

#include <glib.h>
#include <gio/gio.h>
#include <json-glib/json-glib.h>
#include <string.h>

#if !GLIB_CHECK_VERSION(2, 68, 0)
static inline gpointer ewd_memdup2(gconstpointer mem, gsize byte_size)
{
    if (!mem || byte_size == 0)
        return NULL;
    gpointer copy = g_malloc(byte_size);
    memcpy(copy, mem, byte_size);
    return copy;
}
#define g_memdup2 ewd_memdup2
#endif

#ifndef EWD_VERSION
#define EWD_VERSION "dev"
#endif

typedef struct Device Device;
typedef struct Target Target;
typedef struct Session Session;

/* ---- configuration (config.c) ------------------------------------------ */

typedef enum { DEV_ORIGIN_CLI, DEV_ORIGIN_CONFIG, DEV_ORIGIN_RUNTIME } DeviceOrigin;

typedef struct {
    char *name;
    char *host;
    guint16 port;
    char *target_match;   /* NULL/"" = all WebPage targets */
    gboolean enabled;
    gboolean start_paused;     /* initial state (computed by devmgr from the settings below) */
    gboolean auto_record;      /* record whenever the daemon runs; else restore the last manual state */
    int auto_resume_min;       /* resume a paused device after this many minutes (0 = stay paused) */
    DeviceOrigin origin;
} DeviceSpec;

typedef struct {
    char *config_file;     /* path actually used, or NULL */
    char *bind;
    int http_port;
    char *data_dir;
    char **cli_devices;
    char *target_match;
    gboolean record_payloads;  /* keep WebSocket frame payloads (implies ws_frames) */
    gboolean ws_frames;        /* one record per WebSocket frame instead of 1 s aggregates */
    gboolean network;          /* enable Network domain */
    gboolean script_profiler;  /* enable ScriptProfiler domain */
    gboolean start_paused;
    gboolean auto_record;      /* default for devices */
    int auto_resume_min;       /* default for devices */
    int max_backoff;           /* s */
    int connect_timeout;       /* s */
    int stall_timeout;         /* s: unanswered liveness ping => "stall" event; 3x => reconnect */
    int ping_interval;         /* s: 0 disables ping */
    int retention_days;        /* 0 = keep forever */
    int cache_mb;              /* memory budget for parsed sessions served to the UI */
    gboolean daemonize;
    char *pidfile;
    char *log_level;
    char *auth_token;
    char *web_dir;         /* serve UI from this directory (GResource fallback); NULL = bundled only */
} Config;

extern Config *cfg;

gboolean config_parse(int *argc, char ***argv, GError **error);
/* Device specs from CLI + config file [device:NAME] sections. */
GPtrArray *config_load_device_specs(GError **error);
gboolean config_parse_device_arg(const char *arg, DeviceSpec *out, GError **error);
void device_spec_clear(DeviceSpec *s);
DeviceSpec *device_spec_copy(const DeviceSpec *s);
void device_spec_free(DeviceSpec *s);
gboolean device_name_valid(const char *name);
char *device_name_from_host(const char *host);
const char *device_origin_str(DeviceOrigin o);

/* ---- utilities (util.c) ------------------------------------------------ */

double now_wall(void);                       /* UNIX time, seconds */
void json_escape_append(GString *s, const char *str);
void json_append_double(GString *s, double v, int decimals);
char *json_node_to_compact(JsonNode *node);
JsonNode *json_parse_string(const char *text, gssize len, GError **error);
const char *jobj_str(JsonObject *o, const char *member);
double jobj_num(JsonObject *o, const char *member, double def);
JsonObject *jobj_obj(JsonObject *o, const char *member);
JsonArray *jobj_arr(JsonObject *o, const char *member);
gboolean jobj_bool(JsonObject *o, const char *member, gboolean def);
void ewd_log_init(gboolean use_syslog, const char *level);
void ewd_log_set_level(const char *level);

/* A record is one NDJSON line: {"k":"<kind>","t":<time>, ...} */
typedef struct {
    GString *s;
} Rec;
void rec_begin(Rec *r, const char *kind, double t);
void rec_str(Rec *r, const char *key, const char *val);  /* NULL => skipped */
void rec_num(Rec *r, const char *key, double v, int decimals);
void rec_int(Rec *r, const char *key, gint64 v);
void rec_bool(Rec *r, const char *key, gboolean v);
void rec_raw(Rec *r, const char *key, const char *json);  /* already-encoded JSON value */
char *rec_end(Rec *r);  /* returns line without newline; caller frees */

/* ---- device manager (devmgr.c) ----------------------------------------- */

void devmgr_init(void);
void devmgr_shutdown(void);
gboolean devmgr_load(GError **error);          /* CLI + config + devices.json */
void devmgr_reload_config(void);              /* SIGHUP */
GList *devmgr_devices(void);                  /* sorted by name; free list only */
Device *devmgr_get(const char *name);
Device *devmgr_add_runtime(const DeviceSpec *spec, GError **error);
gboolean devmgr_update_runtime(const char *name, JsonObject *patch, GError **error);
gboolean devmgr_remove(const char *name, GError **error);
void devmgr_toggle_pause_all(void);
void devmgr_recording_changed(Device *d);      /* persist manual record/pause state */
JsonNode *devmgr_status_json(void);

/* ---- device (device.c) ------------------------------------------------- */

typedef enum {
    DEV_DISABLED,
    DEV_PAUSED,
    DEV_WAITING,      /* backoff before reconnect */
    DEV_CONNECTING,
    DEV_HANDSHAKE,
    DEV_CONNECTED,    /* handshake done, no attached targets */
    DEV_ATTACHED,     /* >= 1 target attached */
} DeviceState;

Device *device_new(const DeviceSpec *spec);
void device_free(Device *d);                  /* ends sessions with reason "removed" */
void device_shutdown(Device *d, const char *reason);
void device_start(Device *d);
/* minutes < 0: the device's auto-resume setting; 0: until resumed; > 0: resume after that long */
void device_pause(Device *d, int minutes);
void device_resume(Device *d);
gboolean device_is_paused(Device *d);
const DeviceSpec *device_spec(Device *d);
void device_set_spec(Device *d, const DeviceSpec *spec);  /* restarts connection if changed */
const char *device_name(Device *d);
const char *device_state_str(DeviceState s);
JsonNode *device_status_json(Device *d);
/* Send a domain command to every attached target (or the one owning session_id). */
int device_command(Device *d, const char *session_id, const char *what, GError **error);
gboolean device_stop_session(Device *d, const char *session_id, GError **error);
gboolean device_restart_session(Device *d, const char *session_id, GError **error);

/* Internal API used by target.c */
void device_send_to_backend(Device *d, guint64 conn_id, guint64 target_id, const char *json);
void device_target_detached(Device *d, Target *t);
void device_request_reconnect(Device *d, const char *reason);
void device_mark_healthy(Device *d);
void device_notify_changed(Device *d);

/* ---- target (target.c) ------------------------------------------------- */

Target *target_new(Device *d, guint64 conn_id, guint64 target_id, const char *type,
                   const char *name, const char *url, const char *caps_js);
void target_free(Target *t, const char *end_reason);
void target_handle_frontend_message(Target *t, const char *json);
void target_update_info(Target *t, const char *name, const char *url);
void target_tick(Target *t);  /* called every second by device */
guint64 target_conn_id(Target *t);
guint64 target_id(Target *t);
Session *target_session(Target *t);
JsonNode *target_status_json(Target *t);
gboolean target_command(Target *t, const char *what, GError **error);
gboolean target_is_stalled_hard(Target *t);
/* Close the current recording; the inspector stays attached. */
void target_stop_session(Target *t, const char *reason);
/* Close the current recording if any and open a new session file. */
gboolean target_restart_session(Target *t, GError **error);

/* ---- sessions / recording (sessions.c) --------------------------------- */

void sessions_init(void);
void sessions_shutdown(void);
Session *session_open(const char *device, const char *device_addr, guint64 conn_id,
                      guint64 target_id, const char *target_name, const char *target_url,
                      const char *caps_json);
void session_write(Session *s, char *line);    /* takes ownership of line */
void session_close(Session *s, const char *reason);
const char *session_id(Session *s);
void session_set_peak_mem(Session *s, gint64 bytes);
char *sessions_snapshot_dir(void);
/* Index (JSON array) of sessions, optionally filtered by device. */
JsonNode *sessions_index_json(const char *device);
/* One session's index entry (includes title, comment, timestamp markers), or NULL. */
JsonNode *sessions_get_json(const char *id);
/* Lookup a session file path by id (NULL if unknown). */
char *sessions_path_for_id(const char *id);
gboolean sessions_is_live(const char *id);
/* User notes live in a sidecar next to the NDJSON so recordings stay append-only.
 * title/comment NULL or "" clears. Marker `at` is UNIX seconds (graph time). */
gboolean sessions_set_title(const char *id, const char *title, GError **error);
gboolean sessions_set_comment(const char *id, const char *comment, GError **error);
gboolean sessions_add_marker(const char *id, double at, const char *text, char **out_id, GError **error);
/* `at` NAN = keep; `text` NULL = keep. */
gboolean sessions_update_marker(const char *id, const char *marker_id, double at, const char *text,
                                GError **error);
gboolean sessions_delete_marker(const char *id, const char *marker_id, GError **error);
/* Start time and newest record time (end time when finished); flushes a live session's file
 * so that every record up to *last can be read from disk. */
gboolean sessions_bounds(const char *id, double *start, double *last, gboolean *is_live);

/* ---- query store (store.c) --------------------------------------------- */

void store_init(void);
void store_shutdown(void);
/* Returns JSON text for series in [from,to] (NAN for open ends; or the final `last` seconds
 * when last > 0 and from is NAN), downsampled to ~points buckets. */
char *store_series(const char *id, double from, double to, double last, int points,
                   const char *const *threads, GError **error);
/* Same, but never blocks the main loop on loading a session file (parsed in a thread);
 * cb gets the JSON (caller frees) or an error message. threads: fixed thread columns, or NULL
 * for the busiest in range. */
typedef void (*StoreSeriesCb)(char *json, const char *error, gpointer user_data);
void store_series_async(const char *id, double from, double to, int points, const char *const *threads,
                        StoreSeriesCb cb, gpointer user_data);
gboolean devmgr_spec_from_json(JsonObject *o, DeviceSpec *s, GError **error);
void store_forget(const char *id);

/* ---- web server (web.c) ------------------------------------------------ */

gboolean web_start(GError **error);
void web_stop(void);
void web_broadcast(const char *json);          /* to all /ws clients */
void web_broadcast_record(const char *device, const char *session, const char *rec_json);
void web_schedule_status(void);                /* coalesced status push */

/* Pause inspectors, then re-exec this binary (SIGUSR2, POST /api/reload). */
void ewd_reload_init(int argc, char **argv);
void ewd_request_reload(void);
