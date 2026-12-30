/*
 * Metrics Dashboard ACAP entry binary.
 *
 * Serves the full API on 127.0.0.1:2207 (proxied as /local/Metrics/api, admin)
 * and a read-only copy on 127.0.0.1:2209 (/local/Metrics/data, viewer). Ports
 * must be unique across ACAPs; see PARAM_CGI_FALLBACK.md for the registry.
 */

#include <axsdk/axparameter.h>
#include <gio/gio.h>
#include <glib-unix.h>
#include <glib/gstdio.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include "api.h"
#include "alerts.h"
#include "camera_ca.h"
#include "collect.h"
#include "influx.h"
#include "metrics.h"
#include "mqtt.h"
#include "param_lines.h"
#include "persist.h"
#include "storage.h"
#include "procs.h"
#include "selection.h"
#include "store.h"
#include "vapix.h"

#define APP_NAME           "Metrics"
/* Supplied by the Makefile from manifest.json. */
#ifndef APP_VERSION
#define APP_VERSION        "0.0.0-dev"
#endif
#define SETTINGS_HTTP_PORT 2207
/* Target of the viewer-level proxy. The proxy does not tell the app who is
 * asking, so the port itself is what makes these requests read-only. */
#define VIEWER_HTTP_PORT   2209
#define MAX_REQUEST        16384
/* The reverse proxy sends a whole request at once; this only bounds a stuck client. */
#define HTTP_READ_TIMEOUT_S 5
/* A series request names every metric it wants, so paths get long. */
#define MAX_PATH_LENGTH    8192

typedef struct {
    const char *name;
    const char *fallback;
    gboolean secret;
    char *value;
} Parameter;

/* Must stay in sync with paramConfig in manifest.json. */
static Parameter parameters[] = {
    {"SampleInterval", "1", FALSE, NULL},
    {"MqttEnabled", "no", FALSE, NULL},
    {"MqttHost", "", FALSE, NULL},
    {"MqttPort", "1883", FALSE, NULL},
    {"MqttTls", "no", FALSE, NULL},
    {"MqttTlsAllowUntrusted", "no", FALSE, NULL},
    {"MqttUsername", "", FALSE, NULL},
    {"MqttPassword", "", TRUE, NULL},
    {"MqttTopicPrefix", "", FALSE, NULL},
    {"MqttInterval", "30", FALSE, NULL},
    {"MqttDiscovery", "yes", FALSE, NULL},
    {"MqttDiscoveryAll", "no", FALSE, NULL},
    {"InfluxEnabled", "no", FALSE, NULL},
    {"InfluxVersion", "v2", FALSE, NULL},
    {"InfluxUrl", "", FALSE, NULL},
    {"InfluxTlsAllowUntrusted", "no", FALSE, NULL},
    {"InfluxDatabase", "", FALSE, NULL},
    {"InfluxOrg", "", FALSE, NULL},
    {"InfluxToken", "", TRUE, NULL},
    {"InfluxUsername", "", FALSE, NULL},
    {"InfluxPassword", "", TRUE, NULL},
    {"InfluxMeasurement", "axis_metrics", FALSE, NULL},
    {"InfluxInterval", "30", FALSE, NULL},
};

static AXParameter *parameter_handle;
static GMainLoop *main_loop;

static void sse_broadcast(void);

static MetricRegistry registry;
static Collector *collector;
static Store *store;
static Persist *persists[STORE_TIERS];
static Mqtt *mqtt;
static Influx *influx;
static Procs *procs;
static Alerts *alerts;
static Api api;
static float *sample_buffer;
static guint sample_timer;
static guint sample_interval_s;

static Parameter *find_parameter(const char *name) {
    for (gsize i = 0; i < G_N_ELEMENTS(parameters); i++) {
        if (g_strcmp0(parameters[i].name, name) == 0)
            return &parameters[i];
    }
    return NULL;
}

/* Parameter callbacks report a qualified name such as root.Metrics.SampleInterval. */
static Parameter *find_parameter_suffix(const char *qualified_name) {
    const char *last = strrchr(qualified_name, '.');
    return find_parameter(last ? last + 1 : qualified_name);
}

static const char *parameter_value(const char *name) {
    Parameter *parameter = find_parameter(name);
    if (!parameter)
        return "";
    return parameter->value ? parameter->value : parameter->fallback;
}

static void load_parameter(Parameter *parameter) {
    GError *error = NULL;
    gchar *value = NULL;

    if (ax_parameter_get(parameter_handle, parameter->name, &value, &error)) {
        g_free(parameter->value);
        parameter->value = g_strdup(value ? value : "");
        g_free(value);
    } else {
        syslog(LOG_WARNING, "read parameter %s failed: %s", parameter->name,
               error ? error->message : "unknown error");
        if (!parameter->value)
            parameter->value = g_strdup(parameter->fallback);
    }
    g_clear_error(&error);
}

