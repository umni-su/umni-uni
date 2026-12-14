// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

#include "um_webhooks.h"

#if UM_FEATURE_ENABLED(WEBHOOKS)

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "um_nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static const char *TAG = "um_webhooks";

/* Очередь фиксированного размера: выделяется один раз при старте и не
 * фрагментирует heap. 16 * 384 Б ≈ 6 КБ — при переполнении события
 * отбрасываются, а не копятся в памяти. */
#define UM_WEBHOOK_QUEUE_LEN 16
#define UM_WEBHOOK_PAYLOAD_MAX 384
#define UM_WEBHOOK_DEFAULT_TIMEOUT_MS 5000
#define UM_WEBHOOK_RETRY_DELAY_MS 1000
#define UM_WEBHOOK_TASK_STACK 8192

/* Пороговые значения heap: не начинаем отправку/TLS, если памяти мало. */
#define UM_WEBHOOK_MIN_ENQUEUE_HEAP (24 * 1024)
#define UM_WEBHOOK_MIN_SEND_HEAP (48 * 1024)
#define UM_WEBHOOK_MIN_SEND_BLOCK (16 * 1024)

typedef struct
{
    char payload[UM_WEBHOOK_PAYLOAD_MAX];
    int timeout_ms;
} um_webhook_msg_t;

static QueueHandle_t s_queue = NULL;
static TaskHandle_t s_task = NULL;
static uint32_t s_dropped = 0;

/* Ленивое создание воркера может произойти из нескольких задач одновременно.
 * Мьютекс статический, чтобы preinit не выделял heap. */
static StaticSemaphore_t s_init_lock_storage;
static SemaphoreHandle_t s_init_lock = NULL;

esp_err_t um_webhooks_preinit(void)
{
    if (s_init_lock == NULL)
    {
        s_init_lock = xSemaphoreCreateMutexStatic(&s_init_lock_storage);
    }
    return s_init_lock ? ESP_OK : ESP_ERR_NO_MEM;
}

