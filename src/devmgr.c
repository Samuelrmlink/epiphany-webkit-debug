/* Registry of monitored devices: CLI + config-file devices, plus runtime devices added via
 * the API (persisted in <data-dir>/devices.json). */
#include "garmon.h"

#include <string.h>

static GHashTable *devices;  /* name -> Device* */

static char *registry_path(void)
{
    return g_build_filename(cfg->data_dir, "devices.json", NULL);
}

static void persist(void)
{
    g_autoptr(JsonBuilder) b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "devices");
    json_builder_begin_array(b);
    GList *list = devmgr_devices();
    for (GList *l = list; l; l = l->next) {
        const DeviceSpec *s = device_spec(l->data);
        if (s->origin != DEV_ORIGIN_RUNTIME)
            continue;
        json_builder_begin_object(b);
        json_builder_set_member_name(b, "name");
        json_builder_add_string_value(b, s->name);
        json_builder_set_member_name(b, "host");
        json_builder_add_string_value(b, s->host);
        json_builder_set_member_name(b, "port");
        json_builder_add_int_value(b, s->port);
        json_builder_set_member_name(b, "target_match");
        json_builder_add_string_value(b, s->target_match ? s->target_match : "");
        json_builder_set_member_name(b, "enabled");
        json_builder_add_boolean_value(b, s->enabled);
        json_builder_end_object(b);
    }
    g_list_free(list);
    json_builder_end_array(b);
    json_builder_end_object(b);
    g_autoptr(JsonNode) root = json_builder_get_root(b);
    g_autoptr(JsonGenerator) gen = json_generator_new();
    json_generator_set_pretty(gen, TRUE);
    json_generator_set_root(gen, root);
    g_autofree char *text = json_generator_to_data(gen, NULL);
    g_autofree char *path = registry_path();
    g_autoptr(GError) err = NULL;
    if (!g_file_set_contents(path, text, -1, &err))
        g_warning("saving %s: %s", path, err->message);
}

static Device *add_device(const DeviceSpec *spec)
{
    Device *d = device_new(spec);
    g_hash_table_insert(devices, g_strdup(spec->name), d);
    g_message("[%s] monitoring %s:%u (%s)%s", spec->name, spec->host, spec->port, device_origin_str(spec->origin),
              spec->enabled ? "" : " [disabled]");
    device_start(d);
    web_schedule_status();
    return d;
}

void devmgr_init(void)
{
    devices = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)device_free);
}

void devmgr_shutdown(void)
{
    GList *list = devmgr_devices();
    for (GList *l = list; l; l = l->next)
        device_shutdown(l->data, "shutdown");
    g_list_free(list);
    g_clear_pointer(&devices, g_hash_table_unref);
}

static gboolean spec_from_json(JsonObject *o, DeviceSpec *s, GError **error)
{
    memset(s, 0, sizeof *s);
    const char *host = jobj_str(o, "host");
    if (!host || !*host) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "'host' is required");
        return FALSE;
    }
    /* accept "host:port" in host for convenience */
    g_autofree char *arg = NULL;
    const char *name = jobj_str(o, "name");
    arg = name && *name ? g_strdup_printf("%s=%s", name, host) : g_strdup(host);
    if (!config_parse_device_arg(arg, s, error))
        return FALSE;
    double port = jobj_num(o, "port", 0);
    if (port > 0 && port < 65536)
        s->port = (guint16)port;
    s->target_match = g_strdup(jobj_str(o, "target_match"));
    s->enabled = jobj_bool(o, "enabled", TRUE);
    s->start_paused = jobj_bool(o, "paused", FALSE);
    s->origin = DEV_ORIGIN_RUNTIME;
    return TRUE;
}

gboolean devmgr_load(GError **error)
{
    g_autoptr(GPtrArray) specs = config_load_device_specs(error);
    if (!specs)
        return FALSE;
    for (guint i = 0; i < specs->len; i++)
        add_device(specs->pdata[i]);

    g_autofree char *path = registry_path();
    g_autofree char *text = NULL;
    if (g_file_get_contents(path, &text, NULL, NULL)) {
        g_autoptr(GError) err = NULL;
        g_autoptr(JsonNode) root = json_parse_string(text, -1, &err);
        JsonArray *arr = root && JSON_NODE_HOLDS_OBJECT(root) ? jobj_arr(json_node_get_object(root), "devices") : NULL;
        if (!arr)
            g_warning("%s: unreadable, ignoring (%s)", path, err ? err->message : "no 'devices' array");
        for (guint i = 0; arr && i < json_array_get_length(arr); i++) {
            JsonObject *o = json_array_get_object_element(arr, i);
            DeviceSpec s;
            g_autoptr(GError) e2 = NULL;
            if (!o || !spec_from_json(o, &s, &e2)) {
                g_warning("%s: skipping entry %u: %s", path, i, e2 ? e2->message : "not an object");
                continue;
            }
            s.start_paused = cfg->start_paused;
            if (g_hash_table_contains(devices, s.name))
                g_warning("runtime device '%s' shadowed by a configured device of the same name", s.name);
            else
                add_device(&s);
            device_spec_clear(&s);
        }
    }
    if (g_hash_table_size(devices) == 0)
        g_message("no devices configured yet; add one with --device, the config file, or the web UI");
    return TRUE;
}

