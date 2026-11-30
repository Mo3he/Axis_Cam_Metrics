/*
 * JSON and Prometheus rendering for the metric endpoints. Hand-rolled because
 * the response shapes are small and fixed.
 */

#include "api.h"

#include <axsdk/axparameter.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define MAX_SERIES_POINTS 4000

void api_append_json_escaped(GString *out, const char *value) {
    for (const char *c = value ? value : ""; *c; c++) {
        switch (*c) {
        case '"':  g_string_append(out, "\\\""); break;
        case '\\': g_string_append(out, "\\\\"); break;
        case '\n': g_string_append(out, "\\n"); break;
        case '\r': g_string_append(out, "\\r"); break;
        case '\t': g_string_append(out, "\\t"); break;
        default:
            if ((unsigned char)*c < 0x20)
                g_string_append_printf(out, "\\u%04x", (unsigned char)*c);
            else
                g_string_append_c(out, *c);
        }
    }
}

static void append_kv(GString *out, const char *key, const char *value, gboolean comma) {
    if (comma)
        g_string_append_c(out, ',');
    g_string_append_c(out, '"');
    api_append_json_escaped(out, key);
    g_string_append(out, "\":\"");
    api_append_json_escaped(out, value);
    g_string_append_c(out, '"');
}

/* JSON has no NaN, so unavailable readings become null. */
void api_append_json_number(GString *out, double value) {
    if (isnan(value) || isinf(value)) {
        g_string_append(out, "null");
        return;
    }
    char buf[G_ASCII_DTOSTR_BUF_SIZE];
    /* 7 digits is about all a float32 carries, and byte counts need them all. */
    g_ascii_formatd(buf, sizeof(buf), "%.7g", value);
    g_string_append(out, buf);
}

static gchar *take(GString *out) {
    /* g_string_free(out, FALSE) inlines to g_string_free_and_steal() on newer
     * headers and breaks on AXIS OS 11.x runtimes; copy the buffer instead. */
    gchar *result = g_strdup(out->str);
    g_string_free(out, TRUE);
    return result;
}

/* ------------------------------------------------------------ device info */

static void read_param(AXParameter *handle, const char *name, char *out, gsize len) {
    GError *error = NULL;
    gchar *value = NULL;
    out[0] = '\0';
    if (ax_parameter_get(handle, name, &value, &error) && value) {
        g_strlcpy(out, g_strstrip(value), len);
        g_free(value);
    }
    g_clear_error(&error);
}

/* Reads through parhand rather than VAPIX: param.cgi is gone on OS 13 recorders. */
void api_read_device_info(DeviceInfo *info, void *parameter_handle) {
    AXParameter *handle = parameter_handle;
    memset(info, 0, sizeof(*info));

    if (handle) {
        read_param(handle, "root.Brand.ProdShortName", info->model, sizeof(info->model));
        read_param(handle, "root.Brand.ProdFullName", info->product, sizeof(info->product));
        read_param(handle, "root.Brand.ProdType", info->type, sizeof(info->type));
        read_param(handle, "root.Properties.System.SerialNumber", info->serial, sizeof(info->serial));
        read_param(handle, "root.Properties.System.Soc", info->soc, sizeof(info->soc));
        read_param(handle, "root.Properties.System.Architecture", info->arch, sizeof(info->arch));
        read_param(handle, "root.Properties.Firmware.Version", info->firmware, sizeof(info->firmware));
    }

    gchar *hostname = NULL;
    if (g_file_get_contents("/etc/hostname", &hostname, NULL, NULL)) {
        g_strlcpy(info->hostname, g_strstrip(hostname), sizeof(info->hostname));
        g_free(hostname);
    }
    if (!info->firmware[0]) {
        gchar *release = NULL;
        if (g_file_get_contents("/etc/os-release", &release, NULL, NULL)) {
            const char *v = strstr(release, "VERSION_ID=");
            if (v)
                sscanf(v + 11, "%31s", info->firmware);
            g_free(release);
        }
    }
}

/* ------------------------------------------------------------- endpoints */

