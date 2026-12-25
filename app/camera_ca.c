/*
 * The CAs that a user added to the camera, for the TLS connections of the app.
 */

#include "camera_ca.h"

#include <glib/gstdio.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <string.h>
#include <syslog.h>

#ifndef CAMERA_CA_NO_VAPIX
#include "vapix.h"
#endif

#define PEM_BEGIN "-----BEGIN CERTIFICATE-----"
#define PEM_END   "-----END CERTIFICATE-----"

#define REFRESH_S 300
#define RETRY_S   60

/* These CAs sign the certificate that every Axis device has from the factory.
 * They are in every camera's list, but say nothing about a server. */
static gboolean is_axis_device_ca(X509 *certificate) {
    char organization[64] = "", name[64] = "";
    X509_NAME *subject = X509_get_subject_name(certificate);
    X509_NAME_get_text_by_NID(subject, NID_organizationName, organization, sizeof(organization));
    X509_NAME_get_text_by_NID(subject, NID_commonName, name, sizeof(name));
    return strcmp(organization, "Axis Communications AB") == 0 && g_str_has_prefix(name, "Axis device ID");
}

/* PEM text out of a JSON string: "\n" is a line end, and "\/" is "/". */
static X509 *parse_certificate(const char *start, gsize length) {
    GString *pem = g_string_sized_new(length);
    for (gsize i = 0; i < length; i++) {
        if (start[i] != '\\' || i + 1 == length) {
            g_string_append_c(pem, start[i]);
        } else {
            i++;
            if (start[i] == 'n')
                g_string_append_c(pem, '\n');
            else if (start[i] != 'r')
                g_string_append_c(pem, start[i]);
        }
    }
    BIO *bio = BIO_new_mem_buf(pem->str, (int)pem->len);
    X509 *certificate = PEM_read_bio_X509(bio, NULL, NULL, NULL);
    BIO_free(bio);
    g_string_free(pem, TRUE);
    ERR_clear_error();
    return certificate;
}

static gboolean write_certificate(const char *path, X509 *certificate) {
    BIO *bio = BIO_new(BIO_s_mem());
    char *pem = NULL;
    gchar *old = NULL;
    gsize old_length = 0;
    PEM_write_bio_X509(bio, certificate);
    long length = BIO_get_mem_data(bio, &pem);

    gboolean ok = g_file_get_contents(path, &old, &old_length, NULL) && old_length == (gsize)length &&
                  memcmp(old, pem, old_length) == 0;
    if (!ok) {
        GError *error = NULL;
        ok = g_file_set_contents(path, pem, length, &error);
        if (!ok)
            syslog(LOG_WARNING, "CA from the camera not saved: %s", error->message);
        g_clear_error(&error);
    }
    g_free(old);
    BIO_free(bio);
    return ok;
}

int camera_ca_store(const char *json, const char *dir) {
    const char *key = json ? strstr(json, "\"data\"") : NULL;
    const char *data = key ? strchr(key + strlen("\"data\""), ':') : NULL;
    if (!data || !strstr(json, "\"success\""))
        return -1;
    data++;
    while (g_ascii_isspace(*data))
        data++;
    if (*data != '[' || g_mkdir_with_parents(dir, 0755) != 0)
        return -1;

    /* OpenSSL finds a CA by its file name: the hash of its subject, and a
     * number for CAs with the same subject. */
    GHashTable *keep = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    for (const char *start = data; (start = strstr(start, PEM_BEGIN));) {
        const char *end = strstr(start, PEM_END);
        if (!end)
            break;
        end += strlen(PEM_END);
        X509 *certificate = parse_certificate(start, (gsize)(end - start));
        start = end;
        if (!certificate)
            continue;
        if (!is_axis_device_ca(certificate)) {
            gchar *name = NULL;
            for (int i = 0; !name || g_hash_table_contains(keep, name); i++) {
                g_free(name);
                name = g_strdup_printf("%08lx.%d", X509_subject_name_hash(certificate), i);
            }
            gchar *path = g_build_filename(dir, name, NULL);
            if (write_certificate(path, certificate))
                g_hash_table_add(keep, name);
            else
                g_free(name);
            g_free(path);
        }
        X509_free(certificate);
    }

    /* A CA that was removed from the camera must stop counting here too. */
    GDir *entries = g_dir_open(dir, 0, NULL);
    const char *name;
    while (entries && (name = g_dir_read_name(entries))) {
        if (!g_hash_table_contains(keep, name)) {
            gchar *path = g_build_filename(dir, name, NULL);
            if (g_unlink(path) != 0)
                syslog(LOG_WARNING, "CA that was removed from the camera could not be deleted: %s", path);
            g_free(path);
        }
    }
    if (entries)
        g_dir_close(entries);

    int count = (int)g_hash_table_size(keep);
    g_hash_table_destroy(keep);
    return count;
}

const char *camera_ca_path(void) {
    static gchar *path;
    if (!path)
        path = g_strdup_printf("%s:%s", X509_get_default_cert_dir(), CAMERA_CA_DIR);
    return path;
}

#ifndef CAMERA_CA_NO_VAPIX
static gint64 last_read; /* Seconds, 0 before the first read. */

void camera_ca_refresh(void) {
    static int last_count = -2;
    last_read = g_get_monotonic_time() / G_USEC_PER_SEC;
    gchar *answer = vapix_get_path("config/rest/cert/v1/ca_certificates");
    int count = camera_ca_store(answer, CAMERA_CA_DIR);
    g_free(answer);
    if (count == last_count)
        return;
    last_count = count;
    if (count < 0)
        syslog(LOG_WARNING, "the camera's CA list could not be read, using the last copy");
    else
        syslog(LOG_INFO, "%d CAs read from the camera's list", count);
}

void camera_ca_tick(gboolean in_use, gboolean failing) {
    gint64 now = g_get_monotonic_time() / G_USEC_PER_SEC;
    if (in_use && (!last_read || now - last_read >= (failing ? RETRY_S : REFRESH_S)))
        camera_ca_refresh();
}
#endif