/* ----------------------------------------------------------------- sampler */

static void on_tier_sample(const float *values, gint64 timestamp, gpointer user_data) {
    persist_append(persists[GPOINTER_TO_UINT(user_data)], values, timestamp);
}

/* Alerts already reach the device event system; this mirrors them to MQTT so a
 * broker-side consumer does not have to poll. */
static void on_alert_changed(const AlertRule *rule, AlertChange change, gpointer user_data) {
    (void)user_data;
    if (change == ALERT_REMOVED)
        mqtt_remove_alert(mqtt, rule->id);
    else
        mqtt_publish_alert(mqtt, rule->id, rule->name, rule->metric, rule->last_value,
                           change == ALERT_FIRING);
}

/* Storage can mount long after boot (over an hour on a recorder) or be inserted
 * later, so opening it is retried. */
#define PERSIST_RETRY_S 30

/* One file per tier. The coarse tier keeps the original name so an existing
 * recording survives the upgrade that added the other two. */
G_STATIC_ASSERT(STORE_TIERS == 3);
static const char *PERSIST_FILES[STORE_TIERS] = {"history-fine.bin", "history-medium.bin",
                                                "history.bin"};

static guint persist_retry_timer;

/* Opens a tier's file in the app's folder on the storage axstorage set up.
 * Earlier versions kept it in "Metrics" at the storage's root, so a file there
 * is moved over first. */
static Persist *open_tier(guint i) {
    const char *directory = storage_dir();
    if (!directory)
        return NULL;
    gchar *area = g_path_get_dirname(directory);
    gchar *legacy = g_build_filename(area, "root", APP_NAME, NULL);
    persist_adopt(legacy, directory, PERSIST_FILES[i]);
    g_free(legacy);
    g_free(area);
    return persist_open_in(&registry, &store->tiers[i], directory, PERSIST_FILES[i]);
}

static void rebuild_for_new_storage(void);
static void start_sampling(void);

static void close_persistence(void) {
    for (guint i = 0; i < STORE_TIERS; i++) {
        if (!persists[i])
            continue;
        store_set_tier_callback(store, i, NULL, NULL);
        persist_close(persists[i]);
        persists[i] = NULL;
    }
    api.persist_path = NULL;
}

static gboolean try_open_persistence(gpointer user_data) {
    (void)user_data;
    if (persists[STORE_TIERS - 1]) {
        persist_retry_timer = 0;
        return G_SOURCE_REMOVE;
    }

    /* Checked first: a new disk also needs a rebuild, and opening the history
     * only to close it again would rewrite its header. */
    if (collector_mounts_changed(collector)) {
        persist_retry_timer = 0;
        rebuild_for_new_storage();
        return G_SOURCE_REMOVE;
    }

    for (guint i = 0; i < STORE_TIERS; i++) {
        persists[i] = open_tier(i);
        if (!persists[i]) {
            close_persistence();
            return G_SOURCE_CONTINUE;
        }

        /* Replaying older samples on top of newer ones would put the tier out
         * of order, so saved history is only adopted by an empty tier. */
        if (store_tier_count(store, i) == 0)
            persist_load(persists[i], store, i);

        persist_sync(persists[i], store, i);
        store_set_tier_callback(store, i, on_tier_sample, GUINT_TO_POINTER(i));
    }

    api.persist_path = persist_path(persists[STORE_TIERS - 1]);
    persist_retry_timer = 0;
    return G_SOURCE_REMOVE;
}

/* The registry size is baked into the store and sample buffer, so a new mount
 * needs a full rebuild. History is reloaded from disk and remapped by id. */
static void rebuild_for_new_storage(void) {
    syslog(LOG_INFO, "storage changed, rediscovering metrics");

    close_persistence();
    alerts_free(alerts);
    store_free(store);
    collector_free(collector);
    metrics_registry_clear(&registry);
    g_free(sample_buffer);

    metrics_registry_init(&registry);
    collector = collector_new(&registry);
    sample_buffer = g_new0(float, registry.count);
    store = store_new(&registry, sample_interval_s);

    api.registry = &registry;
    api.store = store;
    api.persist_path = NULL;

    alerts = alerts_new(&api);
    alerts_set_notify(alerts, on_alert_changed, NULL);

    if (try_open_persistence(NULL) == G_SOURCE_CONTINUE && !persist_retry_timer)
        persist_retry_timer = g_timeout_add_seconds(PERSIST_RETRY_S, try_open_persistence, NULL);

    syslog(LOG_INFO, "now tracking %u metrics", registry.count);
}

