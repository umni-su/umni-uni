// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

// mbedTLS 4 (IDF v6.0) hides the legacy MD/HMAC and constant-time helpers
// behind MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS. IDF itself uses this trick in
// its port wrappers (port/include/mbedtls/bignum.h, ecp.h), so we mirror it.
#define MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS

#include "um_trust.h"
#include "um_helpers.h"
#include "um_storage.h"
#include "um_capabilities.h"
#include "um_sockets.h"
#include "um_nvs.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_http_client.h"
#include "mbedtls/md.h"
#include "mbedtls/constant_time.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "um_trust";

/* ---------- state ---------- */
static um_trust_peer_t s_peers[UM_TRUST_MAX_PEERS];
static int s_peer_count = 0;
static SemaphoreHandle_t s_lock = NULL;
static char s_self_id[UM_TRUST_ID_MAX];

/* Nonce cache */
#define NONCE_RING 64
typedef struct
{
    char peer[UM_TRUST_ID_MAX];
    uint8_t n[UM_TRUST_NONCE_LEN];
    int64_t ts;
} nonce_slot_t;
static nonce_slot_t s_nonces[NONCE_RING];
static int s_nonce_head = 0;

/* Одноразовые секреты сопряжения (живут 5 минут) */
#define PAIR_SLOTS 4
typedef struct
{
    uint8_t secret[UM_TRUST_SECRET_LEN];
    int64_t expires_ms;
    bool used;
} pair_slot_t;
static pair_slot_t s_pairs[PAIR_SLOTS];

/* ---------- utils ---------- */
static int64_t now_ms(void) { return (int64_t)um_helpers_get_real_timestamp_ms(); }

static void bin_to_hex(const uint8_t *in, size_t n, char *out)
{
    static const char *h = "0123456789abcdef";
    for (size_t i = 0; i < n; i++)
    {
        out[i * 2] = h[in[i] >> 4];
        out[i * 2 + 1] = h[in[i] & 0xF];
    }
    out[n * 2] = 0;
}

static int hex_to_bin(const char *hex, uint8_t *out, size_t out_max)
{
    size_t n = strlen(hex);
    if (n % 2 || n / 2 > out_max)
        return -1;
    for (size_t i = 0; i < n / 2; i++)
    {
        unsigned v;
        if (sscanf(hex + i * 2, "%2x", &v) != 1)
            return -1;
        out[i] = (uint8_t)v;
    }
    return (int)(n / 2);
}

/* =====================================================================
   SPIFFS persistence  (/spiffs/trust.json)
   ===================================================================== */

/* Загрузка файла → s_peers[]. Вызывается один раз при init. */
static esp_err_t spiffs_load(void)
{
    s_peer_count = 0;

    if (!um_storage_file_exists(UM_TRUST_CONFIG_PATH))
    {
        ESP_LOGI(TAG, "No trust.json yet, starting empty");
        return ESP_OK;
    }

    char *json = um_storage_read_json_string(UM_TRUST_CONFIG_PATH);
    if (!json)
    {
        ESP_LOGE(TAG, "Failed to read %s", UM_TRUST_CONFIG_PATH);
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(json);
    free(json);
    if (!root)
    {
        ESP_LOGE(TAG, "Failed to parse trust.json");
        return ESP_ERR_INVALID_RESPONSE;
    }

    cJSON *peers = cJSON_GetObjectItem(root, "peers");
    if (cJSON_IsArray(peers))
    {
        cJSON *it = NULL;
        cJSON_ArrayForEach(it, peers)
        {
            if (s_peer_count >= UM_TRUST_MAX_PEERS)
            {
                ESP_LOGW(TAG, "Too many peers, truncated at %d", UM_TRUST_MAX_PEERS);
                break;
            }
            um_trust_peer_t *p = &s_peers[s_peer_count];

            cJSON *id = cJSON_GetObjectItem(it, "id");
            cJSON *name = cJSON_GetObjectItem(it, "name");
            cJSON *sec = cJSON_GetObjectItem(it, "secret");
            cJSON *perm = cJSON_GetObjectItem(it, "permissions");
            cJSON *ip = cJSON_GetObjectItem(it, "last_ip");
            cJSON *port = cJSON_GetObjectItem(it, "last_port");
            cJSON *seen = cJSON_GetObjectItem(it, "last_seen_ms");
            cJSON *crea = cJSON_GetObjectItem(it, "created_at_ms");

            if (!cJSON_IsString(id))
                continue;

            memset(p, 0, sizeof(*p));
            strlcpy(p->id, id->valuestring, sizeof(p->id));
            if (cJSON_IsString(name))
                strlcpy(p->name, name->valuestring, sizeof(p->name));

            if (cJSON_IsString(sec))
            {
                if (hex_to_bin(sec->valuestring, p->secret, UM_TRUST_SECRET_LEN) != (int)UM_TRUST_SECRET_LEN)
                {
                    ESP_LOGW(TAG, "Peer %s: bad secret length, skipping", p->id);
                    continue;
                }
            }
            else
            {
                ESP_LOGW(TAG, "Peer %s: no secret, skipping", p->id);
                continue;
            }

            if (cJSON_IsArray(perm))
            {
                int n = cJSON_GetArraySize(perm);
                if (n > UM_TRUST_PERMS_MAX)
                    n = UM_TRUST_PERMS_MAX;
                for (int i = 0; i < n; i++)
                {
                    cJSON *s = cJSON_GetArrayItem(perm, i);
                    if (cJSON_IsString(s))
                        strlcpy(p->perms[p->perms_count++],
                                s->valuestring, UM_TRUST_PERM_LEN_MAX);
                }
            }

            if (cJSON_IsString(ip))
                strlcpy(p->last_ip, ip->valuestring, sizeof(p->last_ip));
            if (cJSON_IsNumber(port))
                p->last_port = (uint16_t)port->valueint;
            if (cJSON_IsNumber(seen))
                p->last_seen_ms = (int64_t)seen->valuedouble;
            if (cJSON_IsNumber(crea))
                p->created_at_ms = (int64_t)crea->valuedouble;

            ESP_LOGI(TAG, "Loaded peer %s (%d perms)", p->id, p->perms_count);
            s_peer_count++;
        }
    }

    cJSON_Delete(root);
    ESP_LOGI(TAG, "Loaded %d peers from SPIFFS", s_peer_count);
    return ESP_OK;
}

/* Сохранение s_peers[] → файл. Вызывать под s_lock или из одного контекста. */
static esp_err_t spiffs_save_locked(void)
{
    cJSON *root = cJSON_CreateObject();
    if (!root)
        return ESP_ERR_NO_MEM;

    cJSON_AddNumberToObject(root, "version", UM_TRUST_CONFIG_VERSION);
    cJSON *peers = cJSON_CreateArray();

    for (int i = 0; i < s_peer_count; i++)
    {
        const um_trust_peer_t *p = &s_peers[i];
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "id", p->id);
        cJSON_AddStringToObject(o, "name", p->name);

        char hex[UM_TRUST_SECRET_LEN * 2 + 1];
        bin_to_hex(p->secret, UM_TRUST_SECRET_LEN, hex);
        cJSON_AddStringToObject(o, "secret", hex);

        cJSON *perms = cJSON_CreateArray();
        for (int j = 0; j < p->perms_count; j++)
            cJSON_AddItemToArray(perms, cJSON_CreateString(p->perms[j]));
        cJSON_AddItemToObject(o, "permissions", perms);

        cJSON_AddStringToObject(o, "last_ip", p->last_ip);
        cJSON_AddNumberToObject(o, "last_port", p->last_port);
        cJSON_AddNumberToObject(o, "last_seen_ms", (double)p->last_seen_ms);
        cJSON_AddNumberToObject(o, "created_at_ms", (double)p->created_at_ms);

        cJSON_AddItemToArray(peers, o);
    }

    cJSON_AddItemToObject(root, "peers", peers);

    char *json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json_str)
        return ESP_ERR_NO_MEM;

    esp_err_t e = um_storage_write_json(UM_TRUST_CONFIG_PATH, json_str);
    free(json_str);
    return e;
}

/* Публичный flush (например, из кнопки или при завершении работы) */
esp_err_t um_trust_flush(void)
{
    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE)
        return ESP_FAIL;
    esp_err_t e = spiffs_save_locked();
    xSemaphoreGive(s_lock);
    return e;
}

/* =====================================================================
   nonce replay
   ===================================================================== */
static bool nonce_seen_and_add(const char *peer, const uint8_t *n, int64_t ts)
{
    int64_t cutoff = ts - UM_TRUST_TS_WINDOW_MS;
    for (int i = 0; i < NONCE_RING; i++)
        if (s_nonces[i].ts > 0 && s_nonces[i].ts < cutoff)
            s_nonces[i].ts = 0;

    for (int i = 0; i < NONCE_RING; i++)
    {
        if (s_nonces[i].ts > 0 &&
            strcmp(s_nonces[i].peer, peer) == 0 &&
            memcmp(s_nonces[i].n, n, UM_TRUST_NONCE_LEN) == 0)
            return true;
    }
    nonce_slot_t *slot = &s_nonces[s_nonce_head];
    strlcpy(slot->peer, peer, sizeof(slot->peer));
    memcpy(slot->n, n, UM_TRUST_NONCE_LEN);
    slot->ts = ts;
    s_nonce_head = (s_nonce_head + 1) % NONCE_RING;
    return false;
}

