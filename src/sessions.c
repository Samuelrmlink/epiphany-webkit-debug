/* Session files (append-only NDJSON, one per target attach) and the session index. */
#include "ewd.h"

#include <errno.h>
#include <glib/gstdio.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    char *id;
    double at;
    char *text;
} SessionMarker;

typedef struct {
    char *id, *device, *path, *name, *url, *reason;
    char *title, *comment; /* user-facing rename and session-wide notes; NULL if unset */
    double start, end;     /* end NAN while live / unknown */
    double last_t;         /* time of the newest record written (live sessions) */
    gint64 peak_mem;       /* -1 unknown */
    gboolean live;
    GPtrArray *markers;    /* SessionMarker* timestamp comments */
} IndexEntry;

#define TITLE_MAX 200
#define COMMENT_MAX 8000
#define MARKER_TEXT_MAX 2000
#define MARKERS_MAX 500

struct Session {
    IndexEntry *e;
    FILE *fp;
    gboolean dirty;
};

static GHashTable *index_tbl;  /* id -> IndexEntry */
static GHashTable *live;       /* Session* set */
static guint flush_id, fsync_id, index_write_id, retention_id;
static char *sessions_dir;

static void broadcast_session(const char *event, IndexEntry *e);
static void schedule_index_write(void);

static void marker_free(SessionMarker *m)
{
    g_free(m->id);
    g_free(m->text);
    g_free(m);
}

static GPtrArray *markers_new(void)
{
    return g_ptr_array_new_with_free_func((GDestroyNotify)marker_free);
}

static void entry_free(IndexEntry *e)
{
    g_free(e->id);
    g_free(e->device);
    g_free(e->path);
    g_free(e->name);
    g_free(e->url);
    g_free(e->reason);
    g_free(e->title);
    g_free(e->comment);
    if (e->markers)
        g_ptr_array_unref(e->markers);
    g_free(e);
}

static char *clip_strip(const char *s, glong max_chars)
{
    if (!s)
        return NULL;
    char *t = g_strdup(s);
    g_strstrip(t);
    if (!*t) {
        g_free(t);
        return NULL;
    }
    if (g_utf8_validate(t, -1, NULL)) {
        if (g_utf8_strlen(t, -1) > max_chars)
            *g_utf8_offset_to_pointer(t, max_chars) = '\0';
    } else if (strlen(t) > (size_t)max_chars) {
        t[max_chars] = '\0';
    }
    return t;
}

static char *notes_path(IndexEntry *e)
{
    if (g_str_has_suffix(e->path, ".ndjson"))
        return g_strdup_printf("%.*s.notes.json", (int)(strlen(e->path) - 7), e->path);
    return g_strconcat(e->path, ".notes.json", NULL);
}

static JsonNode *entry_json(IndexEntry *e)
{
    g_autoptr(JsonBuilder) b = json_builder_new();
    json_builder_begin_object(b);
#define S(k, v) do { json_builder_set_member_name(b, k); if (v) json_builder_add_string_value(b, v); else json_builder_add_null_value(b); } while (0)
#define D(k, v) do { json_builder_set_member_name(b, k); if (isfinite(v)) json_builder_add_double_value(b, v); else json_builder_add_null_value(b); } while (0)
    S("id", e->id);
    S("device", e->device);
    S("name", e->name);
    S("url", e->url);
    S("title", e->title);
    S("comment", e->comment);
    D("start", e->start);
    D("end", e->end);
    S("reason", e->live ? "live" : e->reason);
    json_builder_set_member_name(b, "live");
    json_builder_add_boolean_value(b, e->live);
    json_builder_set_member_name(b, "peak_mem");
    if (e->peak_mem >= 0)
        json_builder_add_int_value(b, e->peak_mem);
    else
        json_builder_add_null_value(b);
    json_builder_set_member_name(b, "markers");
    json_builder_begin_array(b);
    for (guint i = 0; e->markers && i < e->markers->len; i++) {
        SessionMarker *m = e->markers->pdata[i];
        json_builder_begin_object(b);
        S("id", m->id);
        D("at", m->at);
        S("text", m->text);
        json_builder_end_object(b);
    }
    json_builder_end_array(b);
    g_autofree char *rel = g_path_get_basename(e->path);
    g_autofree char *file = g_build_filename(e->device, rel, NULL);
    S("file", file);
#undef S
#undef D
    json_builder_end_object(b);
    return json_builder_get_root(b);
}