/* The storage in use is going away (its files must be closed now), or one was
 * set up. */
static void on_storage_changed(gpointer user_data) {
    (void)user_data;
    close_persistence();
    if (persist_retry_timer) {
        g_source_remove(persist_retry_timer);
        persist_retry_timer = 0;
    }
    if (try_open_persistence(NULL) == G_SOURCE_CONTINUE)
        persist_retry_timer = g_timeout_add_seconds(PERSIST_RETRY_S, try_open_persistence, NULL);
    start_sampling();
}

static gboolean parameter_is_yes(const char *name) {
    return g_strcmp0(parameter_value(name), "yes") == 0;
}

/* Only while something connects with TLS: the list is not needed otherwise. */
static void update_camera_cas(void) {
    gboolean mqtt_tls = parameter_is_yes("MqttEnabled") && parameter_is_yes("MqttTls");
    const char *influx_url = parameter_value("InfluxUrl");
    gboolean influx_tls = parameter_is_yes("InfluxEnabled") && influx_url &&
                          g_ascii_strncasecmp(influx_url, "https://", strlen("https://")) == 0;
    gboolean failing = (mqtt_tls && strcmp(api.mqtt_status, "connected") != 0) ||
                       (influx_tls && strcmp(api.influx_status, "connected") != 0);
    camera_ca_tick(mqtt_tls || influx_tls, failing);
}

static gboolean on_sample_tick(gpointer user_data) {
    (void)user_data;
    collector_sample(collector, sample_buffer);
    store_push(store, sample_buffer, (gint64)time(NULL));
    alerts_evaluate(alerts, sample_buffer);
    sse_broadcast();
    mqtt_tick(mqtt);
    influx_tick(influx);
    procs_tick(procs);
    g_strlcpy(api.mqtt_status, mqtt_state(mqtt), sizeof(api.mqtt_status));
    influx_state(influx, api.influx_status, sizeof(api.influx_status));
    update_camera_cas();
    return G_SOURCE_CONTINUE;
}

static void apply_mqtt_settings(void) {
    MqttConfig config;
    memset(&config, 0, sizeof(config));

    config.enabled = parameter_is_yes("MqttEnabled");
    config.tls = parameter_is_yes("MqttTls");
    config.allow_untrusted = parameter_is_yes("MqttTlsAllowUntrusted");
    config.discovery = parameter_is_yes("MqttDiscovery");
    config.discovery_all = parameter_is_yes("MqttDiscoveryAll");
    g_strlcpy(config.host, parameter_value("MqttHost"), sizeof(config.host));
    g_strlcpy(config.username, parameter_value("MqttUsername"), sizeof(config.username));
    g_strlcpy(config.password, parameter_value("MqttPassword"), sizeof(config.password));

    config.port = (guint)g_ascii_strtoull(parameter_value("MqttPort"), NULL, 10);
    if (config.port == 0 || config.port > 65535)
        config.port = config.tls ? 8883 : 1883;

    config.interval_s = (guint)g_ascii_strtoull(parameter_value("MqttInterval"), NULL, 10);
    config.interval_s = CLAMP(config.interval_s, 1, 3600);

    /* Default to the same shape as the device's own MQTT client so topics look
     * familiar next to it. */
    const char *prefix = parameter_value("MqttTopicPrefix");
    if (prefix && *prefix)
        g_strlcpy(config.topic_prefix, prefix, sizeof(config.topic_prefix));
    else
        g_snprintf(config.topic_prefix, sizeof(config.topic_prefix), "axis/%s/metrics",
                   api.device.serial[0] ? api.device.serial : "device");

    if (config.enabled && config.tls)
        camera_ca_refresh();
    mqtt_apply(mqtt, &config);
}

static void apply_influx_settings(void) {
    InfluxConfig config;
    memset(&config, 0, sizeof(config));

    config.enabled = parameter_is_yes("InfluxEnabled");
    config.allow_untrusted = parameter_is_yes("InfluxTlsAllowUntrusted");
    config.version = g_strcmp0(parameter_value("InfluxVersion"), "v1") == 0 ? INFLUX_V1 : INFLUX_V2;
    g_strlcpy(config.url, parameter_value("InfluxUrl"), sizeof(config.url));
    g_strlcpy(config.database, parameter_value("InfluxDatabase"), sizeof(config.database));
    g_strlcpy(config.org, parameter_value("InfluxOrg"), sizeof(config.org));
    g_strlcpy(config.token, parameter_value("InfluxToken"), sizeof(config.token));
    g_strlcpy(config.username, parameter_value("InfluxUsername"), sizeof(config.username));
    g_strlcpy(config.password, parameter_value("InfluxPassword"), sizeof(config.password));

    const char *measurement = parameter_value("InfluxMeasurement");
    g_strlcpy(config.measurement, measurement && *measurement ? measurement : "axis_metrics",
              sizeof(config.measurement));

    config.interval_s = (guint)g_ascii_strtoull(parameter_value("InfluxInterval"), NULL, 10);
    config.interval_s = CLAMP(config.interval_s, 1, 3600);

    if (config.enabled && g_ascii_strncasecmp(config.url, "https://", strlen("https://")) == 0)
        camera_ca_refresh();
    influx_apply(influx, &config);
}

