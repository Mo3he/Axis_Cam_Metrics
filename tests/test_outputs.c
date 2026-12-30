/* Checks what the app asks of the MQTT, HTTP and event libraries: when a
 * server's certificate is checked, and how the alert events are named. The
 * libraries are stand-ins that remember what they were asked. */
#include "../app/alerts.h"
#include "../app/camera_ca.h"
#include "../app/influx.h"
#include "../app/mqtt.h"

#include <MQTTAsync.h>
#include <axsdk/axevent.h>
#include <curl/curl.h>
#include <stdarg.h>
#include <string.h>

/* ------------------------------------------------------------ rest of the app */

const char *camera_ca_path(void) { return "/cas"; }
gboolean selection_enabled(const Selection *selection, SelectScope scope, const char *id) {
    (void)selection; (void)scope; (void)id;
    return TRUE;
}
gchar *api_current_values_json(const Api *api) { (void)api; return g_strdup("{}"); }
void api_append_json_escaped(GString *out, const char *value) { g_string_append(out, value); }
void api_append_json_number(GString *out, double value) { g_string_append_printf(out, "%g", value); }

/* "name=CPU load&id=x", without escapes. */
gchar *api_query_param(const char *query, const char *name) {
    gchar **pairs = g_strsplit(query, "&", -1);
    gchar *found = NULL;
    for (gchar **pair = pairs; *pair && !found; pair++) {
        gsize length = strlen(name);
        if (strncmp(*pair, name, length) == 0 && (*pair)[length] == '=')
            found = g_strdup(*pair + length + 1);
    }
    g_strfreev(pairs);
    return found;
}

/* ----------------------------------------------------------------------- Paho */

static guint connects;
static gboolean connected_with_tls;
static MQTTAsync_SSLOptions last_ssl;
static char last_uri[256];

int MQTTAsync_createWithOptions(MQTTAsync *client, const char *uri, const char *id, int persistence,
                                void *persistence_context, MQTTAsync_createOptions *options) {
    (void)id; (void)persistence; (void)persistence_context; (void)options;
    g_strlcpy(last_uri, uri, sizeof(last_uri));
    *client = &connects;
    return MQTTASYNC_SUCCESS;
}
int MQTTAsync_connect(MQTTAsync client, const MQTTAsync_connectOptions *options) {
    (void)client;
    connects++;
    connected_with_tls = options->ssl != NULL;
    if (options->ssl)
        last_ssl = *options->ssl;
    return MQTTASYNC_SUCCESS;
}
int MQTTAsync_setCallbacks(MQTTAsync client, void *context, MQTTAsync_connectionLost *lost,
                           MQTTAsync_messageArrived *arrived, void *delivered) {
    (void)client; (void)context; (void)lost; (void)arrived; (void)delivered;
    return MQTTASYNC_SUCCESS;
}
int MQTTAsync_setConnected(MQTTAsync client, void *context, MQTTAsync_connected *connected) {
    (void)client; (void)context; (void)connected;
    return MQTTASYNC_SUCCESS;
}
int MQTTAsync_disconnect(MQTTAsync client, const MQTTAsync_disconnectOptions *options) {
    (void)client; (void)options;
    return MQTTASYNC_SUCCESS;
}
void MQTTAsync_destroy(MQTTAsync *client) { *client = NULL; }
int MQTTAsync_sendMessage(MQTTAsync client, const char *topic, const MQTTAsync_message *message,
                          MQTTAsync_responseOptions *response) {
    (void)client; (void)topic; (void)message; (void)response;
    return MQTTASYNC_SUCCESS;
}
int MQTTAsync_waitForCompletion(MQTTAsync client, MQTTAsync_token token, unsigned long timeout) {
    (void)client; (void)token; (void)timeout;
    return MQTTASYNC_SUCCESS;
}
void MQTTAsync_freeMessage(MQTTAsync_message **message) { (void)message; }
void MQTTAsync_free(void *memory) { (void)memory; }

/* ----------------------------------------------------------------------- curl */

/* curl's own defaults: both checks on. */
struct StubCurl { long peer; long host; };
static guint writes;
static struct StubCurl last_write;

