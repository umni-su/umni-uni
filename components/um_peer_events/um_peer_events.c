// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_err.h"
#include "esp_netif.h"
#include "cJSON.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/timers.h"

#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "sys/time.h"

#include "base_config.h"
#include "um_peer_events.h"
#include "um_events.h"
#include "um_trust.h"
#include "um_capabilities.h"
#include "um_dio.h"

static const char *TAG = "um_peer_events";

#define PEER_EVENT_BUF_SIZE 768
#define PEER_EVENT_BODY_SIZE 256
/* peer_pub исторически переполнялся при меньшем размере — 4096. Не уменьшать
 * без нагрузочного теста с реальными UDP/HTTP peer-событиями. */
#define PEER_EVENT_STACK 4096
#define PEER_EVENT_PUB_STACK 4096
#define PEER_EVENT_QUEUE_SIZE 32
#define PEER_EVENT_CACHE_MAX 32
#define PEER_EVENT_REPEAT 2
#define PEER_EVENT_RX_TIMEOUT_MS 500

typedef struct
{
    uint8_t cap;
    char subtype[32];
    float value;
    bool valid;
} peer_sensor_cache_t;

/* Один element очереди: либо изменение датчика, либо команда heartbeat.
 * Копируем subtype в фиксированный буфер — указатель из события живёт
 * только во время вызова обработчика. */
typedef struct
{
    bool heartbeat;
    uint8_t cap;
    char subtype[32];
    float value;
} peer_pub_item_t;

static peer_sensor_cache_t s_cache[PEER_EVENT_CACHE_MAX];
static size_t s_cache_count = 0;
/* Снимок используется только задачей peer_pub — держим его в BSS, чтобы не
 * съедать 1.2 КБ стеке вместе с send_event()/um_trust_sign(). */
static peer_sensor_cache_t s_snapshot[PEER_EVENT_CACHE_MAX];

static SemaphoreHandle_t s_lock = NULL;
static QueueHandle_t s_pub_q = NULL;
static TimerHandle_t s_heartbeat = NULL;
static TaskHandle_t s_rx_task = NULL;
static int s_tx_sock = -1;
static bool s_seeded = false;
static volatile bool s_running = false;

/* ------------------------------------------------------------------ */
/* Утилиты                                                             */
/* ------------------------------------------------------------------ */

static void seed_cache_from_dio(void);

static bool cap_is_bool(uint8_t cap)
{
    return (cap >= UM_CAP_INP1 && cap <= UM_CAP_INP6) ||
           (cap >= UM_CAP_OUT1 && cap <= UM_CAP_OUT8) ||
           cap == UM_CAP_OC1 || cap == UM_CAP_OC2 || cap == UM_CAP_OPENTHERM;
}

static void cache_set(uint8_t cap, const char *subtype, float value)
{
    if (!s_lock || xSemaphoreTake(s_lock, pdMS_TO_TICKS(100)) != pdTRUE)
        return;

    for (size_t i = 0; i < s_cache_count; i++)
    {
        if (s_cache[i].cap != cap)
            continue;
        const char *a = s_cache[i].subtype;
        const char *b = subtype ? subtype : "";
        if (strcmp(a, b) != 0)
            continue;
        s_cache[i].value = value;
        s_cache[i].valid = true;
        xSemaphoreGive(s_lock);
        return;
    }

    if (s_cache_count < PEER_EVENT_CACHE_MAX)
    {
        peer_sensor_cache_t *e = &s_cache[s_cache_count++];
        memset(e, 0, sizeof(*e));
        e->cap = cap;
        e->value = value;
        e->valid = true;
        if (subtype)
            strlcpy(e->subtype, subtype, sizeof(e->subtype));
    }
    else
    {
        ESP_LOGW(TAG, "Sensor cache is full, value for cap=%u not cached", cap);
    }
    xSemaphoreGive(s_lock);
}

/* ------------------------------------------------------------------ */
/* Отправка событий                                                    */
/* ------------------------------------------------------------------ */