/* The fine tier's file records its interval and capacity, so it is rewritten
 * whenever the sample interval changes. */
static void reopen_fine_persistence(void) {
    if (!persists[0])
        return;

    store_set_tier_callback(store, 0, NULL, NULL);
    persist_close(persists[0]);
    persists[0] = open_tier(0);
    if (!persists[0])
        return;

    persist_sync(persists[0], store, 0);
    store_set_tier_callback(store, 0, on_tier_sample, GUINT_TO_POINTER(0));
}

/* Saved history only loads into an empty tier, so sampling waits until the
 * storage AXIS OS is setting up is ready (or STORAGE_WAIT_S has passed). */
#define STORAGE_WAIT_S 10
static gboolean sampling_started;
static guint storage_wait_timer;

static void restart_sampler(void) {
    if (!sampling_started)
        return;
    guint interval = (guint)g_ascii_strtoull(parameter_value("SampleInterval"), NULL, 10);
    interval = CLAMP(interval, 1, 10);
    if (interval == sample_interval_s && sample_timer)
        return;

    sample_interval_s = interval;
    if (store && store->tiers[0].interval_s != interval) {
        store_set_fine_interval(store, interval);
        reopen_fine_persistence();
    }
    if (sample_timer)
        g_source_remove(sample_timer);
    sample_timer = g_timeout_add_seconds(sample_interval_s, on_sample_tick, NULL);
    syslog(LOG_INFO, "sampling every %u s", sample_interval_s);
}

static void start_sampling(void) {
    if (sampling_started)
        return;
    sampling_started = TRUE;
    if (storage_wait_timer) {
        g_source_remove(storage_wait_timer);
        storage_wait_timer = 0;
    }
    restart_sampler();
    on_sample_tick(NULL); /* Seed the counters so the first tick yields real rates. */
}

static gboolean on_storage_wait_timeout(gpointer user_data) {
    (void)user_data;
    storage_wait_timer = 0;
    syslog(LOG_WARNING, "storage not ready after %u s, starting with what is ready", STORAGE_WAIT_S);
    storage_settle();
    on_storage_changed(NULL);
    return G_SOURCE_REMOVE;
}

static void on_parameter_changed(const gchar *name, const gchar *value, gpointer user_data) {
    (void)user_data;
    Parameter *parameter = find_parameter_suffix(name);
    if (!parameter || g_strcmp0(parameter->value, value) == 0)
        return;

    g_free(parameter->value);
    parameter->value = g_strdup(value ? value : "");
    syslog(LOG_INFO, "parameter %s changed", parameter->name);
    restart_sampler();
    apply_mqtt_settings();
    apply_influx_settings();
}

/* ---------------------------------------------------------------- settings */

/* Secrets are never returned; the UI only learns whether one is stored. */
static gchar *settings_json(void) {
    GString *out = g_string_new("{");

    for (gsize i = 0; i < G_N_ELEMENTS(parameters); i++) {
        const char *value = parameter_value(parameters[i].name);
        if (i)
            g_string_append_c(out, ',');
        g_string_append_c(out, '"');
        api_append_json_escaped(out, parameters[i].name);
        g_string_append(out, "\":\"");
        if (!parameters[i].secret)
            api_append_json_escaped(out, value);
        g_string_append_c(out, '"');
        if (parameters[i].secret) {
            g_string_append(out, ",\"");
            api_append_json_escaped(out, parameters[i].name);
            g_string_append_printf(out, "IsSet\":\"%s\"", *value ? "yes" : "no");
        }
    }

    g_string_append_c(out, '}');
    /* g_string_free(out, FALSE) inlines to g_string_free_and_steal() on newer
     * headers and breaks on AXIS OS 11.x runtimes; copy the buffer instead. */
    gchar *json = g_strdup(out->str);
    g_string_free(out, TRUE);
    return json;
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

    gchar *decoded = g_strdup(out->str);
    g_string_free(out, TRUE);
    return decoded;
}