JsonNode *sessions_get_json(const char *id)
{
    IndexEntry *e = id ? g_hash_table_lookup(index_tbl, id) : NULL;
    return e ? entry_json(e) : NULL;
}

static void notes_load(IndexEntry *e)
{
    g_autofree char *path = notes_path(e);
    g_autofree char *text = NULL;
    if (!g_file_get_contents(path, &text, NULL, NULL) || !text || !*text)
        return;
    g_autoptr(JsonNode) n = json_parse_string(text, -1, NULL);
    if (!n || !JSON_NODE_HOLDS_OBJECT(n))
        return;
    JsonObject *o = json_node_get_object(n);
    const char *title = jobj_str(o, "title");
    const char *comment = jobj_str(o, "comment");
    g_free(e->title);
    g_free(e->comment);
    e->title = title && *title ? g_strdup(title) : NULL;
    e->comment = comment && *comment ? g_strdup(comment) : NULL;
    if (e->markers)
        g_ptr_array_set_size(e->markers, 0);
    else
        e->markers = markers_new();
    JsonArray *arr = jobj_arr(o, "markers");
    if (!arr)
        return;
    guint nmark = json_array_get_length(arr);
    if (nmark > MARKERS_MAX)
        nmark = MARKERS_MAX;
    for (guint i = 0; i < nmark; i++) {
        JsonObject *mo = json_array_get_object_element(arr, i);
        if (!mo)
            continue;
        const char *mid = jobj_str(mo, "id");
        const char *mt = jobj_str(mo, "text");
        double at = jobj_num(mo, "at", NAN);
        if (!mid || !*mid || !mt || !isfinite(at))
            continue;
        SessionMarker *m = g_new0(SessionMarker, 1);
        m->id = g_strdup(mid);
        m->text = g_strdup(mt);
        m->at = at;
        g_ptr_array_add(e->markers, m);
    }
}

static gboolean notes_save(IndexEntry *e, GError **error)
{
    g_autofree char *path = notes_path(e);
    gboolean empty = !(e->title && *e->title) && !(e->comment && *e->comment) &&
                     (!e->markers || e->markers->len == 0);
    if (empty) {
        if (g_unlink(path) != 0 && errno != ENOENT) {
            g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno), "cannot remove %s: %s",
                        path, g_strerror(errno));
            return FALSE;
        }
        return TRUE;
    }
    g_autoptr(JsonBuilder) b = json_builder_new();
    json_builder_begin_object(b);
    if (e->title && *e->title) {
        json_builder_set_member_name(b, "title");
        json_builder_add_string_value(b, e->title);
    }
    if (e->comment && *e->comment) {
        json_builder_set_member_name(b, "comment");
        json_builder_add_string_value(b, e->comment);
    }
    json_builder_set_member_name(b, "markers");
    json_builder_begin_array(b);
    for (guint i = 0; e->markers && i < e->markers->len; i++) {
        SessionMarker *m = e->markers->pdata[i];
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "id");
        json_builder_add_string_value(b, m->id);
        json_builder_set_member_name(b, "at");
        json_builder_add_double_value(b, m->at);
        json_builder_set_member_name(b, "text");
        json_builder_add_string_value(b, m->text);
        json_builder_end_object(b);
    }
    json_builder_end_array(b);
    json_builder_end_object(b);
    g_autoptr(JsonNode) n = json_builder_get_root(b);
    g_autoptr(JsonGenerator) gen = json_generator_new();
    json_generator_set_pretty(gen, TRUE);
    json_generator_set_root(gen, n);
    g_autofree char *text = json_generator_to_data(gen, NULL);
    return g_file_set_contents(path, text, -1, error);
}

static IndexEntry *lookup_entry(const char *id, GError **error)
{
    IndexEntry *e = id ? g_hash_table_lookup(index_tbl, id) : NULL;
    if (!e)
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "unknown session");
    return e;
}

static gboolean notes_commit(IndexEntry *e, GError **error)
{
    if (!notes_save(e, error))
        return FALSE;
    broadcast_session("update", e);
    schedule_index_write();
    return TRUE;
}

gboolean sessions_set_title(const char *id, const char *title, GError **error)
{
    IndexEntry *e = lookup_entry(id, error);
    if (!e)
        return FALSE;
    g_free(e->title);
    e->title = clip_strip(title, TITLE_MAX);
    return notes_commit(e, error);
}

