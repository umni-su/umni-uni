// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

#include "um_sockets.h"
#include "lwip/sockets.h"
#include "mdns.h"
#include "um_helpers.h"
#include "um_nvs.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/timers.h"
#include "freertos/semphr.h"
#include "psa/crypto.h"
#include "cJSON.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <inttypes.h>

static const char *TAG = "sockets";
static char discovered_ips[MAX_REMOTE_SERVERS][16];
static int discovered_count = 0;
static bool s_broadcast_mode = false;
static TimerHandle_t discovery_timer;

bool udp_socket_ready = false;

uint16_t socket_port = 0;

static char s_syslog_token[128] = {0};
static portMUX_TYPE s_syslog_token_lock = portMUX_INITIALIZER_UNLOCKED;

static void um_sockets_copy_token_locked(const char *token)
{
    portENTER_CRITICAL(&s_syslog_token_lock);
    if (token && token[0] != '\0')
    {
        strlcpy(s_syslog_token, token, sizeof(s_syslog_token));
    }
    else
    {
        s_syslog_token[0] = '\0';
    }
    portEXIT_CRITICAL(&s_syslog_token_lock);
}

static bool um_sockets_get_token_copy(char *out, size_t out_len)
{
    if (!out || out_len == 0)
        return false;
    portENTER_CRITICAL(&s_syslog_token_lock);
    strlcpy(out, s_syslog_token, out_len);
    portEXIT_CRITICAL(&s_syslog_token_lock);
    return out[0] != '\0';
}

static void bytes_to_hex(const uint8_t *bytes, size_t len, char *out, size_t out_len)
{
    static const char hex[] = "0123456789abcdef";
    if (out_len < (len * 2 + 1))
    {
        if (out_len > 0)
            out[0] = '\0';
        return;
    }
    for (size_t i = 0; i < len; i++)
    {
        out[i * 2] = hex[(bytes[i] >> 4) & 0x0F];
        out[i * 2 + 1] = hex[bytes[i] & 0x0F];
    }
    out[len * 2] = '\0';
}

static int cmp_cjson_string_keys(const void *a, const void *b)
{
    const cJSON *const *ia = (const cJSON *const *)a;
    const cJSON *const *ib = (const cJSON *const *)b;
    const char *ka = (*ia && (*ia)->string) ? (*ia)->string : "";
    const char *kb = (*ib && (*ib)->string) ? (*ib)->string : "";
    return strcmp(ka, kb);
}