CURL *curl_easy_init(void) {
    CURL *handle = g_new0(CURL, 1);
    handle->peer = 1;
    handle->host = 2;
    return handle;
}
CURLcode curl_easy_setopt(CURL *handle, CURLoption option, ...) {
    va_list args;
    va_start(args, option);
    if (option == CURLOPT_SSL_VERIFYPEER)
        handle->peer = va_arg(args, long);
    else if (option == CURLOPT_SSL_VERIFYHOST)
        handle->host = va_arg(args, long);
    va_end(args);
    return CURLE_OK;
}
CURLcode curl_easy_perform(CURL *handle) {
    writes++;
    last_write = *handle;
    return CURLE_OK;
}
CURLcode curl_easy_getinfo(CURL *handle, CURLINFO info, ...) {
    (void)handle; (void)info;
    va_list args;
    va_start(args, info);
    *va_arg(args, long *) = 204;
    va_end(args);
    return CURLE_OK;
}
void curl_easy_cleanup(CURL *handle) { g_free(handle); }
const char *curl_easy_strerror(CURLcode code) { (void)code; return ""; }
char *curl_easy_escape(CURL *handle, const char *text, int length) {
    (void)handle; (void)length;
    return g_strdup(text);
}
void curl_free(void *memory) { g_free(memory); }
struct curl_slist *curl_slist_append(struct curl_slist *list, const char *text) { (void)text; return list; }
void curl_slist_free_all(struct curl_slist *list) { (void)list; }

/* -------------------------------------------------------------- event library */

struct AXEventKeyValueSet { char id[64]; char topic[64]; char name[256]; };
static GHashTable *declared; /* Event id to shown name. */
static guint declarations;

AXEventHandler *ax_event_handler_new(void) { return (AXEventHandler *)&declarations; }
void ax_event_handler_free(AXEventHandler *handler) { (void)handler; }
AXEventKeyValueSet *ax_event_key_value_set_new(void) { return g_new0(AXEventKeyValueSet, 1); }
void ax_event_key_value_set_free(AXEventKeyValueSet *set) { g_free(set); }
gboolean ax_event_key_value_set_add_key_value(AXEventKeyValueSet *set, const char *key, const char *space,
                                              gconstpointer value, AXEventValueType type, GError **error) {
    (void)space; (void)type; (void)error;
    if (strcmp(key, "topic1") == 0)
        g_strlcpy(set->topic, value, sizeof(set->topic));
    if (strcmp(key, "topic2") == 0)
        g_strlcpy(set->id, value, sizeof(set->id));
    return TRUE;
}
gboolean ax_event_key_value_set_add_nice_names(AXEventKeyValueSet *set, const char *key, const char *space,
                                               const char *value, const char *name, GError **error) {
    (void)space; (void)error;
    if (strcmp(key, "topic2") == 0) {
        g_assert_cmpstr(value, ==, set->id);
        g_strlcpy(set->name, name, sizeof(set->name));
    }
    return TRUE;
}
gboolean ax_event_key_value_set_mark_as_data(AXEventKeyValueSet *set, const char *key, const char *space,
                                             GError **error) {
    (void)set; (void)key; (void)space; (void)error;
    return TRUE;
}
gboolean ax_event_handler_declare(AXEventHandler *handler, AXEventKeyValueSet *set, gboolean stateless,
                                  guint *declaration, gpointer callback, gpointer user_data, GError **error) {
    (void)handler; (void)stateless; (void)callback; (void)user_data; (void)error;
    g_assert_cmpstr(set->topic, ==, "Metrics");
    g_hash_table_insert(declared, g_strdup(set->id), g_strdup(set->name));
    *declaration = ++declarations;
    return TRUE;
}
gboolean ax_event_handler_undeclare(AXEventHandler *handler, guint declaration, GError **error) {
    (void)handler; (void)declaration; (void)error;
    return TRUE;
}
gboolean ax_event_handler_send_event(AXEventHandler *handler, guint declaration, AXEvent *event, GError **error) {
    (void)handler; (void)declaration; (void)event; (void)error;
    return TRUE;
}
AXEvent *ax_event_new2(AXEventKeyValueSet *set, GDateTime *time) { (void)set; (void)time; return NULL; }
void ax_event_free(AXEvent *event) { (void)event; }

/* ---------------------------------------------------------------------- tests */

static MetricRegistry registry;
static Api api;

static void test_mqtt(void) {
    /* Zeroed, so an option nobody set means: check. */
    MqttConfig config = {.enabled = TRUE, .host = "broker", .port = 8883, .tls = TRUE, .interval_s = 30};
    Mqtt *mqtt = mqtt_new(&api);

    mqtt_apply(mqtt, &config);
    g_assert_cmpuint(connects, ==, 1);
    g_assert_cmpstr(last_uri, ==, "ssl://broker:8883");
    g_assert_true(connected_with_tls);
    g_assert_cmpint(last_ssl.enableServerCertAuth, ==, 1);
    g_assert_cmpint(last_ssl.verify, ==, 1);
    g_assert_cmpstr(last_ssl.CApath, ==, "/cas");

    /* A change of only this option has to reconnect, still with TLS. */
    config.allow_untrusted = TRUE;
    mqtt_apply(mqtt, &config);
    g_assert_cmpuint(connects, ==, 2);
    g_assert_cmpstr(last_uri, ==, "ssl://broker:8883");
    g_assert_true(connected_with_tls);
    g_assert_cmpint(last_ssl.enableServerCertAuth, ==, 0);
    g_assert_cmpint(last_ssl.verify, ==, 0);

    /* Turning it off must not leave the unchecked connection open. */
    config.allow_untrusted = FALSE;
    mqtt_apply(mqtt, &config);
    g_assert_cmpuint(connects, ==, 3);
    g_assert_cmpint(last_ssl.enableServerCertAuth, ==, 1);
    g_assert_cmpint(last_ssl.verify, ==, 1);

    mqtt_apply(mqtt, &config);
    g_assert_cmpuint(connects, ==, 3);
    mqtt_free(mqtt);
}

