#include "data/backup_secretos.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "mbedtls/base64.h"
#include "mbedtls/gcm.h"
#include "mbedtls/sha256.h"

static const char *TAG = "BK_SEC";

/* Dominio del KDF. Si algun dia cambia el formato, se usa otro dominio y se
 * mantiene este para descifrar las copias viejas. */
#define BK_DOMINIO "joint-p4-config-backup-v1:"
#define BK_NONCE_LEN 12
#define BK_TAG_LEN 16

bool backup_mac_placa(char *out, size_t n)
{
    if (!out || n < 18) {
        if (out && n) out[0] = '\0';
        return false;
    }
    uint8_t mac[6] = {0};
    if (esp_efuse_mac_get_default(mac) != ESP_OK) {
        out[0] = '\0';
        return false;
    }
    snprintf(out, n, "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return true;
}

/* Clave de 32 bytes = SHA-256(dominio || mac). */
static bool derivar_clave(const char *mac, uint8_t key[32])
{
    if (!mac || !mac[0]) return false;
    char material[64];
    int l = snprintf(material, sizeof material, BK_DOMINIO "%s", mac);
    if (l < 0 || (size_t)l >= sizeof material) return false;
    return mbedtls_sha256((const unsigned char *)material, (size_t)l, key, 0) == 0;
}

static bool a_base64(const uint8_t *in, size_t n, char *out, size_t out_n)
{
    size_t len = 0;
    out[0] = '\0';
    if (mbedtls_base64_encode((unsigned char *)out, out_n, &len, in, n) != 0)
        return false;
    if (len >= out_n) return false;
    out[len] = '\0';
    return true;
}

static bool de_base64(const char *s, uint8_t *out, size_t out_n, size_t *got)
{
    if (!s) return false;
    size_t n = 0;
    if (mbedtls_base64_decode(out, out_n, &n,
                              (const unsigned char *)s, strlen(s)) != 0) return false;
    *got = n;
    return true;
}

cJSON *backup_secretos_cifrar(const char *mac, const cJSON *secretos)
{
    if (!mac || !secretos) return NULL;
    char *plano = cJSON_PrintUnformatted(secretos);
    if (!plano) return NULL;
    const size_t plen = strlen(plano);

    uint8_t key[32], iv[BK_NONCE_LEN], tag[BK_TAG_LEN];
    if (!derivar_clave(mac, key)) {
        free(plano);
        return NULL;
    }
    esp_fill_random(iv, sizeof iv);

    uint8_t *ct = malloc(plen + 1);
    if (!ct) {
        free(plano);
        return NULL;
    }
    int rc = -1;
    mbedtls_gcm_context gcm;
    mbedtls_gcm_init(&gcm);
    if (mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key, 256) == 0 &&
        mbedtls_gcm_crypt_and_tag(&gcm, MBEDTLS_GCM_ENCRYPT, plen,
                                  iv, sizeof iv, NULL, 0,
                                  (const unsigned char *)plano, ct,
                                  sizeof tag, tag) == 0)
        rc = 0;
    mbedtls_gcm_free(&gcm);
    free(plano);
    if (rc != 0) {
        free(ct);
        ESP_LOGE(TAG, "no pude cifrar los secretos de la copia");
        return NULL;
    }

    char nonce_b64[24], tag_b64[32];
    const size_t data_n = 4 * ((plen + 2) / 3) + 4;
    char *data_b64 = malloc(data_n);
    if (!data_b64 || !a_base64(iv, sizeof iv, nonce_b64, sizeof nonce_b64) ||
        !a_base64(tag, sizeof tag, tag_b64, sizeof tag_b64) ||
        !a_base64(ct, plen, data_b64, data_n)) {
        free(data_b64);
        free(ct);
        return NULL;
    }
    free(ct);

    cJSON *blob = cJSON_CreateObject();
    if (!blob) {
        free(data_b64);
        return NULL;
    }
    cJSON_AddStringToObject(blob, "alg", "AES-256-GCM");
    cJSON_AddStringToObject(blob, "mac", mac);
    cJSON_AddStringToObject(blob, "nonce", nonce_b64);
    cJSON_AddStringToObject(blob, "tag", tag_b64);
    cJSON_AddStringToObject(blob, "data", data_b64);
    free(data_b64);
    return blob;
}

cJSON *backup_secretos_descifrar(const cJSON *blob)
{
    if (!cJSON_IsObject(blob)) return NULL;
    const cJSON *jalg = cJSON_GetObjectItem(blob, "alg");
    const cJSON *jmac = cJSON_GetObjectItem(blob, "mac");
    const cJSON *jn = cJSON_GetObjectItem(blob, "nonce");
    const cJSON *jt = cJSON_GetObjectItem(blob, "tag");
    const cJSON *jd = cJSON_GetObjectItem(blob, "data");
    if (!cJSON_IsString(jalg) || strcmp(jalg->valuestring, "AES-256-GCM") != 0) {
        ESP_LOGW(TAG, "secretos de la copia: algoritmo no soportado");
        return NULL;
    }
    if (!cJSON_IsString(jmac) || !cJSON_IsString(jn) || !cJSON_IsString(jt) ||
        !cJSON_IsString(jd)) {
        ESP_LOGW(TAG, "secretos de la copia: faltan campos");
        return NULL;
    }

    uint8_t key[32], iv[16], tag[16];
    size_t n_iv = 0, n_tag = 0;
    if (!de_base64(jn->valuestring, iv, sizeof iv, &n_iv) || n_iv != BK_NONCE_LEN ||
        !de_base64(jt->valuestring, tag, sizeof tag, &n_tag) || n_tag != BK_TAG_LEN) {
        ESP_LOGW(TAG, "secretos de la copia: nonce o etiqueta mal");
        return NULL;
    }
    const size_t dlen = strlen(jd->valuestring);
    const size_t max_out = (dlen / 4 + 1) * 3 + 1;
    uint8_t *ct = malloc(max_out);
    uint8_t *pt = malloc(max_out + 1);
    if (!ct || !pt) {
        free(ct);
        free(pt);
        return NULL;
    }
    size_t ct_len = 0;
    cJSON *out = NULL;
    if (de_base64(jd->valuestring, ct, max_out, &ct_len) &&
        derivar_clave(jmac->valuestring, key)) {
        int rc = -1;
        mbedtls_gcm_context gcm;
        mbedtls_gcm_init(&gcm);
        if (mbedtls_gcm_setkey(&gcm, MBEDTLS_CIPHER_ID_AES, key, 256) == 0 &&
            mbedtls_gcm_auth_decrypt(&gcm, ct_len, iv, sizeof iv, NULL, 0,
                                     tag, sizeof tag, ct, pt) == 0)
            rc = 0;
        mbedtls_gcm_free(&gcm);
        if (rc == 0) {
            pt[ct_len] = '\0';
            out = cJSON_Parse((const char *)pt);
        } else {
            ESP_LOGW(TAG, "secretos de la copia: no descifran (etiqueta GCM mal)");
        }
    }
    free(ct);
    free(pt);
    return out;
}