static esp_err_t cjson_print_canonical(const cJSON *item, char *buf, size_t buf_len, size_t *off)
{
    if (!item || !buf || !off || *off >= buf_len)
        return ESP_ERR_INVALID_ARG;

    int n = 0;
    if (cJSON_IsNull(item))
    {
        n = snprintf(buf + *off, buf_len - *off, "null");
    }
    else if (cJSON_IsTrue(item))
    {
        n = snprintf(buf + *off, buf_len - *off, "true");
    }
    else if (cJSON_IsFalse(item))
    {
        n = snprintf(buf + *off, buf_len - *off, "false");
    }
    else if (cJSON_IsNumber(item))
    {
        char *num = cJSON_PrintUnformatted((cJSON *)item);
        if (!num)
            return ESP_ERR_NO_MEM;
        n = snprintf(buf + *off, buf_len - *off, "%s", num);
        cJSON_free(num);
    }
    else if (cJSON_IsString(item))
    {
        char *str = cJSON_PrintUnformatted((cJSON *)item);
        if (!str)
            return ESP_ERR_NO_MEM;
        n = snprintf(buf + *off, buf_len - *off, "%s", str);
        cJSON_free(str);
    }
    else if (cJSON_IsArray(item))
    {
        n = snprintf(buf + *off, buf_len - *off, "[");
        if (n < 0 || (size_t)n >= buf_len - *off)
            return ESP_ERR_NO_MEM;
        *off += (size_t)n;
        cJSON *child = item->child;
        bool first = true;
        while (child)
        {
            if (!first)
            {
                n = snprintf(buf + *off, buf_len - *off, ",");
                if (n < 0 || (size_t)n >= buf_len - *off)
                    return ESP_ERR_NO_MEM;
                *off += (size_t)n;
            }
            esp_err_t err = cjson_print_canonical(child, buf, buf_len, off);
            if (err != ESP_OK)
                return err;
            first = false;
            child = child->next;
        }
        n = snprintf(buf + *off, buf_len - *off, "]");
    }
    else if (cJSON_IsObject(item))
    {
        size_t count = 0;
        for (cJSON *c = item->child; c; c = c->next)
            count++;

        cJSON **items = NULL;
        if (count > 0)
        {
            items = calloc(count, sizeof(cJSON *));
            if (!items)
                return ESP_ERR_NO_MEM;
            size_t i = 0;
            for (cJSON *c = item->child; c && i < count; c = c->next)
                items[i++] = c;
            qsort(items, count, sizeof(cJSON *), cmp_cjson_string_keys);
        }

        n = snprintf(buf + *off, buf_len - *off, "{");
        if (n < 0 || (size_t)n >= buf_len - *off)
        {
            free(items);
            return ESP_ERR_NO_MEM;
        }
        *off += (size_t)n;
        for (size_t i = 0; i < count; i++)
        {
            if (i > 0)
            {
                n = snprintf(buf + *off, buf_len - *off, ",");
                if (n < 0 || (size_t)n >= buf_len - *off)
                {
                    free(items);
                    return ESP_ERR_NO_MEM;
                }
                *off += (size_t)n;
            }
            cJSON *kobj = cJSON_CreateString(items[i]->string ? items[i]->string : "");
            char *k = kobj ? cJSON_PrintUnformatted(kobj) : NULL;
            if (!k)
            {
                cJSON_Delete(kobj);
                free(items);
                return ESP_ERR_NO_MEM;
            }
            n = snprintf(buf + *off, buf_len - *off, "%s:", k);
            cJSON_free(k);
            cJSON_Delete(kobj);
            if (n < 0 || (size_t)n >= buf_len - *off)
            {
                free(items);
                return ESP_ERR_NO_MEM;
            }
            *off += (size_t)n;
            esp_err_t err = cjson_print_canonical(items[i], buf, buf_len, off);
            if (err != ESP_OK)
            {
                free(items);
                return err;
            }
        }
        free(items);
        n = snprintf(buf + *off, buf_len - *off, "}");
    }
    else
    {
        n = snprintf(buf + *off, buf_len - *off, "null");
    }

    if (n < 0 || (size_t)n >= buf_len - *off)
        return ESP_ERR_NO_MEM;
    *off += (size_t)n;
    return ESP_OK;
}

// Внутренняя функция для широковещания (fallback)
static void broadcast_fallback(const char *data)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock < 0)
        return;

    int bc = 1;
    setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &bc, sizeof(bc));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(socket_port),
        .sin_addr.s_addr = inet_addr("255.255.255.255")};

    sendto(sock, data, strlen(data), 0, (struct sockaddr *)&addr, sizeof(addr));
    close(sock);
}

esp_err_t um_sockets_reload_discovery(void)
{
    ESP_LOGD(TAG, "Searching servers _umni_srv._udp...");

    mdns_result_t *results = NULL;
    esp_err_t err = mdns_query_ptr("_umni_srv", "_udp", 2000, MAX_REMOTE_SERVERS, &results);

    if (err != ESP_OK || !results)
    {
        discovered_count = 0;
        if (results)
        {
            mdns_query_results_free(results);
        }
        if (!s_broadcast_mode)
        {
            ESP_LOGW(TAG, "No servers found. Mode: Broadcast");
            s_broadcast_mode = true;
        }
        else
        {
            ESP_LOGD(TAG, "No servers found. Mode: Broadcast");
        }
        return ESP_OK;
    }

    if (s_broadcast_mode)
    {
        ESP_LOGI(TAG, "Servers discovered, leaving broadcast mode");
        s_broadcast_mode = false;
    }

    discovered_count = 0;
    mdns_result_t *r = results;
    while (r && discovered_count < MAX_REMOTE_SERVERS)
    {
        if (r->addr)
        {
            esp_ip4addr_ntoa(&(r->addr->addr.u_addr.ip4), discovered_ips[discovered_count], 16);
            ESP_LOGD(TAG, "Server found: %s", discovered_ips[discovered_count]);
            discovered_count++;
        }
        r = r->next;
    }
    mdns_query_results_free(results);
    return ESP_OK;
}

