/* Parses session NDJSON files (incrementally, so live sessions are cheap to re-query)
 * and answers range queries with min/max/avg downsampling for the UI. */
#include "ewd.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define CACHE_MAX 8
#define MAX_EVENTS 5000
#define TOP_THREADS 6

enum { M_JS, M_JIT, M_IMAGES, M_LAYERS, M_PAGE, M_OTHER, M_TOTAL, M_N };
static const char *mem_keys[M_N] = { "js", "jit", "images", "layers", "page", "other", "total" };
enum { W_RXN, W_RXB, W_TXN, W_TXB, W_N };
static const char *wsr_keys[W_N] = { "rx_n", "rx_b", "tx_n", "tx_b" };

typedef struct {
    double t;
    char *kind;
    char *json;
    gboolean low;  /* low priority: dropped first when a range has too many events */
} Event;

typedef struct {
    GArray *t;
    GArray *v[8];
    int nv;
} Series;

typedef struct {
    char *id, *path;
    off_t offset;
    GString *partial;
    gint64 used;
    double tmin, tmax;
    Series mem, cpu, lat, wsr, script;
    GHashTable *threads;   /* name -> GArray<double>, aligned with cpu.t (NaN padded) */
    GPtrArray *events;     /* Event* */
    gsize event_bytes;
    GHashTable *counts;    /* kind -> GUINT count */
} Cache;

static GHashTable *caches;  /* id -> Cache */

static void series_init(Series *s, int nv)
{
    s->t = g_array_new(FALSE, FALSE, sizeof(double));
    s->nv = nv;
    for (int i = 0; i < nv; i++)
        s->v[i] = g_array_new(FALSE, FALSE, sizeof(double));
}

static void series_clear(Series *s)
{
    g_array_unref(s->t);
    for (int i = 0; i < s->nv; i++)
        g_array_unref(s->v[i]);
}

static void event_free(Event *e)
{
    g_free(e->kind);
    g_free(e->json);
    g_free(e);
}

static void cache_free(Cache *c)
{
    g_free(c->id);
    g_free(c->path);
    g_string_free(c->partial, TRUE);
    series_clear(&c->mem);
    series_clear(&c->cpu);
    series_clear(&c->lat);
    series_clear(&c->wsr);
    series_clear(&c->script);
    g_hash_table_unref(c->threads);
    g_ptr_array_unref(c->events);
    g_hash_table_unref(c->counts);
    g_free(c);
}

static Cache *cache_new(const char *id, const char *path)
{
    Cache *c = g_new0(Cache, 1);
    c->id = g_strdup(id);
    c->path = g_strdup(path);
    c->partial = g_string_new(NULL);
    c->tmin = NAN;
    c->tmax = NAN;
    series_init(&c->mem, M_N);
    series_init(&c->cpu, 1);
    series_init(&c->lat, 1);
    series_init(&c->wsr, W_N);
    series_init(&c->script, 1);
    c->threads = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_array_unref);
    c->events = g_ptr_array_new_with_free_func((GDestroyNotify)event_free);
    c->counts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    return c;
}

static void push(GArray *a, double v)
{
    g_array_append_val(a, v);
}