/* =====================================================================
   HMAC
   ===================================================================== */
static esp_err_t hmac_sha256(const uint8_t *key, size_t key_len,
                             const uint8_t *data, size_t data_len,
                             uint8_t out[32])
{
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    return mbedtls_md_hmac(md, key, key_len, data, data_len, out) == 0 ? ESP_OK : ESP_FAIL;
}

static void body_sha256_hex(const uint8_t *body, size_t body_len, char out_hex[65])
{
    uint8_t h[32];
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    mbedtls_md(md, body, body_len, h);
    bin_to_hex(h, 32, out_hex);
}

static esp_err_t build_canonical_str(const char *method, const char *path,
                                     const char *ts, const char *nonce,
                                     const char *body_hash_hex,
                                     char *out, size_t out_len)
{
    int n = snprintf(out, out_len, "UMNI1\n%s\n%s\n%s\n%s\n%s",
                     method, path, ts, nonce, body_hash_hex);
    if (n < 0 || (size_t)n >= out_len)
        return ESP_ERR_NO_MEM;
    return ESP_OK;
}

static esp_err_t build_canonical(httpd_req_t *req, const char *ts,
                                 const char *nonce, const char *body_hash_hex,
                                 char *out, size_t out_len)
{
    return build_canonical_str(http_method_str(req->method), req->uri,
                               ts, nonce, body_hash_hex, out, out_len);
}

static esp_err_t read_auth_headers(httpd_req_t *req, char *dev, size_t dev_len,
                                   char *ts_s, size_t ts_len,
                                   char *nonce_s, size_t nonce_len,
                                   char *sig_s, size_t sig_len)
{
    if (httpd_req_get_hdr_value_str(req, "X-UMNI-Device", dev, dev_len) != ESP_OK)
        return ESP_ERR_NOT_FOUND;
    if (httpd_req_get_hdr_value_str(req, "X-UMNI-Timestamp", ts_s, ts_len) != ESP_OK)
        return ESP_ERR_NOT_FOUND;
    if (httpd_req_get_hdr_value_str(req, "X-UMNI-Nonce", nonce_s, nonce_len) != ESP_OK)
        return ESP_ERR_NOT_FOUND;
    if (httpd_req_get_hdr_value_str(req, "X-UMNI-Signature", sig_s, sig_len) != ESP_OK)
        return ESP_ERR_NOT_FOUND;
    return ESP_OK;
}

esp_err_t um_trust_sign(const um_trust_peer_t *peer,
                        const char *method, const char *path,
                        const uint8_t *body, size_t body_len,
                        char *out_sig, size_t sig_len,
                        char *out_ts, size_t ts_len,
                        char *out_nonce, size_t nonce_len)
{
    if (!peer || !method || !path)
        return ESP_ERR_INVALID_ARG;
    if (sig_len < UM_TRUST_SIG_HEX_LEN ||
        ts_len < 24 ||
        nonce_len < UM_TRUST_NONCE_LEN * 2 + 1)
        return ESP_ERR_INVALID_ARG;

    uint8_t nonce[UM_TRUST_NONCE_LEN];
    esp_fill_random(nonce, sizeof(nonce));
    bin_to_hex(nonce, sizeof(nonce), out_nonce);

    int64_t ts = now_ms();
    snprintf(out_ts, ts_len, "%lld", (long long)ts);

    uint8_t body_hash[32];
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    mbedtls_md(md, body, body_len, body_hash);
    char body_hash_hex[65];
    bin_to_hex(body_hash, 32, body_hash_hex);

    char canonical[768];
    snprintf(canonical, sizeof(canonical),
             "UMNI1\n%s\n%s\n%s\n%s\n%s",
             method, path, out_ts, out_nonce, body_hash_hex);

    uint8_t mac[32];
    if (hmac_sha256(peer->secret, UM_TRUST_SECRET_LEN,
                    (const uint8_t *)canonical, strlen(canonical), mac) != ESP_OK)
        return ESP_FAIL;

    bin_to_hex(mac, 32, out_sig);
    return ESP_OK;
}