gboolean sessions_set_comment(const char *id, const char *comment, GError **error)
{
    IndexEntry *e = lookup_entry(id, error);
    if (!e)
        return FALSE;
    g_free(e->comment);
    e->comment = clip_strip(comment, COMMENT_MAX);
    return notes_commit(e, error);
}

static SessionMarker *find_marker(IndexEntry *e, const char *mid)
{
    if (!e->markers || !mid)
        return NULL;
    for (guint i = 0; i < e->markers->len; i++) {
        SessionMarker *m = e->markers->pdata[i];
        if (!strcmp(m->id, mid))
            return m;
    }
    return NULL;
}

gboolean sessions_add_marker(const char *id, double at, const char *text, char **out_id, GError **error)
{
    IndexEntry *e = lookup_entry(id, error);
    if (!e)
        return FALSE;
    if (!isfinite(at)) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "comment time is invalid");
        return FALSE;
    }
    g_autofree char *t = clip_strip(text, MARKER_TEXT_MAX);
    if (!t) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "comment text is empty");
        return FALSE;
    }
    if (!e->markers)
        e->markers = markers_new();
    if (e->markers->len >= MARKERS_MAX) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "too many timestamp comments on this session");
        return FALSE;
    }
    SessionMarker *m = g_new0(SessionMarker, 1);
    m->id = g_uuid_string_random();
    m->at = at;
    m->text = g_steal_pointer(&t);
    g_ptr_array_add(e->markers, m);
    if (out_id)
        *out_id = g_strdup(m->id);
    return notes_commit(e, error);
}

gboolean sessions_update_marker(const char *id, const char *marker_id, double at, const char *text,
                                GError **error)
{
    IndexEntry *e = lookup_entry(id, error);
    if (!e)
        return FALSE;
    SessionMarker *m = find_marker(e, marker_id);
    if (!m) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "no such comment");
        return FALSE;
    }
    if (isfinite(at))
        m->at = at;
    if (text) {
        char *t = clip_strip(text, MARKER_TEXT_MAX);
        if (!t) {
            g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "comment text is empty");
            return FALSE;
        }
        g_free(m->text);
        m->text = t;
    }
    return notes_commit(e, error);
}

gboolean sessions_delete_marker(const char *id, const char *marker_id, GError **error)
{
    IndexEntry *e = lookup_entry(id, error);
    if (!e)
        return FALSE;
    if (!e->markers) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "no such comment");
        return FALSE;
    }
    for (guint i = 0; i < e->markers->len; i++) {
        SessionMarker *m = e->markers->pdata[i];
        if (strcmp(m->id, marker_id))
            continue;
        g_ptr_array_remove_index(e->markers, i);
        return notes_commit(e, error);
    }
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "no such comment");
    return FALSE;
}

static gint cmp_entry_start_desc(gconstpointer a, gconstpointer b)
{
    const IndexEntry *x = *(IndexEntry *const *)a, *y = *(IndexEntry *const *)b;
    return (y->start > x->start) - (y->start < x->start);
}

JsonNode *sessions_index_json(const char *device)
{
    GPtrArray *arr = g_ptr_array_new();
    GHashTableIter hi;
    gpointer k, v;
    g_hash_table_iter_init(&hi, index_tbl);
    while (g_hash_table_iter_next(&hi, &k, &v)) {
        IndexEntry *e = v;
        if (!device || !*device || !g_strcmp0(device, e->device))
            g_ptr_array_add(arr, e);
    }
    g_ptr_array_sort(arr, cmp_entry_start_desc);
    JsonArray *ja = json_array_sized_new(arr->len);
    for (guint i = 0; i < arr->len; i++)
        json_array_add_element(ja, entry_json(arr->pdata[i]));
    g_ptr_array_free(arr, TRUE);
    JsonNode *n = json_node_new(JSON_NODE_ARRAY);
    json_node_take_array(n, ja);
    return n;
}

static gboolean write_index(gpointer data)
{
    index_write_id = 0;
    g_autoptr(JsonNode) n = sessions_index_json(NULL);
    g_autoptr(JsonGenerator) gen = json_generator_new();
    json_generator_set_pretty(gen, TRUE);
    json_generator_set_root(gen, n);
    g_autofree char *text = json_generator_to_data(gen, NULL);
    g_autofree char *path = g_build_filename(cfg->data_dir, "index.json", NULL);
    g_autoptr(GError) err = NULL;
    if (!g_file_set_contents(path, text, -1, &err))  /* atomic: temp file + rename */
        g_warning("writing %s: %s", path, err->message);
    return G_SOURCE_REMOVE;
}

