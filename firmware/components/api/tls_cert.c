#include "tls_cert.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "mbedtls/md.h"
#include "mbedtls/pk.h"
#include "mbedtls/x509_crt.h"
#include "nvs.h"
#include "psa/crypto.h"

static const char *TAG = "tls";

#define NVS_NS   "tls"
#define PEM_MAX  1024  // Schlüssel ~230 B, Zertifikat ~600 B als PEM (ECDSA P-256)

static char *s_cert;
static char *s_key;
static size_t s_cert_len, s_key_len;
static char s_fp[65];

static char *nvs_read_str(nvs_handle_t h, const char *key, size_t *len)
{
    size_t n = 0;
    if (nvs_get_blob(h, key, NULL, &n) != ESP_OK || n < 2 || n > PEM_MAX) return NULL;
    char *buf = malloc(n);
    if (!buf) return NULL;
    if (nvs_get_blob(h, key, buf, &n) != ESP_OK || buf[n - 1] != '\0') {
        free(buf);
        return NULL;
    }
    *len = n;
    return buf;
}

// Erzeugt Schlüssel (ECDSA P-256 – der C6 hat dafür einen ECC-Beschleuniger) und ein 30 Jahre gültiges,
// selbstsigniertes Zertifikat. Ablauf ist bewusst egal: die App prüft nur den Fingerabdruck, keine Laufzeit.
static esp_err_t create(const char *cn, char **cert, size_t *cert_len, char **key, size_t *key_len)
{
    esp_err_t res = ESP_FAIL;
    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_key_id_t id = 0;
    mbedtls_pk_context pk;
    mbedtls_x509write_cert crt;
    mbedtls_pk_init(&pk);
    mbedtls_x509write_crt_init(&crt);
    char *c = calloc(1, PEM_MAX), *k = calloc(1, PEM_MAX);
    if (!c || !k) goto out;

    psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
    psa_set_key_bits(&attr, 256);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_HASH | PSA_KEY_USAGE_EXPORT);
    psa_set_key_algorithm(&attr, PSA_ALG_ECDSA(PSA_ALG_SHA_256));
    if (psa_generate_key(&attr, &id) != PSA_SUCCESS) goto out;
    if (mbedtls_pk_copy_from_psa(id, &pk) != 0) goto out;

    char subject[64];
    snprintf(subject, sizeof(subject), "CN=%s,O=Ruehrlink", cn);
    uint8_t serial[16];
    esp_fill_random(serial, sizeof(serial));
    serial[0] &= 0x7f;  // positive Seriennummer (RFC 5280)

    mbedtls_x509write_crt_set_version(&crt, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_md_alg(&crt, MBEDTLS_MD_SHA256);
    mbedtls_x509write_crt_set_subject_key(&crt, &pk);
    mbedtls_x509write_crt_set_issuer_key(&crt, &pk);
    if (mbedtls_x509write_crt_set_subject_name(&crt, subject) != 0 ||
        mbedtls_x509write_crt_set_issuer_name(&crt, subject) != 0 ||
        mbedtls_x509write_crt_set_serial_raw(&crt, serial, sizeof(serial)) != 0 ||
        mbedtls_x509write_crt_set_validity(&crt, "20260101000000", "20560101000000") != 0 ||
        mbedtls_x509write_crt_set_basic_constraints(&crt, 0, -1) != 0) {
        goto out;
    }
    if (mbedtls_x509write_crt_pem(&crt, (unsigned char *)c, PEM_MAX) != 0) goto out;
    if (mbedtls_pk_write_key_pem(&pk, (unsigned char *)k, PEM_MAX) != 0) goto out;

    *cert = c;
    *cert_len = strlen(c) + 1;
    *key = k;
    *key_len = strlen(k) + 1;
    c = k = NULL;
    res = ESP_OK;
out:
    if (k) memset(k, 0, PEM_MAX);
    free(c);
    free(k);
    mbedtls_x509write_crt_free(&crt);
    mbedtls_pk_free(&pk);
    if (id) psa_destroy_key(id);
    return res;
}

static void fingerprint(const char *pem, size_t len)
{
    s_fp[0] = '\0';
    mbedtls_x509_crt crt;
    mbedtls_x509_crt_init(&crt);
    uint8_t h[32];
    size_t hl = 0;
    if (mbedtls_x509_crt_parse(&crt, (const unsigned char *)pem, len) == 0 &&
        psa_hash_compute(PSA_ALG_SHA_256, crt.raw.p, crt.raw.len, h, sizeof(h), &hl) == PSA_SUCCESS &&
        hl == sizeof(h)) {
        for (size_t i = 0; i < sizeof(h); i++) sprintf(&s_fp[i * 2], "%02x", h[i]);
    }
    mbedtls_x509_crt_free(&crt);
}

esp_err_t tls_cert_load_or_create(const char *cn, const char **cert_pem, size_t *cert_len, const char **key_pem,
                                  size_t *key_len)
{
    if (!s_cert) {
        if (psa_crypto_init() != PSA_SUCCESS) return ESP_FAIL;
        nvs_handle_t h;
        esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
        if (err != ESP_OK) return err;
        s_cert = nvs_read_str(h, "cert", &s_cert_len);
        s_key = nvs_read_str(h, "key", &s_key_len);
        if (!s_cert || !s_key) {
            free(s_cert);
            free(s_key);
            s_cert = s_key = NULL;
            int64_t t0 = esp_timer_get_time();
            err = create(cn, &s_cert, &s_cert_len, &s_key, &s_key_len);
            if (err == ESP_OK) {
                err = nvs_set_blob(h, "cert", s_cert, s_cert_len);
                if (err == ESP_OK) err = nvs_set_blob(h, "key", s_key, s_key_len);
                if (err == ESP_OK) err = nvs_commit(h);
                ESP_LOGI(TAG, "Neues Zertifikat erzeugt (%lld ms)", (esp_timer_get_time() - t0) / 1000);
            }
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Zertifikat erzeugen/speichern: %s", esp_err_to_name(err));
                free(s_cert);
                free(s_key);
                s_cert = s_key = NULL;
            }
        }
        nvs_close(h);
        if (!s_cert) return ESP_FAIL;
        fingerprint(s_cert, s_cert_len);
        ESP_LOGI(TAG, "Fingerabdruck %.16s…", s_fp);
    }
    *cert_pem = s_cert;
    *cert_len = s_cert_len;
    *key_pem = s_key;
    *key_len = s_key_len;
    return ESP_OK;
}

const char *tls_cert_fingerprint(void) { return s_fp; }

void tls_cert_erase(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_erase_key(h, "cert");
    nvs_erase_key(h, "key");
    nvs_commit(h);
    nvs_close(h);
}