esp_err_t um_trust_verify_body(httpd_req_t *req,
                               const uint8_t *body, size_t body_len,
                               um_auth_ctx_t *ctx)
{
    ctx->kind = UM_AUTH_NONE;

    char dev[UM_TRUST_ID_MAX] = {0};
    char ts_s[24] = {0};
    char nonce_s[UM_TRUST_NONCE_LEN * 2 + 1] = {0};
    char sig_s[UM_TRUST_SIG_HEX_LEN] = {0};

    if (read_auth_headers(req, dev, sizeof(dev), ts_s, sizeof(ts_s),
                          nonce_s, sizeof(nonce_s), sig_s, sizeof(sig_s)) != ESP_OK)
        return ESP_ERR_NOT_FOUND;

    bool is_admin = (strcmp(dev, UM_TRUST_ADMIN_ID) == 0);

    /* Определяем ключ и «личность» до проверки nonce/времени, чтобы не
     * расходовать ring на неизвестных отправителей. */
    char *token = NULL;
    const um_trust_peer_t *peer = NULL;
    if (is_admin)
    {
        if (um_nvs_get_webserver_token(&token) != ESP_OK || !token || token[0] == '\0')
        {
            free(token);
            return ESP_ERR_NOT_FOUND;
        }
    }
    else
    {
        peer = um_trust_get(dev);
        if (!peer)
            return ESP_ERR_NOT_FOUND;
    }

    int64_t ts = atoll(ts_s);
    int64_t now = now_ms();
    if (llabs(now - ts) > UM_TRUST_TS_WINDOW_MS)
    {
        free(token);
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t nonce[UM_TRUST_NONCE_LEN];
    if (hex_to_bin(nonce_s, nonce, sizeof(nonce)) != (int)sizeof(nonce))
    {
        free(token);
        return ESP_ERR_INVALID_ARG;
    }
    if (nonce_seen_and_add(dev, nonce, now))
    {
        free(token);
        return ESP_ERR_INVALID_STATE; // replay
    }

    char body_hash_hex[65];
    body_sha256_hex(body, body_len, body_hash_hex);

    char canonical[768];
    if (build_canonical(req, ts_s, nonce_s, body_hash_hex,
                        canonical, sizeof(canonical)) != ESP_OK)
    {
        free(token);
        return ESP_FAIL;
    }

    const uint8_t *key = is_admin ? (const uint8_t *)token : peer->secret;
    size_t key_len = is_admin ? strlen(token) : UM_TRUST_SECRET_LEN;

    uint8_t mac[32];
    esp_err_t e = hmac_sha256(key, key_len,
                              (const uint8_t *)canonical, strlen(canonical), mac);
    free(token);
    if (e != ESP_OK)
        return ESP_FAIL;

    uint8_t given[32];
    if (hex_to_bin(sig_s, given, sizeof(given)) != (int)sizeof(given))
        return ESP_ERR_INVALID_ARG;
    if (mbedtls_ct_memcmp(mac, given, 32) != 0)
        return ESP_ERR_INVALID_STATE;

    if (is_admin)
    {
        ctx->kind = UM_AUTH_LOCAL;
    }
    else
    {
        ctx->kind = UM_AUTH_PEER;
        strlcpy(ctx->peer_id, dev, sizeof(ctx->peer_id));
    }
    return ESP_OK;
}

esp_err_t um_trust_verify_datagram(const uint8_t *body, size_t body_len,
                                   const char *id, const char *ts_s,
                                   const char *nonce_s, const char *sig_s)
{
    if (!body || !id || !ts_s || !nonce_s || !sig_s)
        return ESP_ERR_INVALID_ARG;

    const um_trust_peer_t *peer = um_trust_get(id);
    if (!peer)
        return ESP_ERR_NOT_FOUND;

    int64_t ts = atoll(ts_s);
    int64_t now = now_ms();
    if (llabs(now - ts) > UM_TRUST_TS_WINDOW_MS)
        return ESP_ERR_INVALID_STATE;

    uint8_t nonce[UM_TRUST_NONCE_LEN];
    if (hex_to_bin(nonce_s, nonce, sizeof(nonce)) != (int)sizeof(nonce))
        return ESP_ERR_INVALID_ARG;
    if (nonce_seen_and_add(id, nonce, now))
        return ESP_ERR_INVALID_STATE; // replay

    char body_hash_hex[65];
    body_sha256_hex(body, body_len, body_hash_hex);

    char canonical[768];
    if (build_canonical_str("UDP", "/event", ts_s, nonce_s, body_hash_hex,
                            canonical, sizeof(canonical)) != ESP_OK)
        return ESP_FAIL;

    uint8_t mac[32];
    esp_err_t e = hmac_sha256(peer->secret, UM_TRUST_SECRET_LEN,
                              (const uint8_t *)canonical, strlen(canonical), mac);
    if (e != ESP_OK)
        return ESP_FAIL;

    uint8_t given[32];
    if (hex_to_bin(sig_s, given, sizeof(given)) != (int)sizeof(given))
        return ESP_ERR_INVALID_ARG;
    if (mbedtls_ct_memcmp(mac, given, 32) != 0)
        return ESP_ERR_INVALID_RESPONSE;

    return ESP_OK;
}

esp_err_t um_trust_verify_stream(httpd_req_t *req, um_auth_ctx_t *ctx,
                                 uint8_t out_expected_hash[32])
{
    ctx->kind = UM_AUTH_NONE;
    if (!out_expected_hash)
        return ESP_ERR_INVALID_ARG;

    char dev[UM_TRUST_ID_MAX] = {0};
    char ts_s[24] = {0};
    char nonce_s[UM_TRUST_NONCE_LEN * 2 + 1] = {0};
    char sig_s[UM_TRUST_SIG_HEX_LEN] = {0};
    char hash_hex[65] = {0};

    if (read_auth_headers(req, dev, sizeof(dev), ts_s, sizeof(ts_s),
                          nonce_s, sizeof(nonce_s), sig_s, sizeof(sig_s)) != ESP_OK)
        return ESP_ERR_NOT_FOUND;
    if (strcmp(dev, UM_TRUST_ADMIN_ID) != 0)
        return ESP_ERR_NOT_FOUND;
    if (httpd_req_get_hdr_value_str(req, UM_TRUST_BODY_HASH_HDR,
                                    hash_hex, sizeof(hash_hex)) != ESP_OK)
        return ESP_ERR_NOT_FOUND;
    if (hex_to_bin(hash_hex, out_expected_hash, 32) != 32)
        return ESP_ERR_INVALID_ARG;

    char *token = NULL;
    if (um_nvs_get_webserver_token(&token) != ESP_OK || !token || token[0] == '\0')
    {
        free(token);
        return ESP_ERR_NOT_FOUND;
    }

    int64_t ts = atoll(ts_s);
    int64_t now = now_ms();
    if (llabs(now - ts) > UM_TRUST_TS_WINDOW_MS)
    {
        free(token);
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t nonce[UM_TRUST_NONCE_LEN];
    if (hex_to_bin(nonce_s, nonce, sizeof(nonce)) != (int)sizeof(nonce))
    {
        free(token);
        return ESP_ERR_INVALID_ARG;
    }
    if (nonce_seen_and_add(dev, nonce, now))
    {
        free(token);
        return ESP_ERR_INVALID_STATE; // replay
    }

    char canonical[768];
    if (build_canonical(req, ts_s, nonce_s, hash_hex,
                        canonical, sizeof(canonical)) != ESP_OK)
    {
        free(token);
        return ESP_FAIL;
    }

    uint8_t mac[32];
    esp_err_t e = hmac_sha256((const uint8_t *)token, strlen(token),
                              (const uint8_t *)canonical, strlen(canonical), mac);
    free(token);
    if (e != ESP_OK)
        return ESP_FAIL;

    uint8_t given[32];
    if (hex_to_bin(sig_s, given, sizeof(given)) != (int)sizeof(given))
        return ESP_ERR_INVALID_ARG;
    if (mbedtls_ct_memcmp(mac, given, 32) != 0)
        return ESP_ERR_INVALID_STATE;

    ctx->kind = UM_AUTH_LOCAL;
    return ESP_OK;
}

/* =====================================================================
   Enforcement
   ===================================================================== */
/* Право — это имя capability из um_capabilities.c (inp1, out3, adc1 …).
 * Для /api/conf?section=… секция уже совпадает с именем capability,
 * кроме legacy-значения adc, которое соответствует capability ai. */
static const char *section_to_perm(const char *section)
{
    if (!section)
        return NULL;
    if (!strcmp(section, "adc"))
        return "ai";
    return um_capabilities_has_by_name(section) ? section : NULL;
}

bool um_trust_enforce(const um_auth_ctx_t *ctx, httpd_req_t *req, cJSON *input)
{
    if (ctx->kind == UM_AUTH_LOCAL)
        return true;
    if (ctx->kind != UM_AUTH_PEER)
        return false;

    const char *uri = req->uri;

    /* Peer'ам запрещено всё «административное» */
    if (!strncmp(uri, "/api/configuration", 18))
        return false;
    if (!strncmp(uri, "/api/reboot", 11))
        return false;
    if (!strncmp(uri, "/api/ota", 8))
        return false;
    if (!strncmp(uri, "/api/trust", 9))
        return false;
    /* Сброс ошибки котла — только локально (Bearer-токен). */
    if (!strncmp(uri, "/api/opentherm", 14))
        return false;
    if (!strncmp(uri, "/api/automations", 16))
        return false;
    /* POST /api/settings: peer'ам доступна только секция opentherm
     * (Management котла). Остальные секции остаются админскими. */
    if (!strncmp(uri, "/api/settings", 13))
    {
        cJSON *setting = input ? cJSON_GetObjectItem(input, "setting") : NULL;
        if (cJSON_IsString(setting) && !strcmp(setting->valuestring, "opentherm"))
            return um_trust_peer_has(ctx->peer_id, "opentherm");
        ESP_LOGW(TAG, "Peer %s denied /api/settings section='%s'",
                 ctx->peer_id,
                 cJSON_IsString(setting) ? setting->valuestring : "<none>");
        return false;
    }
    if (!strncmp(uri, "/api/login", 10))
        return false;

    /* POST /api/state: capability и есть право (inp1, out3, adc1 …) */
    if (!strncmp(uri, "/api/state", 10))
    {
        cJSON *cap = input ? cJSON_GetObjectItem(input, "capability") : NULL;
        if (!cJSON_IsString(cap))
            return false;
        const char *perm = cap->valuestring;
        if (!um_capabilities_has_by_name(perm))
        {
            ESP_LOGW(TAG, "Peer %s: unknown capability '%s' for /api/state",
                     ctx->peer_id, perm);
            return false;
        }
        if (!um_trust_peer_has(ctx->peer_id, perm))
        {
            ESP_LOGW(TAG, "Peer %s denied /api/state capability='%s' "
                          "(need permission '%s')", ctx->peer_id, perm, perm);
            return false;
        }
        return true;
    }

    /* POST /api/switch: право = конкретный канал outN / ocN */
    if (!strncmp(uri, "/api/switch", 11))
    {
        cJSON *mode = input ? cJSON_GetObjectItem(input, "mode") : NULL;
        cJSON *index = input ? cJSON_GetObjectItem(input, "index") : NULL;
        if (!cJSON_IsString(mode) || !cJSON_IsNumber(index))
            return false;
        char perm[16];
        if (!strcmp(mode->valuestring, "outputs"))
            snprintf(perm, sizeof(perm), "out%d", index->valueint);
        else if (!strcmp(mode->valuestring, "opencollectors"))
            snprintf(perm, sizeof(perm), "oc%d", index->valueint);
        else
            return false;
        if (!um_capabilities_has_by_name(perm))
        {
            ESP_LOGW(TAG, "Peer %s: unknown switch target '%s'", ctx->peer_id, perm);
            return false;
        }
        if (!um_trust_peer_has(ctx->peer_id, perm))
        {
            ESP_LOGW(TAG, "Peer %s denied /api/switch %s (need permission '%s')",
                     ctx->peer_id, perm, perm);
            return false;
        }
        return true;
    }

    if (!strncmp(uri, "/api/beep", 9))
        return um_trust_peer_has(ctx->peer_id, "buzzer");
    if (!strncmp(uri, "/api/rf/scan", 12))
        return um_trust_peer_has(ctx->peer_id, "rf433");

    /* GET /api/conf?section=… */
    if (!strncmp(uri, "/api/conf", 9))
    {
        char q[128] = {0}, section[32] = {0};
        if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK)
            httpd_query_key_value(q, "section", section, sizeof(section));
        const char *perm = section_to_perm(section);
        return perm && um_trust_peer_has(ctx->peer_id, perm);
    }

    if (!strncmp(uri, "/api/systeminfo", 15))
        return true;
    if (!strncmp(uri, "/api/wifi/scan", 14))
        return false;

    return false;
}

/* =====================================================================
   Pairing (PSK, base32)
   ===================================================================== */
static const char B32[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";

static void b32_encode(const uint8_t *in, size_t n, char *out)
{
    size_t o = 0;
    uint32_t buf = 0;
    int bits = 0;
    for (size_t i = 0; i < n; i++)
    {
        buf = (buf << 8) | in[i];
        bits += 8;
        while (bits >= 5)
        {
            out[o++] = B32[(buf >> (bits - 5)) & 0x1F];
            bits -= 5;
        }
    }
    if (bits > 0)
        out[o++] = B32[(buf << (5 - bits)) & 0x1F];
    out[o] = 0;
}

static int b32_decode(const char *in, uint8_t *out, size_t out_max)
{
    uint32_t buf = 0;
    int bits = 0;
    size_t o = 0;
    for (const char *p = in; *p; p++)
    {
        const char *q = strchr(B32, *p);
        if (!q)
            continue;
        buf = (buf << 5) | (uint32_t)(q - B32);
        bits += 5;
        if (bits >= 8)
        {
            if (o >= out_max)
                return -1;
            out[o++] = (buf >> (bits - 8)) & 0xFF;
            bits -= 8;
        }
    }
    return (int)o;
}

/* Сохранить метаданные уже известного peer'а (права, имя, кэш адреса) */
static void preserve_existing_meta(um_trust_peer_t *p)
{
    const um_trust_peer_t *old = um_trust_get(p->id);
    if (!old)
        return;
    strlcpy(p->name, old->name, sizeof(p->name));
    memcpy(p->perms, old->perms, sizeof(p->perms));
    p->perms_count = old->perms_count;
    strlcpy(p->last_ip, old->last_ip, sizeof(p->last_ip));
    p->last_port = old->last_port;
    p->created_at_ms = old->created_at_ms;
    /* last_seen_ms не переносим: при переспаривании метка «последний раз
     * видели» должна быть текущей, иначе кэш адреса сразу просрочен. */
}

esp_err_t um_trust_pair_generate(char *out_str, size_t out_len)
{
    if (!out_str || out_len < 80)
        return ESP_ERR_INVALID_ARG;
    int slot = -1;
    int64_t now = now_ms();
    for (int i = 0; i < PAIR_SLOTS; i++)
    {
        if (!s_pairs[i].used)
        {
            slot = i;
            break;
        }
        /* Освобождаем слот, если срок действия кода истёк */
        if (s_pairs[i].expires_ms <= now)
        {
            s_pairs[i].used = false;
            slot = i;
            break;
        }
    }
    if (slot < 0)
        return ESP_ERR_NO_MEM;

    pair_slot_t *ps = &s_pairs[slot];
    esp_fill_random(ps->secret, sizeof(ps->secret));
    ps->expires_ms = now_ms() + 5LL * 60 * 1000;
    ps->used = false;

    char b32[64] = {0};
    b32_encode(ps->secret, sizeof(ps->secret), b32);

    snprintf(out_str, out_len, "%s:%s", s_self_id, b32);
    ESP_LOGI(TAG, "Pair string generated (valid 5 min)");
    return ESP_OK;
}

esp_err_t um_trust_pair_consume(const char *pair_str,
                                char *out_peer_id, size_t out_peer_id_len)
{
    if (!pair_str)
        return ESP_ERR_INVALID_ARG;
    const char *colon = strchr(pair_str, ':');
    if (!colon)
        return ESP_ERR_INVALID_ARG;

    size_t id_len = colon - pair_str;
    if (id_len == 0 || id_len >= UM_TRUST_ID_MAX)
        return ESP_ERR_INVALID_ARG;

    uint8_t secret[UM_TRUST_SECRET_LEN];
    if (b32_decode(colon + 1, secret, sizeof(secret)) != (int)sizeof(secret))
        return ESP_ERR_INVALID_ARG;

    um_trust_peer_t p = {0};
    strlcpy(p.id, pair_str, id_len + 1);
    if (s_self_id[0] && !strcmp(p.id, s_self_id))
        return ESP_ERR_INVALID_ARG; /* нельзя сопрягаться с самим собой */
    strlcpy(p.name, p.id, sizeof(p.name));
    memcpy(p.secret, secret, sizeof(secret));
    p.created_at_ms = now_ms();
    preserve_existing_meta(&p);

    if (out_peer_id && out_peer_id_len)
        strlcpy(out_peer_id, p.id, out_peer_id_len);
    return um_trust_add_or_update(&p);
}

/* =====================================================================
   Peers CRUD
   ===================================================================== */
const um_trust_peer_t *um_trust_get(const char *peer_id)
{
    if (!peer_id)
        return NULL;
    for (int i = 0; i < s_peer_count; i++)
        if (!strcmp(s_peers[i].id, peer_id))
            return &s_peers[i];
    return NULL;
}

int um_trust_list(const um_trust_peer_t **out, int max)
{
    int n = s_peer_count < max ? s_peer_count : max;
    for (int i = 0; i < n; i++)
        out[i] = &s_peers[i];
    return n;
}

esp_err_t um_trust_add_or_update(const um_trust_peer_t *peer)
{
    if (!peer || !peer->id[0])
        return ESP_ERR_INVALID_ARG;
    if (strcmp(peer->id, UM_TRUST_ADMIN_ID) == 0)
        return ESP_ERR_INVALID_ARG; /* зарезервировано за администратором */
    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE)
        return ESP_FAIL;

    esp_err_t ret = ESP_OK;
    int idx = -1;
    for (int i = 0; i < s_peer_count; i++)
        if (!strcmp(s_peers[i].id, peer->id))
        {
            idx = i;
            break;
        }

    if (idx < 0)
    {
        if (s_peer_count >= UM_TRUST_MAX_PEERS)
        {
            ret = ESP_ERR_NO_MEM;
            goto out;
        }
        idx = s_peer_count++;
    }
    s_peers[idx] = *peer;
    ret = spiffs_save_locked(); /* синхронно сохраняем — операция редкая */

out:
    xSemaphoreGive(s_lock);
    return ret;
}

esp_err_t um_trust_remove(const char *peer_id)
{
    if (!peer_id)
        return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE)
        return ESP_FAIL;

    int idx = -1;
    for (int i = 0; i < s_peer_count; i++)
        if (!strcmp(s_peers[i].id, peer_id))
        {
            idx = i;
            break;
        }

    if (idx < 0)
    {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_FOUND;
    }

    ESP_LOGW(TAG, "Peer removed: %s", peer_id);
    for (int i = idx; i < s_peer_count - 1; i++)
        s_peers[i] = s_peers[i + 1];
    s_peer_count--;
    esp_err_t e = spiffs_save_locked();

    xSemaphoreGive(s_lock);
    return e;
}