static void ingest_line(Cache *c, JsonParser *parser, const char *line, gsize len)
{
    if (len == 0 || !json_parser_load_from_data(parser, line, len, NULL))
        return;
    JsonNode *n = json_parser_get_root(parser);
    if (!n || !JSON_NODE_HOLDS_OBJECT(n))
        return;
    JsonObject *o = json_node_get_object(n);
    const char *k = jobj_str(o, "k");
    double t = jobj_num(o, "t", NAN);
    if (!k || !isfinite(t))
        return;
    if (!isfinite(c->tmin) || t < c->tmin)
        c->tmin = t;
    if (!isfinite(c->tmax) || t > c->tmax)
        c->tmax = t;

    if (!strcmp(k, "mem")) {
        push(c->mem.t, t);
        for (int i = 0; i < M_N; i++)
            push(c->mem.v[i], jobj_num(o, mem_keys[i], NAN));
    } else if (!strcmp(k, "cpu")) {
        guint idx = c->cpu.t->len;
        push(c->cpu.t, t);
        push(c->cpu.v[0], jobj_num(o, "usage", NAN));
        JsonArray *th = jobj_arr(o, "threads");
        for (guint i = 0; th && i < json_array_get_length(th); i++) {
            JsonObject *to = json_array_get_object_element(th, i);
            const char *name = jobj_str(to, "n");
            if (!name)
                continue;
            GArray *a = g_hash_table_lookup(c->threads, name);
            if (!a) {
                a = g_array_new(FALSE, FALSE, sizeof(double));
                g_hash_table_insert(c->threads, g_strdup(name), a);
            }
            while (a->len < idx)
                push(a, NAN);
            if (a->len == idx)
                push(a, jobj_num(to, "u", NAN));
            else  /* duplicate thread name in one sample: sum */
                g_array_index(a, double, idx) += jobj_num(to, "u", 0);
        }
    } else if (!strcmp(k, "lat")) {
        push(c->lat.t, t);
        push(c->lat.v[0], jobj_num(o, "ms", NAN));
    } else if (!strcmp(k, "wsr")) {
        push(c->wsr.t, t);
        for (int i = 0; i < W_N; i++)
            push(c->wsr.v[i], jobj_num(o, wsr_keys[i], 0));
    } else if (!strcmp(k, "script")) {
        push(c->script.t, t);
        push(c->script.v[0], jobj_num(o, "busy_ms", NAN));
    } else {
        guint cnt = GPOINTER_TO_UINT(g_hash_table_lookup(c->counts, k));
        g_hash_table_replace(c->counts, g_strdup(k), GUINT_TO_POINTER(cnt + 1));
        if (!strcmp(k, "ws"))  /* per-frame records: counted, not listed */
            return;
        Event *e = g_new0(Event, 1);
        e->t = t;
        e->kind = g_strdup(k);
        e->low = !strcmp(k, "net") || !strcmp(k, "ws_hs") || (!strcmp(k, "gc") && !g_strcmp0(jobj_str(o, "type"), "partial"));
        e->json = g_strndup(line, len);
        g_ptr_array_add(c->events, e);
        c->event_bytes += sizeof(Event) + len + strlen(k) + 32;
    }
}

static gboolean cache_update(Cache *c, GError **error)
{
    FILE *fp = fopen(c->path, "r");
    if (!fp) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "cannot open session file");
        return FALSE;
    }
    if (fseeko(fp, c->offset, SEEK_SET) != 0) {
        fclose(fp);
        return TRUE;
    }
    char buf[64 * 1024];
    size_t n;
    g_autoptr(JsonParser) parser = json_parser_new_immutable();
    while ((n = fread(buf, 1, sizeof buf, fp)) > 0) {
        c->offset += n;
        size_t start = 0;
        for (size_t i = 0; i < n; i++) {
            if (buf[i] != '\n')
                continue;
            if (c->partial->len) {
                g_string_append_len(c->partial, buf + start, i - start);
                ingest_line(c, parser, c->partial->str, c->partial->len);
                g_string_truncate(c->partial, 0);
            } else {
                ingest_line(c, parser, buf + start, i - start);
            }
            start = i + 1;
        }
        if (start < n)
            g_string_append_len(c->partial, buf + start, n - start);
    }
    fclose(fp);
    return TRUE;
}

static gsize series_bytes(const Series *s)
{
    return (gsize)s->t->len * sizeof(double) * (1 + s->nv);
}

/* Approximate heap use of one parsed session. */
static gsize cache_bytes(Cache *c)
{
    gsize b = sizeof(Cache) + c->partial->allocated_len;
    b += series_bytes(&c->mem) + series_bytes(&c->cpu) + series_bytes(&c->lat) + series_bytes(&c->wsr) +
         series_bytes(&c->script);
    b += (gsize)g_hash_table_size(c->threads) * c->cpu.t->len * sizeof(double);
    return b + c->event_bytes;
}

/* Keep the total under --cache-mb by dropping the least recently used sessions (never `keep`,
 * the one being served; a single session bigger than the budget stays until another is used). */