static void schedule_index_write(void)
{
    if (!index_write_id)
        index_write_id = g_timeout_add(1000, write_index, NULL);
}

char *sessions_path_for_id(const char *id)
{
    IndexEntry *e = id ? g_hash_table_lookup(index_tbl, id) : NULL;
    return e ? g_strdup(e->path) : NULL;
}

gboolean sessions_bounds(const char *id, double *start, double *last, gboolean *is_live)
{
    IndexEntry *e = id ? g_hash_table_lookup(index_tbl, id) : NULL;
    if (!e)
        return FALSE;
    *start = e->start;
    *is_live = e->live;
    *last = e->live ? e->last_t : e->end;
    if (e->live) {  /* make everything up to *last readable from the file */
        GHashTableIter hi;
        gpointer k, v;
        g_hash_table_iter_init(&hi, live);
        while (g_hash_table_iter_next(&hi, &k, &v)) {
            Session *s = k;
            if (s->e == e)
                fflush(s->fp);
        }
    }
    return TRUE;
}

gboolean sessions_is_live(const char *id)
{
    IndexEntry *e = id ? g_hash_table_lookup(index_tbl, id) : NULL;
    return e && e->live;
}

char *sessions_snapshot_dir(void)
{
    char *d = g_build_filename(cfg->data_dir, "snapshots", NULL);
    g_mkdir_with_parents(d, 0755);
    return d;
}

static void broadcast_session(const char *event, IndexEntry *e)
{
    g_autoptr(JsonBuilder) b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "type");
    json_builder_add_string_value(b, "session");
    json_builder_set_member_name(b, "event");
    json_builder_add_string_value(b, event);
    json_builder_set_member_name(b, "session");
    json_builder_add_value(b, entry_json(e));
    json_builder_end_object(b);
    g_autoptr(JsonNode) n = json_builder_get_root(b);
    g_autofree char *s = json_node_to_compact(n);
    web_broadcast(s);
}

/* ---- scan existing files ------------------------------------------------ */

static char *read_first_line(FILE *fp)
{
    GString *s = g_string_new(NULL);
    int c;
    while ((c = fgetc(fp)) != EOF && c != '\n')
        g_string_append_c(s, (char)c);
    return g_string_free(s, FALSE);
}

static char *read_last_line(FILE *fp)
{
    if (fseeko(fp, 0, SEEK_END) != 0)
        return NULL;
    off_t size = ftello(fp);
    off_t chunk = MIN(size, (off_t)(1024 * 1024));
    if (chunk <= 0)
        return NULL;
    char *buf = g_malloc(chunk + 1);
    fseeko(fp, size - chunk, SEEK_SET);
    size_t n = fread(buf, 1, chunk, fp);
    buf[n] = 0;
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
        buf[--n] = 0;
    char *nl = strrchr(buf, '\n');
    char *out = g_strdup(nl ? nl + 1 : buf);
    g_free(buf);
    return out;
}

static void scan_file(const char *device, const char *path)
{
    FILE *fp = fopen(path, "r");
    if (!fp)
        return;
    g_autofree char *first = read_first_line(fp);
    g_autofree char *last = read_last_line(fp);
    fclose(fp);
    g_autoptr(JsonNode) h = first ? json_parse_string(first, -1, NULL) : NULL;
    if (!h || !JSON_NODE_HOLDS_OBJECT(h))
        return;
    JsonObject *ho = json_node_get_object(h);
    if (g_strcmp0(jobj_str(ho, "k"), "session") || !jobj_str(ho, "id"))
        return;
    IndexEntry *e = g_new0(IndexEntry, 1);
    e->id = g_strdup(jobj_str(ho, "id"));
    e->device = g_strdup(device);
    e->path = g_strdup(path);
    e->name = g_strdup(jobj_str(ho, "name"));
    e->url = g_strdup(jobj_str(ho, "url"));
    e->start = jobj_num(ho, "t", NAN);
    e->end = NAN;
    e->peak_mem = -1;
    e->markers = markers_new();
    g_autoptr(JsonNode) l = last ? json_parse_string(last, -1, NULL) : NULL;
    JsonObject *lo = l && JSON_NODE_HOLDS_OBJECT(l) ? json_node_get_object(l) : NULL;
    if (lo && !g_strcmp0(jobj_str(lo, "k"), "end")) {
        e->end = jobj_num(lo, "t", NAN);
        e->reason = g_strdup(jobj_str(lo, "reason"));
        e->peak_mem = (gint64)jobj_num(lo, "peak_mem", -1);
    } else {
        e->end = lo ? jobj_num(lo, "t", e->start) : e->start;
        e->reason = g_strdup("unclean");  /* daemon crashed or was killed */
    }
    notes_load(e);
    g_hash_table_replace(index_tbl, e->id, e);
}