/* Валидация права: это должно быть имя capability из um_capabilities.c.
 * Короткие псевдонимы (in/out/adc/oc) больше не принимаются —
 * используйте inpN/outN/adcN/ocN, onewire, rf433, opentherm и т.д. */
static bool perm_is_valid_cap(const char *perm)
{
    return perm && um_capabilities_has_by_name(perm);
}

esp_err_t um_trust_set_perms(const char *peer_id, const char *const *perms, int n)
{
    if (!peer_id)
        return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE)
        return ESP_FAIL;

    int idx = -1;
    for (int i = 0; i < s_peer_count; i++)
        if (!strcmp(s_peers[i].id, peer_id))
        {
            idx = i;
            break;
        }

    if (idx < 0)
    {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_FOUND;
    }

    if (n > UM_TRUST_PERMS_MAX)
        n = UM_TRUST_PERMS_MAX;

    /* Валидируем все права против списка capabilities устройства перед записью */
    for (int i = 0; i < n; i++)
    {
        if (!perms[i])
            continue;
        if (!perm_is_valid_cap(perms[i]))
        {
            ESP_LOGW(TAG, "Permission '%s' rejected: not an enabled capability",
                     perms[i]);
            xSemaphoreGive(s_lock);
            return ESP_ERR_INVALID_ARG;
        }
    }

    s_peers[idx].perms_count = 0;
    for (int i = 0; i < n; i++)
    {
        if (!perms[i])
            continue;
        strlcpy(s_peers[idx].perms[s_peers[idx].perms_count],
                perms[i], UM_TRUST_PERM_LEN_MAX);
        s_peers[idx].perms_count++;
    }
    esp_err_t e = spiffs_save_locked();

    xSemaphoreGive(s_lock);
    return e;
}

bool um_trust_peer_has(const char *peer_id, const char *cap)
{
    if (!peer_id || !cap)
        return false;
    const um_trust_peer_t *p = um_trust_get(peer_id);
    if (!p)
        return false;
    for (int i = 0; i < p->perms_count; i++)
        if (!strcmp(p->perms[i], cap))
            return true;
    return false;
}

/* IP обновляется часто — только в RAM. Персист при реальной смене адреса
   делает um_trust_update_ip_and_save() из контекста задачи/HTTP-хендлера. */
esp_err_t um_trust_update_ip(const char *peer_id,
                             const char *ip, uint16_t port)
{
    if (!peer_id || !ip)
        return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE)
        return ESP_FAIL;

    int idx = -1;
    for (int i = 0; i < s_peer_count; i++)
        if (!strcmp(s_peers[i].id, peer_id))
        {
            idx = i;
            break;
        }

    if (idx < 0)
    {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_FOUND;
    }

    if (strcmp(s_peers[idx].last_ip, ip) != 0 || s_peers[idx].last_port != port)
    {
        strlcpy(s_peers[idx].last_ip, ip, sizeof(s_peers[idx].last_ip));
        s_peers[idx].last_port = port ? port : 80;
    }
    s_peers[idx].last_seen_ms = now_ms();

    xSemaphoreGive(s_lock);
    return ESP_OK;
}

/* Персист только при реальной смене адреса. Вызывается из UDP-листенера
 * и HTTP-прокси — не из таймеров, чтобы не грузить стек Tmr Svc. */
esp_err_t um_trust_update_ip_and_save(const char *peer_id,
                                      const char *ip, uint16_t port)
{
    if (!peer_id || !ip)
        return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE)
        return ESP_FAIL;

    int idx = -1;
    for (int i = 0; i < s_peer_count; i++)
        if (!strcmp(s_peers[i].id, peer_id))
        {
            idx = i;
            break;
        }

    if (idx < 0)
    {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_FOUND;
    }

    uint16_t new_port = port ? port : 80;
    bool changed = strcmp(s_peers[idx].last_ip, ip) != 0 ||
                   s_peers[idx].last_port != new_port;

    if (!changed)
    {
        s_peers[idx].last_seen_ms = now_ms();
        xSemaphoreGive(s_lock);
        return ESP_OK;
    }

    strlcpy(s_peers[idx].last_ip, ip, sizeof(s_peers[idx].last_ip));
    s_peers[idx].last_port = new_port;
    s_peers[idx].last_seen_ms = now_ms();

    esp_err_t e = spiffs_save_locked();
    if (e != ESP_OK)
        ESP_LOGW(TAG, "Failed to save IP change for %s: %s",
                 peer_id, esp_err_to_name(e));

    xSemaphoreGive(s_lock);
    return e;
}