static void send_event(const um_trust_peer_t *peer, const char *cap_name,
                       const char *subtype, float value, bool is_bool)
{
    /* Только кэш: mDNS-запрос в задаче отправки съедает стек и блокирует
     * очередь. um_trust обновляет last_ip фоновым таймером. */
    const char *ip = peer->last_ip;
    if (!ip[0])
    {
        ESP_LOGW(TAG, "No cached IP for peer %s, UDP event skipped", peer->id);
        return;
    }

    const char *self_id = um_trust_get_self_id();
    char body[PEER_EVENT_BODY_SIZE] = {0};
    snprintf(body, sizeof(body), "%s\n%s\n%s\n%.3f",
             self_id, cap_name, subtype ? subtype : "", (double)value);

    char sig[UM_TRUST_SIG_HEX_LEN] = {0};
    char ts[24] = {0};
    char nonce[UM_TRUST_NONCE_LEN * 2 + 1] = {0};
    if (um_trust_sign(peer, "UDP", "/event",
                      (const uint8_t *)body, strlen(body),
                      sig, sizeof(sig), ts, sizeof(ts), nonce, sizeof(nonce)) != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to sign UDP event for %s", peer->id);
        return;
    }

    cJSON *root = cJSON_CreateObject();
    if (!root)
        return;
    cJSON_AddStringToObject(root, "id", self_id);
    cJSON_AddStringToObject(root, "cap", cap_name);
    cJSON_AddStringToObject(root, "sub", subtype ? subtype : "");
    cJSON_AddNumberToObject(root, "v", value);
    cJSON_AddBoolToObject(root, "b", is_bool);
    cJSON_AddStringToObject(root, "ts", ts);
    cJSON_AddStringToObject(root, "n", nonce);
    cJSON_AddStringToObject(root, "s", sig);

    char *pkt = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!pkt)
        return;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(UM_PEER_EVENT_PORT);
    addr.sin_addr.s_addr = inet_addr(ip);

    for (int i = 0; i < PEER_EVENT_REPEAT; i++)
    {
        if (sendto(s_tx_sock, pkt, strlen(pkt), 0,
                   (struct sockaddr *)&addr, sizeof(addr)) < 0)
        {
            ESP_LOGW(TAG, "sendto(%s:%d) failed", ip, UM_PEER_EVENT_PORT);
            break;
        }
    }
    free(pkt);
}

static void publish_to_peers(uint8_t cap, const char *subtype, float value)
{
    const char *cap_name = um_capabilities_get_name((um_capability_t)cap);
    if (!cap_name || cap_name[0] == '\0')
        return;

    const um_trust_peer_t *peers[UM_TRUST_MAX_PEERS] = {0};
    int count = um_trust_list(peers, UM_TRUST_MAX_PEERS);
    for (int i = 0; i < count; i++)
    {
        if (!peers[i] || !um_trust_peer_has(peers[i]->id, cap_name))
            continue;
        send_event(peers[i], cap_name, subtype, value, cap_is_bool(cap));
    }
}

/* Выполняется в sys_evt — только копирование в очередь, без cJSON/HMAC/сокетов. */
static void sensor_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    if (id != UMNI_EVENT_SENSOR_CHANGED || !data || !s_pub_q)
        return;

    um_event_sensor_payload_t *payload = (um_event_sensor_payload_t *)data;
    peer_pub_item_t item;
    memset(&item, 0, sizeof(item));
    item.cap = payload->capability;
    item.value = payload->value;
    if (payload->serial)
        strlcpy(item.subtype, payload->serial, sizeof(item.subtype));

    if (xQueueSend(s_pub_q, &item, 0) != pdTRUE)
        ESP_LOGW(TAG, "Publisher queue full, sensor cap=%u dropped", item.cap);
}

/* ------------------------------------------------------------------ */
/* Приём событий                                                       */
/* ------------------------------------------------------------------ */