/* Applies an application/x-www-form-urlencoded body, ignoring unknown keys.
 * Returns whether anything changed; *failed reports a rejected write. */
static gboolean apply_settings_body(const char *body, gboolean *failed) {
    gchar **pairs = g_strsplit(body ? body : "", "&", -1);
    gboolean changed = FALSE;
    *failed = FALSE;

    for (gchar **pair = pairs; *pair; pair++) {
        gchar *separator = strchr(*pair, '=');
        if (!separator)
            continue;

        gchar *name = url_decode(*pair, (gsize)(separator - *pair));
        gchar *value = url_decode(separator + 1, strlen(separator + 1));
        gchar *clean = param_lines_clean(value);
        if (clean) {
            g_free(value);
            value = clean;
        }
        Parameter *parameter = find_parameter(name);
        GError *error = NULL;

        if (!parameter) {
            syslog(LOG_WARNING, "rejected unknown parameter %s", name);
        } else if (g_strcmp0(parameter->value, value) == 0) {
            /* No change. */
        } else if (ax_parameter_set(parameter_handle, parameter->name, value, TRUE, &error)) {
            g_free(parameter->value);
            parameter->value = g_strdup(value);
            changed = TRUE;
        } else {
            syslog(LOG_ERR, "write parameter %s failed: %s", parameter->name,
                   error ? error->message : "unknown error");
            *failed = TRUE;
        }

        g_clear_error(&error);
        g_free(name);
        g_free(value);
    }

    g_strfreev(pairs);
    return changed;
}

/* ------------------------------------------------------------- http server */

static void send_response(GOutputStream *out, const char *status, const char *content_type, const char *body) {
    gchar *response = g_strdup_printf("HTTP/1.1 %s\r\n"
                                      "Content-Type: %s\r\n"
                                      "Content-Length: %zu\r\n"
                                      "Cache-Control: no-store\r\n"
                                      "X-Content-Type-Options: nosniff\r\n"
                                      "Connection: close\r\n"
                                      "\r\n"
                                      "%s",
                                      status, content_type, strlen(body), body);
    g_output_stream_write_all(out, response, strlen(response), NULL, NULL, NULL);
    g_free(response);
}

/* The reverse proxy may or may not strip the apiPath prefix, so routes are
 * matched on the trailing segment rather than the full path. */
static gboolean route_is(const char *path, const char *name) {
    const char *found = strstr(path, name);
    if (!found)
        return FALSE;
    char next = found[strlen(name)];
    return next == '\0' || next == '?' || next == '/';
}

static void send_json(GOutputStream *out, gchar *json) {
    send_response(out, "200 OK", "application/json", json);
    g_free(json);
}

/* ---------------------------------------------------------- event stream */

/* The listener is synchronous, so SSE sockets are non-blocking: a slow client
 * misses frames rather than stalling the sampler. A frame that only partly fit
 * is finished before the next one starts, so the stream is never torn. */
typedef struct {
    GSocketConnection *connection;
    GString *pending; /* Unsent tail of the current frame. */
    guint stalled;    /* Consecutive frames the client had no room for. */
} SseClient;

static GList *sse_clients;

/* A full buffer looks the same as a slow client, so a dead reader is dropped. */
#define SSE_MAX_STALLED 30

static void sse_drop(SseClient *client) {
    sse_clients = g_list_remove(sse_clients, client);
    g_io_stream_close(G_IO_STREAM(client->connection), NULL, NULL);
    g_object_unref(client->connection);
    g_string_free(client->pending, TRUE);
    g_free(client);
}

static void sse_add(GSocketConnection *connection) {
    GOutputStream *out = g_io_stream_get_output_stream(G_IO_STREAM(connection));
    static const char headers[] = "HTTP/1.1 200 OK\r\n"
                                  "Content-Type: text/event-stream\r\n"
                                  "Cache-Control: no-store\r\n"
                                  "X-Content-Type-Options: nosniff\r\n"
                                  "Connection: keep-alive\r\n\r\n";
    if (!g_output_stream_write_all(out, headers, sizeof(headers) - 1, NULL, NULL, NULL))
        return;

    GSocket *client_socket = g_socket_connection_get_socket(connection);
    g_socket_set_timeout(client_socket, 0);
    g_socket_set_blocking(client_socket, FALSE);

    SseClient *client = g_new0(SseClient, 1);
    client->connection = g_object_ref(connection);
    client->pending = g_string_new(NULL);
    sse_clients = g_list_prepend(sse_clients, client);
}