/* =====================================================================
   Init
   ===================================================================== */
esp_err_t um_trust_init(void)
{
    if (s_lock)
        return ESP_OK;

    s_lock = xSemaphoreCreateMutex();
    if (!s_lock)
        return ESP_ERR_NO_MEM;

    char *hn = NULL;
    if (um_helpers_get_hostname(&hn) == ESP_OK && hn)
    {
        strlcpy(s_self_id, hn, sizeof(s_self_id));
        free(hn);
    }
    else
    {
        strlcpy(s_self_id, "umni-unknown", sizeof(s_self_id));
    }

    /* SPIFFS должен быть уже смонтирован выше (um_storage_init) */
    spiffs_load();

    /* Фоновых таймеров нет: адреса обновляются из UDP-событий
       и при принудительном mDNS-резолве через REST. */
    ESP_LOGI(TAG, "Trust init: self=%s, peers=%d", s_self_id, s_peer_count);
    return ESP_OK;
}

const char *um_trust_get_self_id(void)
{
    return s_self_id;
}

static bool httpd_req_get_peer_ip(httpd_req_t *req, char *ip, size_t ip_len)
{
    if (!req || !ip || ip_len < 16)
        return false;

    int fd = httpd_req_to_sockfd(req);
    struct sockaddr_storage addr = {0};
    socklen_t addr_len = sizeof(addr);
    if (getpeername(fd, (struct sockaddr *)&addr, &addr_len) != 0)
        return false;

    if (addr.ss_family == AF_INET)
    {
        struct sockaddr_in *a = (struct sockaddr_in *)&addr;
        uint8_t *b = (uint8_t *)&a->sin_addr.s_addr;
        snprintf(ip, ip_len, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
        return true;
    }

    if (addr.ss_family == AF_INET6)
    {
        const struct sockaddr_in6 *a6 = (const struct sockaddr_in6 *)&addr;
        const uint8_t *b = (const uint8_t *)&a6->sin6_addr;

        /* ESP-IDF httpd слушает AF_INET6 dual-stack (CONFIG_LWIP_IPV6),
         * поэтому IPv4-клиент приходит как ::ffff:a.b.c.d. Без этой ветки
         * last_ip у пира оставался пустым ("ip=-"). */
        bool mapped = true;
        for (int i = 0; i < 10; i++)
        {
            if (b[i] != 0)
            {
                mapped = false;
                break;
            }
        }
        if (mapped && b[10] == 0xFF && b[11] == 0xFF)
        {
            snprintf(ip, ip_len, "%u.%u.%u.%u", b[12], b[13], b[14], b[15]);
            return true;
        }

        if (inet_ntop(AF_INET6, &a6->sin6_addr, ip, (socklen_t)ip_len) != NULL)
            return true;
    }
    return false;
}

/* =====================================================================
   Peer-confirmed pairing (приём «висящего» секрета)
   ===================================================================== */
esp_err_t um_trust_pair_confirm(httpd_req_t *req,
                                const uint8_t *body, size_t body_len,
                                um_auth_ctx_t *ctx)
{
    if (!req)
        return ESP_ERR_INVALID_ARG;

    char dev[UM_TRUST_ID_MAX] = {0};
    char ts_s[24] = {0};
    char nonce_s[UM_TRUST_NONCE_LEN * 2 + 1] = {0};
    char sig_s[UM_TRUST_SIG_HEX_LEN] = {0};

    if (httpd_req_get_hdr_value_str(req, "X-UMNI-Device", dev, sizeof(dev)) != ESP_OK ||
        httpd_req_get_hdr_value_str(req, "X-UMNI-Timestamp", ts_s, sizeof(ts_s)) != ESP_OK ||
        httpd_req_get_hdr_value_str(req, "X-UMNI-Nonce", nonce_s, sizeof(nonce_s)) != ESP_OK ||
        httpd_req_get_hdr_value_str(req, "X-UMNI-Signature", sig_s, sizeof(sig_s)) != ESP_OK)
        return ESP_ERR_NOT_FOUND;

    int64_t ts = atoll(ts_s);
    int64_t now = now_ms();
    if (llabs(now - ts) > UM_TRUST_TS_WINDOW_MS)
        return ESP_ERR_INVALID_STATE;

    uint8_t nonce[UM_TRUST_NONCE_LEN];
    if (hex_to_bin(nonce_s, nonce, sizeof(nonce)) != (int)sizeof(nonce))
        return ESP_ERR_INVALID_ARG;

    uint8_t body_hash[32];
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    mbedtls_md(md, body, body_len, body_hash);
    char body_hash_hex[65];
    bin_to_hex(body_hash, 32, body_hash_hex);

    char canonical[768];
    snprintf(canonical, sizeof(canonical),
             "UMNI1\n%s\n%s\n%s\n%s\n%s",
             http_method_str(req->method), req->uri,
             ts_s, nonce_s, body_hash_hex);

    uint8_t given[32];
    if (hex_to_bin(sig_s, given, sizeof(given)) != (int)sizeof(given))
        return ESP_ERR_INVALID_ARG;

    uint8_t matched[UM_TRUST_SECRET_LEN];
    bool found = false;

    for (int i = 0; i < PAIR_SLOTS; i++)
    {
        if (s_pairs[i].used || s_pairs[i].expires_ms <= now)
            continue;

        uint8_t mac[32];
        if (hmac_sha256(s_pairs[i].secret, UM_TRUST_SECRET_LEN,
                        (const uint8_t *)canonical, strlen(canonical), mac) != ESP_OK)
            continue;
        if (mbedtls_ct_memcmp(mac, given, 32) != 0)
            continue;

        /* Секрет совпал — одноразовый: забираем его и освобождаем слот,
           чтобы он не «протёк» и мог быть переиспользован для нового кода */
        memcpy(matched, s_pairs[i].secret, UM_TRUST_SECRET_LEN);
        s_pairs[i].used = false;
        s_pairs[i].expires_ms = 0;
        found = true;
        break;
    }

    if (!found)
        return ESP_ERR_NOT_FOUND;

    if (s_self_id[0] && !strcmp(dev, s_self_id))
        return ESP_ERR_INVALID_ARG; /* нельзя сопрягаться с самим собой */

    um_trust_peer_t p = {0};
    strlcpy(p.id, dev, sizeof(p.id));
    strlcpy(p.name, dev, sizeof(p.name));
    memcpy(p.secret, matched, UM_TRUST_SECRET_LEN);
    p.last_seen_ms = now;
    p.created_at_ms = now;
    preserve_existing_meta(&p);

    if (um_trust_add_or_update(&p) != ESP_OK)
        return ESP_FAIL;

    char peer_ip[UM_TRUST_IP_LEN] = {0};
    if (httpd_req_get_peer_ip(req, peer_ip, sizeof(peer_ip)))
    {
        esp_err_t ip_err = um_trust_update_ip_and_save(dev, peer_ip, 80);
        if (ip_err != ESP_OK)
            ESP_LOGW(TAG, "Paired peer %s IP save failed: %s", dev, esp_err_to_name(ip_err));
    }

    if (ctx)
    {
        ctx->kind = UM_AUTH_PEER;
        strlcpy(ctx->peer_id, dev, sizeof(ctx->peer_id));
    }
    ESP_LOGI(TAG, "Paired: registered peer %s (ip=%s)", dev, peer_ip[0] ? peer_ip : "-");
    return ESP_OK;
}

/* =====================================================================
   HTTP-клиент к peer'у (резолв id->IP, подпись, запрос)
   ===================================================================== */
static esp_err_t peer_resolve_addr(const um_trust_peer_t *peer,
                                   char *ip, size_t ip_len, uint16_t *port,
                                   bool force)
{
    *port = peer->last_port ? peer->last_port : 80;

    /* Быстрый путь: свежий кэш. mDNS-опрос занимает до 2 с, поэтому
     * на каждый state/switch его делать нельзя. Кэш обновляется из
     * входящих UDP-событий пиров и при неудачной первой попытке. */
    if (!force && peer->last_ip[0])
    {
        int64_t age = now_ms() - peer->last_seen_ms;
        if (age >= 0 && age < UM_TRUST_IP_TTL_MS)
        {
            strlcpy(ip, peer->last_ip, ip_len);
            return ESP_OK;
        }
    }

    if (um_sockets_resolve(peer->id, ip, ip_len, port) == ESP_OK)
    {
        um_trust_update_ip_and_save(peer->id, ip, *port);
        return ESP_OK;
    }

    /* mDNS не ответил — используем кэш предыдущего адреса */
    if (peer->last_ip[0])
    {
        strlcpy(ip, peer->last_ip, ip_len);
        return ESP_OK;
    }
    return ESP_ERR_NOT_FOUND;
}

esp_err_t um_trust_resolve_peer(const char *peer_id,
                                char *ip, size_t ip_len, uint16_t *port)
{
    const um_trust_peer_t *peer = um_trust_get(peer_id);
    if (!peer || !ip || ip_len == 0 || !port)
        return ESP_ERR_INVALID_ARG;
    return peer_resolve_addr(peer, ip, ip_len, port, false);
}

/* esp_http_client_perform() в ESP-IDF 6.0 дочитывает тело ответа сам и
 * очищает внутренний кэш, поэтому esp_http_client_read() после perform()
 * возвращает 0. Тело нужно собирать в HTTP_EVENT_ON_DATA. */
typedef struct
{
    char *buf;
    size_t len;
    size_t cap;
    bool truncated;
} peer_resp_ctx_t;

static esp_err_t peer_http_event_handler(esp_http_client_event_t *evt)
{
    if (evt->event_id != HTTP_EVENT_ON_DATA || !evt->data || evt->data_len <= 0)
        return ESP_OK;

    peer_resp_ctx_t *ctx = (peer_resp_ctx_t *)evt->user_data;
    if (!ctx || !ctx->buf)
        return ESP_OK;

    /* Буфер растёт по мере данных: для маленьких ответов не держим 32 КБ. */
    const size_t max_cap = 32768;
    size_t n = (size_t)evt->data_len;
    size_t need = ctx->len + n;

    if (need + 1 > ctx->cap)
    {
        size_t new_cap = ctx->cap ? ctx->cap : 256;
        while (new_cap < need + 1 && new_cap < max_cap)
            new_cap *= 2;
        if (new_cap > max_cap)
            new_cap = max_cap;

        if (need + 1 > new_cap)
        {
            n = new_cap > ctx->len ? new_cap - ctx->len : 0;
            ctx->truncated = true;
        }
        if (n > 0)
        {
            char *tmp = realloc(ctx->buf, new_cap + 1);
            if (!tmp)
            {
                ctx->truncated = true;
                return ESP_OK;
            }
            ctx->buf = tmp;
            ctx->cap = new_cap;
        }
    }

    if (n > 0)
    {
        memcpy(ctx->buf + ctx->len, evt->data, n);
        ctx->len += n;
        ctx->buf[ctx->len] = 0;
    }
    return ESP_OK;
}

static esp_err_t call_peer_impl(const char *peer_id,
                                const char *ip_override,
                                uint16_t port_override,
                                const char *method,
                                const char *path,
                                const char *body,
                                char **resp_out)
{
    if (!peer_id || !method || !path)
        return ESP_ERR_INVALID_ARG;

    const um_trust_peer_t *peer = um_trust_get(peer_id);
    if (!peer)
        return ESP_ERR_NOT_FOUND;
    if (resp_out)
        *resp_out = NULL;

    const uint8_t *b = (const uint8_t *)(body ? body : "");
    size_t blen = body ? strlen(body) : 0;
    esp_err_t last_err = ESP_FAIL;

    /* Попытка 0 — из кэша (быстро). Попытка 1 — принудительный mDNS
     * и новый HTTP-запрос, если кэшенный адрес оказался устаревшим. */
    for (int attempt = 0; attempt < 2; attempt++)
    {
        char ip[UM_TRUST_IP_LEN] = {0};
        uint16_t port = 80;
        int64_t t0 = esp_timer_get_time();

        if (ip_override && ip_override[0])
        {
            /* Явный адрес нужен на этапе сопряжения: mDNS ещё может не знать
             * только что добавленного peer, а кэш last_ip пуст. */
            strlcpy(ip, ip_override, sizeof(ip));
            port = port_override ? port_override : 80;
        }
        else if (peer_resolve_addr(peer, ip, sizeof(ip), &port, attempt > 0) != ESP_OK)
        {
            ESP_LOGW(TAG, "Cannot resolve peer %s", peer_id);
            last_err = ESP_ERR_NOT_FOUND;
            continue;
        }
        int64_t t1 = esp_timer_get_time();

        char sig[UM_TRUST_SIG_HEX_LEN];
        char ts[24];
        char nonce[UM_TRUST_NONCE_LEN * 2 + 1];
        if (um_trust_sign(peer, method, path, b, blen,
                          sig, sizeof(sig), ts, sizeof(ts), nonce, sizeof(nonce)) != ESP_OK)
        {
            last_err = ESP_FAIL;
            continue;
        }

        char url[192];
        snprintf(url, sizeof(url), "http://%s:%u%s", ip, (unsigned)port, path);

        /* Буфер создаём до perform(): в ESP-IDF 6.0 тело приходит
         * только через HTTP_EVENT_ON_DATA. Стартуем с 256 байт и ростим. */
        peer_resp_ctx_t resp_ctx = {0};
        if (resp_out)
        {
            resp_ctx.buf = calloc(1, 257);
            if (!resp_ctx.buf)
            {
                last_err = ESP_ERR_NO_MEM;
                continue;
            }
            resp_ctx.cap = 256;
        }

        esp_http_client_config_t cfg = {
            .url = url,
            .method = strcmp(method, "POST") == 0 ? HTTP_METHOD_POST : HTTP_METHOD_GET,
            .timeout_ms = 5000,
            .event_handler = peer_http_event_handler,
            .user_data = resp_out ? &resp_ctx : NULL,
        };

        esp_http_client_handle_t client = esp_http_client_init(&cfg);
        if (!client)
        {
            free(resp_ctx.buf);
            last_err = ESP_ERR_NO_MEM;
            continue;
        }

        esp_http_client_set_header(client, "X-UMNI-Device", s_self_id);
        esp_http_client_set_header(client, "X-UMNI-Timestamp", ts);
        esp_http_client_set_header(client, "X-UMNI-Nonce", nonce);
        esp_http_client_set_header(client, "X-UMNI-Signature", sig);
        esp_http_client_set_header(client, "Content-Type", "application/json");
        if (blen > 0)
            esp_http_client_set_post_field(client, body, blen);

        esp_err_t err = esp_http_client_perform(client);
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "Call %s%s failed: %s", ip, path, esp_err_to_name(err));
            esp_http_client_cleanup(client);
            free(resp_ctx.buf);
            last_err = err;
            continue;
        }

        int status = esp_http_client_get_status_code(client);
        int64_t t2 = esp_timer_get_time();

        ESP_LOGD(TAG, "Peer %s %s resolve=%d ms, http=%d ms, body=%d bytes (HTTP %d)",
                 peer_id, path,
                 (int)((t1 - t0) / 1000), (int)((t2 - t1) / 1000),
                 (int)resp_ctx.len, status);
        if (resp_ctx.len == 0)
            ESP_LOGW(TAG, "Peer %s %s returned empty body (HTTP %d)", peer_id, path, status);
        if (resp_ctx.truncated)
            ESP_LOGW(TAG, "Peer %s %s response truncated at %d bytes",
                     peer_id, path, (int)resp_ctx.len);

        esp_http_client_cleanup(client);

        if (status < 200 || status >= 300)
        {
            ESP_LOGW(TAG, "Peer %s %s -> HTTP %d", peer_id, path, status);
            free(resp_ctx.buf);
            last_err = ESP_FAIL;
            continue;
        }

        if (resp_out)
            *resp_out = resp_ctx.buf; // вызывающий освобождает
        else
            free(resp_ctx.buf);

        um_trust_update_ip_and_save(peer_id, ip, port);
        return ESP_OK;
    }

    ESP_LOGW(TAG, "Peer %s %s failed after 2 attempts", peer_id, path);
    return last_err;
}