static void handle_datagram(const char *pkt, size_t len, const char *src_ip)
{
    cJSON *root = cJSON_Parse(pkt);
    if (!cJSON_IsObject(root))
    {
        cJSON_Delete(root);
        return;
    }

    cJSON *id = cJSON_GetObjectItem(root, "id");
    cJSON *cap = cJSON_GetObjectItem(root, "cap");
    cJSON *sub = cJSON_GetObjectItem(root, "sub");
    cJSON *val = cJSON_GetObjectItem(root, "v");
    cJSON *is_bool = cJSON_GetObjectItem(root, "b");
    cJSON *ts = cJSON_GetObjectItem(root, "ts");
    cJSON *nonce = cJSON_GetObjectItem(root, "n");
    cJSON *sig = cJSON_GetObjectItem(root, "s");

    if (!cJSON_IsString(id) || !cJSON_IsString(cap) || !cJSON_IsNumber(val) ||
        !cJSON_IsString(ts) || !cJSON_IsString(nonce) || !cJSON_IsString(sig))
    {
        cJSON_Delete(root);
        return;
    }

    const char *self_id = um_trust_get_self_id();
    if (self_id && strcmp(id->valuestring, self_id) == 0)
    {
        cJSON_Delete(root);
        return;
    }

    char body[PEER_EVENT_BODY_SIZE] = {0};
    snprintf(body, sizeof(body), "%s\n%s\n%s\n%.3f",
             id->valuestring, cap->valuestring,
             cJSON_IsString(sub) ? sub->valuestring : "",
             (double)val->valuedouble);

    esp_err_t verify_err = um_trust_verify_datagram((const uint8_t *)body, strlen(body),
                                                    id->valuestring, ts->valuestring,
                                                    nonce->valuestring, sig->valuestring);
    if (verify_err == ESP_ERR_INVALID_STATE)
    {
        /* Повторная копия или устаревший timestamp — тихо игнорируем. */
        cJSON_Delete(root);
        return;
    }
    if (verify_err != ESP_OK)
    {
        ESP_LOGW(TAG, "Rejected UDP event from %s (%s): %s",
                 src_ip, id->valuestring, esp_err_to_name(verify_err));
        cJSON_Delete(root);
        return;
    }

    um_capability_t c = um_capabilities_get_by_name(cap->valuestring);
    if (c == UM_CAP_NONE)
    {
        ESP_LOGW(TAG, "Unknown capability in UDP event: %s", cap->valuestring);
        cJSON_Delete(root);
        return;
    }

    /* Хэш совпал — отправитель подтверждён. Обновляем IP для HTTP-действий,
     * но сохраняем HTTP-порт по умолчанию (0 -> 80). */
    um_trust_update_ip_and_save(id->valuestring, src_ip, 0);

    um_event_peer_sensor_payload_t payload;
    memset(&payload, 0, sizeof(payload));
    strlcpy(payload.peer_id, id->valuestring, sizeof(payload.peer_id));
    payload.capability = (uint8_t)c;
    if (cJSON_IsString(sub) && sub->valuestring[0])
        strlcpy(payload.subtype, sub->valuestring, sizeof(payload.subtype));
    payload.value = (float)val->valuedouble;
    payload.is_bool = cJSON_IsBool(is_bool) && cJSON_IsTrue(is_bool);
    payload.age_ms = 0;

    ESP_LOGD(TAG, "Peer event: %s cap=%s val=%.3f",
             payload.peer_id, cap->valuestring, (double)payload.value);
    um_event_publish(UMNI_EVENT_PEER_SENSOR_CHANGED, &payload, sizeof(payload), 0);
    cJSON_Delete(root);
}

static void udp_listener_task(void *arg)
{
    (void)arg;

    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0)
    {
        ESP_LOGE(TAG, "Failed to create UDP listener socket");
        s_rx_task = NULL;
        return;
    }

    int reuse = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    struct timeval timeout = {.tv_sec = 0, .tv_usec = PEER_EVENT_RX_TIMEOUT_MS * 1000};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(UM_PEER_EVENT_PORT);

    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0)
    {
        ESP_LOGE(TAG, "Failed to bind UDP port %d", UM_PEER_EVENT_PORT);
        close(sock);
        s_rx_task = NULL;
        return;
    }

    char buf[PEER_EVENT_BUF_SIZE];
    while (s_running)
    {
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        int len = recvfrom(sock, buf, sizeof(buf) - 1, 0,
                           (struct sockaddr *)&from, &from_len);
        if (len <= 0)
            continue;
        buf[len] = '\0';
        handle_datagram(buf, (size_t)len, inet_ntoa(from.sin_addr));
    }

    close(sock);
    s_rx_task = NULL;
    vTaskDelete(NULL);
}

/* ------------------------------------------------------------------ */
/* Очередь отправки и heartbeat                                        */
/* ------------------------------------------------------------------ */

/* Tmr Svc и sys_evt имеют маленькие стеки — оба только кладут item в очередь. */
static void heartbeat_cb(TimerHandle_t timer)
{
    (void)timer;
    if (!s_pub_q)
        return;

    peer_pub_item_t item;
    memset(&item, 0, sizeof(item));
    item.heartbeat = true;
    if (xQueueSend(s_pub_q, &item, 0) != pdTRUE)
        ESP_LOGW(TAG, "Publisher queue full, heartbeat dropped");
}

static void publisher_task(void *arg)
{
    (void)arg;

    while (s_running)
    {
        peer_pub_item_t item;
        if (xQueueReceive(s_pub_q, &item, portMAX_DELAY) != pdTRUE)
            continue;
        if (!s_running)
            break;

        if (item.heartbeat)
        {
            if (!s_lock || xSemaphoreTake(s_lock, pdMS_TO_TICKS(200)) != pdTRUE)
                continue;

            /* um_dio_init() вызывается позже, чем инициализация peer_events.
             * Первое чтение состояний делаем на первом heartbeat, когда DIO готов. */
            if (!s_seeded)
            {
                s_seeded = true;
                xSemaphoreGive(s_lock);
                seed_cache_from_dio();
                if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(200)) != pdTRUE)
                    continue;
            }

            size_t count = s_cache_count;
            memcpy(s_snapshot, s_cache, count * sizeof(s_snapshot[0]));
            xSemaphoreGive(s_lock);

            for (size_t i = 0; i < count; i++)
            {
                if (!s_snapshot[i].valid)
                    continue;
                publish_to_peers(s_snapshot[i].cap,
                                 s_snapshot[i].subtype[0] ? s_snapshot[i].subtype : NULL,
                                 s_snapshot[i].value);
            }
        }
        else
        {
            const char *subtype = item.subtype[0] ? item.subtype : NULL;
            cache_set(item.cap, subtype, item.value);
            publish_to_peers(item.cap, subtype, item.value);
        }
    }

    vTaskDelete(NULL);
}