/* Writes as much of the pending frame as the socket takes. FALSE on a hard error. */
static gboolean sse_flush(SseClient *client) {
    GOutputStream *out = g_io_stream_get_output_stream(G_IO_STREAM(client->connection));

    while (client->pending->len) {
        GError *error = NULL;
        gssize written = g_output_stream_write(out, client->pending->str, client->pending->len, NULL, &error);
        if (written > 0) {
            g_string_erase(client->pending, 0, written);
            continue;
        }
        gboolean would_block = g_error_matches(error, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK);
        g_clear_error(&error);
        return would_block;
    }
    return TRUE;
}

static void sse_broadcast(void) {
    if (!sse_clients)
        return;

    gchar *json = api_current_json(&api);
    gchar *frame = g_strdup_printf("data: %s\n\n", json);
    gsize length = strlen(frame);
    g_free(json);

    for (GList *node = sse_clients; node;) {
        GList *next = node->next;
        SseClient *client = node->data;

        if (!sse_flush(client)) {
            sse_drop(client);
        } else if (client->pending->len) {
            if (++client->stalled >= SSE_MAX_STALLED)
                sse_drop(client);
        } else {
            client->stalled = 0;
            g_string_append_len(client->pending, frame, (gssize)length);
            if (!sse_flush(client))
                sse_drop(client);
        }

        node = next;
    }

    g_free(frame);
}

/* Returns TRUE when the connection must stay open, which only the event stream
 * needs. */
static gboolean handle_request(GSocketConnection *connection,
                              const char *method,
                              const char *path,
                              const char *body,
                              gboolean read_only) {
    GOutputStream *out = g_io_stream_get_output_stream(G_IO_STREAM(connection));
    gboolean is_get = strcmp(method, "GET") == 0;

    if (read_only && (!is_get || route_is(path, "settings"))) {
        send_response(out, "403 Forbidden", "application/json", "{\"error\":\"forbidden\"}");
    } else if (is_get && route_is(path, "settings")) {
        send_json(out, settings_json());
    } else if (strcmp(method, "POST") == 0 && route_is(path, "settings")) {
        gboolean failed = FALSE;
        gboolean changed = apply_settings_body(body, &failed);
        if (failed)
            send_response(out, "500 Internal Server Error", "application/json",
                          "{\"error\":\"one or more settings could not be saved\"}");
        else
            send_response(out, "200 OK", "application/json", "{\"status\":\"ok\"}");
        if (changed) {
            restart_sampler();
            apply_mqtt_settings();
            apply_influx_settings();
        }
    } else if (is_get && route_is(path, "meta")) {
        send_json(out, api_meta_json(&api));
    } else if (is_get && route_is(path, "current")) {
        send_json(out, api_current_json(&api));
    } else if (is_get && route_is(path, "series")) {
        send_json(out, api_series_json(&api, path));
    } else if (is_get && route_is(path, "health")) {
        send_json(out, api_health_json(&api));
    } else if (is_get && route_is(path, "prometheus")) {
        gchar *text = api_prometheus_text(&api);
        send_response(out, "200 OK", "text/plain; version=0.0.4; charset=utf-8", text);
        g_free(text);
    } else if (is_get && route_is(path, "processes")) {
        gchar *limit = api_query_param(path, "limit");
        guint count = limit ? (guint)g_ascii_strtoull(limit, NULL, 10) : 12;
        g_free(limit);
        send_json(out, procs_json(procs, CLAMP(count, 1, 100)));
    } else if (is_get && route_is(path, "dlpu")) {
        send_json(out, collector_dlpu_json(collector));
    } else if (is_get && route_is(path, "alerts")) {
        send_json(out, alerts_json(alerts));
    } else if (strcmp(method, "POST") == 0 && route_is(path, "rules")) {
        const char *error = NULL;
        alerts_apply(alerts, body, &error);
        if (error) {
            gchar *json = g_strdup_printf("{\"error\":\"%s\"}", error);
            send_response(out, "400 Bad Request", "application/json", json);
            g_free(json);
        } else {
            send_json(out, alerts_json(alerts));
        }
    } else if (strcmp(method, "POST") == 0 && route_is(path, "metrics")) {
        gchar *scope = api_query_param(body, "scope");
        gchar *disabled = api_query_param(body, "disabled");
        if (scope && disabled) {
            SelectScope which = g_strcmp0(scope, "transmit") == 0 ? SELECT_TRANSMIT : SELECT_DISPLAY;
            /* Discovery is otherwise only republished on connect, leaving dead entities. */
            if (selection_set_disabled(api.selection, which, disabled) && which == SELECT_TRANSMIT)
                mqtt_rediscover(mqtt);
        }
        g_free(scope);
        g_free(disabled);
        send_response(out, "200 OK", "application/json", "{\"status\":\"ok\"}");
    } else if (is_get && route_is(path, "stream")) {
        sse_add(connection);
        return TRUE;
    } else {
        send_response(out, "404 Not Found", "application/json", "{\"error\":\"not found\"}");
    }
    return FALSE;
}