gchar *api_meta_json(const Api *api) {
    GString *out = g_string_new("{\"app\":{");
    append_kv(out, "name", "Metrics", FALSE);
    append_kv(out, "version", api->app_version, TRUE);
    g_string_append(out, "},\"device\":{");
    append_kv(out, "model", api->device.model, FALSE);
    append_kv(out, "product", api->device.product, TRUE);
    append_kv(out, "type", api->device.type, TRUE);
    append_kv(out, "serial", api->device.serial, TRUE);
    append_kv(out, "soc", api->device.soc, TRUE);
    append_kv(out, "architecture", api->device.arch, TRUE);
    append_kv(out, "firmware", api->device.firmware, TRUE);
    append_kv(out, "hostname", api->device.hostname, TRUE);

    g_string_append(out, "},\"store\":{");
    g_string_append_printf(out, "\"persisted\":%s,", api->persist_path ? "true" : "false");
    append_kv(out, "persistPath", api->persist_path ? api->persist_path : "", FALSE);
    g_string_append(out, ",\"tiers\":[");
    for (guint i = 0; i < STORE_TIERS; i++) {
        const StoreTier *tier = &api->store->tiers[i];
        g_string_append_printf(out,
                               "%s{\"interval\":%u,\"capacity\":%u,\"span\":%u,\"points\":%u,"
                               "\"persisted\":%s}",
                               i ? "," : "", tier->interval_s, tier->capacity,
                               store_tier_span_s(api->store, i), tier->count,
                               api->persist_path ? "true" : "false");
    }
    g_string_append_printf(out,
                           "],\"bytes\":%zu},\"windows\":[300,900,1800,3600,21600,86400,604800,2592000],",
                           store_bytes(api->store));

    g_string_append(out, "\"metrics\":[");
    for (guint i = 0; i < api->registry->count; i++) {
        const MetricDef *def = &api->registry->defs[i];
        g_string_append(out, i ? ",{" : "{");
        append_kv(out, "id", def->id, FALSE);
        append_kv(out, "label", def->label, TRUE);
        append_kv(out, "unit", def->unit, TRUE);
        append_kv(out, "group", def->group, TRUE);
        g_string_append_printf(out, ",\"display\":%s,\"transmit\":%s",
                               selection_enabled(api->selection, SELECT_DISPLAY, def->id) ? "true" : "false",
                               selection_enabled(api->selection, SELECT_TRANSMIT, def->id) ? "true" : "false");
        g_string_append_c(out, '}');
    }
    g_string_append(out, "]}");
    return take(out);
}

static void append_values_object(const Api *api, GString *out, const float *values) {
    g_string_append_c(out, '{');
    gboolean first = TRUE;
    for (guint i = 0; i < api->registry->count; i++) {
        if (isnan(values[i]))
            continue; /* Omit rather than emit null: the current view wants facts. */
        if (!first)
            g_string_append_c(out, ',');
        first = FALSE;
        g_string_append_c(out, '"');
        api_append_json_escaped(out, api->registry->defs[i].id);
        g_string_append(out, "\":");
        api_append_json_number(out, values[i]);
    }
    g_string_append_c(out, '}');
}

gchar *api_current_json(const Api *api) {
    float *values = g_new(float, api->registry->count);
    gint64 timestamp = 0;

    if (!store_latest(api->store, values, &timestamp)) {
        g_free(values);
        return g_strdup("{\"timestamp\":0,\"values\":{}}");
    }

    GString *out = g_string_new(NULL);
    g_string_append_printf(out, "{\"timestamp\":%" G_GINT64_FORMAT ",\"values\":", timestamp);
    append_values_object(api, out, values);
    g_string_append_c(out, '}');

    g_free(values);
    return take(out);
}

gchar *api_current_values_json(const Api *api) {
    float *values = g_new(float, api->registry->count);
    if (!store_latest(api->store, values, NULL)) {
        g_free(values);
        return g_strdup("{}");
    }

    GString *out = g_string_new("{");
    gboolean first = TRUE;
    for (guint i = 0; i < api->registry->count; i++) {
        const char *id = api->registry->defs[i].id;
        if (isnan(values[i]) || !selection_enabled(api->selection, SELECT_TRANSMIT, id))
            continue;
        if (!first)
            g_string_append_c(out, ',');
        first = FALSE;
        g_string_append_c(out, '"');
        api_append_json_escaped(out, id);
        g_string_append(out, "\":");
        api_append_json_number(out, values[i]);
    }
    g_string_append_c(out, '}');

    g_free(values);
    return take(out);
}

static gchar *url_decode(const char *value, gsize length) {
    GString *out = g_string_sized_new(length);

    for (gsize i = 0; i < length; i++) {
        if (value[i] == '+') {
            g_string_append_c(out, ' ');
        } else if (value[i] == '%' && i + 2 < length && g_ascii_isxdigit(value[i + 1]) &&
                   g_ascii_isxdigit(value[i + 2])) {
            g_string_append_c(out, (gchar)(g_ascii_xdigit_value(value[i + 1]) * 16 +
                                           g_ascii_xdigit_value(value[i + 2])));
            i += 2;
        } else {
            g_string_append_c(out, value[i]);
        }
    }
    return take(out);
}