static size_t webhook_free_heap(void)
{
    return heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

static size_t webhook_largest_block(void)
{
    return heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

/* Логируем только схему и хост: query-строка может содержать секреты. */
static void webhook_log_target(const char *url, char *out, size_t out_len)
{
    if (out == NULL || out_len == 0)
        return;

    out[0] = '\0';
    if (url == NULL)
        return;

    const char *scheme_end = strstr(url, "://");
    const char *host_start = scheme_end ? scheme_end + 3 : url;
    size_t scheme_len = scheme_end ? (size_t)(host_start - url) : 0;
    size_t host_len = strcspn(host_start, "/?#");

    if (scheme_len >= out_len)
    {
        out[0] = '\0';
        return;
    }

    if (scheme_len + host_len >= out_len)
        host_len = out_len > scheme_len + 1 ? out_len - scheme_len - 1 : 0;

    if (scheme_len)
        memcpy(out, url, scheme_len);
    if (host_len)
        memcpy(out + scheme_len, host_start, host_len);
    out[scheme_len + host_len] = '\0';
}

bool um_webhooks_validate_url(const char *url)
{
    if (url == NULL)
        return false;

    size_t len = strlen(url);
    if (len == 0 || len >= 1024)
        return false;
    if (strpbrk(url, " \t\r\n") != NULL)
        return false;

    const char *host = NULL;
    if (strncasecmp(url, "http://", 7) == 0)
        host = url + 7;
    else if (strncasecmp(url, "https://", 8) == 0)
        host = url + 8;
    else
        return false;

    if (host[0] == '\0' || host[0] == '/' || host[0] == '?' || host[0] == '#' || host[0] == ':')
        return false;

    return true;
}

bool um_webhooks_is_enabled(void)
{
    bool enabled = false;
    esp_err_t err = um_nvs_get_webhooks_enabled(&enabled);

    if (err != ESP_OK)
    {
        return false;
    }

    return enabled;
}

char *um_webhooks_get_url(void)
{
    char *url = NULL;
    esp_err_t err = um_nvs_get_webhooks_url(&url);

    if (err != ESP_OK)
    {
        return NULL;
    }

    return url;
}

static esp_err_t um_webhooks_send_request(const char *url, const char *method,
                                          const char *data, int timeout_ms)
{
    if (url == NULL)
    {
        ESP_LOGE(TAG, "URL is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    char target[96];
    webhook_log_target(url, target, sizeof(target));

    bool is_https = (strncasecmp(url, "https://", 8) == 0);

    esp_http_client_config_t config = {
        .url = url,
        .method = strcmp(method, "POST") == 0 ? HTTP_METHOD_POST : HTTP_METHOD_GET,
        .timeout_ms = timeout_ms > 0 ? timeout_ms : UM_WEBHOOK_DEFAULT_TIMEOUT_MS,
        .buffer_size = 1024,
        .buffer_size_tx = 2048,
        /* Не отключаем проверку имени: вместе с ней esp-tls выключает SNI,
         * и виртуальные хосты отдают чужой/дефолтный сертификат. */
        .keep_alive_enable = false,
    };

    if (is_https)
    {
        config.crt_bundle_attach = esp_crt_bundle_attach;
        config.transport_type = HTTP_TRANSPORT_OVER_SSL;
    }

    esp_http_client_handle_t client = esp_http_client_init(&config);

    if (client == NULL)
    {
        ESP_LOGE(TAG, "Failed to initialize HTTP client");
        return ESP_FAIL;
    }

    esp_http_client_set_header(client, "User-Agent", "ESP32-Webhook/1.0");
    esp_http_client_set_header(client, "Accept", "application/json");

    if (data != NULL && strcmp(method, "POST") == 0)
    {
        esp_http_client_set_header(client, "Content-Type", "application/json");
        esp_http_client_set_post_field(client, data, strlen(data));
        ESP_LOGD(TAG, "Sending data: %s", data);
    }

    esp_err_t err = esp_http_client_perform(client);

    if (err == ESP_OK)
    {
        int status = esp_http_client_get_status_code(client);

        if (status < 200 || status >= 300)
        {
            ESP_LOGW(TAG, "HTTP %s %s -> %d", method, target, status);
            /* 4xx повторять бессмысленно, 5xx/сетевые ошибки — можно. */
            err = (status >= 400 && status < 500) ? ESP_ERR_INVALID_RESPONSE : ESP_FAIL;
        }
        else
        {
            ESP_LOGD(TAG, "HTTP %s %s -> %d", method, target, status);
        }
    }
    else
    {
        ESP_LOGW(TAG, "HTTP %s %s failed: %s", method, target, esp_err_to_name(err));
    }

    esp_http_client_cleanup(client);
    return err;
}

static esp_err_t um_webhooks_enqueue(const char *json_string, int timeout_ms)
{
    if (!um_webhooks_is_enabled())
    {
        return ESP_OK;
    }

    if (json_string == NULL)
    {
        json_string = "{}";
    }

    size_t len = strlen(json_string);
    if (len == 0 || len >= UM_WEBHOOK_PAYLOAD_MAX)
    {
        ESP_LOGW(TAG, "Payload size %u is out of range (1..%d), dropping",
                 (unsigned)len, UM_WEBHOOK_PAYLOAD_MAX - 1);
        return ESP_ERR_INVALID_SIZE;
    }

    size_t free_heap = webhook_free_heap();
    if (free_heap < UM_WEBHOOK_MIN_ENQUEUE_HEAP)
    {
        ESP_LOGW(TAG, "Skip webhook: low heap (%u free), dropping", (unsigned)free_heap);
        return ESP_ERR_NO_MEM;
    }

    if (s_queue == NULL)
    {
        esp_err_t err = um_webhooks_init();
        if (err != ESP_OK)
        {
            return err;
        }
    }

    um_webhook_msg_t msg = {0};
    memcpy(msg.payload, json_string, len + 1);
    msg.timeout_ms = timeout_ms;

    if (xQueueSend(s_queue, &msg, 0) != pdTRUE)
    {
        s_dropped++;
        if (s_dropped == 1 || (s_dropped % 10) == 0)
        {
            ESP_LOGW(TAG, "Webhook queue full, dropped %u event(s)",
                     (unsigned)s_dropped);
        }
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}

static void um_webhooks_worker(void *arg)
{
    (void)arg;

    um_webhook_msg_t msg;

    while (xQueueReceive(s_queue, &msg, portMAX_DELAY) == pdTRUE)
    {
        if (!um_webhooks_is_enabled())
        {
            continue;
        }

        size_t free_heap = webhook_free_heap();
        size_t largest_block = webhook_largest_block();
        if (free_heap < UM_WEBHOOK_MIN_SEND_HEAP || largest_block < UM_WEBHOOK_MIN_SEND_BLOCK)
        {
            ESP_LOGW(TAG, "Skip webhook send: low heap (%u free, %u largest)",
                     (unsigned)free_heap, (unsigned)largest_block);
            continue;
        }

        char *url = um_webhooks_get_url();
        if (url == NULL || !um_webhooks_validate_url(url))
        {
            ESP_LOGW(TAG, "No valid webhook URL configured, dropping event");
            free(url);
            continue;
        }

        esp_err_t err = um_webhooks_send_request(url, "POST", msg.payload, msg.timeout_ms);

        if (err != ESP_OK && err != ESP_ERR_INVALID_RESPONSE)
        {
            ESP_LOGW(TAG, "Webhook delivery failed (%s), retrying once", esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(UM_WEBHOOK_RETRY_DELAY_MS));

            if (um_webhooks_is_enabled() &&
                webhook_free_heap() >= UM_WEBHOOK_MIN_SEND_HEAP &&
                webhook_largest_block() >= UM_WEBHOOK_MIN_SEND_BLOCK)
            {
                err = um_webhooks_send_request(url, "POST", msg.payload, msg.timeout_ms);
            }
        }

        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "Webhook dropped: %s", esp_err_to_name(err));
        }

        free(url);
    }

    s_task = NULL;
    vTaskDelete(NULL);
}

esp_err_t um_webhooks_init(void)
{
    esp_err_t lock_err = um_webhooks_preinit();
    if (lock_err != ESP_OK)
    {
        return lock_err;
    }

    if (xSemaphoreTake(s_init_lock, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }

    if (s_queue != NULL)
    {
        xSemaphoreGive(s_init_lock);
        return ESP_OK;
    }

    s_queue = xQueueCreate(UM_WEBHOOK_QUEUE_LEN, sizeof(um_webhook_msg_t));
    if (s_queue == NULL)
    {
        ESP_LOGE(TAG, "Failed to create webhook queue");
        xSemaphoreGive(s_init_lock);
        return ESP_ERR_NO_MEM;
    }

    if (xTaskCreate(um_webhooks_worker, "um_webhook", UM_WEBHOOK_TASK_STACK,
                    NULL, 3, &s_task) != pdPASS)
    {
        ESP_LOGE(TAG, "Failed to create webhook task");
        vQueueDelete(s_queue);
        s_queue = NULL;
        xSemaphoreGive(s_init_lock);
        return ESP_ERR_NO_MEM;
    }

    xSemaphoreGive(s_init_lock);
    ESP_LOGI(TAG, "Webhook worker started (%d slots)", UM_WEBHOOK_QUEUE_LEN);
    return ESP_OK;
}

esp_err_t um_webhooks_post_string(const char *json_string)
{
    return um_webhooks_post_string_timeout(json_string, 0);
}

esp_err_t um_webhooks_post_string_timeout(const char *json_string, int timeout_ms)
{
    return um_webhooks_enqueue(json_string, timeout_ms);
}

esp_err_t um_webhooks_post_json(cJSON *json)
{
    return um_webhooks_post_json_timeout(json, 0);
}

esp_err_t um_webhooks_post_json_timeout(cJSON *json, int timeout_ms)
{
    if (json == NULL)
    {
        return um_webhooks_post_string_timeout("{}", timeout_ms);
    }

    char *json_string = cJSON_PrintUnformatted(json);
    if (json_string == NULL)
    {
        ESP_LOGE(TAG, "Failed to print JSON");
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = um_webhooks_post_string_timeout(json_string, timeout_ms);
    free(json_string);

    return err;
}

esp_err_t um_webhooks_send_sync(const char *json_string, int timeout_ms)
{
    if (!um_webhooks_is_enabled())
    {
        return ESP_ERR_INVALID_STATE;
    }

    /* Синхронный путь (тест из UI) тоже не должен начинать TLS, если
     * памяти заведомо не хватит: иначе min free heap падает почти в ноль. */
    size_t free_heap = webhook_free_heap();
    size_t largest = webhook_largest_block();
    if (free_heap < UM_WEBHOOK_MIN_SEND_HEAP || largest < UM_WEBHOOK_MIN_SEND_BLOCK)
    {
        ESP_LOGW(TAG, "Skip sync webhook: low heap (%u free, %u largest)",
                 (unsigned)free_heap, (unsigned)largest);
        return ESP_ERR_NO_MEM;
    }

    char *url = um_webhooks_get_url();
    if (url == NULL)
    {
        ESP_LOGE(TAG, "No webhook URL configured");
        return ESP_ERR_INVALID_STATE;
    }

    if (!um_webhooks_validate_url(url))
    {
        ESP_LOGE(TAG, "Invalid webhook URL");
        free(url);
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = um_webhooks_send_request(url, "POST",
                                             json_string ? json_string : "{}",
                                             timeout_ms);
    free(url);

    return err;
}

esp_err_t um_webhooks_get(const char *query_string)
{
    return um_webhooks_get_timeout(query_string, 0);
}

esp_err_t um_webhooks_get_timeout(const char *query_string, int timeout_ms)
{
    if (!um_webhooks_is_enabled())
    {
        ESP_LOGD(TAG, "Webhooks are disabled, skipping GET");
        return ESP_OK;
    }

    char *url = um_webhooks_get_url();
    if (url == NULL || !um_webhooks_validate_url(url))
    {
        ESP_LOGE(TAG, "No valid webhook URL configured");
        free(url);
        return ESP_ERR_INVALID_STATE;
    }

    char *full_url = NULL;

    const char *query = query_string;
    while (query != NULL && (*query == '?' || *query == '&'))
    {
        query++;
    }

    if (query != NULL && query[0] != '\0')
    {
        const char *separator = strchr(url, '?') != NULL ? "&" : "?";
        size_t url_len = strlen(url) + strlen(separator) + strlen(query) + 1;
        full_url = malloc(url_len);

        if (full_url != NULL)
        {
            snprintf(full_url, url_len, "%s%s%s", url, separator, query);
        }
        else
        {
            ESP_LOGE(TAG, "Failed to allocate memory for full URL");
            free(url);
            return ESP_ERR_NO_MEM;
        }
    }
    else
    {
        full_url = strdup(url);
        if (full_url == NULL)
        {
            free(url);
            return ESP_ERR_NO_MEM;
        }
    }

    esp_err_t err = um_webhooks_send_request(full_url, "GET", NULL, timeout_ms);

    free(url);
    free(full_url);
    return err;
}

#endif