static void cache_trim(Cache *keep)
{
    gsize budget = (gsize)cfg->cache_mb << 20;
    for (;;) {
        gsize total = 0;
        Cache *old = NULL;
        GHashTableIter hi;
        gpointer k, v;
        g_hash_table_iter_init(&hi, caches);
        while (g_hash_table_iter_next(&hi, &k, &v)) {
            Cache *c = v;
            total += cache_bytes(c);
            if (c != keep && (!old || c->used < old->used))
                old = c;
        }
        if (total <= budget || !old)
            return;
        g_debug("store: cache %zu MB over budget, dropping %s", total >> 20, old->id);
        g_hash_table_remove(caches, old->id);
    }
}

static Cache *cache_get(const char *id, GError **error)
{
    Cache *c = g_hash_table_lookup(caches, id);
    if (!c) {
        g_autofree char *path = sessions_path_for_id(id);
        if (!path) {
            g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "unknown session '%s'", id);
            return NULL;
        }
        if (g_hash_table_size(caches) >= CACHE_MAX) {  /* evict least recently used */
            GHashTableIter hi;
            gpointer k, v;
            Cache *old = NULL;
            g_hash_table_iter_init(&hi, caches);
            while (g_hash_table_iter_next(&hi, &k, &v))
                if (!old || ((Cache *)v)->used < old->used)
                    old = v;
            if (old)
                g_hash_table_remove(caches, old->id);
        }
        c = cache_new(id, path);
        g_hash_table_insert(caches, c->id, c);
    }
    c->used = g_get_monotonic_time();
    if (!cache_update(c, error))
        return NULL;
    cache_trim(c);
    return c;
}

/* ---- output ------------------------------------------------------------- */

static void put_num(GString *s, double v, int dec)
{
    json_append_double(s, v, dec);
}