gchar *api_query_param(const char *query, const char *name) {
    if (!query)
        return NULL;
    const char *cursor = strchr(query, '?');
    cursor = cursor ? cursor + 1 : query;

    gsize name_len = strlen(name);
    while (*cursor) {
        const char *end = strchr(cursor, '&');
        gsize len = end ? (gsize)(end - cursor) : strlen(cursor);
        if (len > name_len && strncmp(cursor, name, name_len) == 0 && cursor[name_len] == '=')
            return url_decode(cursor + name_len + 1, len - name_len - 1);
        if (!end)
            break;
        cursor = end + 1;
    }
    return NULL;
}

gchar *api_series_json(const Api *api, const char *query) {
    gchar *window_arg = api_query_param(query, "window");
    gchar *metrics_arg = api_query_param(query, "metrics");

    guint window = window_arg ? (guint)g_ascii_strtoull(window_arg, NULL, 10) : 1800;
    if (window == 0)
        window = 1800;
    g_free(window_arg);

    guint tier_index = store_tier_for_window(api->store, window);
    gint64 since = (gint64)time(NULL) - window;

    gchar **wanted = metrics_arg ? g_strsplit(metrics_arg, ",", -1) : NULL;
    g_free(metrics_arg);

    gint64 *timestamps = g_new(gint64, MAX_SERIES_POINTS);
    float *values = g_new(float, MAX_SERIES_POINTS);

    GString *out = g_string_new(NULL);
    g_string_append_printf(out,
                           "{\"window\":%u,\"tier\":%u,\"interval\":%u,\"series\":{",
                           window, tier_index, api->store->tiers[tier_index].interval_s);

    gboolean first = TRUE;
    gint64 *shared_timestamps = NULL;
    guint shared_count = 0;

    for (guint i = 0; i < api->registry->count; i++) {
        const char *id = api->registry->defs[i].id;
        if (wanted) {
            gboolean match = FALSE;
            for (gchar **w = wanted; *w; w++) {
                if (strcmp(*w, id) == 0)
                    match = TRUE;
            }
            if (!match)
                continue;
        }

        guint n = store_series(api->store, tier_index, i, since, timestamps, values, MAX_SERIES_POINTS);

        /* Every metric shares one sample clock, so timestamps are emitted once. */
        if (!shared_timestamps && n > 0) {
            shared_timestamps = store_memdup(timestamps, n * sizeof(gint64));
            shared_count = n;
        }

        if (!first)
            g_string_append_c(out, ',');
        first = FALSE;
        g_string_append_c(out, '"');
        api_append_json_escaped(out, id);
        g_string_append(out, "\":[");
        for (guint p = 0; p < n; p++) {
            if (p)
                g_string_append_c(out, ',');
            api_append_json_number(out, values[p]);
        }
        g_string_append_c(out, ']');
    }

    g_string_append(out, "},\"timestamps\":[");
    for (guint p = 0; p < shared_count; p++)
        g_string_append_printf(out, "%s%" G_GINT64_FORMAT, p ? "," : "", shared_timestamps[p]);
    g_string_append(out, "]}");

    g_free(shared_timestamps);
    g_free(timestamps);
    g_free(values);
    if (wanted)
        g_strfreev(wanted);
    return take(out);
}

gchar *api_health_json(const Api *api) {
    GString *out = g_string_new(NULL);
    g_string_append_printf(out,
                           "{\"ok\":true,\"metrics\":%u,\"uptime\":%" G_GINT64_FORMAT
                           ",\"samples\":%u,\"bytes\":%zu,\"persisted\":%s,\"mqtt\":\"%s\""
                           ",\"influx\":\"%s\"}",
                           api->registry->count, (gint64)time(NULL) - api->started,
                           api->store->tiers[0].count, store_bytes(api->store),
                           api->persist_path ? "true" : "false",
                           api->mqtt_status[0] ? api->mqtt_status : "disabled",
                           api->influx_status[0] ? api->influx_status : "disabled");
    return take(out);
}

/* ---------------------------------------------------------- prometheus */

/* Label values escape backslash, quote and newline; HELP text escapes only
 * backslash and newline. */
static void append_prometheus_escaped(GString *out, const char *value, gboolean label) {
    for (const char *c = value ? value : ""; *c; c++) {
        if (*c == '\\')
            g_string_append(out, "\\\\");
        else if (*c == '\n')
            g_string_append(out, "\\n");
        else if (*c == '"' && label)
            g_string_append(out, "\\\"");
        else
            g_string_append_c(out, *c);
    }
}