void devmgr_reload_config(void)
{
    g_autoptr(GError) err = NULL;
    g_autoptr(GPtrArray) specs = config_load_device_specs(&err);
    if (!specs) {
        g_warning("reload failed: %s", err->message);
        return;
    }
    g_message("reloading configuration");
    GHashTable *want = g_hash_table_new(g_str_hash, g_str_equal);
    for (guint i = 0; i < specs->len; i++) {
        DeviceSpec *s = specs->pdata[i];
        g_hash_table_insert(want, s->name, s);
        Device *d = g_hash_table_lookup(devices, s->name);
        if (!d) {
            add_device(s);
        } else if (device_spec(d)->origin == DEV_ORIGIN_RUNTIME) {
            g_warning("config device '%s' conflicts with a runtime device; keeping the runtime one", s->name);
        } else {
            device_set_spec(d, s);
        }
    }
    GList *list = devmgr_devices();
    for (GList *l = list; l; l = l->next) {
        const DeviceSpec *s = device_spec(l->data);
        if (s->origin != DEV_ORIGIN_RUNTIME && !g_hash_table_contains(want, s->name)) {
            g_message("[%s] removed from configuration", s->name);
            g_hash_table_remove(devices, s->name);
        }
    }
    g_list_free(list);
    g_hash_table_unref(want);
    web_schedule_status();
}

static gint cmp_dev(gconstpointer a, gconstpointer b)
{
    return g_strcmp0(device_name((Device *)a), device_name((Device *)b));
}

GList *devmgr_devices(void)
{
    return devices ? g_list_sort(g_hash_table_get_values(devices), cmp_dev) : NULL;
}

Device *devmgr_get(const char *name)
{
    return name ? g_hash_table_lookup(devices, name) : NULL;
}

Device *devmgr_add_runtime(const DeviceSpec *spec, GError **error)
{
    if (!device_name_valid(spec->name)) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "invalid device name");
        return NULL;
    }
    if (g_hash_table_contains(devices, spec->name)) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_EXISTS, "device '%s' already exists", spec->name);
        return NULL;
    }
    DeviceSpec s = *spec;
    s.origin = DEV_ORIGIN_RUNTIME;
    Device *d = add_device(&s);
    persist();
    return d;
}

gboolean devmgr_update_runtime(const char *name, JsonObject *patch, GError **error)
{
    Device *d = devmgr_get(name);
    if (!d) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "no device '%s'", name);
        return FALSE;
    }
    const DeviceSpec *cur = device_spec(d);
    if (cur->origin != DEV_ORIGIN_RUNTIME) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                    "device '%s' is defined by the %s; edit it there", name,
                    cur->origin == DEV_ORIGIN_CLI ? "command line" : "config file");
        return FALSE;
    }
    DeviceSpec s = *cur;
    s.name = g_strdup(cur->name);
    s.host = g_strdup(cur->host);
    s.target_match = g_strdup(cur->target_match);
    const char *host = jobj_str(patch, "host");
    if (host && *host) {
        DeviceSpec parsed;
        if (!config_parse_device_arg(host, &parsed, error)) {
            device_spec_clear(&s);
            return FALSE;
        }
        g_free(s.host);
        s.host = g_strdup(parsed.host);
        if (strchr(host, ':'))
            s.port = parsed.port;
        device_spec_clear(&parsed);
    }
    double port = jobj_num(patch, "port", 0);
    if (port > 0 && port < 65536)
        s.port = (guint16)port;
    if (json_object_has_member(patch, "target_match")) {
        g_free(s.target_match);
        s.target_match = g_strdup(jobj_str(patch, "target_match"));
    }
    s.enabled = jobj_bool(patch, "enabled", s.enabled);
    device_set_spec(d, &s);
    device_spec_clear(&s);
    persist();
    web_schedule_status();
    return TRUE;
}

gboolean devmgr_remove(const char *name, GError **error)
{
    Device *d = devmgr_get(name);
    if (!d) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "no device '%s'", name);
        return FALSE;
    }
    if (device_spec(d)->origin != DEV_ORIGIN_RUNTIME) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                    "device '%s' is defined by the %s; remove it there (or pause it)", name,
                    device_spec(d)->origin == DEV_ORIGIN_CLI ? "command line" : "config file");
        return FALSE;
    }
    g_message("[%s] removed", name);
    g_hash_table_remove(devices, name);
    persist();
    web_schedule_status();
    return TRUE;
}

void devmgr_toggle_pause_all(void)
{
    GList *list = devmgr_devices();
    gboolean any_running = FALSE;
    for (GList *l = list; l; l = l->next)
        if (!device_is_paused(l->data))
            any_running = TRUE;
    for (GList *l = list; l; l = l->next) {
        if (any_running)
            device_pause(l->data);
        else
            device_resume(l->data);
    }
    g_list_free(list);
}

/* API helper used by web.c to construct a spec from a JSON body */
gboolean devmgr_spec_from_json(JsonObject *o, DeviceSpec *s, GError **error)
{
    return spec_from_json(o, s, error);
}

JsonNode *devmgr_status_json(void)
{
    g_autoptr(JsonBuilder) b = json_builder_new();
    json_builder_begin_object(b);
    json_builder_set_member_name(b, "type");
    json_builder_add_string_value(b, "status");
    json_builder_set_member_name(b, "time");
    json_builder_add_double_value(b, now_wall());
    json_builder_set_member_name(b, "version");
    json_builder_add_string_value(b, GARMON_VERSION);
    json_builder_set_member_name(b, "devices");
    json_builder_begin_array(b);
    GList *list = devmgr_devices();
    for (GList *l = list; l; l = l->next)
        json_builder_add_value(b, device_status_json(l->data));
    g_list_free(list);
    json_builder_end_array(b);
    json_builder_end_object(b);
    return json_builder_get_root(b);
}