/* Required on every POST. HTML forms cannot set custom headers, and a
 * cross-origin fetch that does needs a CORS preflight, which the camera's web
 * server rejects, so other sites cannot change settings with an admin's
 * session. */
#define ACTION_HEADER "X-Metrics-Action"

static gboolean has_action_header(const gchar *headers, gsize length) {
    gchar *lower = g_ascii_strdown(headers, (gssize)length);
    gchar *wanted = g_ascii_strdown("\r\n" ACTION_HEADER ":", -1);
    gboolean found = strstr(lower, wanted) != NULL;
    g_free(wanted);
    g_free(lower);
    return found;
}

static gboolean on_http_request(GSocketService *service, GSocketConnection *connection, GObject *source,
                                gpointer user_data) {
    (void)service;
    (void)source;
    gboolean read_only = GPOINTER_TO_INT(user_data);

    /* Requests are read on the main loop, so a client that stops sending must
     * not hold up the sampler for long. */
    g_socket_set_timeout(g_socket_connection_get_socket(connection), HTTP_READ_TIMEOUT_S);

    GInputStream *in = g_io_stream_get_input_stream(G_IO_STREAM(connection));
    GOutputStream *out = g_io_stream_get_output_stream(G_IO_STREAM(connection));
    gchar buffer[MAX_REQUEST];
    gsize total = 0;
    gsize header_length = 0;
    gint64 content_length = 0;
    gboolean too_large = FALSE;
    gboolean keep_open = FALSE;

    while (total < sizeof(buffer) - 1) {
        gssize got = g_input_stream_read(in, buffer + total, sizeof(buffer) - 1 - total, NULL, NULL);
        if (got <= 0)
            break;
        total += (gsize)got;
        buffer[total] = '\0';

        gchar *header_end = strstr(buffer, "\r\n\r\n");
        if (!header_end)
            continue;

        if (header_length == 0) {
            header_length = (gsize)(header_end - buffer) + 4;
            gchar *headers = g_ascii_strdown(buffer, (gssize)header_length);
            gchar *field = strstr(headers, "\r\ncontent-length:");
            if (field)
                content_length = g_ascii_strtoll(field + strlen("\r\ncontent-length:"), NULL, 10);
            g_free(headers);

            if (content_length < 0 || (guint64)content_length > sizeof(buffer) - 1 - header_length) {
                too_large = TRUE;
                break;
            }
        }
        if (total - header_length >= (gsize)content_length)
            break;
    }

    if (too_large) {
        send_response(out, "413 Payload Too Large", "application/json", "{\"error\":\"request too large\"}");
    } else if (header_length == 0 || total - header_length < (gsize)content_length) {
        send_response(out, "400 Bad Request", "application/json", "{\"error\":\"bad request\"}");
    } else {
        gchar method[8] = {0};
        gchar *path = g_malloc0(MAX_PATH_LENGTH);
        if (sscanf(buffer, "%7s %8191s", method, path) == 2) {
            if (strcmp(method, "POST") == 0 && !has_action_header(buffer, header_length)) {
                syslog(LOG_WARNING, "rejected POST without %s header", ACTION_HEADER);
                send_response(out, "403 Forbidden", "application/json",
                              "{\"error\":\"missing " ACTION_HEADER " header\"}");
            } else {
                gchar *request_body = g_strndup(buffer + header_length, total - header_length);
                keep_open = handle_request(connection, method, path, request_body, read_only);
                g_free(request_body);
            }
        } else {
            send_response(out, "400 Bad Request", "application/json", "{\"error\":\"bad request\"}");
        }
        g_free(path);
    }

    if (!keep_open)
        g_io_stream_close(G_IO_STREAM(connection), NULL, NULL);
    return TRUE;
}

static gboolean start_http_server(guint16 port, gboolean read_only) {
    GError *error = NULL;
    GSocketService *service = g_socket_service_new();
    GInetAddress *address = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
    GSocketAddress *socket_address = g_inet_socket_address_new(address, port);
    gboolean added = g_socket_listener_add_address(G_SOCKET_LISTENER(service), socket_address,
                                                   G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_TCP, NULL, NULL, &error);

    g_object_unref(socket_address);
    g_object_unref(address);

    if (!added) {
        /* A failure here usually means another ACAP already claimed the port,
         * which would silently forward this app's API to that app. */
        syslog(LOG_ERR, "http server cannot bind 127.0.0.1:%u: %s", port,
               error ? error->message : "unknown error");
        g_clear_error(&error);
        g_object_unref(service);
        return FALSE;
    }

    g_signal_connect(service, "incoming", G_CALLBACK(on_http_request), GINT_TO_POINTER(read_only));
    g_socket_service_start(service);
    syslog(LOG_INFO, "http server listening on 127.0.0.1:%u%s", port, read_only ? " (read-only)" : "");
    return TRUE;
}