static guint lower_bound(GArray *t, double x)
{
    guint lo = 0, hi = t->len;
    while (lo < hi) {
        guint mid = (lo + hi) / 2;
        if (g_array_index(t, double, mid) < x)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static double at(GArray *a, guint i)
{
    return (a && i < a->len) ? g_array_index(a, double, i) : NAN;
}

typedef struct {
    const char *key;
    GArray *src;
    int dec;
    gboolean minmax;
} Col;

/* Emits "name":{"t":[...],"key":[...],...} for [from,to]; downsampled to `points` buckets
 * (avg; plus key_min/key_max when requested) if there are more samples than that. */
static gboolean emit_series(GString *out, const char *name, GArray *t, Col *cols, int ncols, double from,
                            double to, int points)
{
    guint lo = lower_bound(t, from);
    guint hi = lower_bound(t, nextafter(to, INFINITY));
    /* one sample of margin each side so lines reach the edges */
    if (lo > 0)
        lo--;
    if (hi < t->len)
        hi++;
    guint n = hi > lo ? hi - lo : 0;
    gboolean ds = n > (guint)points;

    GString **cs = g_new0(GString *, ncols * 3);
    GString *ts = g_string_new("[");
    for (int c = 0; c < ncols; c++) {
        cs[c * 3] = g_string_new("[");
        if (ds && cols[c].minmax) {
            cs[c * 3 + 1] = g_string_new("[");
            cs[c * 3 + 2] = g_string_new("[");
        }
    }
    gboolean first = TRUE;
#define SEP(gs) do { if (!first) g_string_append_c(gs, ','); } while (0)
    if (!ds) {
        for (guint i = lo; i < hi; i++) {
            SEP(ts);
            put_num(ts, at(t, i), 3);
            for (int c = 0; c < ncols; c++) {
                SEP(cs[c * 3]);
                put_num(cs[c * 3], at(cols[c].src, i), cols[c].dec);
            }
            first = FALSE;
        }
    } else {
        double w = (to - from) / points;
        guint i = lo;
        double *sum = g_new0(double, ncols), *mn = g_new0(double, ncols), *mx = g_new0(double, ncols);
        int *cnt = g_new0(int, ncols);
        while (i < hi) {
            double t0 = at(t, i);
            long b = (long)floor((t0 - from) / w);
            double tsum = 0;
            int tn = 0;
            for (int c = 0; c < ncols; c++) {
                sum[c] = 0;
                cnt[c] = 0;
                mn[c] = INFINITY;
                mx[c] = -INFINITY;
            }
            while (i < hi && (long)floor((at(t, i) - from) / w) == b) {
                tsum += at(t, i);
                tn++;
                for (int c = 0; c < ncols; c++) {
                    double v = at(cols[c].src, i);
                    if (isfinite(v)) {
                        sum[c] += v;
                        cnt[c]++;
                        mn[c] = MIN(mn[c], v);
                        mx[c] = MAX(mx[c], v);
                    }
                }
                i++;
            }
            SEP(ts);
            put_num(ts, tsum / tn, 3);
            for (int c = 0; c < ncols; c++) {
                SEP(cs[c * 3]);
                put_num(cs[c * 3], cnt[c] ? sum[c] / cnt[c] : NAN, cols[c].dec);
                if (cs[c * 3 + 1]) {
                    SEP(cs[c * 3 + 1]);
                    put_num(cs[c * 3 + 1], cnt[c] ? mn[c] : NAN, cols[c].dec);
                    SEP(cs[c * 3 + 2]);
                    put_num(cs[c * 3 + 2], cnt[c] ? mx[c] : NAN, cols[c].dec);
                }
            }
            first = FALSE;
        }
        g_free(sum);
        g_free(mn);
        g_free(mx);
        g_free(cnt);
    }
#undef SEP
    g_string_append_printf(out, "\"%s\":{\"t\":%s]", name, ts->str);
    g_string_free(ts, TRUE);
    for (int c = 0; c < ncols; c++) {
        g_string_append_printf(out, ",\"%s\":%s]", cols[c].key, cs[c * 3]->str);
        if (cs[c * 3 + 1])
            g_string_append_printf(out, ",\"%s_min\":%s],\"%s_max\":%s]", cols[c].key, cs[c * 3 + 1]->str,
                                   cols[c].key, cs[c * 3 + 2]->str);
        for (int j = 0; j < 3; j++)
            if (cs[c * 3 + j])
                g_string_free(cs[c * 3 + j], TRUE);
    }
    g_free(cs);
    g_string_append_c(out, '}');
    return ds;
}

typedef struct {
    char *name;
    double avg;
} ThreadAvg;

static gint cmp_thread(gconstpointer a, gconstpointer b)
{
    const ThreadAvg *x = a, *y = b;
    return (y->avg > x->avg) - (y->avg < x->avg);
}

static char *series_json(Cache *c, const char *id, double from, double to, double last, int points,
                         const char *const *threads);

char *store_series(const char *id, double from, double to, double last, int points,
                   const char *const *threads, GError **error)
{
    Cache *c = cache_get(id, error);
    if (!c)
        return NULL;
    return series_json(c, id, from, to, last, points, threads);
}

/* ---- asynchronous loading ------------------------------------------------ */

typedef struct {
    double from, to;
    int points;
    char **threads;
    StoreSeriesCb cb;
    gpointer ud;
} Waiter;

static GHashTable *loading;  /* id -> GPtrArray<Waiter*> : sessions being parsed in a thread */

static void waiter_free(Waiter *w)
{
    g_strfreev(w->threads);
    g_free(w);
}

static void load_in_thread(GTask *task, gpointer src, gpointer data, GCancellable *cancel)
{
    GError *err = NULL;
    if (cache_update(data, &err))
        g_task_return_boolean(task, TRUE);
    else
        g_task_return_error(task, err);
}

static void load_done(GObject *src, GAsyncResult *res, gpointer ud)
{
    Cache *c = ud;
    g_autofree char *id = g_strdup(c->id);
    g_autoptr(GError) err = NULL;
    gboolean ok = g_task_propagate_boolean(G_TASK(res), &err);
    GPtrArray *waiters = NULL;
    gpointer key = NULL;
    if (loading && g_hash_table_steal_extended(loading, id, &key, (gpointer *)&waiters))
        g_free(key);
    if (ok && caches && !g_hash_table_contains(caches, id)) {
        g_hash_table_insert(caches, c->id, c);
        cache_trim(c);
    } else {
        cache_free(c);  /* failed, shutting down, or loaded synchronously meanwhile */
    }
    for (guint i = 0; waiters && i < waiters->len; i++) {
        Waiter *w = waiters->pdata[i];
        if (!ok || !caches) {
            w->cb(NULL, err ? err->message : "shutting down", w->ud);
            continue;
        }
        g_autoptr(GError) e2 = NULL;
        char *json = store_series(id, w->from, w->to, NAN, w->points, (const char *const *)w->threads, &e2);
        w->cb(json, json ? NULL : e2->message, w->ud);
    }
    if (waiters)
        g_ptr_array_unref(waiters);
}

void store_series_async(const char *id, double from, double to, int points, const char *const *threads,
                        StoreSeriesCb cb, gpointer user_data)
{
    if (caches && g_hash_table_contains(caches, id)) {
        g_autoptr(GError) err = NULL;
        char *json = store_series(id, from, to, NAN, points, threads, &err);
        cb(json, json ? NULL : err->message, user_data);
        return;
    }
    Waiter *w = g_new0(Waiter, 1);
    w->from = from;
    w->to = to;
    w->points = points;
    w->threads = g_strdupv((char **)threads);
    w->cb = cb;
    w->ud = user_data;
    GPtrArray *waiters = g_hash_table_lookup(loading, id);
    if (waiters) {
        g_ptr_array_add(waiters, w);
        return;
    }
    g_autofree char *path = sessions_path_for_id(id);
    if (!path) {
        cb(NULL, "unknown session", user_data);
        waiter_free(w);
        return;
    }
    waiters = g_ptr_array_new_with_free_func((GDestroyNotify)waiter_free);
    g_ptr_array_add(waiters, w);
    g_hash_table_insert(loading, g_strdup(id), waiters);
    Cache *c = cache_new(id, path);
    c->used = g_get_monotonic_time();
    GTask *task = g_task_new(NULL, NULL, load_done, c);
    g_task_set_task_data(task, c, NULL);
    g_task_run_in_thread(task, load_in_thread);
    g_object_unref(task);
}

static char *series_json(Cache *c, const char *id, double from, double to, double last, int points,
                         const char *const *threads)
{
    if (last > 0 && !isfinite(from) && isfinite(c->tmax)) {
        /* a fixed-width window: when there is less data than that, the left part stays empty
         * rather than the data being stretched across the chart */
        to = c->tmax;
        from = c->tmax - last;
    }
    if (!isfinite(from))
        from = isfinite(c->tmin) ? c->tmin : 0;
    if (!isfinite(to))
        to = isfinite(c->tmax) ? c->tmax : from + 1;
    if (to <= from)
        to = from + 1;
    points = CLAMP(points <= 0 ? 1500 : points, 20, 20000);

    GString *s = g_string_sized_new(64 * 1024);
    g_string_append(s, "{\"id\":");
    json_escape_append(s, c->id);
    g_string_append(s, ",\"live\":");
    g_string_append(s, sessions_is_live(id) ? "true" : "false");
    g_string_append(s, ",\"range\":[");
    put_num(s, from, 3);
    g_string_append_c(s, ',');
    put_num(s, to, 3);
    g_string_append(s, "],\"full\":[");
    put_num(s, c->tmin, 3);
    g_string_append_c(s, ',');
    put_num(s, c->tmax, 3);
    g_string_append(s, "],");

    gboolean ds = FALSE;
    Col mem[M_N];
    for (int i = 0; i < M_N; i++)
        mem[i] = (Col){ mem_keys[i], c->mem.v[i], 0, i == M_TOTAL };
    ds |= emit_series(s, "mem", c->mem.t, mem, M_N, from, to, points);
    g_string_append_c(s, ',');

    /* thread columns: the requested ones (so chunks of one view line up), else the busiest
     * by average usage within range */
    guint lo = lower_bound(c->cpu.t, from), hi = lower_bound(c->cpu.t, to);
    GArray *tavg = g_array_new(FALSE, FALSE, sizeof(ThreadAvg));
    GHashTableIter hi_it;
    gpointer k, v;
    g_hash_table_iter_init(&hi_it, c->threads);
    for (const char *const *tn = threads; tn && *tn && tavg->len < TOP_THREADS; tn++) {
        ThreadAvg ta = { (char *)*tn, 0 };
        g_array_append_val(tavg, ta);
    }
    while (!threads && g_hash_table_iter_next(&hi_it, &k, &v)) {
        double sum = 0;
        for (guint i = lo; i < hi; i++) {
            double x = at(v, i);
            if (isfinite(x))
                sum += x;
        }
        ThreadAvg ta = { k, hi > lo ? sum / (hi - lo) : 0 };
        if (ta.avg > 0)
            g_array_append_val(tavg, ta);
    }
    if (!threads)
        g_array_sort(tavg, cmp_thread);
    int nth = MIN((int)tavg->len, TOP_THREADS);
    Col *cpu = g_new0(Col, 1 + nth);
    cpu[0] = (Col){ "usage", c->cpu.v[0], 2, TRUE };
    for (int i = 0; i < nth; i++) {
        ThreadAvg *ta = &g_array_index(tavg, ThreadAvg, i);
        cpu[1 + i] = (Col){ NULL, g_hash_table_lookup(c->threads, ta->name), 2, FALSE };
    }
    /* thread columns get synthetic keys th0..thN, names listed separately */
    char keys[TOP_THREADS][8];
    for (int i = 0; i < nth; i++) {
        g_snprintf(keys[i], sizeof keys[i], "th%d", i);
        cpu[1 + i].key = keys[i];
    }
    ds |= emit_series(s, "cpu", c->cpu.t, cpu, 1 + nth, from, to, points);
    g_free(cpu);
    g_string_append(s, ",\"threads\":[");
    for (int i = 0; i < nth; i++) {
        if (i)
            g_string_append_c(s, ',');
        json_escape_append(s, g_array_index(tavg, ThreadAvg, i).name);
    }
    g_string_append(s, "],");
    g_array_unref(tavg);

    Col lat[1] = { { "ms", c->lat.v[0], 2, TRUE } };
    ds |= emit_series(s, "lat", c->lat.t, lat, 1, from, to, points);
    g_string_append_c(s, ',');
    Col wsr[W_N];
    for (int i = 0; i < W_N; i++)
        wsr[i] = (Col){ wsr_keys[i], c->wsr.v[i], 1, FALSE };
    ds |= emit_series(s, "wsr", c->wsr.t, wsr, W_N, from, to, points);
    g_string_append_c(s, ',');
    Col sc[1] = { { "busy_ms", c->script.v[0], 2, TRUE } };
    ds |= emit_series(s, "script", c->script.t, sc, 1, from, to, points);

    /* events in range; when there are too many, drop low-priority ones first, then oldest */
    g_string_append(s, ",\"events\":[");
    guint lo_e = 0, hi_e = c->events->len, n_all = 0, n_high = 0;
    for (guint i = 0; i < c->events->len; i++) {
        Event *e = c->events->pdata[i];
        if (e->t < from) {
            lo_e = i + 1;
            continue;
        }
        if (e->t > to) {
            hi_e = i;
            break;
        }
        n_all++;
        if (!e->low)
            n_high++;
    }
    gboolean drop_low = n_all > MAX_EVENTS;
    guint keep = drop_low ? MIN(n_high, MAX_EVENTS) : n_all;
    guint skip = (drop_low ? n_high : n_all) - keep;  /* oldest to skip */
    gboolean trunc = drop_low;
    guint ne = 0;
    for (guint i = lo_e; i < hi_e; i++) {
        Event *e = c->events->pdata[i];
        if (drop_low && e->low)
            continue;
        if (skip) {
            skip--;
            continue;
        }
        if (ne++)
            g_string_append_c(s, ',');
        g_string_append(s, e->json);
    }
    g_string_append_printf(s, "],\"events_truncated\":%s,\"downsampled\":%s,\"counts\":{",
                           trunc ? "true" : "false", ds ? "true" : "false");
    gboolean first = TRUE;
    g_hash_table_iter_init(&hi_it, c->counts);
    while (g_hash_table_iter_next(&hi_it, &k, &v)) {
        if (!first)
            g_string_append_c(s, ',');
        first = FALSE;
        json_escape_append(s, k);
        g_string_append_printf(s, ":%u", GPOINTER_TO_UINT(v));
    }
    g_string_append(s, "}}");

    return g_string_free(s, FALSE);
}

void store_forget(const char *id)
{
    if (caches)
        g_hash_table_remove(caches, id);
}

void store_init(void)
{
    caches = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, (GDestroyNotify)cache_free);
    loading = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_ptr_array_unref);
}

void store_shutdown(void)
{
    g_clear_pointer(&caches, g_hash_table_unref);
    g_clear_pointer(&loading, g_hash_table_unref);
}