esp_err_t um_trust_call_peer(const char *peer_id,
                             const char *method,
                             const char *path,
                             const char *body,
                             char **resp_out)
{
    return call_peer_impl(peer_id, NULL, 0, method, path, body, resp_out);
}

esp_err_t um_trust_call_peer_addr(const char *peer_id,
                                  const char *ip,
                                  uint16_t port,
                                  const char *method,
                                  const char *path,
                                  const char *body,
                                  char **resp_out)
{
    return call_peer_impl(peer_id, ip, port, method, path, body, resp_out);
}

/* =====================================================================
   Хелперы для автоматизаций: действия и чтение состояния peer
   ===================================================================== */

static void peer_json_value_to_float(cJSON *v, float *out, bool *is_bool)
{
    if (is_bool)
        *is_bool = false;
    if (!v || !out)
        return;
    if (cJSON_IsNumber(v))
    {
        *out = (float)v->valuedouble;
    }
    else if (cJSON_IsBool(v))
    {
        *out = cJSON_IsTrue(v) ? 1.0f : 0.0f;
        if (is_bool)
            *is_bool = true;
    }
}

esp_err_t um_trust_peer_execute_action(const char *peer_id,
                                       uint32_t cap,
                                       const char *subtype,
                                       uint8_t action)
{
    if (!peer_id || peer_id[0] == 0)
        return ESP_ERR_INVALID_ARG;

    bool level = action != 0;
    const char *path = NULL;
    cJSON *root = cJSON_CreateObject();
    if (!root)
        return ESP_ERR_NO_MEM;

    if (cap >= UM_CAP_OUT1 && cap <= UM_CAP_OUT8)
    {
        path = "/api/switch";
        cJSON_AddStringToObject(root, "mode", "outputs");
        cJSON_AddNumberToObject(root, "index", (int)(cap - UM_CAP_OUT1 + 1));
        cJSON_AddBoolToObject(root, "level", level);
    }
    else if (cap >= UM_CAP_OC1 && cap <= UM_CAP_OC2)
    {
        path = "/api/switch";
        cJSON_AddStringToObject(root, "mode", "opencollectors");
        cJSON_AddNumberToObject(root, "index", (int)(cap - UM_CAP_OC1 + 1));
        cJSON_AddBoolToObject(root, "level", level);
    }
    else if (cap == UM_CAP_OPENTHERM)
    {
        if (!subtype)
        {
            cJSON_Delete(root);
            return ESP_ERR_INVALID_ARG;
        }
        cJSON *values = cJSON_CreateObject();
        if (!values)
        {
            cJSON_Delete(root);
            return ESP_ERR_NO_MEM;
        }
        if (strcmp(subtype, "ch") == 0)
            cJSON_AddBoolToObject(values, "ch_en", level);
        else if (strcmp(subtype, "dhw") == 0)
            cJSON_AddBoolToObject(values, "dhw_en", level);
        else
        {
            cJSON_Delete(values);
            cJSON_Delete(root);
            return ESP_ERR_INVALID_ARG;
        }
        path = "/api/settings";
        cJSON_AddStringToObject(root, "setting", "opentherm");
        cJSON_AddItemToObject(root, "values", values);
    }
    else
    {
        ESP_LOGW(TAG, "Peer action capability %s is not executable",
                 um_capabilities_get_name((um_capability_t)cap));
        cJSON_Delete(root);
        return ESP_ERR_NOT_SUPPORTED;
    }

    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body)
        return ESP_ERR_NO_MEM;

    char *resp = NULL;
    esp_err_t err = um_trust_call_peer(peer_id, "POST", path, body, &resp);
    free(resp);
    free(body);

    if (err != ESP_OK)
        ESP_LOGW(TAG, "Peer %s action %s failed: %s",
                 peer_id, um_capabilities_get_name((um_capability_t)cap),
                 esp_err_to_name(err));
    return err;
}