/* ------------------------------------------------------------------ */
/* Инициализация                                                       */
/* ------------------------------------------------------------------ */

static void seed_cache_from_dio(void)
{
#if UM_FEATURE_ENABLED(INPUTS)
    for (int i = 0; i < 6; i++)
    {
        um_capability_t cap = (um_capability_t)(UM_CAP_INP1 + i);
        if (!um_capabilities_has(cap))
            continue;
        bool state = false;
        if (um_dio_get_input((uint8_t)i, &state) == ESP_OK)
            cache_set((uint8_t)cap, NULL, state ? 1.0f : 0.0f);
    }
#endif
#if UM_FEATURE_ENABLED(OUTPUTS)
    for (int i = 0; i < 8; i++)
    {
        um_capability_t cap = (um_capability_t)(UM_CAP_OUT1 + i);
        if (!um_capabilities_has(cap))
            continue;
        bool state = false;
        if (um_dio_get_output((uint8_t)i, &state) == ESP_OK)
            cache_set((uint8_t)cap, NULL, state ? 1.0f : 0.0f);
    }
#endif
}

esp_err_t um_peer_events_init(void)
{
    if (s_running)
        return ESP_OK;

    /* Инициализация идемпотентна: если сеть уже поднята, вернёт ESP_OK.
     * Без этого socket() до старта TCP/IP-тред падает assert "Invalid mbox". */
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "esp_netif_init failed: %s", esp_err_to_name(err));
        return err;
    }

    s_lock = xSemaphoreCreateMutex();
    if (!s_lock)
        return ESP_ERR_NO_MEM;

    s_pub_q = xQueueCreate(PEER_EVENT_QUEUE_SIZE, sizeof(peer_pub_item_t));
    if (!s_pub_q)
    {
        vSemaphoreDelete(s_lock);
        s_lock = NULL;
        return ESP_ERR_NO_MEM;
    }

    s_tx_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_tx_sock < 0)
    {
        ESP_LOGE(TAG, "Failed to create UDP sender socket");
        vQueueDelete(s_pub_q);
        s_pub_q = NULL;
        vSemaphoreDelete(s_lock);
        s_lock = NULL;
        return ESP_FAIL;
    }

    err = um_event_subscribe(UMNI_EVENT_SENSOR_CHANGED, sensor_event_handler, NULL);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to subscribe to sensor events: %s", esp_err_to_name(err));
        close(s_tx_sock);
        s_tx_sock = -1;
        vQueueDelete(s_pub_q);
        s_pub_q = NULL;
        vSemaphoreDelete(s_lock);
        s_lock = NULL;
        return err;
    }

    s_running = true;
    if (xTaskCreate(udp_listener_task, "peer_evt", PEER_EVENT_STACK,
                    NULL, 2, &s_rx_task) != pdPASS)
    {
        ESP_LOGE(TAG, "Failed to create UDP listener task");
        s_running = false;
        close(s_tx_sock);
        s_tx_sock = -1;
        vQueueDelete(s_pub_q);
        s_pub_q = NULL;
        vSemaphoreDelete(s_lock);
        s_lock = NULL;
        return ESP_ERR_NO_MEM;
    }

    if (xTaskCreate(publisher_task, "peer_pub", PEER_EVENT_PUB_STACK,
                    NULL, 2, NULL) != pdPASS)
    {
        ESP_LOGE(TAG, "Failed to create publisher task");
        s_running = false;
        vTaskDelete(s_rx_task);
        s_rx_task = NULL;
        close(s_tx_sock);
        s_tx_sock = -1;
        vQueueDelete(s_pub_q);
        s_pub_q = NULL;
        vSemaphoreDelete(s_lock);
        s_lock = NULL;
        return ESP_ERR_NO_MEM;
    }

    s_heartbeat = xTimerCreate("peer_hb", pdMS_TO_TICKS(UM_PEER_EVENT_HEARTBEAT_MS),
                               pdTRUE, NULL, heartbeat_cb);
    if (!s_heartbeat || xTimerStart(s_heartbeat, 0) != pdPASS)
        ESP_LOGW(TAG, "Failed to start heartbeat timer");

    ESP_LOGI(TAG, "Peer events initialized on UDP port %d", UM_PEER_EVENT_PORT);
    return ESP_OK;
}