static void scan_all(void)
{
    g_autoptr(GDir) top = g_dir_open(sessions_dir, 0, NULL);
    if (!top)
        return;
    const char *dev;
    while ((dev = g_dir_read_name(top))) {
        g_autofree char *dpath = g_build_filename(sessions_dir, dev, NULL);
        g_autoptr(GDir) dd = g_dir_open(dpath, 0, NULL);
        if (!dd)
            continue;
        const char *f;
        while ((f = g_dir_read_name(dd))) {
            if (!g_str_has_suffix(f, ".ndjson"))
                continue;
            g_autofree char *fp = g_build_filename(dpath, f, NULL);
            scan_file(dev, fp);
        }
    }
}

/* ---- timers ------------------------------------------------------------- */

static gboolean on_flush(gpointer data)
{
    GHashTableIter hi;
    gpointer k, v;
    GString *ids = NULL;
    g_hash_table_iter_init(&hi, live);
    while (g_hash_table_iter_next(&hi, &k, &v)) {
        Session *s = k;
        if (!s->dirty)
            continue;
        fflush(s->fp);
        s->dirty = FALSE;
        if (!ids)
            ids = g_string_new("{\"type\":\"tick\",\"sessions\":[");
        else
            g_string_append_c(ids, ',');
        json_escape_append(ids, s->e->id);
    }
    if (ids) {
        g_string_append(ids, "]}");
        web_broadcast(ids->str);
        g_string_free(ids, TRUE);
    }
    return G_SOURCE_CONTINUE;
}

static gboolean on_fsync(gpointer data)
{
    GHashTableIter hi;
    gpointer k, v;
    g_hash_table_iter_init(&hi, live);
    while (g_hash_table_iter_next(&hi, &k, &v)) {
        Session *s = k;
        fflush(s->fp);
        fdatasync(fileno(s->fp));
    }
    return G_SOURCE_CONTINUE;
}

static gboolean on_retention(gpointer data)
{
    if (cfg->retention_days <= 0)
        return G_SOURCE_CONTINUE;
    double cutoff = now_wall() - cfg->retention_days * 86400.0;
    GHashTableIter hi;
    gpointer k, v;
    int n = 0;
    g_hash_table_iter_init(&hi, index_tbl);
    while (g_hash_table_iter_next(&hi, &k, &v)) {
        IndexEntry *e = v;
        if (e->live || !isfinite(e->end) || e->end >= cutoff)
            continue;
        if (g_unlink(e->path) == 0 || errno == ENOENT) {
            g_autofree char *np = notes_path(e);
            g_unlink(np);
            store_forget(e->id);
            g_hash_table_iter_remove(&hi);
            n++;
        }
    }
    if (n) {
        g_message("retention: deleted %d session(s) older than %d days", n, cfg->retention_days);
        schedule_index_write();
    }
    return G_SOURCE_CONTINUE;
}

void sessions_init(void)
{
    sessions_dir = g_build_filename(cfg->data_dir, "sessions", NULL);
    if (g_mkdir_with_parents(sessions_dir, 0755) != 0)
        g_error("cannot create %s: %s", sessions_dir, g_strerror(errno));
    index_tbl = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, (GDestroyNotify)entry_free);
    live = g_hash_table_new(g_direct_hash, g_direct_equal);
    scan_all();
    g_message("data dir %s: %u existing session(s)", cfg->data_dir, g_hash_table_size(index_tbl));
    write_index(NULL);
    /* Hand buffered records to the OS and tell the UI to redraw. WebKit samples memory and CPU
     * every 500 ms, so 250 ms keeps charts within a quarter second of the device. */
    flush_id = g_timeout_add(250, on_flush, NULL);
    fsync_id = g_timeout_add_seconds(10, on_fsync, NULL);
    on_retention(NULL);
    retention_id = g_timeout_add_seconds(3600, on_retention, NULL);
}

void sessions_shutdown(void)
{
    g_clear_handle_id(&flush_id, g_source_remove);
    g_clear_handle_id(&fsync_id, g_source_remove);
    g_clear_handle_id(&retention_id, g_source_remove);
    if (index_write_id) {
        g_clear_handle_id(&index_write_id, g_source_remove);
    }
    write_index(NULL);
}