esp_err_t um_sockets_resolve(const char *device_id,
                             char *ip_out, size_t ip_len,
                             uint16_t *port_out)
{
    if (!device_id || !ip_out || ip_len < 8)
        return ESP_ERR_INVALID_ARG;

    if (!um_helpers_mdns_running())
        return ESP_ERR_INVALID_STATE;

    mdns_result_t *results = NULL;
    esp_err_t err = mdns_query_ptr(UM_SOCKETS_MDNS_SERVICE, UM_SOCKETS_MDNS_PROTO,
                                   2000, MAX_REMOTE_SERVERS, &results);
    if (err != ESP_OK || !results)
    {
        if (results)
        {
            mdns_query_results_free(results);
        }
        return ESP_ERR_NOT_FOUND;
    }

    esp_err_t found = ESP_ERR_NOT_FOUND;
    for (mdns_result_t *r = results; r && found != ESP_OK; r = r->next)
    {
        bool match = false;
        for (size_t i = 0; i < r->txt_count; i++)
        {
            const char *k = r->txt[i].key;
            const char *v = r->txt[i].value;
            if (!k || !v)
                continue;
            if ((!strcmp(k, "id") || !strcmp(k, "unique_id") || !strcmp(k, "hostname")) &&
                !strcmp(v, device_id))
            {
                match = true;
                break;
            }
        }
        if (!match && r->instance_name && !strcmp(r->instance_name, device_id))
            match = true;

        if (!match || !r->addr)
            continue;

        esp_ip4addr_ntoa(&(r->addr->addr.u_addr.ip4), ip_out, ip_len);
        if (port_out)
            *port_out = r->port ? r->port : 80;
        found = ESP_OK;
    }

    mdns_query_results_free(results);
    return found;
}

static void discovery_timer_cb(TimerHandle_t xTimer)
{
    if (um_helpers_mdns_running())
    {
        um_sockets_reload_discovery();
    }
    else
    {
        ESP_LOGE(TAG, "um_helpers_mdns_running return false");
    }
}

void um_sockets_set_syslog_token(const char *token)
{
    um_sockets_copy_token_locked(token);
}

esp_err_t um_sockets_init(uint16_t port)
{
    if (udp_socket_ready)
        return ESP_OK;

    socket_port = port;
    // Гарантируем, что mDNS запущен
    esp_err_t err = um_helpers_mdns_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE)
        return err;

    char *token = NULL;
    if (um_nvs_get_webserver_token(&token) == ESP_OK)
    {
        um_sockets_set_syslog_token(token);
        free(token);
    }

    um_sockets_reload_discovery();

    // Запускаем таймер авто-обновления списка серверов
    discovery_timer = xTimerCreate("um_disc", pdMS_TO_TICKS(DISCOVERY_INTERVAL_MS), pdTRUE, NULL, discovery_timer_cb);
    if (discovery_timer == NULL)
    {
        return ESP_ERR_NO_MEM;
    }
    if (xTimerStart(discovery_timer, pdMS_TO_TICKS(1000)) != pdPASS)
    {
        xTimerDelete(discovery_timer, pdMS_TO_TICKS(1000));
        discovery_timer = NULL;
        return ESP_ERR_NO_MEM;
    }

    udp_socket_ready = true;

    return ESP_OK;
}