esp_err_t um_trust_peer_read_sensor(const char *peer_id,
                                    const char *capability,
                                    const char *subtype,
                                    float *out_value,
                                    bool *out_bool,
                                    int64_t *out_age_ms)
{
    if (!peer_id || !capability || !out_value)
        return ESP_ERR_INVALID_ARG;
    if (out_bool)
        *out_bool = false;
    if (out_age_ms)
        *out_age_ms = 0;

    cJSON *req = cJSON_CreateObject();
    if (!req)
        return ESP_ERR_NO_MEM;
    cJSON_AddStringToObject(req, "capability", capability);
    char *body = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    if (!body)
        return ESP_ERR_NO_MEM;

    char *resp = NULL;
    esp_err_t err = um_trust_call_peer(peer_id, "POST", "/api/state", body, &resp);
    free(body);
    if (err != ESP_OK || !resp)
    {
        free(resp);
        return err == ESP_OK ? ESP_ERR_INVALID_RESPONSE : err;
    }

    cJSON *root = cJSON_Parse(resp);
    free(resp);
    if (!root)
        return ESP_ERR_INVALID_RESPONSE;

    cJSON *data = cJSON_GetObjectItem(root, "data");
    if (!data)
        data = root;
    cJSON *state = cJSON_GetObjectItem(data, "state");
    if (!state)
    {
        cJSON_Delete(root);
        ESP_LOGW(TAG, "Peer %s state response has no 'state' field", peer_id);
        return ESP_ERR_INVALID_RESPONSE;
    }

    bool ok = false;
    if (cJSON_IsArray(state) && subtype && subtype[0])
    {
        for (cJSON *item = state->child; item; item = item->next)
        {
            cJSON *serial = cJSON_GetObjectItem(item, "serial");
            if (!cJSON_IsString(serial) || strcmp(serial->valuestring, subtype) != 0)
                continue;
            cJSON *v = cJSON_GetObjectItem(item, "value");
            if (!cJSON_IsNumber(v) && !cJSON_IsBool(v))
                v = cJSON_GetObjectItem(item, "temp");
            peer_json_value_to_float(v, out_value, out_bool);
            ok = (v != NULL);
            break;
        }
    }
    else if (cJSON_IsObject(state))
    {
        cJSON *v = NULL;
        if (subtype && subtype[0])
        {
            if (strcmp(subtype, "ch") == 0)
                v = cJSON_GetObjectItem(state, "ch_en");
            else if (strcmp(subtype, "dhw") == 0)
                v = cJSON_GetObjectItem(state, "dhw_en");
        }
        if (!v)
            v = cJSON_GetObjectItem(state, "value");
        if (v)
        {
            peer_json_value_to_float(v, out_value, out_bool);
            ok = true;
        }
    }

    cJSON_Delete(root);
    if (!ok)
    {
        ESP_LOGW(TAG, "Peer %s state has no value for capability=%s subtype=%s",
                 peer_id, capability, subtype ? subtype : "");
        return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}

/* =====================================================================
   Web-server handlers for /api/trust endpoints
   ===================================================================== */
static cJSON *peer_to_json(const um_trust_peer_t *p)
{
    cJSON *o = cJSON_CreateObject();
    if (!o)
        return NULL;
    cJSON_AddStringToObject(o, "id", p->id);
    cJSON_AddStringToObject(o, "name", p->name);

    cJSON *perms = cJSON_CreateArray();
    for (int i = 0; i < p->perms_count; i++)
        cJSON_AddItemToArray(perms, cJSON_CreateString(p->perms[i]));
    cJSON_AddItemToObject(o, "permissions", perms);

    cJSON_AddStringToObject(o, "last_ip", p->last_ip);
    cJSON_AddNumberToObject(o, "last_port", p->last_port);
    cJSON_AddNumberToObject(o, "last_seen_ms", (double)p->last_seen_ms);
    cJSON_AddNumberToObject(o, "created_at_ms", (double)p->created_at_ms);
    return o;
}

esp_err_t um_trust_ws_pairs_list(httpd_req_t *req, cJSON **out)
{
    (void)req;
    cJSON *arr = cJSON_CreateArray();
    if (!arr)
        return ESP_ERR_NO_MEM;

    if (s_lock && xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE)
    {
        for (int i = 0; i < s_peer_count; i++)
        {
            cJSON *o = peer_to_json(&s_peers[i]);
            if (o)
                cJSON_AddItemToArray(arr, o);
        }
        xSemaphoreGive(s_lock);
    }

    *out = arr;
    return ESP_OK;
}

esp_err_t um_trust_ws_pair_generate(httpd_req_t *req, cJSON *in, cJSON **out)
{
    (void)req;
    (void)in;

    char pair[128] = {0};
    esp_err_t e = um_trust_pair_generate(pair, sizeof(pair));
    if (e != ESP_OK)
        return e;

    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "pair", pair);
    cJSON_AddNumberToObject(o, "expires_in", 300);
    *out = o;
    return ESP_OK;
}

esp_err_t um_trust_ws_pair_consume(httpd_req_t *req, cJSON *in, cJSON **out)
{
    (void)req;
    if (!cJSON_IsObject(in))
        return ESP_ERR_INVALID_ARG;

    cJSON *jpair = cJSON_GetObjectItem(in, "pair");
    if (!cJSON_IsString(jpair))
        return ESP_ERR_INVALID_ARG;

    char peer_id[UM_TRUST_ID_MAX] = {0};
    esp_err_t e = um_trust_pair_consume(jpair->valuestring, peer_id, sizeof(peer_id));
    if (e != ESP_OK)
        return e;

    /* Сообщаем peer'у о себе, чтобы он тоже добавил нас как доверенное.
     * ip/port из запроса необязательны, но спасают, когда mDNS ещё не
     * знает свежесозданного пира и кэш last_ip пуст. */
    char peer_ip[UM_TRUST_IP_LEN] = {0};
    uint16_t peer_port = 80;
    cJSON *jip = cJSON_GetObjectItem(in, "ip");
    cJSON *jport = cJSON_GetObjectItem(in, "port");
    if (cJSON_IsString(jip))
        strlcpy(peer_ip, jip->valuestring, sizeof(peer_ip));
    if (cJSON_IsNumber(jport) && jport->valueint > 0 && jport->valueint <= 65535)
        peer_port = (uint16_t)jport->valueint;

    bool confirmed = false;
    char *resp = NULL;
    esp_err_t confirm_err = um_trust_call_peer_addr(
        peer_id, peer_ip[0] ? peer_ip : NULL, peer_port,
        "POST", "/api/trust/confirm", "{}", &resp);
    if (confirm_err == ESP_OK)
        confirmed = true;
    else
        ESP_LOGW(TAG, "Pair confirm to %s failed: %s", peer_id,
                 esp_err_to_name(confirm_err));
    free(resp);

    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "peer", peer_id);
    cJSON_AddBoolToObject(o, "confirmed", confirmed);
    if (!confirmed)
        cJSON_AddStringToObject(o, "confirm_error", esp_err_to_name(confirm_err));
    *out = o;
    return ESP_OK;
}