/* ---- session lifecycle -------------------------------------------------- */

Session *session_open(const char *device, const char *device_addr, guint64 conn_id, guint64 target_id,
                      const char *target_name, const char *target_url, const char *caps_json)
{
    double t = now_wall();
    g_autoptr(GDateTime) dt = g_date_time_new_from_unix_utc((gint64)t);
    g_autofree char *stamp = g_date_time_format(dt, "%Y%m%dT%H%M%SZ");
    g_autofree char *base = g_strdup_printf("%s_%s_%" G_GUINT64_FORMAT "-%" G_GUINT64_FORMAT, device, stamp, conn_id, target_id);
    char *id = g_strdup(base);
    for (int n = 2; g_hash_table_contains(index_tbl, id); n++) {
        g_free(id);
        id = g_strdup_printf("%s-%d", base, n);
    }
    g_autofree char *dir = g_build_filename(sessions_dir, device, NULL);
    g_mkdir_with_parents(dir, 0755);
    g_autofree char *fname = g_strdup_printf("%s.ndjson", id);

    IndexEntry *e = g_new0(IndexEntry, 1);
    e->id = id;
    e->device = g_strdup(device);
    e->path = g_build_filename(dir, fname, NULL);
    e->name = g_strdup(target_name);
    e->url = g_strdup(target_url);
    e->start = t;
    e->end = NAN;
    e->last_t = t;
    e->peak_mem = 0;
    e->live = TRUE;
    e->markers = markers_new();

    Session *s = g_new0(Session, 1);
    s->e = e;
    s->fp = fopen(e->path, "a");
    if (!s->fp) {
        g_warning("cannot open %s: %s", e->path, g_strerror(errno));
        s->fp = fopen("/dev/null", "w");
    }
    setvbuf(s->fp, NULL, _IOFBF, 64 * 1024);
    g_hash_table_replace(index_tbl, e->id, e);
    g_hash_table_add(live, s);

    Rec r;
    rec_begin(&r, "session", t);
    rec_int(&r, "v", 1);
    rec_str(&r, "id", e->id);
    rec_str(&r, "device", device);
    rec_str(&r, "addr", device_addr);
    rec_int(&r, "conn", (gint64)conn_id);
    rec_int(&r, "target", (gint64)target_id);
    rec_str(&r, "name", target_name);
    rec_str(&r, "url", target_url);
    rec_raw(&r, "caps", caps_json);
    rec_str(&r, "tool_version", EWD_VERSION);
    char *line = rec_end(&r);
    fputs(line, s->fp);
    fputc('\n', s->fp);
    fflush(s->fp);
    g_free(line);
    g_message("[%s] session %s started", device, e->id);
    broadcast_session("start", e);
    schedule_index_write();
    return s;
}

void session_write(Session *s, char *line)
{
    const char *tp = strstr(line, "\"t\":");  /* records start {"k":..,"t":<time>,... */
    if (tp) {
        double t = g_ascii_strtod(tp + 4, NULL);
        if (isfinite(t) && t > s->e->last_t)
            s->e->last_t = t;
    }
    fputs(line, s->fp);
    fputc('\n', s->fp);
    s->dirty = TRUE;
    web_broadcast_record(s->e->device, s->e->id, line);
    g_free(line);
}

void session_set_peak_mem(Session *s, gint64 bytes)
{
    if (bytes > s->e->peak_mem)
        s->e->peak_mem = bytes;
}

const char *session_id(Session *s)
{
    return s->e->id;
}

void session_close(Session *s, const char *reason)
{
    IndexEntry *e = s->e;
    double t = now_wall();
    Rec r;
    rec_begin(&r, "end", t);
    rec_str(&r, "reason", reason);
    rec_int(&r, "peak_mem", e->peak_mem);
    char *line = rec_end(&r);
    fputs(line, s->fp);
    fputc('\n', s->fp);
    g_free(line);
    fflush(s->fp);
    fdatasync(fileno(s->fp));
    fclose(s->fp);
    g_hash_table_remove(live, s);
    e->live = FALSE;
    e->end = t;
    g_free(e->reason);
    e->reason = g_strdup(reason);
    g_message("[%s] session %s ended (%s, %.0f s)", e->device, e->id, reason, e->end - e->start);
    broadcast_session("end", e);
    schedule_index_write();
    g_free(s);
}