/* Maps a unit to the suffix Prometheus convention expects. */
static const char *unit_suffix(const char *unit) {
    if (strcmp(unit, "%") == 0) return "_percent";
    if (strcmp(unit, "B") == 0) return "_bytes";
    if (strcmp(unit, "B/s") == 0) return "_bytes_per_second";
    if (strcmp(unit, "C") == 0) return "_celsius";
    if (strcmp(unit, "MHz") == 0) return "_megahertz";
    if (strcmp(unit, "Mb/s") == 0) return "_megabits_per_second";
    if (strcmp(unit, "s") == 0) return "_seconds";
    if (strcmp(unit, "/s") == 0) return "_per_second";
    return "";
}

/* Per-device ids like net.eth0.rx_bps become one metric name with a label, so
 * they aggregate in PromQL. */
static const char *label_key_for(const char *group_prefix) {
    if (strcmp(group_prefix, "net") == 0) return "interface";
    if (strcmp(group_prefix, "disk") == 0) return "device";
    if (strcmp(group_prefix, "fs") == 0) return "filesystem";
    if (strcmp(group_prefix, "cpu") == 0) return "core";
    return "instance";
}

static void prometheus_name(const MetricDef *def,
                            char *name,
                            gsize name_len,
                            char *label_key,
                            gsize label_key_len,
                            char *label_value,
                            gsize label_value_len) {
    label_key[0] = '\0';
    label_value[0] = '\0';
    gchar **parts = g_strsplit(def->id, ".", -1);
    guint n = g_strv_length(parts);

    if (n == 3) {
        const char *prefix = parts[0];
        const char *device = parts[1];
        const char *leaf = parts[2];
        g_strlcpy(label_key, label_key_for(prefix), label_key_len);
        /* cpu.core0.usage must not collide with the aggregate cpu.usage. */
        if (strcmp(prefix, "cpu") == 0 && g_str_has_prefix(device, "core")) {
            g_snprintf(name, name_len, "axis_cpu_core_%s%s", leaf, unit_suffix(def->unit));
            g_strlcpy(label_value, device + strlen("core"), label_value_len);
        } else {
            g_snprintf(name, name_len, "axis_%s_%s%s", prefix, leaf, unit_suffix(def->unit));
            g_strlcpy(label_value, device, label_value_len);
        }
    } else {
        gchar *flat = g_strjoinv("_", parts);
        g_snprintf(name, name_len, "axis_%s%s", flat, unit_suffix(def->unit));
        g_free(flat);
    }

    g_strfreev(parts);
}

gchar *api_prometheus_text(const Api *api) {
    float *values = g_new(float, api->registry->count);
    gint64 timestamp = 0;
    GString *out = g_string_new(NULL);

    if (!store_latest(api->store, values, &timestamp)) {
        g_free(values);
        return take(out);
    }

    g_string_append(out, "# HELP axis_device_info Device identity, always 1.\n"
                         "# TYPE axis_device_info gauge\n"
                         "axis_device_info{model=\"");
    append_prometheus_escaped(out, api->device.model, TRUE);
    g_string_append(out, "\",serial=\"");
    append_prometheus_escaped(out, api->device.serial, TRUE);
    g_string_append(out, "\",firmware=\"");
    append_prometheus_escaped(out, api->device.firmware, TRUE);
    g_string_append(out, "\"} 1\n");

    /* HELP/TYPE must appear once per name, and several ids share a name. */
    GHashTable *declared = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

    for (guint i = 0; i < api->registry->count; i++) {
        if (isnan(values[i]))
            continue;

        const MetricDef *def = &api->registry->defs[i];
        char name[160];
        char label_key[32];
        char label_value[96];
        prometheus_name(def, name, sizeof(name), label_key, sizeof(label_key), label_value,
                        sizeof(label_value));

        if (!g_hash_table_contains(declared, name)) {
            g_hash_table_add(declared, g_strdup(name));
            g_string_append_printf(out, "# HELP %s ", name);
            append_prometheus_escaped(out, def->label, FALSE);
            g_string_append_printf(out, "\n# TYPE %s gauge\n", name);
        }

        char buf[G_ASCII_DTOSTR_BUF_SIZE];
        g_ascii_formatd(buf, sizeof(buf), "%.7g", values[i]);
        if (label_value[0]) {
            g_string_append_printf(out, "%s{%s=\"", name, label_key);
            append_prometheus_escaped(out, label_value, TRUE);
            g_string_append_printf(out, "\"} %s\n", buf);
        } else {
            g_string_append_printf(out, "%s %s\n", name, buf);
        }
    }

    g_hash_table_destroy(declared);
    g_free(values);
    return take(out);
}