esp_err_t um_trust_ws_pair_confirm(httpd_req_t *req, cJSON *in, cJSON **out)
{
    (void)in;
    char dev[UM_TRUST_ID_MAX] = {0};
    httpd_req_get_hdr_value_str(req, "X-UMNI-Device", dev, sizeof(dev));

    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "peer", dev);
    cJSON_AddBoolToObject(o, "paired", true);
    *out = o;
    return ESP_OK;
}

esp_err_t um_trust_ws_peer_update(httpd_req_t *req, cJSON *in, cJSON **out)
{
    (void)req;
    if (!cJSON_IsObject(in))
        return ESP_ERR_INVALID_ARG;

    cJSON *id = cJSON_GetObjectItem(in, "id");
    if (!cJSON_IsString(id))
        return ESP_ERR_INVALID_ARG;

    const um_trust_peer_t *peer = um_trust_get(id->valuestring);
    if (!peer)
        return ESP_ERR_NOT_FOUND;

    cJSON *jname = cJSON_GetObjectItem(in, "name");
    if (cJSON_IsString(jname))
    {
        um_trust_peer_t tmp = *peer;
        strlcpy(tmp.name, jname->valuestring, sizeof(tmp.name));
        um_trust_add_or_update(&tmp);
    }

    cJSON *jperms = cJSON_GetObjectItem(in, "permissions");
    if (cJSON_IsArray(jperms))
    {
        const char *perms[UM_TRUST_PERMS_MAX];
        int n = 0;
        cJSON *it = NULL;
        cJSON_ArrayForEach(it, jperms)
        {
            if (cJSON_IsString(it) && n < UM_TRUST_PERMS_MAX)
                perms[n++] = it->valuestring;
        }
        esp_err_t e = um_trust_set_perms(id->valuestring, perms, n);
        if (e != ESP_OK)
            return e;
    }

    *out = peer_to_json(um_trust_get(id->valuestring));
    return ESP_OK;
}

esp_err_t um_trust_ws_peer_delete(httpd_req_t *req, cJSON **out)
{
    char q[128] = {0};
    char id[UM_TRUST_ID_MAX] = {0};
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK)
        httpd_query_key_value(q, "id", id, sizeof(id));

    if (!id[0])
        return ESP_ERR_INVALID_ARG;

    esp_err_t e = um_trust_remove(id);
    if (e != ESP_OK)
        return e;

    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "id", id);
    *out = o;
    return ESP_OK;
}

esp_err_t um_trust_ws_peer_state(httpd_req_t *req, cJSON *in, cJSON **out)
{
    (void)req;
    if (!cJSON_IsObject(in))
        return ESP_ERR_INVALID_ARG;

    cJSON *id = cJSON_GetObjectItem(in, "id");
    cJSON *cap = cJSON_GetObjectItem(in, "capability");
    if (!cJSON_IsString(id) || !cJSON_IsString(cap))
        return ESP_ERR_INVALID_ARG;

    cJSON *req_obj = cJSON_CreateObject();
    cJSON_AddStringToObject(req_obj, "capability", cap->valuestring);
    char *req_body = cJSON_PrintUnformatted(req_obj);
    cJSON_Delete(req_obj);

    char *resp = NULL;
    esp_err_t e = um_trust_call_peer(id->valuestring, "POST", "/api/state", req_body, &resp);
    free(req_body);
    if (e != ESP_OK)
    {
        free(resp);
        return e;
    }

    cJSON *parsed = resp ? cJSON_Parse(resp) : NULL;
    if (!parsed)
    {
        ESP_LOGW(TAG, "Peer %s /api/state returned invalid JSON: %.256s",
                 id->valuestring, resp ? resp : "<empty>");
        free(resp);
        return ESP_ERR_INVALID_RESPONSE;
    }
    free(resp);

    *out = parsed;
    return ESP_OK;
}

esp_err_t um_trust_ws_peer_switch(httpd_req_t *req, cJSON *in, cJSON **out)
{
    (void)req;
    if (!cJSON_IsObject(in))
        return ESP_ERR_INVALID_ARG;

    cJSON *id = cJSON_GetObjectItem(in, "id");
    cJSON *mode = cJSON_GetObjectItem(in, "mode");
    cJSON *index = cJSON_GetObjectItem(in, "index");
    cJSON *level = cJSON_GetObjectItem(in, "level");
    if (!cJSON_IsString(id) || !cJSON_IsString(mode))
        return ESP_ERR_INVALID_ARG;

    cJSON *req_obj = cJSON_CreateObject();
    cJSON_AddStringToObject(req_obj, "mode", mode->valuestring);
    if (cJSON_IsNumber(index))
        cJSON_AddNumberToObject(req_obj, "index", index->valueint);
    if (cJSON_IsBool(level))
        cJSON_AddBoolToObject(req_obj, "level", cJSON_IsTrue(level));
    char *req_body = cJSON_PrintUnformatted(req_obj);
    cJSON_Delete(req_obj);

    char *resp = NULL;
    esp_err_t e = um_trust_call_peer(id->valuestring, "POST", "/api/switch", req_body, &resp);
    free(req_body);
    if (e != ESP_OK)
    {
        free(resp);
        return e;
    }

    cJSON *parsed = resp ? cJSON_Parse(resp) : NULL;
    free(resp);
    if (!parsed)
    {
        *out = cJSON_CreateObject();
        return ESP_OK;
    }

    *out = parsed;
    return ESP_OK;
}

/* Универсальный прокси: {"id":"...", ...поля запроса...} -> peer: POST path */
static esp_err_t ws_peer_call_json(const char *path, cJSON *in, cJSON **out)
{
    if (!path || !cJSON_IsObject(in))
        return ESP_ERR_INVALID_ARG;

    cJSON *id = cJSON_GetObjectItem(in, "id");
    if (!cJSON_IsString(id) || !id->valuestring || !id->valuestring[0])
        return ESP_ERR_INVALID_ARG;

    cJSON *body_obj = cJSON_Duplicate(in, true);
    if (!body_obj)
        return ESP_ERR_NO_MEM;
    cJSON_DeleteItemFromObject(body_obj, "id");
    char *body = cJSON_PrintUnformatted(body_obj);
    cJSON_Delete(body_obj);
    if (!body)
        return ESP_ERR_NO_MEM;

    char *resp = NULL;
    esp_err_t e = um_trust_call_peer(id->valuestring, "POST", path, body, &resp);
    free(body);
    if (e != ESP_OK)
    {
        free(resp);
        return e;
    }

    cJSON *parsed = resp ? cJSON_Parse(resp) : NULL;
    free(resp);
    if (!parsed)
        parsed = cJSON_CreateObject();
    if (!parsed)
        return ESP_ERR_NO_MEM;

    *out = parsed;
    return ESP_OK;
}

esp_err_t um_trust_ws_peer_opentherm(httpd_req_t *req, cJSON *in, cJSON **out)
{
    (void)req;
    if (!cJSON_IsObject(in))
        return ESP_ERR_INVALID_ARG;

    cJSON *id = cJSON_GetObjectItem(in, "id");
    if (!cJSON_IsString(id) || !id->valuestring || !id->valuestring[0])
        return ESP_ERR_INVALID_ARG;

    /* Проксируем в существующий POST /api/settings, секция opentherm.
     * Принимаем как плоские поля {"ch_en":true,...}, так и уже готовый
     * объект {"values":{...}} — секция всё равно принудительно opentherm. */
    cJSON *root = cJSON_CreateObject();
    cJSON *values = cJSON_CreateObject();
    if (!root || !values)
    {
        cJSON_Delete(values);
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddStringToObject(root, "setting", "opentherm");

    cJSON *provided = cJSON_GetObjectItem(in, "values");
    if (cJSON_IsObject(provided))
    {
        cJSON *dup = cJSON_Duplicate(provided, true);
        if (!dup)
        {
            cJSON_Delete(values);
            cJSON_Delete(root);
            return ESP_ERR_NO_MEM;
        }
        cJSON_Delete(values);
        values = dup;
    }
    else
    {
        for (cJSON *it = in->child; it; it = it->next)
        {
            if (!it->string || !strcmp(it->string, "id"))
                continue;
            cJSON *dup = cJSON_Duplicate(it, true);
            if (!dup)
            {
                cJSON_Delete(values);
                cJSON_Delete(root);
                return ESP_ERR_NO_MEM;
            }
            cJSON_AddItemToObject(values, it->string, dup);
        }
    }
    cJSON_AddItemToObject(root, "values", values); // root владеет values

    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body)
        return ESP_ERR_NO_MEM;

    char *resp = NULL;
    esp_err_t e = um_trust_call_peer(id->valuestring, "POST", "/api/settings", body, &resp);
    free(body);
    if (e != ESP_OK)
    {
        free(resp);
        return e;
    }

    cJSON *parsed = resp ? cJSON_Parse(resp) : NULL;
    free(resp);
    if (!parsed)
        parsed = cJSON_CreateObject();
    if (!parsed)
        return ESP_ERR_NO_MEM;

    *out = parsed;
    return ESP_OK;
}

esp_err_t um_trust_ws_peer_rf_scan(httpd_req_t *req, cJSON *in, cJSON **out)
{
    (void)req;
    return ws_peer_call_json("/api/rf/scan", in, out);
}