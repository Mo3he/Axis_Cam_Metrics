/* Checks which CAs of the camera's answer end up in the folder OpenSSL searches. */
#include "../app/camera_ca.h"

#include <glib/gstdio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509v3.h>
#include <string.h>

typedef struct {
    X509 *ca;
    X509 *server; /* A certificate that the CA signed. */
} Pair;

static void extend(X509 *certificate, X509 *issuer, int nid, const char *value) {
    X509V3_CTX context;
    X509V3_set_ctx(&context, issuer, certificate, NULL, NULL, 0);
    X509_EXTENSION *extension = X509V3_EXT_conf_nid(NULL, &context, nid, value);
    g_assert_nonnull(extension);
    X509_add_ext(certificate, extension, -1);
    X509_EXTENSION_free(extension);
}

static X509 *make(const char *organization, const char *name, X509 *issuer, EVP_PKEY *key, EVP_PKEY *issuer_key) {
    X509 *ca = X509_new();
    X509_set_version(ca, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(ca), 1);
    X509_gmtime_adj(X509_getm_notBefore(ca), -60);
    X509_gmtime_adj(X509_getm_notAfter(ca), 3600);
    X509_set_pubkey(ca, key);
    X509_NAME *subject = X509_get_subject_name(ca);
    X509_NAME_add_entry_by_txt(subject, "O", MBSTRING_UTF8, (const unsigned char *)organization, -1, -1, 0);
    X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_UTF8, (const unsigned char *)name, -1, -1, 0);
    X509_set_issuer_name(ca, issuer ? X509_get_subject_name(issuer) : subject);
    extend(ca, ca, NID_subject_key_identifier, "hash");
    extend(ca, issuer ? issuer : ca, NID_authority_key_identifier, "keyid:always");
    extend(ca, ca, NID_basic_constraints, issuer ? "critical,CA:FALSE" : "critical,CA:TRUE");
    X509_sign(ca, issuer_key, EVP_sha256());
    return ca;
}

static Pair make_ca(const char *organization, const char *name) {
    EVP_PKEY *ca_key = EVP_EC_gen("P-256"), *key = EVP_EC_gen("P-256");
    Pair pair;
    pair.ca = make(organization, name, NULL, ca_key, ca_key);
    pair.server = make(organization, "server", pair.ca, key, ca_key);
    EVP_PKEY_free(ca_key);
    EVP_PKEY_free(key);
    return pair;
}

/* The camera's answer, with "/" escaped as JSON may do. */
static gchar *answer(const Pair *cas, int count) {
    GString *json = g_string_new("{ \"status\": \"success\", \"data\": [");
    for (int i = 0; i < count; i++) {
        BIO *bio = BIO_new(BIO_s_mem());
        char *pem = NULL;
        PEM_write_bio_X509(bio, cas[i].ca);
        long length = BIO_get_mem_data(bio, &pem);
        g_string_append_printf(json, "%s{\"alias\": \"ca %d\", \"certificate\": \"", i ? "," : "", i);
        for (long c = 0; c < length; c++) {
            if (pem[c] == '\n')
                g_string_append(json, "\\n");
            else if (pem[c] == '/')
                g_string_append(json, "\\/");
            else
                g_string_append_c(json, pem[c]);
        }
        g_string_append(json, "\"}");
        BIO_free(bio);
    }
    g_string_append(json, "] }");
    return g_string_free(json, FALSE);
}

/* Whether OpenSSL accepts a certificate of the CA when it searches the folder. */
static gboolean trusted(const char *dir, Pair pair) {
    X509_STORE *store = X509_STORE_new();
    X509_STORE_load_path(store, dir);
    X509_STORE_CTX *context = X509_STORE_CTX_new();
    X509_STORE_CTX_init(context, store, pair.server, NULL);
    gboolean ok = X509_verify_cert(context) == 1;
    X509_STORE_CTX_free(context);
    X509_STORE_free(store);
    return ok;
}

int main(void) {
    gchar *top = g_dir_make_tmp("camera-ca-XXXXXX", NULL);
    gchar *dir = g_build_filename(top, "camera-cas", NULL);
    /* The second and third have the same name, as after a CA was renewed. */
    Pair cas[] = {make_ca("Example", "Plant CA"), make_ca("Example", "Renewed CA"), make_ca("Example", "Renewed CA"),
                  make_ca("Axis Communications AB", "Axis device ID Root CA ECC")};

    gchar *json = answer(cas, 4);
    g_assert_cmpint(camera_ca_store(json, dir), ==, 3);
    g_assert_cmpint(camera_ca_store(json, dir), ==, 3);
    for (int i = 0; i < 3; i++)
        g_assert_true(trusted(dir, cas[i]));
    g_assert_false(trusted(dir, cas[3]));
    g_free(json);

    /* An answer that is not a list changes nothing. */
    g_assert_cmpint(camera_ca_store(NULL, dir), ==, -1);
    g_assert_cmpint(camera_ca_store("", dir), ==, -1);
    g_assert_cmpint(camera_ca_store("{\"status\": \"error\", \"error\": {\"code\": 1}}", dir), ==, -1);
    g_assert_true(trusted(dir, cas[0]));

    /* Removed from the camera, so removed here. */
    json = answer(&cas[1], 1);
    g_assert_cmpint(camera_ca_store(json, dir), ==, 1);
    g_assert_false(trusted(dir, cas[0]));
    g_assert_true(trusted(dir, cas[1]));
    g_assert_false(trusted(dir, cas[2]));
    g_free(json);

    g_assert_cmpint(camera_ca_store("{\"status\": \"success\", \"data\": []}", dir), ==, 0);
    g_assert_false(trusted(dir, cas[1]));

    g_rmdir(dir);
    g_rmdir(top);
    g_free(dir);
    g_free(top);
    for (int i = 0; i < 4; i++) {
        X509_free(cas[i].ca);
        X509_free(cas[i].server);
    }
    puts("camera CA list: ok");
    return 0;
}