esp_err_t um_sockets_send(const char *data)
{
    if (!udp_socket_ready)
        return ESP_FAIL;

    if (discovered_count == 0)
    {
        broadcast_fallback(data);
        return ESP_OK;
    }

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock < 0)
        return ESP_FAIL;

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(socket_port)};

    size_t len = strlen(data);
    for (int i = 0; i < discovered_count; i++)
    {
        addr.sin_addr.s_addr = inet_addr(discovered_ips[i]);
        sendto(sock, data, len, 0, (struct sockaddr *)&addr, sizeof(addr));
    }

    close(sock);
    return ESP_OK;
}

esp_err_t um_sockets_send_syslog(const char *tag, const char *json_data)
{
    if (!udp_socket_ready)
        return ESP_FAIL;

    size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    size_t free_dma = heap_caps_get_free_size(MALLOC_CAP_DMA);
    if (free_internal < 16384 || free_dma < 8192)
    {
        ESP_LOGW(TAG, "Skip syslog: low heap (internal=%u, dma=%u)", (unsigned)free_internal, (unsigned)free_dma);
        return ESP_OK;
    }

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock < 0)
        return ESP_FAIL;

    char *hostname = NULL;
    um_helpers_get_hostname(&hostname);
    if (hostname == NULL)
    {
        hostname = strdup("umni-uni-unknown");
    }

    char token[128] = {0};
    bool has_token = um_sockets_get_token_copy(token, sizeof(token));

    size_t pkt_buf_len = 2048;
    char *syslog_pkt = malloc(pkt_buf_len);
    if (!syslog_pkt)
    {
        free(hostname);
        close(sock);
        return ESP_ERR_NO_MEM;
    }

    int len = 0;
    if (has_token)
    {
        cJSON *data_obj = cJSON_Parse(json_data ? json_data : "null");
        if (!data_obj)
        {
            data_obj = cJSON_CreateString(json_data ? json_data : "");
        }

        uint8_t nonce_bytes[16];
        esp_fill_random(nonce_bytes, sizeof(nonce_bytes));
        char nonce_hex[33];
        bytes_to_hex(nonce_bytes, sizeof(nonce_bytes), nonce_hex, sizeof(nonce_hex));

        uint64_t ts = (uint64_t)um_helpers_get_real_timestamp_ms();
        char ts_str[24];
        snprintf(ts_str, sizeof(ts_str), "%" PRIu64, ts);

        cJSON *unsigned_env = cJSON_CreateObject();
        if (!unsigned_env || !data_obj)
        {
            cJSON_Delete(unsigned_env);
            cJSON_Delete(data_obj);
            free(syslog_pkt);
            free(hostname);
            close(sock);
            return ESP_ERR_NO_MEM;
        }
        cJSON_AddStringToObject(unsigned_env, "alg", "HS256");
        cJSON_AddStringToObject(unsigned_env, "ctx", "umni.syslog.v1");
        cJSON_AddItemToObject(unsigned_env, "data", data_obj);
        cJSON_AddStringToObject(unsigned_env, "device", hostname ? hostname : "umni-uni-unknown");
        cJSON_AddStringToObject(unsigned_env, "event", tag ? tag : "event");
        cJSON_AddStringToObject(unsigned_env, "nonce", nonce_hex);
        cJSON_AddStringToObject(unsigned_env, "ts", ts_str);
        cJSON_AddNumberToObject(unsigned_env, "v", 1);

        size_t canon_off = 0;
        esp_err_t cerr = cjson_print_canonical(unsigned_env, syslog_pkt, pkt_buf_len, &canon_off);
        if (cerr != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to canonicalize signed syslog envelope: %s", esp_err_to_name(cerr));
            cJSON_Delete(unsigned_env);
            free(syslog_pkt);
            free(hostname);
            close(sock);
            return cerr;
        }

        uint8_t hmac[32];
        size_t hmac_len = 0;
        psa_status_t st = psa_crypto_init();
        if (st == PSA_SUCCESS)
        {
            psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
            psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);
            psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);
            psa_set_key_algorithm(&attr, PSA_ALG_HMAC(PSA_ALG_SHA_256));
            mbedtls_svc_key_id_t key_id = MBEDTLS_SVC_KEY_ID_INIT;
            st = psa_import_key(&attr, (const uint8_t *)token, strlen(token), &key_id);
            psa_reset_key_attributes(&attr);
            if (st == PSA_SUCCESS)
            {
                st = psa_mac_compute(key_id, PSA_ALG_HMAC(PSA_ALG_SHA_256),
                                     (const uint8_t *)syslog_pkt, canon_off,
                                     hmac, sizeof(hmac), &hmac_len);
                psa_destroy_key(key_id);
            }
        }
        if (st != PSA_SUCCESS || hmac_len != sizeof(hmac))
        {
            ESP_LOGE(TAG, "HMAC failed: %d", (int)st);
            cJSON_Delete(unsigned_env);
            free(syslog_pkt);
            free(hostname);
            close(sock);
            return ESP_FAIL;
        }

        char sig_hex[65];
        bytes_to_hex(hmac, sizeof(hmac), sig_hex, sizeof(sig_hex));
        cJSON_AddStringToObject(unsigned_env, "sig", sig_hex);

        canon_off = 0;
        cerr = cjson_print_canonical(unsigned_env, syslog_pkt, pkt_buf_len, &canon_off);
        cJSON_Delete(unsigned_env);
        if (cerr != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to serialize signed syslog envelope: %s", esp_err_to_name(cerr));
            free(syslog_pkt);
            free(hostname);
            close(sock);
            return cerr;
        }

        char *final_pkt = malloc(pkt_buf_len + 96);
        if (!final_pkt)
        {
            free(syslog_pkt);
            free(hostname);
            close(sock);
            return ESP_ERR_NO_MEM;
        }
        len = snprintf(final_pkt, pkt_buf_len + 96, "<14>%s %s: %s",
                       hostname ? hostname : "umni-uni-unknown",
                       tag ? tag : "event",
                       syslog_pkt);
        free(syslog_pkt);
        syslog_pkt = final_pkt;
    }
    else
    {
        len = snprintf(syslog_pkt, pkt_buf_len, "<14>%s %s: %s",
                       hostname ? hostname : "umni-uni-unknown",
                       tag ? tag : "event",
                       json_data ? json_data : "null");
    }

    if (len < 0 || (size_t)len >= pkt_buf_len + (has_token ? 96 : 0))
    {
        ESP_LOGE(TAG, "Packet very big for syslog!");
        free(syslog_pkt);
        free(hostname);
        close(sock);
        return ESP_ERR_NO_MEM;
    }

    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(socket_port)};

    if (discovered_count == 0)
    {
        int bc = 1;
        setsockopt(sock, SOL_SOCKET, SO_BROADCAST, &bc, sizeof(bc));
        addr.sin_addr.s_addr = inet_addr("255.255.255.255");
        sendto(sock, syslog_pkt, len, 0, (struct sockaddr *)&addr, sizeof(addr));
    }
    else
    {
        for (int i = 0; i < discovered_count; i++)
        {
            addr.sin_addr.s_addr = inet_addr(discovered_ips[i]);
            sendto(sock, syslog_pkt, len, 0, (struct sockaddr *)&addr, sizeof(addr));
        }
    }

    free(syslog_pkt);
    free(hostname);
    close(sock);
    return ESP_OK;
}

esp_err_t um_sockets_deinit(void)
{
    if (!udp_socket_ready)
        return ESP_OK;

    // 1. Останавливаем таймер
    if (discovery_timer != NULL)
    {
        xTimerStop(discovery_timer, pdMS_TO_TICKS(1000));
        xTimerDelete(discovery_timer, pdMS_TO_TICKS(1000));
        discovery_timer = NULL;
    }

    // 2. Сбрасываем счетчик найденных серверов
    discovered_count = 0;

    // 3. mDNS деинициализировать обычно не нужно (он общий),
    // но можно очистить конкретные запросы, если они висят.

    udp_socket_ready = false;
    ESP_LOGI(TAG, "Sockets deinitialized (Ethernet Down)");
    return ESP_OK;
}