static void write_once(gboolean allow_untrusted) {
    InfluxConfig config = {.enabled = TRUE, .version = INFLUX_V2, .url = "https://influx",
                           .allow_untrusted = allow_untrusted, .measurement = "m", .interval_s = 30};
    guint before = writes;
    Influx *influx = influx_new(&api);
    influx_apply(influx, &config);
    influx_tick(influx);
    influx_free(influx); /* Waits for the queued write. */
    g_assert_cmpuint(writes, ==, before + 1);
}

static void test_influx(void) {
    write_once(FALSE);
    g_assert_cmpint(last_write.peer, ==, 1);
    g_assert_cmpint(last_write.host, ==, 2);
    write_once(TRUE);
    g_assert_cmpint(last_write.peer, ==, 0);
    g_assert_cmpint(last_write.host, ==, 0);
}

static const char *shown(const char *id) { return g_hash_table_lookup(declared, id); }

static void test_event_names(void) {
    declared = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
    Alerts *alerts = alerts_new(&api);
    /* The ids are what a rule on the camera refers to: they never change. */
    g_assert_cmpuint(g_hash_table_size(declared), ==, 2);
    g_assert_cmpstr(shown("cpu_high"), ==, "Metrics: CPU usage high");
    g_assert_cmpstr(shown("storage_full_mnt_flash"), ==, "Metrics: mnt_flash almost full");

    const char *error = NULL;
    g_assert_true(alerts_apply(alerts, "action=save&id=fan&name=Fan stopped&metric=cpu.usage", &error));
    g_assert_cmpstr(shown("fan"), ==, "Metrics: Fan stopped");
    g_assert_true(alerts_apply(alerts, "action=save&id=fan&name=Fan off", &error));
    g_assert_cmpstr(shown("fan"), ==, "Metrics: Fan off");
    g_assert_cmpuint(g_hash_table_size(declared), ==, 3);

    /* The app's own page, MQTT and the log keep the plain name. */
    gchar *json = alerts_json(alerts);
    g_assert_nonnull(strstr(json, "\"name\":\"CPU usage high\""));
    g_assert_null(strstr(json, "Metrics: "));
    g_free(json);

    alerts_free(alerts);
    g_hash_table_destroy(declared);
}

/* The camera fills a parameter that is new in an update with the manifest's
 * default; main.c uses its own when the camera has no value. Both must check. */
static void test_defaults(void) {
    gchar *manifest = NULL, *code = NULL;
    g_assert_true(g_file_get_contents("app/manifest.json", &manifest, NULL, NULL));
    g_assert_true(g_file_get_contents("app/main.c", &code, NULL, NULL));
    const char *names[] = {"MqttTlsAllowUntrusted", "InfluxTlsAllowUntrusted"};
    for (guint i = 0; i < G_N_ELEMENTS(names); i++) {
        gchar *pattern = g_strdup_printf("\"name\": \"%s\",\\s*\"default\": \"no\",\\s*\"type\": \"bool:no,yes\"", names[i]);
        g_assert_true(g_regex_match_simple(pattern, manifest, 0, 0));
        g_free(pattern);
        gchar *row = g_strdup_printf("{\"%s\", \"no\", FALSE, NULL}", names[i]);
        g_assert_nonnull(strstr(code, row));
        g_free(row);
    }
    g_free(manifest);
    g_free(code);
}

int main(void) {
    metrics_registry_init(&registry);
    metrics_register(&registry, "cpu.usage", "CPU", "%", "cpu");
    metrics_register(&registry, "fs.mnt_flash.usage", "Flash", "%", "fs");
    api.registry = &registry;
    api.store = store_new(&registry, 1);
    float values[] = {1, 2};
    store_push(api.store, values, 1000);

    test_mqtt();
    test_influx();
    test_event_names();
    test_defaults();

    store_free(api.store);
    metrics_registry_clear(&registry);
    g_print("outputs: ok\n");
    return 0;
}