/* -------------------------------------------------------------------- main */

static gboolean on_terminate(gpointer user_data) {
    (void)user_data;
    g_main_loop_quit(main_loop);
    return G_SOURCE_REMOVE;
}

int main(void) {
    GError *error = NULL;

    openlog(APP_NAME, LOG_PID, LOG_USER);

    /* First, before a library installs GLib's signal handler: a stop that arrives
     * while the app starts (AXIS OS restarts it right after an install) waits for
     * the main loop. Added later, it was lost, and AXIS OS killed the app after 90 s. */
    main_loop = g_main_loop_new(NULL, FALSE);
    g_unix_signal_add(SIGTERM, on_terminate, NULL);
    g_unix_signal_add(SIGINT, on_terminate, NULL);

    parameter_handle = ax_parameter_new(APP_NAME, &error);
    if (!parameter_handle) {
        syslog(LOG_ERR, "ax_parameter_new failed: %s", error ? error->message : "unknown error");
        g_clear_error(&error);
        return EXIT_FAILURE;
    }
    param_lines_watch(parameter_handle);

    for (gsize i = 0; i < G_N_ELEMENTS(parameters); i++) {
        load_parameter(&parameters[i]);
        if (!param_lines_register(parameter_handle, parameters[i].name, on_parameter_changed, NULL, &error)) {
            syslog(LOG_WARNING, "callback for %s failed: %s", parameters[i].name,
                   error ? error->message : "unknown error");
        }
        g_clear_error(&error);
    }

    metrics_registry_init(&registry);
    vapix_init();
    collector = collector_new(&registry);
    sample_buffer = g_new0(float, registry.count);

    guint interval = (guint)g_ascii_strtoull(parameter_value("SampleInterval"), NULL, 10);
    store = store_new(&registry, CLAMP(interval, 1, 10));
    /* Set before sampling starts: a storage rebuild during the startup wait
     * creates the store with it. */
    sample_interval_s = CLAMP(interval, 1, 10);

    api.registry = &registry;
    api.store = store;
    api.selection = selection_new();
    api.app_version = APP_VERSION;
    api.started = (gint64)time(NULL);
    api_read_device_info(&api.device, parameter_handle);

    mqtt = mqtt_new(&api);
    influx = influx_new(&api);
    procs = procs_new();
    alerts = alerts_new(&api);
    alerts_set_notify(alerts, on_alert_changed, NULL);

    syslog(LOG_INFO, "%s %s on %s (%s), %u metrics", APP_NAME, APP_VERSION,
           api.device.model[0] ? api.device.model : "unknown device", api.device.firmware, registry.count);

    start_http_server(SETTINGS_HTTP_PORT, FALSE);
    start_http_server(VIEWER_HTTP_PORT, TRUE);
    apply_mqtt_settings();
    apply_influx_settings();

    /* Every tier is persisted, so the short windows survive a restart too. */
    storage_start(on_storage_changed, NULL);
    if (try_open_persistence(NULL) == G_SOURCE_CONTINUE && !persist_retry_timer)
        persist_retry_timer = g_timeout_add_seconds(PERSIST_RETRY_S, try_open_persistence, NULL);
    if (storage_pending())
        storage_wait_timer = g_timeout_add_seconds(STORAGE_WAIT_S, on_storage_wait_timeout, NULL);
    else
        start_sampling();

    g_main_loop_run(main_loop);

    while (sse_clients)
        sse_drop(sse_clients->data);
    if (sample_timer)
        g_source_remove(sample_timer);
    if (storage_wait_timer)
        g_source_remove(storage_wait_timer);
    if (persist_retry_timer)
        g_source_remove(persist_retry_timer);
    for (gsize i = 0; i < G_N_ELEMENTS(parameters); i++)
        g_free(parameters[i].value);
    g_free(sample_buffer);
    alerts_abandon(alerts);
    mqtt_free(mqtt);
    influx_free(influx);
    procs_free(procs);
    selection_free(api.selection);
    close_persistence();
    storage_stop();
    store_free(store);
    collector_free(collector);
    metrics_registry_clear(&registry);
    vapix_cleanup();
    ax_parameter_free(parameter_handle);
    g_main_loop_unref(main_loop);
    closelog();
    return EXIT_SUCCESS;
}
