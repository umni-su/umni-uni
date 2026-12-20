// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>
#include <sys/param.h>
#include "esp_log.h"
#include "esp_err.h"
#include "esp_netif.h"

#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_image_format.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/md.h"
#include "mbedtls/constant_time.h"

#include "base_config.h"
#include "um_nvs.h"
#include "um_store.h"
#include "um_helpers.h"
#include "um_log.h"
#include "um_webserver.h"
#include "um_capabilities.h"
#include "um_sockets.h"
#include "um_automations.h"
#include "um_consts.h"

#if UM_FEATURE_ENABLED(DASHBOARD)
#include "um_dashboard.h"
#endif

#if UM_FEATURE_ENABLED(CRON)
#include "um_cron.h"
#endif

#if UM_FEATURE_ENABLED(WIFI)
#include "um_wifi.h"
#endif

#if UM_FEATURE_ENABLED(BUZZER)
#include "um_buzzer.h"
#endif

#if UM_FEATURE_ENABLED(ONEWIRE)
#include "um_onewire_config.h"
#endif

#if UM_FEATURE_ENABLED(OPENTHERM)
#include "um_opentherm.h"
#endif

#if UM_FEATURE_ENABLED(INPUTS) || UM_FEATURE_ENABLED(OUTPUTS)
#include "um_dio.h"
#include "um_dio_config.h"
#endif

#if UM_FEATURE_ENABLED(RF433)
#include "um_rf433.h"
#include "um_rf433_config.h"
#endif

#if UM_FEATURE_ENABLED(AI1) || UM_FEATURE_ENABLED(AI2)
#include "um_adc_config.h"
#endif

#if UM_FEATURE_ENABLED(NTC1) || UM_FEATURE_ENABLED(NTC2)
#include "um_ntc_config.h"
#endif

#if UM_FEATURE_ENABLED(WEBHOOKS)
#include "um_webhooks.h"
#endif

#if UM_FEATURE_ENABLED(OPENCOLLECTORS)
#include "um_opencollectors.h"
#include "um_opencollectors_config.h"
#endif

#if UM_FEATURE_ENABLED(WEBSERVER)

#define WEBSERVER_TAG "um_webserver"
#define OTA_TAG "um_webserver_ota"

#if UM_FEATURE_ENABLED(TRUST)
#include "um_trust.h"
#endif

#define OTA_BUFFER_SIZE 4096
#define OTA_MIN_DMA_BLOCK 4096
#define UM_RESTART_TASK_STACK 4096
#define OTA_MAX_FILE_SIZE (5 * 1024 * 1024)

static const char *REST_TAG = "um_webserver";
static httpd_handle_t server = NULL;
static volatile bool s_ota_in_progress = false;

/* Диагностика памяти: логируем только запрос, который опустил глобальный
 * минимум free heap. Так видно, какой именно URI/этап съел память, без
 * включения heap tracing (он сам стоит ~19 КБ DRAM).
 * HTTP-сервер однопоточный, поэтому статической переменной достаточно. */
static size_t s_req_min_before = 0;

static void um_webserver_mem_trace_begin(void)
{
    s_req_min_before = esp_get_minimum_free_heap_size();
}

static void um_webserver_mem_trace_end(const char *phase, const char *uri)
{
    size_t min_free = esp_get_minimum_free_heap_size();

    if (min_free >= s_req_min_before)
    {
        return;
    }

    s_req_min_before = min_free;
    ESP_LOGW(REST_TAG, "MEM %s %s: free=%u min=%u largest=%u",
             phase, uri ? uri : "-",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)min_free,
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
}

bool um_webserver_is_ota_in_progress(void)
{
    return s_ota_in_progress;
}

typedef esp_err_t (*um_data_provider_t)(httpd_req_t *req, cJSON **data_out);

typedef struct rest_server_context
{
    char base_path[16];
} rest_server_context_t;

typedef struct
{
    esp_err_t (*get_data)(httpd_req_t *, cJSON **);
} get_ctx_t;

typedef struct
{
    esp_err_t (*process_data)(httpd_req_t *, cJSON *, cJSON **);
} post_ctx_t;

typedef struct
{
    esp_err_t (*handler)(httpd_req_t *);
} raw_ctx_t;

/* httpd_stop() не освобождает user_ctx зарегистрированных хендлеров,
 * поэтому контексты храняться здесь и освобождаются при остановке сервера. */
#define UM_WEBSERVER_MAX_URI_CTX 64
static rest_server_context_t *s_rest_context = NULL;
static void *s_uri_ctx[UM_WEBSERVER_MAX_URI_CTX];
static size_t s_uri_ctx_count = 0;

static void um_webserver_free_uri_ctxs(void)
{
    for (size_t i = 0; i < s_uri_ctx_count; i++)
    {
        free(s_uri_ctx[i]);
        s_uri_ctx[i] = NULL;
    }
    s_uri_ctx_count = 0;
}

static void *um_webserver_alloc_uri_ctx(size_t size)
{
    if (s_uri_ctx_count >= UM_WEBSERVER_MAX_URI_CTX)
    {
        ESP_LOGE(REST_TAG, "Too many URI handlers (%d)", UM_WEBSERVER_MAX_URI_CTX);
        return NULL;
    }
    void *ctx = calloc(1, size);
    if (ctx)
    {
        s_uri_ctx[s_uri_ctx_count++] = ctx;
    }
    return ctx;
}

// Простая HTML страница для теста, если нет SD карты
static const char *TEST_HTML =
    "<!DOCTYPE html><html><head><title>UM WebServer</title>"
    "<meta charset='UTF-8'><meta name='viewport' content='width=device-width, initial-scale=1'>"
    "<style>body{font-family:Arial,sans-serif;margin:40px;background:#f5f5f5;}"
    ".container{max-width:800px;margin:0 auto;background:white;padding:30px;border-radius:10px;box-shadow:0 2px 10px rgba(0,0,0,0.1);}"
    "h1{color:#333;border-bottom:2px solid #4CAF50;padding-bottom:10px;}"
    ".status{background:#e8f5e9;padding:15px;border-radius:5px;margin:20px 0;}"
    "</style></head>"
    "<body><div class='container'>"
    "<h1>UM WebServer</h1>"
    "<div class='status'>Веб-сервер работает успешно!</div>"
    "<p>Версия: 1.0.0</p>"
    "<p>Используйте REST API для взаимодействия</p>"
    "</div></body></html>";

// Проверка авторизации
static bool check_auth(httpd_req_t *req)
{
    // Режим конфигурации (перемычка установлена): аварийный обход токена
    bool config_state = false;
    um_dio_get_config_state(&config_state);
    if (!config_state)
    {
        ESP_LOGW(REST_TAG, "CONFIG MODE: token auth bypassed");
        return true;
    }

    // Получаем токен из заголовка
    char token[128] = {0};
    httpd_req_get_hdr_value_str(req, "Authorization", token, sizeof(token));

    // Если в заголовке нет - пробуем из query параметра
    if (strlen(token) == 0)
    {
        char query[256] = {0};
        if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK)
        {
            httpd_query_key_value(query, "token", token, sizeof(token));
        }
    }

    // Убираем "Bearer " если есть
    char *bearer = strstr(token, "Bearer ");
    if (bearer)
    {
        memmove(token, bearer + 7, strlen(bearer + 7) + 1);
    }

    // Сверяем с NVS
    char *saved_token = NULL;
    um_nvs_get_webserver_token(&saved_token);

    bool valid = false;
    if (saved_token && strlen(saved_token) > 0)
    {
        valid = (strlen(token) > 0 && strcmp(token, saved_token) == 0);
    }
    else
    {
        valid = true;
    }

    free(saved_token);
    return valid;
}

static esp_err_t send_unauthorized(httpd_req_t *req)
{
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Unauthorized\"}");
    return ESP_FAIL;
}

static esp_err_t send_forbidden(httpd_req_t *req)
{
    httpd_resp_set_status(req, "403 Forbidden");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Forbidden\"}");
    return ESP_FAIL;
}

static esp_err_t base_post_handler_from(httpd_req_t *req,
                                        esp_err_t (*process_data)(httpd_req_t *, cJSON *, cJSON **),
                                        char *prefetched, size_t prefetched_len);

static esp_err_t authorize_get_request(httpd_req_t *req)
{
    um_auth_ctx_t actx = {.kind = UM_AUTH_NONE};
    bool local = check_auth(req);
    if (local)
        actx.kind = UM_AUTH_LOCAL;

#if UM_FEATURE_ENABLED(TRUST)
    if (!local)
    {
        const uint8_t empty_body[1] = {0};
        if (um_trust_verify_body(req, empty_body, 0, &actx) == ESP_OK)
        {
            if (!um_trust_enforce(&actx, req, NULL))
                return send_forbidden(req);
            local = true;
        }
    }
#endif

    if (!local)
        return send_unauthorized(req);

    return ESP_OK;
}

static esp_err_t get_wrapper(httpd_req_t *req)
{
    esp_err_t auth = authorize_get_request(req);
    if (auth != ESP_OK)
    {
        return auth;
    }

    get_ctx_t *ctx = (get_ctx_t *)req->user_ctx;
    return um_webserver_base_get_handler(req, ctx->get_data);
}

esp_err_t post_wrapper(httpd_req_t *req)
{
    um_auth_ctx_t actx = {.kind = UM_AUTH_NONE};
    bool local = check_auth(req);
    if (local)
        actx.kind = UM_AUTH_LOCAL;

#if UM_FEATURE_ENABLED(TRUST)
    if (!local)
    {
        if (req->content_len == 0 || req->content_len > 2048)
            return send_unauthorized(req);

        bool is_confirm = (strcmp(req->uri, "/api/trust/confirm") == 0);
        bool is_peer = is_confirm || httpd_req_get_hdr_value_len(req, "X-UMNI-Device") > 0;
        if (!is_peer)
            return send_unauthorized(req);

        char *buf = malloc(req->content_len + 1);
        if (!buf)
            return send_unauthorized(req);

        int rd = httpd_req_recv(req, buf, req->content_len);
        if (rd <= 0)
        {
            free(buf);
            return send_unauthorized(req);
        }
        buf[rd] = '\0';

        esp_err_t res = is_confirm
                            ? um_trust_pair_confirm(req, (const uint8_t *)buf, (size_t)rd, &actx)
                            : um_trust_verify_body(req, (const uint8_t *)buf, (size_t)rd, &actx);

        if (res != ESP_OK)
        {
            free(buf);
            return send_unauthorized(req);
        }

        if (!is_confirm)
        {
            cJSON *input = cJSON_Parse(buf);
            bool ok = um_trust_enforce(&actx, req, input);
            cJSON_Delete(input);
            if (!ok)
            {
                free(buf);
                return send_forbidden(req);
            }
        }

        post_ctx_t *pc = (post_ctx_t *)req->user_ctx;
        esp_err_t r = base_post_handler_from(req, pc->process_data, buf, (size_t)rd);
        free(buf);
        return r;
    }
#endif

    if (!local)
        return send_unauthorized(req);

    post_ctx_t *ctx = (post_ctx_t *)req->user_ctx;
    return base_post_handler_from(req, ctx->process_data, NULL, 0);
}

/**
 * Обертка для raw-обработчиков: только локальный администратор.
 * Peer-HMAC сюда сознательно не пускаем — файловые операции доступны
 * только владельцу устройства (Bearer-токен / режим конфигурации).
 */
static esp_err_t raw_wrapper(httpd_req_t *req)
{
    if (!check_auth(req))
    {
        ESP_LOGW(REST_TAG, "raw %s: unauthorized", req->uri);
        return send_unauthorized(req);
    }

    raw_ctx_t *ctx = (raw_ctx_t *)req->user_ctx;
    if (ctx == NULL || ctx->handler == NULL)
    {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No handler");
    }
    return ctx->handler(req);
}

/**
 * Базовый обработчик для всех GET запросов
 * @param req HTTP запрос
 * @param get_data функция, которая заполняет data
 */
esp_err_t um_webserver_base_get_handler(
    httpd_req_t *req,
    esp_err_t (*get_data)(httpd_req_t *, cJSON **))
{
    um_webserver_mem_trace_begin();
    httpd_resp_set_type(req, "application/json");

    cJSON *root = cJSON_CreateObject();
    if (!root)
    {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No memory");
        return ESP_FAIL;
    }

    cJSON *data = NULL;
    esp_err_t ret = get_data(req, &data);

    cJSON_AddBoolToObject(root, "success", (ret == ESP_OK && data));

    if (ret == ESP_OK && data)
    {
        cJSON_AddItemToObject(root, "data", data);
    }
    else
    {
        const char *err_msg = "Unknown error";
        if (ret == ESP_ERR_INVALID_ARG)
            err_msg = "Invalid arguments";
        else if (ret == ESP_ERR_NOT_FOUND)
            err_msg = "Not found";
        else if (ret == ESP_ERR_NOT_SUPPORTED)
            err_msg = "Feature disabled";
        else if (ret == ESP_ERR_NO_MEM)
            err_msg = "Out of memory";
        else if (ret == ESP_ERR_INVALID_STATE)
            err_msg = "Invalid state";
        else if (ret == ESP_ERR_TIMEOUT)
            err_msg = "Timeout";

        cJSON_AddStringToObject(root, "error", err_msg);
    }

    char *response = cJSON_PrintUnformatted(root);
    esp_err_t http_ret = ESP_OK;

    if (response)
    {
        httpd_resp_sendstr(req, response);
        free(response);
    }
    else
    {
        ESP_LOGE(REST_TAG, "JSON print failed for %s, heap=%u",
                 req->uri, (unsigned)esp_get_free_heap_size());
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "JSON error");
        http_ret = ESP_FAIL;
    }

    cJSON_Delete(root);
    um_webserver_mem_trace_end("GET", req->uri);
    ESP_LOGD(REST_TAG, "URI %s, heap before: %ld", req->uri, esp_get_free_heap_size());
    return http_ret;
}

esp_err_t um_webserver_register_get(const char *uri, esp_err_t (*data_func)(httpd_req_t *, cJSON **))
{
    if (!server || !uri || !data_func)
    {
        return ESP_ERR_INVALID_ARG;
    }

    // Создаем контекст
    get_ctx_t *ctx = um_webserver_alloc_uri_ctx(sizeof(get_ctx_t));
    if (!ctx)
    {
        return ESP_ERR_NO_MEM;
    }
    ctx->get_data = data_func;

    // Регистрируем
    httpd_uri_t uri_struct = {
        .uri = uri,
        .method = HTTP_GET,
        .handler = get_wrapper,
        .user_ctx = ctx,
    };

    return httpd_register_uri_handler(server, &uri_struct);
}

esp_err_t um_webserver_register_post(const char *uri,
                                     esp_err_t (*process_func)(httpd_req_t *, cJSON *, cJSON **))
{
    if (!server || !uri || !process_func)
        return ESP_ERR_INVALID_ARG;

    post_ctx_t *ctx = um_webserver_alloc_uri_ctx(sizeof(post_ctx_t));
    if (!ctx)
        return ESP_ERR_NO_MEM;
    ctx->process_data = process_func;

    httpd_uri_t uri_struct = {
        .uri = uri,
        .method = HTTP_POST,
        .handler = post_wrapper,
        .user_ctx = ctx,
    };

    return httpd_register_uri_handler(server, &uri_struct);
}

esp_err_t um_webserver_register_put(const char *uri,
                                    esp_err_t (*process_func)(httpd_req_t *, cJSON *, cJSON **))
{
    if (!server || !uri || !process_func)
        return ESP_ERR_INVALID_ARG;

    post_ctx_t *ctx = um_webserver_alloc_uri_ctx(sizeof(post_ctx_t));
    if (!ctx)
        return ESP_ERR_NO_MEM;
    ctx->process_data = process_func;

    httpd_uri_t uri_struct = {
        .uri = uri,
        .method = HTTP_PUT,
        .handler = post_wrapper,
        .user_ctx = ctx,
    };

    return httpd_register_uri_handler(server, &uri_struct);
}

// Вспомогательная функция для регистрации DELETE

esp_err_t um_webserver_register_delete(const char *uri, esp_err_t (*data_func)(httpd_req_t *, cJSON **))
{
    if (!server || !uri || !data_func)
    {
        return ESP_ERR_INVALID_ARG;
    }

    // Создаем контекст
    get_ctx_t *ctx = um_webserver_alloc_uri_ctx(sizeof(get_ctx_t));
    if (!ctx)
    {
        return ESP_ERR_NO_MEM;
    }
    ctx->get_data = data_func;

    // Регистрируем
    httpd_uri_t uri_struct = {
        .uri = uri,
        .method = HTTP_DELETE,
        .handler = get_wrapper,
        .user_ctx = ctx,
    };

    return httpd_register_uri_handler(server, &uri_struct);
}

esp_err_t um_webserver_register_raw(const char *uri, httpd_method_t method,
                                    esp_err_t (*handler)(httpd_req_t *req))
{
    if (!server || !uri || !handler)
        return ESP_ERR_INVALID_ARG;

    raw_ctx_t *ctx = um_webserver_alloc_uri_ctx(sizeof(raw_ctx_t));
    if (!ctx)
        return ESP_ERR_NO_MEM;
    ctx->handler = handler;

    httpd_uri_t uri_struct = {
        .uri = uri,
        .method = method,
        .handler = raw_wrapper,
        .user_ctx = ctx,
    };

    esp_err_t err = httpd_register_uri_handler(server, &uri_struct);
    if (err != ESP_OK)
    {
        /* Регистрация не удалась — вернуть слот контекста, иначе повторные
         * вызовы init'а быстро исчерпают UM_WEBSERVER_MAX_URI_CTX. */
        if (s_uri_ctx_count > 0 && s_uri_ctx[s_uri_ctx_count - 1] == ctx)
        {
            s_uri_ctx[--s_uri_ctx_count] = NULL;
        }
        free(ctx);
    }
    return err;
}

/**
 * Базовый обработчик для ВСЕХ POST запросов
 * @param req HTTP запрос
 * @param process_data функция, которая обрабатывает входные данные и создает выходные
 */
static esp_err_t base_post_handler_from(
    httpd_req_t *req,
    esp_err_t (*process_data)(httpd_req_t *, cJSON *input, cJSON **output),
    char *prefetched, size_t prefetched_len)
{
    (void)prefetched_len;
    um_webserver_mem_trace_begin();
    httpd_resp_set_type(req, "application/json");

    // 1. Читаем тело запроса (то, что прислал клиент), если не передано заранее
    char *content = prefetched;
    if (!content)
    {
        if (req->content_len == 0)
        {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty request");
            return ESP_FAIL;
        }

        // Ограничим размер для безопасности
        if (req->content_len > 2048)
        {
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Request too large");
            return ESP_FAIL;
        }

        content = malloc(req->content_len + 1);
        if (!content)
        {
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No memory");
            return ESP_FAIL;
        }

        int received = httpd_req_recv(req, content, req->content_len);
        if (received <= 0)
        {
            free(content);
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Failed to read data");
            return ESP_FAIL;
        }
        content[received] = '\0';
    }

    // 2. Парсим входной JSON
    cJSON *input = cJSON_Parse(content);
    if (!prefetched)
        free(content);

    if (!input)
    {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }

    // 3. Вызываем функцию обработки
    cJSON *output = NULL;
    esp_err_t ret = process_data(req, input, &output);

    // 4. Формируем ответ (как в GET, но может включать данные от process_data)
    cJSON *root = cJSON_CreateObject();
    if (!root)
    {
        cJSON_Delete(input);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No memory");
        return ESP_FAIL;
    }

    cJSON_AddBoolToObject(root, "success", (ret == ESP_OK));

    if (ret == ESP_OK)
    {
        if (output)
        {
            cJSON_AddItemToObject(root, "data", output);
        }
        else
        {
            cJSON_AddStringToObject(root, "message", "Operation successful");
        }
    }
    else
    {
        const char *err_msg = "Operation failed";
        if (ret == ESP_ERR_INVALID_ARG)
            err_msg = "Invalid arguments";
        else if (ret == ESP_ERR_NOT_FOUND)
            err_msg = "Resource not found";
        else if (ret == ESP_ERR_NOT_SUPPORTED)
            err_msg = "Feature disabled";
        else if (ret == ESP_ERR_INVALID_RESPONSE)
            err_msg = "Invalid peer response";
        else if (ret == ESP_ERR_NO_MEM)
            err_msg = "Out of memory";
        else if (ret == ESP_ERR_INVALID_STATE)
            err_msg = "Invalid state";
        else if (ret == ESP_ERR_TIMEOUT)
            err_msg = "Timeout";

        cJSON_AddStringToObject(root, "error", err_msg);
    }

    // 5. Отправляем ответ
    char *response = cJSON_PrintUnformatted(root);
    esp_err_t http_ret = ESP_OK;

    if (response)
    {
        httpd_resp_sendstr(req, response);
        free(response);
    }
    else
    {
        ESP_LOGE(REST_TAG, "JSON print failed for %s, heap=%u",
                 req->uri, (unsigned)esp_get_free_heap_size());
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "JSON error");
        http_ret = ESP_FAIL;
    }

    cJSON_Delete(root);
    cJSON_Delete(input);

    um_webserver_mem_trace_end("POST", req->uri);
    ESP_LOGD(REST_TAG, "URI %s, heap before: %ld", req->uri, esp_get_free_heap_size());

    return http_ret;
}

esp_err_t um_webserver_base_post_handler(
    httpd_req_t *req,
    esp_err_t (*process_data)(httpd_req_t *, cJSON *input, cJSON **output))
{
    return base_post_handler_from(req, process_data, NULL, 0);
}

#if UM_FEATURE_ENABLED(LOG)
static esp_err_t um_log_http_emit(void *ctx, const char *data, size_t len)
{
    return httpd_resp_send_chunk((httpd_req_t *)ctx, data, len);
}

static esp_err_t um_webserver_log_handler(httpd_req_t *req)
{
    esp_err_t auth = authorize_get_request(req);
    if (auth != ESP_OK)
    {
        return auth;
    }

    uint16_t limit = 50;
    esp_log_level_t min_level = ESP_LOG_INFO;

    size_t query_len = httpd_req_get_url_query_len(req);
    if (query_len > 0)
    {
        char *query = malloc(query_len + 1);
        if (query == NULL)
        {
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No memory");
            return ESP_FAIL;
        }
        if (httpd_req_get_url_query_str(req, query, query_len + 1) == ESP_OK)
        {
            char value[16] = {0};
            if (httpd_query_key_value(query, "lines", value, sizeof(value)) == ESP_OK)
            {
                int parsed = atoi(value);
                if (parsed > 0)
                {
                    limit = (uint16_t)parsed;
                }
            }
            if (httpd_query_key_value(query, "level", value, sizeof(value)) == ESP_OK)
            {
                if (strcmp(value, "E") == 0)
                {
                    min_level = ESP_LOG_ERROR;
                }
                else if (strcmp(value, "W") == 0)
                {
                    min_level = ESP_LOG_WARN;
                }
            }
        }
        free(query);
    }

    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_sendstr_chunk(req, "{\"success\":true,\"data\":");
    if (err == ESP_OK)
    {
        err = um_log_stream_json(limit, min_level, um_log_http_emit, req);
    }
    if (err == ESP_OK)
    {
        err = httpd_resp_sendstr_chunk(req, "}");
    }
    httpd_resp_sendstr_chunk(req, NULL);

    if (err != ESP_OK)
    {
        ESP_LOGW(REST_TAG, "Failed to stream log: %s", esp_err_to_name(err));
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t um_webserver_delete_log(httpd_req_t *req, cJSON **data)
{
    (void)req;
    *data = cJSON_CreateObject();
    if (*data == NULL)
    {
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddBoolToObject(*data, "cleared", um_log_clear() == ESP_OK);
    return ESP_OK;
}
#endif // UM_FEATURE_ENABLED(LOG)

static esp_err_t get_systeminfo(httpd_req_t *req, cJSON **data)
{
    esp_err_t info_err = um_helpers_get_systeminfo(data);
    if (info_err != ESP_OK || *data == NULL)
        return info_err != ESP_OK ? info_err : ESP_ERR_NO_MEM;

    bool config_state = false;
    um_dio_get_config_state(&config_state);
    cJSON_AddBoolToObject(*data, "config", config_state == false);

#if UM_FEATURE_ENABLED(CRON)
    /* Состояние планировщика: видно, загружены ли правила, ждём ли NTP и
     * когда было последнее срабатывание (RAM-журнал слишком короткий). */
    um_cron_status_t cron_status;
    if (um_cron_get_status(&cron_status) == ESP_OK)
    {
        cJSON *cron = cJSON_CreateObject();
        if (cron)
        {
            cJSON_AddNumberToObject(cron, "rules", cron_status.rule_count);
            cJSON_AddNumberToObject(cron, "const_refs", cron_status.const_ref_count);
            cJSON_AddBoolToObject(cron, "ntp_synced", cron_status.ntp_synced);
            cJSON_AddNumberToObject(cron, "last_fire_unix", (double)cron_status.last_fire_unix);
            cJSON_AddStringToObject(cron, "last_fire", cron_status.last_fire_local);
            cJSON_AddNumberToObject(cron, "last_actions", cron_status.last_fire_actions);
            if (cron_status.last_error[0])
                cJSON_AddStringToObject(cron, "last_error", cron_status.last_error);
            else
                cJSON_AddNullToObject(cron, "last_error");
            cJSON_AddItemToObject(*data, "cron", cron);
        }
    }
#endif

    return ESP_OK;
}

static void um_restart(void *arg)
{
    vTaskDelay(10); // время на отдачу ответа сервера по перезагрузке
    esp_restart();
    vTaskDelete(NULL);
}

static esp_err_t um_webserver_reboot_handler(httpd_req_t *req, cJSON **data)
{
    xTaskCreatePinnedToCore(um_restart, "restart", UM_RESTART_TASK_STACK, NULL, 2, NULL, 0);
    *data = cJSON_CreateObject();
    return ESP_FAIL;
}

/* Диагностика P1.2: остаток стека (минимум за всё время) по известным задачам.
 * Имена — как в xTaskCreate; длиннее configMAX_TASK_NAME_LEN-1 обрезаны. */
static esp_err_t get_task_watermarks(httpd_req_t *req, cJSON **data)
{
    (void)req;
    static const char *names[] = {
        "sensor_pub", "um_main_device_", "httpd", "um_webhook",
        "auto_act", "auto_wd", "cron", "peer_evt", "peer_pub",
        "opentherm", "rf433_task", "rf433_recv", "rf433_search",
        "dio_input_monit", "alarm_task", "um_beep_task", "Tmr Svc",
        "esp_timer", "ipc0", "ipc1", "sys_evt", "tiT", "wifi", "mdns",
        "IDLE0", "IDLE1"};

    cJSON *root = cJSON_CreateObject();
    cJSON *tasks = cJSON_CreateArray();
    if (!root || !tasks)
    {
        cJSON_Delete(root);
        cJSON_Delete(tasks);
        return ESP_ERR_NO_MEM;
    }

    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
    {
        TaskHandle_t handle = xTaskGetHandle(names[i]);
        if (handle == NULL)
            continue;

        cJSON *item = cJSON_CreateObject();
        if (!item)
            continue;
        cJSON_AddStringToObject(item, "name", names[i]);
        cJSON_AddNumberToObject(item, "free",
                                (double)uxTaskGetStackHighWaterMark(handle));
        cJSON_AddItemToArray(tasks, item);
    }

    cJSON_AddItemToObject(root, "tasks", tasks);
    *data = root;
    return ESP_OK;
}

static esp_err_t get_config_data(httpd_req_t *req, cJSON **data)
{
    char section[32] = {0};

    // 1. Получаем параметры (всегда одинаково)
    size_t query_len = httpd_req_get_url_query_len(req);
    if (query_len > 0)
    {
        char *query = malloc(query_len + 1);
        if (!query)
            return ESP_ERR_NO_MEM;

        if (httpd_req_get_url_query_str(req, query, query_len + 1) == ESP_OK)
        {
            httpd_query_key_value(query, "section", section, sizeof(section));
        }
        free(query);
    }

    // 2. Проверяем обязательные параметры
    if (strlen(section) == 0)
    {
        return ESP_ERR_INVALID_ARG;
    }

    // 3. Логика получения данных
    char *config_str = NULL;

    if (strcmp(section, "onewire") == 0)
    {
#if UM_FEATURE_ENABLED(ONEWIRE)
        config_str = um_onewire_get_all_sensors_json();
#else
        return ESP_ERR_NOT_SUPPORTED;
#endif
    }
    else if (strcmp(section, "inputs") == 0)
    {
#if UM_FEATURE_ENABLED(INPUTS)
        config_str = um_dio_config_get_inputs_json();
#else
        return ESP_ERR_NOT_SUPPORTED;
#endif
    }
    else if (strcmp(section, "outputs") == 0)
    {
#if UM_FEATURE_ENABLED(INPUTS)
        config_str = um_dio_config_get_outputs_json();
#else
        return ESP_ERR_NOT_SUPPORTED;
#endif
    }
    else if (strcmp(section, "opencollectors") == 0)
    {
#if UM_FEATURE_ENABLED(OPENCOLLECTORS)
        config_str = um_oc_config_get_json();
#else
        return ESP_ERR_NOT_SUPPORTED;
#endif
    }
    else if (strcmp(section, "rf433") == 0)
    {
#if UM_FEATURE_ENABLED(RF433)
        config_str = um_rf433_config_read_with_state();
#else
        return ESP_ERR_NOT_SUPPORTED;
#endif
    }
    else if ((strcmp(section, "adc") == 0) || (strcmp(section, "ai") == 0))
    {
#if UM_FEATURE_ENABLED(AI1) || UM_FEATURE_ENABLED(AI2)
        config_str = um_adc_config_read();
#else
        return ESP_ERR_NOT_SUPPORTED;
#endif
    }
    else if (strcmp(section, "ntc") == 0)
    {
#if UM_FEATURE_ENABLED(NTC1) || UM_FEATURE_ENABLED(NTC2)
        config_str = um_ntc_config_read();
#else
        return ESP_ERR_NOT_SUPPORTED;
#endif
    }
    else
    {
        return ESP_ERR_NOT_FOUND;
    }

    if (!config_str)
    {
        return ESP_FAIL;
    }

    // 4. Парсим JSON (всегда одинаково для строк)
    cJSON *json = cJSON_Parse(config_str);
    free(config_str);

    if (!json)
    {
        return ESP_FAIL;
    }

    *data = json;
    return ESP_OK;
}

static esp_err_t um_webserver_on_off_handler(httpd_req_t *req, cJSON *input, cJSON **output)
{
    cJSON *mode = cJSON_GetObjectItem(input, "mode");
    cJSON *level = cJSON_GetObjectItem(input, "level");
    cJSON *index = cJSON_GetObjectItem(input, "index");

    // 2. Проверяем обязательные параметры
    if (cJSON_IsString(mode) && strlen(mode->valuestring) == 0)
    {
        return ESP_ERR_INVALID_ARG;
    }

    if (strcmp(mode->valuestring, "outputs") == 0)
    {
#if UM_FEATURE_ENABLED(OUTPUTS)
        if (cJSON_IsBool(level) && cJSON_IsNumber(index) && index->valueint >= 0)
        {
            int idx = index->valueint;
            int lvl = cJSON_IsTrue(level) ? 1 : 0;

            ESP_LOGI(REST_TAG, "Setting output %d to %d", idx, lvl);

            if (idx > 0 && idx <= 8 && (lvl == 0 || lvl == 1))
            {
                um_dio_set_output(idx - 1, lvl); // fix
            }
            else
            {
                ESP_LOGW(REST_TAG, "Invalid values: index=%d, level=%d", idx, lvl);
                return ESP_ERR_INVALID_ARG;
            }
        }
#endif
    }
    else if (strcmp(mode->valuestring, "opencollectors") == 0)
    {
#if UM_FEATURE_ENABLED(OPENCOLLECTORS)
        if (cJSON_IsBool(level) && cJSON_IsNumber(index) && index->valueint >= 0)
        {
            int lvl = cJSON_IsTrue(level) ? 1 : 0;
            return um_opencollectors_set(
                index->valueint,
                lvl);
        }
#endif
    }
    else
    {
        return ESP_ERR_NOT_FOUND;
    }

    *output = NULL;
    return ESP_OK;
}

static esp_err_t um_webserver_beep_handler(httpd_req_t *req, cJSON *input, cJSON **output)
{

#if UM_FEATURE_ENABLED(BUZZER)
    cJSON *beep_count = cJSON_GetObjectItem(input, "count");
    cJSON *beep_on_ms = cJSON_GetObjectItem(input, "on_ms");
    cJSON *beep_off_ms = cJSON_GetObjectItem(input, "off_ms");
    if (
        cJSON_IsNumber(beep_count) &&
        cJSON_IsNumber(beep_on_ms) &&
        cJSON_IsNumber(beep_off_ms))
    {
        uint8_t beep_count_res = beep_count->valueint > 16 || beep_count->valueint < 0 ? 3 : beep_count->valueint;
        uint16_t beep_on_ms_res = beep_on_ms->valueint > 1000 || beep_on_ms->valueint < 0 ? 100 : beep_on_ms->valueint;
        uint16_t beep_off_ms_res = beep_off_ms->valueint > 1000 || beep_off_ms->valueint < 0 ? 100 : beep_off_ms->valueint;
        um_buzzer_beep_in_task(beep_count_res, beep_on_ms_res, beep_off_ms_res);
    }

#endif
    *output = NULL;
    return ESP_OK;
}

#if UM_FEATURE_ENABLED(OPENTHERM)
static esp_err_t um_webserver_opentherm_reset_handler(httpd_req_t *req, cJSON *input, cJSON **output)
{
    (void)req;
    (void)input;

    esp_err_t err = um_ot_reset_error();
    if (err != ESP_OK)
    {
        return err;
    }

    /* Сброс выполняет задача OT (обмен по шине + чтение свежих ASF-флагов).
     * Ждём результат до 5 секунд, чтобы ответ был понятен без
     * дополнительного опроса /api/state. */
    for (int i = 0; i < 100 && um_ot_get_data().reset_pending; i++)
    {
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    um_ot_data_t data = um_ot_get_data();
    cJSON *result = cJSON_CreateObject();
    if (result == NULL)
    {
        return ESP_ERR_NO_MEM;
    }

    cJSON_AddBoolToObject(result, "reset_sent", data.reset_result == UM_OT_RESET_OK);
    cJSON_AddBoolToObject(result, "pending", data.reset_pending);
    cJSON_AddStringToObject(result, "reason",
                            um_ot_reset_result_str(data.reset_result));
    *output = result;
    return ESP_OK;
}
#endif // UM_FEATURE_ENABLED(OPENTHERM)

static esp_err_t um_webserver_state_handler(httpd_req_t *req, cJSON *input, cJSON **output)
{
    cJSON *capability = cJSON_GetObjectItem(input, "capability");
    cJSON *result = NULL;
    cJSON *history = NULL;
    cJSON *data = NULL;
    if (cJSON_IsString(capability))
    {
        // получение настроек или значений согласно capability
        if (um_capabilities_has_by_name(capability->valuestring))
        {

            um_store_t *history_store = um_store_find_store(capability->valuestring);
            // функция доступна
            um_capability_t cap = um_capabilities_get_by_name(capability->valuestring);
            result = cJSON_CreateObject();
            if (cap == UM_CAP_OPENTHERM)
            {
#if UM_FEATURE_ENABLED(OPENTHERM)
                char *ot_json = um_ot_get_status_json();
                data = cJSON_Parse(ot_json);
                free(ot_json);
#endif
            }
            else if (cap == UM_CAP_NTC1)
            {
                data = cJSON_CreateObject();
                float temp1 = 0;
                um_ntc_get_last_temperature(UM_NTC_CHANNEL_1, &temp1);
                cJSON_AddNumberToObject(data, "value", temp1);
            }
            else if (cap == UM_CAP_NTC2)
            {
                data = cJSON_CreateObject();
                float temp2 = 0;
                um_ntc_get_last_temperature(UM_NTC_CHANNEL_2, &temp2);
                cJSON_AddNumberToObject(data, "value", temp2);
            }
#if UM_FEATURE_ENABLED(INPUTS)
            else if (cap >= UM_CAP_INP1 && cap <= UM_CAP_INP6)
            {
                bool level = false;
                um_dio_get_input((uint8_t)(cap - UM_CAP_INP1), &level);
                data = cJSON_CreateObject();
                cJSON_AddBoolToObject(data, "value", level);
            }
#endif
#if UM_FEATURE_ENABLED(OUTPUTS)
            else if (cap >= UM_CAP_OUT1 && cap <= UM_CAP_OUT8)
            {
                bool level = false;
                um_dio_get_output((uint8_t)(cap - UM_CAP_OUT1), &level);
                data = cJSON_CreateObject();
                cJSON_AddBoolToObject(data, "value", level);
            }
#endif
#if UM_FEATURE_ENABLED(AI1)
            else if (cap == UM_CAP_AI1)
            {
                data = cJSON_CreateObject();
                int ai1 = 0;
                um_adc_get_last_raw(UM_ADC_CHANNEL_1, &ai1);
                cJSON_AddNumberToObject(data, "value", ai1);
            }
#endif
#if UM_FEATURE_ENABLED(AI2)
            else if (cap == UM_CAP_AI2)
            {
                data = cJSON_CreateObject();
                int ai2 = 0;
                um_adc_get_last_raw(UM_ADC_CHANNEL_2, &ai2);
                cJSON_AddNumberToObject(data, "value", ai2);
            }
#endif
            else if (cap == UM_CAP_ONEWIRE)
            {
                data = cJSON_CreateArray();
                const um_onewire_state_t *state = um_onewire_get_state();

                // Собираем историю всех датчиков в один общий набор для /api/state.
                // История хранится в store с именем серийного номера, а не "onewire",
                // поэтому history_store по имени capability здесь всегда NULL.
                size_t ow_total_entries = 0;
                for (int i = 0; i < state->sensor_count; i++)
                {
                    um_store_t *ow_store = um_store_find_store(state->sensors[i].serial);
                    if (ow_store != NULL)
                    {
                        ow_total_entries += ow_store->count;
                    }
                }

                um_store_entry_t *ow_entries = ow_total_entries > 0
                                                   ? calloc(ow_total_entries, sizeof(um_store_entry_t))
                                                   : NULL;
                size_t ow_offset = 0;

                for (int i = 0; i < state->sensor_count; i++)
                {
                    const um_onewire_sensor_t *sensor = &state->sensors[i];
                    cJSON *sensor_json = cJSON_CreateObject();
                    cJSON_AddStringToObject(sensor_json, "serial", sensor->serial);
                    // temp оставляем для совместимости, value — для общего фронтового кода
                    cJSON_AddNumberToObject(sensor_json, "temp", sensor->temperature);
                    cJSON_AddNumberToObject(sensor_json, "value", sensor->temperature);

                    const um_onewire_sensor_config_t *ow_cfg = um_onewire_config_get(sensor->serial);
                    if (ow_cfg != NULL && strlen(ow_cfg->label) > 0)
                    {
                        cJSON_AddStringToObject(sensor_json, "label", ow_cfg->label);
                    }
                    cJSON_AddBoolToObject(sensor_json, "active", sensor->active);
                    cJSON_AddNumberToObject(sensor_json, "calibration", sensor->calibration);

                    um_store_t *ow_sensor_store = um_store_find_store(sensor->serial);
                    if (ow_sensor_store != NULL && ow_sensor_store->count > 0)
                    {
                        char *ow_sensor_history = um_store_to_json(ow_sensor_store);
                        cJSON *ow_history = ow_sensor_history != NULL ? cJSON_Parse(ow_sensor_history) : NULL;
                        if (ow_history != NULL)
                        {
                            cJSON_AddItemToObject(sensor_json, "history", ow_history);
                        }
                        else
                        {
                            cJSON_AddNullToObject(sensor_json, "history");
                        }
                        free(ow_sensor_history);

                        if (ow_entries != NULL)
                        {
                            um_store_entry_t buf[UM_STORE_MAX_SLOTS];
                            uint8_t n = um_store_get_all(ow_sensor_store, buf, UM_STORE_MAX_SLOTS);
                            for (uint8_t j = 0; j < n && ow_offset < ow_total_entries; j++)
                            {
                                ow_entries[ow_offset++] = buf[j];
                            }
                        }
                    }
                    else
                    {
                        // um_store_to_json() вернул бы {"error":"no data"} — это не история
                        cJSON_AddNullToObject(sensor_json, "history");
                    }

                    cJSON_AddItemToArray(data, sensor_json);
                }

                if (ow_entries != NULL && ow_offset > 0)
                {
                    // Сортируем по времени, чтобы график фронта не «прыгал»
                    for (size_t i = 1; i < ow_offset; i++)
                    {
                        um_store_entry_t key = ow_entries[i];
                        size_t j = i;
                        while (j > 0 && ow_entries[j - 1].timestamp_ms > key.timestamp_ms)
                        {
                            ow_entries[j] = ow_entries[j - 1];
                            j--;
                        }
                        ow_entries[j] = key;
                    }

                    history = cJSON_CreateObject();
                    cJSON_AddStringToObject(history, "name", "onewire");
                    cJSON *timestamps = cJSON_CreateArray();
                    cJSON *values = cJSON_CreateArray();
                    for (size_t i = 0; i < ow_offset; i++)
                    {
                        cJSON_AddItemToArray(timestamps, cJSON_CreateNumber((double)ow_entries[i].timestamp_ms));
                        cJSON_AddItemToArray(values, cJSON_CreateNumber(ow_entries[i].value));
                    }
                    cJSON_AddItemToObject(history, "timestamps", timestamps);
                    cJSON_AddItemToObject(history, "values", values);
                    cJSON_AddNumberToObject(history, "count", (double)ow_offset);
                    free(ow_entries);
                }
            }

            cJSON_AddItemToObject(result, "state", data);

            if (history == NULL && history_store != NULL)
            {
                char *json_history = um_store_to_json(history_store);

                history = cJSON_Parse(json_history);

                free(json_history);
            }

            if (history != NULL)
            {
                cJSON_AddItemToObject(result, "history", history);
            }

            *output = result;
            return ESP_OK;
        }
    }

    *output = result;
    return ESP_ERR_INVALID_ARG;
}

static esp_err_t um_webserver_get_rf433_scan(httpd_req_t *req, cJSON *input, cJSON **output)
{
    cJSON *mode = cJSON_GetObjectItem(input, "mode");
    if (cJSON_IsBool(mode))
    {
        if (cJSON_IsTrue(mode))
        {
#if UM_FEATURE_ENABLED(RF433)
            um_rf433_activale_search();
#endif
        }
        return ESP_OK;
    }
    return ESP_ERR_INVALID_ARG;
}

/**
 * @brief GET /api/automations - Получить все правила автоматизаций
 */
static esp_err_t um_webserver_get_automations(httpd_req_t *req, cJSON **output)
{
#if UM_FEATURE_ENABLED(AUTOMATIONS)
    char *rules_json = um_automations_get_config_json();
    if (rules_json == NULL)
    {
        *output = cJSON_CreateArray();
        return ESP_OK;
    }

    cJSON *rules = cJSON_Parse(rules_json);
    free(rules_json);

    if (rules == NULL)
    {
        *output = cJSON_CreateArray();
        return ESP_OK;
    }

    *output = rules;
    return ESP_OK;
#else
    *output = cJSON_CreateObject();
    cJSON_AddStringToObject(*output, "error", "Automations feature disabled");
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

#if UM_FEATURE_ENABLED(AUTOMATIONS)
/**
 * @brief Проверить базовую структуру правила (формат if.type / if.rules)
 *
 * Детальную проверку условий и действий выполняет um_automations.
 */
static esp_err_t um_webserver_validate_automation_rule(cJSON *input)
{
    cJSON *if_obj = cJSON_GetObjectItem(input, "if");
    cJSON *then_arr = cJSON_GetObjectItem(input, "then");

    if (!cJSON_IsObject(if_obj) || !cJSON_IsArray(then_arr) ||
        cJSON_GetArraySize(then_arr) == 0)
    {
        ESP_LOGW(REST_TAG, "Automation rule requires 'if' object and non-empty 'then' array");
        return ESP_ERR_INVALID_ARG;
    }

    cJSON *active = cJSON_GetObjectItem(input, "active");
    if (active && !cJSON_IsBool(active) && !cJSON_IsNumber(active))
    {
        ESP_LOGW(REST_TAG, "Automation 'active' must be a boolean");
        return ESP_ERR_INVALID_ARG;
    }

    cJSON *type = cJSON_GetObjectItem(if_obj, "type");
    cJSON *rules = cJSON_GetObjectItem(if_obj, "rules");

    if (!cJSON_IsString(type) ||
        (strcmp(type->valuestring, "any") != 0 && strcmp(type->valuestring, "all") != 0) ||
        !cJSON_IsArray(rules) || cJSON_GetArraySize(rules) == 0)
    {
        ESP_LOGW(REST_TAG, "Automation condition requires 'type' (any|all) and non-empty 'rules' array");
        return ESP_ERR_INVALID_ARG;
    }

    /* Строка в value и поле const ссылаются на локальные константы. */
    int term_count = cJSON_GetArraySize(rules);
    for (int i = 0; i < term_count; i++)
    {
        cJSON *term = cJSON_GetArrayItem(rules, i);
        if (!cJSON_IsObject(term))
            return ESP_ERR_INVALID_ARG;

        cJSON *value = cJSON_GetObjectItem(term, "value");
        if (cJSON_IsString(value) && !um_consts_exists(value->valuestring))
        {
            ESP_LOGW(REST_TAG, "Unknown const in condition value: %s",
                     value->valuestring);
            return ESP_ERR_INVALID_ARG;
        }

        cJSON *const_item = cJSON_GetObjectItem(term, "const");
        if (cJSON_IsString(const_item) && !um_consts_exists(const_item->valuestring))
        {
            ESP_LOGW(REST_TAG, "Unknown const condition source: %s",
                     const_item->valuestring);
            return ESP_ERR_INVALID_ARG;
        }
    }
    return ESP_OK;
}
#endif

/**
 * @brief POST /api/automations - Добавить новое правило
 *
 * JSON формат:
 * {
 *   "if": {
 *     "type": "any",
 *     "rules": [
 *       { "capability": "ntc1", "op": ">", "value": 30.0 }
 *     ]
 *   },
 *   "then": [
 *     { "capability": "out1", "action": 1 }
 *   ],
 *   "else": [
 *     { "capability": "out1", "action": 0 }
 *   ]
 * }
 */
static esp_err_t um_webserver_post_automations(httpd_req_t *req, cJSON *input, cJSON **output)
{
#if UM_FEATURE_ENABLED(AUTOMATIONS)
    esp_err_t err = um_webserver_validate_automation_rule(input);
    if (err != ESP_OK)
    {
        return err;
    }

    err = um_automations_add_rule(input);

    if (err == ESP_OK)
    {
        *output = cJSON_CreateObject();
        cJSON_AddStringToObject(*output, "message", "Rule added successfully");
        return ESP_OK;
    }
    else if (err == ESP_ERR_NO_MEM)
    {
        return ESP_ERR_NO_MEM;
    }
    else
    {
        return ESP_FAIL;
    }
    return err;
#else
    *output = cJSON_CreateObject();
    cJSON_AddStringToObject(*output, "error", "Automations feature disabled");
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

/**
 * @brief PUT /api/automations/{id} - Обновить правило по ID
 *
 * ID извлекается из URI, данные из JSON тела запроса
 */
static esp_err_t um_webserver_put_automations(httpd_req_t *req, cJSON *input, cJSON **output)
{
#if UM_FEATURE_ENABLED(AUTOMATIONS)
    // Извлекаем ID из URI
    const char *uri = req->uri;
    uint32_t rule_id = 0;

    // Ищем последний сегмент URI
    const char *last_slash = strrchr(uri, '/');
    if (last_slash && strlen(last_slash + 1) > 0)
    {
        rule_id = atoi(last_slash + 1);
    }

    if (rule_id == 0)
    {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = um_webserver_validate_automation_rule(input);
    if (err != ESP_OK)
    {
        return err;
    }

    err = um_automations_update_rule(rule_id, input);

    if (err == ESP_OK)
    {
        *output = cJSON_CreateObject();
        cJSON_AddStringToObject(*output, "message", "Rule updated successfully");
        return ESP_OK;
    }
    else if (err == ESP_ERR_NOT_FOUND)
    {
        return ESP_ERR_NOT_FOUND;
    }
    else
    {
        return ESP_FAIL;
    }
#else
    *output = cJSON_CreateObject();
    cJSON_AddStringToObject(*output, "error", "Automations feature disabled");
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

/**
 * @brief POST /api/automations/{id}/active - live активация/деактивация правила
 *
 * Тело: {"active": true|false}
 */
static esp_err_t um_webserver_post_automations_active(httpd_req_t *req, cJSON *input, cJSON **output)
{
#if UM_FEATURE_ENABLED(AUTOMATIONS)
    unsigned rule_id = 0;
    if (sscanf(req->uri, "/api/automations/%u/active", &rule_id) != 1 || rule_id == 0)
    {
        return ESP_ERR_INVALID_ARG;
    }

    cJSON *active = cJSON_GetObjectItem(input, "active");
    if (!cJSON_IsBool(active))
    {
        ESP_LOGW(REST_TAG, "Automation active flag must be a boolean");
        return ESP_ERR_INVALID_ARG;
    }

    bool enable = cJSON_IsTrue(active);
    esp_err_t err = um_automations_set_rule_active(rule_id, enable);
    if (err != ESP_OK)
        return err;

    *output = cJSON_CreateObject();
    if (!*output)
        return ESP_ERR_NO_MEM;
    cJSON_AddBoolToObject(*output, "active", enable);
    cJSON_AddStringToObject(*output, "message",
                            enable ? "Rule activated" : "Rule deactivated");
    return ESP_OK;
#else
    *output = cJSON_CreateObject();
    if (!*output)
        return ESP_ERR_NO_MEM;
    cJSON_AddStringToObject(*output, "error", "Automations feature disabled");
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

/**
 * @brief DELETE /api/automations/{id} - Удалить правило по ID
 */
static esp_err_t um_webserver_delete_automations(httpd_req_t *req, cJSON **output)
{
#if UM_FEATURE_ENABLED(AUTOMATIONS)
    // Извлекаем ID из URI
    const char *uri = req->uri;
    uint32_t rule_id = 0;

    const char *last_slash = strrchr(uri, '/');
    if (last_slash && strlen(last_slash + 1) > 0)
    {
        rule_id = atoi(last_slash + 1);
    }

    if (rule_id == 0)
    {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = um_automations_remove_rule(rule_id);

    if (err == ESP_OK)
    {
        *output = cJSON_CreateObject();
        cJSON_AddStringToObject(*output, "message", "Rule deleted successfully");
        return ESP_OK;
    }
    else if (err == ESP_ERR_NOT_FOUND)
    {
        return ESP_ERR_NOT_FOUND;
    }
    else
    {
        return ESP_FAIL;
    }
#else
    *output = cJSON_CreateObject();
    cJSON_AddStringToObject(*output, "error", "Automations feature disabled");
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

/**
 * @brief GET /api/cron - Получить все правила расписания
 */
static esp_err_t um_webserver_get_cron(httpd_req_t *req, cJSON **output)
{
    (void)req;
#if UM_FEATURE_ENABLED(CRON)
    char *cron_json = um_cron_get_config_json();
    if (!cron_json)
    {
        *output = cJSON_CreateArray();
        return ESP_OK;
    }

    cJSON *rules = cJSON_Parse(cron_json);
    free(cron_json);

    if (!cJSON_IsArray(rules))
    {
        cJSON_Delete(rules);
        *output = cJSON_CreateArray();
        return ESP_OK;
    }

    *output = rules;
    return ESP_OK;
#else
    (void)output;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

/**
 * @brief PUT /api/cron - Заменить весь массив правил расписания
 */
static esp_err_t um_webserver_put_cron(httpd_req_t *req, cJSON *input, cJSON **output)
{
    (void)req;
#if UM_FEATURE_ENABLED(CRON)
    if (!cJSON_IsArray(input))
        return ESP_ERR_INVALID_ARG;

    /* Строковые уставки ch_sp/dhw_sp ссылаются на локальные константы. */
    int rule_count = cJSON_GetArraySize(input);
    for (int i = 0; i < rule_count; i++)
    {
        cJSON *rule = cJSON_GetArrayItem(input, i);
        cJSON *actions = cJSON_GetObjectItem(rule, "actions");
        cJSON *ot = actions ? cJSON_GetObjectItem(actions, "opentherm") : NULL;
        if (!cJSON_IsObject(ot))
            continue;

        static const char *setpoint_keys[] = {"ch_sp", "dhw_sp"};
        for (size_t k = 0; k < sizeof(setpoint_keys) / sizeof(setpoint_keys[0]); k++)
        {
            cJSON *value = cJSON_GetObjectItem(ot, setpoint_keys[k]);
            if (cJSON_IsString(value) && !um_consts_exists(value->valuestring))
            {
                ESP_LOGW(REST_TAG, "Unknown const in cron %s: %s",
                         setpoint_keys[k], value->valuestring);
                return ESP_ERR_INVALID_ARG;
            }
        }
    }

    for (int i = 0; i < rule_count; i++)
    {
        cJSON *rule = cJSON_GetArrayItem(input, i);
        cJSON *actions = cJSON_GetObjectItem(rule, "actions");
        cJSON *consts = actions ? cJSON_GetObjectItem(actions, "const") : NULL;
        if (!consts)
            continue;
        if (!cJSON_IsObject(consts))
            return ESP_ERR_INVALID_ARG;

        for (cJSON *cv = consts->child; cv; cv = cv->next)
        {
            if (!cv->string || !cv->string[0])
                return ESP_ERR_INVALID_ARG;

            for (cJSON *dup = cv->next; dup; dup = dup->next)
            {
                if (dup->string && strcmp(dup->string, cv->string) == 0)
                {
                    ESP_LOGW(REST_TAG, "Duplicate const in cron: %s", cv->string);
                    return ESP_ERR_INVALID_ARG;
                }
            }

            um_const_t c;
            if (um_consts_get(cv->string, &c) != ESP_OK)
            {
                ESP_LOGW(REST_TAG, "Unknown const in cron actions: %s", cv->string);
                return ESP_ERR_INVALID_ARG;
            }

            if (c.type == UM_CONST_TYPE_BOOL)
            {
                if (!cJSON_IsBool(cv) &&
                    !(cJSON_IsNumber(cv) &&
                      (cv->valuedouble == 0.0 || cv->valuedouble == 1.0)))
                {
                    ESP_LOGW(REST_TAG, "Const %s must be boolean", cv->string);
                    return ESP_ERR_INVALID_ARG;
                }
            }
            else
            {
                if (!cJSON_IsNumber(cv) || !isfinite(cv->valuedouble) ||
                    (c.has_min && cv->valuedouble < c.min) ||
                    (c.has_max && cv->valuedouble > c.max))
                {
                    ESP_LOGW(REST_TAG, "Const %s value is invalid", cv->string);
                    return ESP_ERR_INVALID_ARG;
                }
            }
        }
    }

    esp_err_t err = um_cron_set_config(input);
    if (err != ESP_OK)
    {
        ESP_LOGE(REST_TAG, "Failed to save cron config: %s", esp_err_to_name(err));
        return err;
    }

    *output = cJSON_CreateObject();
    cJSON_AddStringToObject(*output, "message", "Cron config saved");
    return ESP_OK;
#else
    (void)input;
    (void)output;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

/* ------------------------------------------------------------------ */
/* Именованные константы (um_consts)                                   */
/* ------------------------------------------------------------------ */

static bool const_name_from_uri(const char *uri, char *out, size_t out_len)
{
    if (!uri || !out || out_len == 0)
        return false;
    const char *slash = strrchr(uri, '/');
    if (!slash || !slash[1])
        return false;
    size_t len = strlen(slash + 1);
    if (len >= out_len)
        return false;
    memcpy(out, slash + 1, len + 1);
    return true;
}

/**
 * @brief GET /api/consts - все константы
 */
static esp_err_t um_webserver_get_consts(httpd_req_t *req, cJSON **output)
{
    (void)req;
    char *json = um_consts_get_json();
    if (!json)
    {
        *output = cJSON_CreateArray();
        return ESP_OK;
    }

    cJSON *arr = cJSON_Parse(json);
    free(json);
    if (!cJSON_IsArray(arr))
    {
        cJSON_Delete(arr);
        *output = cJSON_CreateArray();
        return ESP_OK;
    }

    *output = arr;
    return ESP_OK;
}

/**
 * @brief GET /api/consts/{name}
 */
static esp_err_t um_webserver_get_const(httpd_req_t *req, cJSON **output)
{
    char name[UM_CONSTS_NAME_MAX];
    if (!const_name_from_uri(req->uri, name, sizeof(name)))
        return ESP_ERR_INVALID_ARG;

    um_const_t c;
    esp_err_t err = um_consts_get(name, &c);
    if (err != ESP_OK)
        return err;

    cJSON *obj = um_consts_to_json(&c);
    if (!obj)
        return ESP_ERR_NO_MEM;

    *output = obj;
    return ESP_OK;
}

/**
 * @brief POST /api/consts - создать константу
 */
static esp_err_t um_webserver_post_consts(httpd_req_t *req, cJSON *input, cJSON **output)
{
    (void)req;
    esp_err_t err = um_consts_add(input);
    if (err != ESP_OK)
        return err;

    *output = cJSON_CreateObject();
    if (!*output)
        return ESP_ERR_NO_MEM;
    cJSON_AddStringToObject(*output, "message", "Const added successfully");
    return ESP_OK;
}

/**
 * @brief PUT /api/consts/{name} - значение и/или метаданные
 */
static esp_err_t um_webserver_put_consts(httpd_req_t *req, cJSON *input, cJSON **output)
{
    char name[UM_CONSTS_NAME_MAX];
    if (!const_name_from_uri(req->uri, name, sizeof(name)))
        return ESP_ERR_INVALID_ARG;

    esp_err_t err = um_consts_update(name, input);
    if (err != ESP_OK)
        return err;

    *output = cJSON_CreateObject();
    if (!*output)
        return ESP_ERR_NO_MEM;
    cJSON_AddStringToObject(*output, "message", "Const updated successfully");
    return ESP_OK;
}

/**
 * @brief DELETE /api/consts/{name}
 *
 * Удаление запрещено, если константа используется правилами или cron.
 */
static esp_err_t um_webserver_delete_consts(httpd_req_t *req, cJSON **output)
{
    char name[UM_CONSTS_NAME_MAX];
    if (!const_name_from_uri(req->uri, name, sizeof(name)))
        return ESP_ERR_INVALID_ARG;

#if UM_FEATURE_ENABLED(AUTOMATIONS)
    if (um_automations_has_const_ref(name))
    {
        ESP_LOGW(REST_TAG, "Const %s is used by automations", name);
        return ESP_ERR_INVALID_STATE;
    }
#endif
#if UM_FEATURE_ENABLED(CRON)
    if (um_cron_has_const_ref(name))
    {
        ESP_LOGW(REST_TAG, "Const %s is used by cron", name);
        return ESP_ERR_INVALID_STATE;
    }
#endif

    esp_err_t err = um_consts_remove(name);
    if (err != ESP_OK)
        return err;

    *output = cJSON_CreateObject();
    if (!*output)
        return ESP_ERR_NO_MEM;
    cJSON_AddStringToObject(*output, "message", "Const deleted successfully");
    return ESP_OK;
}

/**
 * @brief Дашборд: layout, значения и действия
 *
 * Layout хранится в um_dashboard, значения резолвятся на лету. Все эндпоинты
 * доступны только локальному админу: um_trust_enforce() по умолчанию
 * запрещает peer'ам неизвестные маршруты.
 */
#if UM_FEATURE_ENABLED(DASHBOARD)
static bool dashboard_page_id_from_uri(const char *uri, uint8_t *out)
{
    if (!uri || !out)
        return false;

    const char *slash = strrchr(uri, '/');
    if (!slash || !slash[1])
        return false;

    char *end = NULL;
    long value = strtol(slash + 1, &end, 10);
    if (end == slash + 1 || *end != '\0' || value < 1 || value > 255)
        return false;

    *out = (uint8_t)value;
    return true;
}

/**
 * @brief GET /api/dashboard - layout всех страниц
 */
static esp_err_t um_webserver_get_dashboard(httpd_req_t *req, cJSON **output)
{
    (void)req;
    char *json = um_dashboard_get_json();
    if (!json)
        return ESP_ERR_NO_MEM;

    cJSON *root = cJSON_Parse(json);
    free(json);
    if (!cJSON_IsObject(root))
    {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }

    *output = root;
    return ESP_OK;
}

/**
 * @brief GET /api/dashboard/state - значения всех виджетов
 */
static esp_err_t um_webserver_get_dashboard_state(httpd_req_t *req, cJSON **output)
{
    (void)req;
    char *json = um_dashboard_state_json();
    if (!json)
        return ESP_ERR_NO_MEM;

    cJSON *root = cJSON_Parse(json);
    free(json);
    if (!cJSON_IsObject(root))
    {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }

    *output = root;
    return ESP_OK;
}

/**
 * @brief POST /api/dashboard/pages - создать страницу
 */
static esp_err_t um_webserver_post_dashboard_page(httpd_req_t *req, cJSON *input, cJSON **output)
{
    (void)req;
    uint8_t id = 0;
    esp_err_t err = um_dashboard_page_add(input, &id);
    if (err != ESP_OK)
        return err;

    cJSON *result = cJSON_CreateObject();
    if (!result)
        return ESP_ERR_NO_MEM;
    cJSON_AddNumberToObject(result, "id", id);
    cJSON_AddStringToObject(result, "message", "Page added successfully");
    *output = result;
    return ESP_OK;
}

/**
 * @brief PUT /api/dashboard/pages/{id} - заменить страницу
 */
static esp_err_t um_webserver_put_dashboard_page(httpd_req_t *req, cJSON *input, cJSON **output)
{
    uint8_t id = 0;
    if (!dashboard_page_id_from_uri(req->uri, &id))
        return ESP_ERR_INVALID_ARG;

    esp_err_t err = um_dashboard_page_put(id, input);
    if (err != ESP_OK)
        return err;

    *output = cJSON_CreateObject();
    if (!*output)
        return ESP_ERR_NO_MEM;
    cJSON_AddStringToObject(*output, "message", "Page updated successfully");
    return ESP_OK;
}

/**
 * @brief DELETE /api/dashboard/pages/{id}
 */
static esp_err_t um_webserver_delete_dashboard_page(httpd_req_t *req, cJSON **output)
{
    uint8_t id = 0;
    if (!dashboard_page_id_from_uri(req->uri, &id))
        return ESP_ERR_INVALID_ARG;

    esp_err_t err = um_dashboard_page_delete(id);
    if (err != ESP_OK)
        return err;

    *output = cJSON_CreateObject();
    if (!*output)
        return ESP_ERR_NO_MEM;
    cJSON_AddStringToObject(*output, "message", "Page deleted successfully");
    return ESP_OK;
}

/**
 * @brief PUT /api/dashboard/order - порядок страниц
 */
static esp_err_t um_webserver_put_dashboard_order(httpd_req_t *req, cJSON *input, cJSON **output)
{
    (void)req;
    cJSON *ids = cJSON_GetObjectItem(input, "ids");
    if (!cJSON_IsArray(ids))
        return ESP_ERR_INVALID_ARG;

    esp_err_t err = um_dashboard_set_order(ids);
    if (err != ESP_OK)
        return err;

    *output = cJSON_CreateObject();
    if (!*output)
        return ESP_ERR_NO_MEM;
    cJSON_AddStringToObject(*output, "message", "Order updated successfully");
    return ESP_OK;
}

/**
 * @brief POST /api/dashboard/set - установить значения виджетов
 */
static esp_err_t um_webserver_post_dashboard_set(httpd_req_t *req, cJSON *input, cJSON **output)
{
    (void)req;
    cJSON *items = cJSON_GetObjectItem(input, "items");
    if (!cJSON_IsArray(items))
        return ESP_ERR_INVALID_ARG;

    return um_dashboard_set_items(items, output);
}

/**
 * @brief POST /api/dashboard/reset - удалить все страницы
 */
static esp_err_t um_webserver_post_dashboard_reset(httpd_req_t *req, cJSON *input, cJSON **output)
{
    (void)req;
    (void)input;

    esp_err_t err = um_dashboard_reset();
    if (err != ESP_OK)
        return err;

    *output = cJSON_CreateObject();
    if (!*output)
        return ESP_ERR_NO_MEM;
    cJSON_AddStringToObject(*output, "message", "Dashboard reset successfully");
    return ESP_OK;
}
#endif // UM_FEATURE_ENABLED(DASHBOARD)

static esp_err_t um_webserver_save_settings_handler(httpd_req_t *req, cJSON *input, cJSON **output)
{
    // Ключ настройки
    cJSON *setting = cJSON_GetObjectItem(input, "setting");

    // Объект значений настройки
    cJSON *values = cJSON_GetObjectItem(input, "values");

    if (!setting || !setting->valuestring || !values || !cJSON_IsObject(values))
    {
        return ESP_ERR_INVALID_ARG;
    }

    if (strcmp(setting->valuestring, "webhook") == 0)
    {
#if UM_FEATURE_ENABLED(WEBHOOKS)
        cJSON *whk_en = cJSON_GetObjectItem(values, "en");
        cJSON *whk_url = cJSON_GetObjectItem(values, "url");

        if (cJSON_IsString(whk_url))
        {
            const char *url = whk_url->valuestring;
            if (url[0] == '\0')
            {
                esp_err_t err = um_nvs_set_webhooks_url(NULL);
                if (err != ESP_OK)
                {
                    return err;
                }
            }
            else
            {
                if (!um_webhooks_validate_url(url))
                {
                    ESP_LOGW(REST_TAG, "Invalid webhook URL rejected");
                    return ESP_ERR_INVALID_ARG;
                }

                esp_err_t err = um_nvs_set_webhooks_url(url);
                if (err != ESP_OK)
                {
                    return err;
                }
            }
        }

        if (cJSON_IsBool(whk_en))
        {
            esp_err_t err = um_nvs_set_webhooks_enabled(cJSON_IsTrue(whk_en));
            if (err != ESP_OK)
            {
                return err;
            }
        }
#else
        return ESP_ERR_NOT_SUPPORTED;
#endif
    }
    else if (strcmp(setting->valuestring, "outputs") == 0)
    {
#if UM_FEATURE_ENABLED(OUTPUTS)
        cJSON *do_index = cJSON_GetObjectItem(values, "index");
        cJSON *do_en = cJSON_GetObjectItem(values, "en");
        cJSON *do_label = cJSON_GetObjectItem(values, "label");

        if (
            cJSON_IsNumber(do_index) &&
            cJSON_IsBool(do_en) &&
            cJSON_IsString(do_label))
        {
            esp_err_t res = ESP_FAIL;
            bool default_state = false;
            res = um_dio_get_output(do_index->valueint, &default_state);

            if (res != ESP_OK)
                return res;

            res = um_dio_config_update_output(
                do_index->valueint,
                do_label->valuestring,
                cJSON_IsTrue(do_en),
                default_state);

            if (res != ESP_OK)
                return res;

            return um_dio_config_save();
        }
        else
        {
            return ESP_FAIL;
        }
#endif
    }
    else if (strcmp(setting->valuestring, "inputs") == 0)
    {
#if UM_FEATURE_ENABLED(INPUTS)
        cJSON *di_index = cJSON_GetObjectItem(values, "index");
        cJSON *di_en = cJSON_GetObjectItem(values, "en");
        cJSON *di_label = cJSON_GetObjectItem(values, "label");

        if (
            cJSON_IsNumber(di_index) &&
            cJSON_IsBool(di_en) &&
            cJSON_IsString(di_label))
        {
            esp_err_t res = ESP_FAIL;
            res = um_dio_config_update_input(
                di_index->valueint,
                di_label->valuestring,
                cJSON_IsTrue(di_en));

            if (res != ESP_OK)
                return res;

            return um_dio_config_save();
        }
        else
        {
            return ESP_FAIL;
        }
#endif
    }
    else if (strcmp(setting->valuestring, "ntc") == 0)
    {
#if UM_FEATURE_ENABLED(NTC1) || UM_FEATURE_ENABLED(NTC2)
        cJSON *ntc_channel = cJSON_GetObjectItem(values, "channel");
        cJSON *ntc_active = cJSON_GetObjectItem(values, "active");

        cJSON *ntc_calibration_offset = cJSON_GetObjectItem(values, "offset");
        cJSON *ntc_label = cJSON_GetObjectItem(values, "label");
        if (
            cJSON_IsNumber(ntc_channel) &&
            cJSON_IsBool(ntc_active) &&
            cJSON_IsNumber(ntc_calibration_offset) &&
            cJSON_IsString(ntc_label))
        {

            um_ntc_channel_config_t ntc_config = {0}; // Сначала обнуляем
            ntc_config.channel_id = ntc_channel->valueint;
            um_helpers_copy_utf8(ntc_config.label, sizeof(ntc_config.label), ntc_label->valuestring);
            ntc_config.active = cJSON_IsTrue(ntc_active);

            double rounded_calibration = roundf(ntc_calibration_offset->valuedouble * 10.0f) / 10.0f;
            ntc_config.calibration = rounded_calibration;
            um_ntc_config_update(
                ntc_channel->valueint,
                &ntc_config);
            um_ntc_config_apply();
            return um_ntc_config_save();
        }
        else
        {
            return ESP_ERR_INVALID_ARG;
        }
#endif
    }
    else if (strcmp(setting->valuestring, "adc") == 0)
    {
#if UM_FEATURE_ENABLED(AI1) || UM_FEATURE_ENABLED(AI2)
        cJSON *adc_channel = cJSON_GetObjectItem(values, "channel");
        cJSON *adc_active = cJSON_GetObjectItem(values, "active");
        cJSON *adc_offset = cJSON_GetObjectItem(values, "offset");
        cJSON *adc_label = cJSON_GetObjectItem(values, "label");
        if (
            cJSON_IsNumber(adc_channel) &&
            cJSON_IsBool(adc_active) &&
            cJSON_IsNumber(adc_offset) &&
            cJSON_IsString(adc_label))
        {

            um_adc_channel_config_t adc_config = {0}; // Сначала обнуляем
            adc_config.channel_id = adc_channel->valueint;
            um_helpers_copy_utf8(adc_config.label, sizeof(adc_config.label), adc_label->valuestring);
            adc_config.active = cJSON_IsTrue(adc_active);
            adc_config.offset = adc_offset->valuedouble;
            um_adc_config_update(
                adc_channel->valueint,
                &adc_config);
            return um_adc_config_save();
        }
        else
        {
            return ESP_ERR_INVALID_ARG;
        }
#endif
    }
    else if (strcmp(setting->valuestring, "opentherm") == 0)
    {
#if UM_FEATURE_ENABLED(OPENTHERM)
        esp_err_t ot_ret = ESP_OK;
        cJSON *ot_en = cJSON_GetObjectItem(values, "en");

        cJSON *ot_ch_en = cJSON_GetObjectItem(values, "ch_en");
        cJSON *ot_ch_sp = cJSON_GetObjectItem(values, "ch_sp");

        cJSON *ot_dhw_en = cJSON_GetObjectItem(values, "dhw_en");
        cJSON *ot_dhw_sp = cJSON_GetObjectItem(values, "dhw_sp");

        cJSON *ot_ch2_en = cJSON_GetObjectItem(values, "ch2_en");

        cJSON *ot_cool_en = cJSON_GetObjectItem(values, "cool_en");

        cJSON *ot_mod = cJSON_GetObjectItem(values, "mod");

        // TODO cJSON *ot_hcr = cJSON_GetObjectItem(values, "hcr");

        cJSON *ot_otc_en = cJSON_GetObjectItem(values, "otc_en");

        if (cJSON_IsBool(ot_en))
        {
            um_ot_set_active(cJSON_IsTrue(ot_en));
            // um_nvs_set_ot_enabled(cJSON_IsTrue(ot_en));
        }
        if (cJSON_IsBool(ot_ch_en))
        {
            esp_err_t ret = um_ot_set_ch_en(cJSON_IsTrue(ot_ch_en));
            if (ret != ESP_OK)
            {
                ot_ret = ret;
            }
        }
        if (cJSON_IsNumber(ot_ch_sp))
        {
            um_ot_set_ch_setpoint((uint8_t)ot_ch_sp->valueint);
            // um_nvs_set_ot_ch_setpoint((uint8_t)ot_ch_sp->valueint);
        }
        if (cJSON_IsBool(ot_dhw_en))
        {
            esp_err_t ret = um_ot_set_dhw_en(cJSON_IsTrue(ot_dhw_en));
            if (ret != ESP_OK)
            {
                ot_ret = ret;
            }
        }
        if (cJSON_IsNumber(ot_dhw_sp))
        {
            um_ot_set_dhw_setpoint((uint8_t)ot_dhw_sp->valueint);
            // um_nvs_set_ot_dhw_setpoint();
        }
        if (cJSON_IsBool(ot_ch2_en))
        {
            um_ot_set_ch2(cJSON_IsTrue(ot_ch2_en));
            // um_nvs_set_ot_ch2_enabled(cJSON_IsTrue(ot_ch2_en));
        }
        if (cJSON_IsBool(ot_cool_en))
        {
            um_nvs_set_ot_cool_enabled(cJSON_IsTrue(ot_cool_en));
        }
        if (cJSON_IsNumber(ot_mod))
        {
            um_ot_set_modulation_level((uint8_t)ot_mod->valueint);
            // um_nvs_set_ot_modulation((uint8_t)ot_mod->valueint);
        }
        // TODO um_nvs_set_ot_heating_curve_ratio();
        if (cJSON_IsBool(ot_otc_en))
        {
            um_ot_set_otc_en(cJSON_IsTrue(ot_otc_en));
            // um_nvs_set_ot_outdoor_temp_comp(cJSON_IsTrue(ot_otc_en));
        }

        if (ot_ret != ESP_OK)
        {
            return ot_ret;
        }
#endif
    }
    else if (strcmp(setting->valuestring, "automations") == 0)
    {
        /* Централизованное управление: выключаем локальные автоматизации.
         * Подписки и фоновые задачи создаются только при старте, поэтому
         * изменение флага требует перезагрузки. */
        cJSON *auto_en = cJSON_GetObjectItem(values, "en");
        if (cJSON_IsBool(auto_en))
            um_nvs_set_automations_disabled(!cJSON_IsTrue(auto_en));

        cJSON *data = cJSON_CreateObject();
        if (!data)
            return ESP_ERR_NO_MEM;
        cJSON_AddBoolToObject(data, "reboot_required", true);
        *output = data;
        return ESP_OK;
    }
    else if (strcmp(setting->valuestring, "rf433") == 0)
    {
#if (UM_FEATURE_ENABLED(RF433))
        cJSON *rf_mode = cJSON_GetObjectItem(values, "mode");
        cJSON *rf_serial = cJSON_GetObjectItem(values, "serial");
        cJSON *rf_label = cJSON_GetObjectItem(values, "label");
        cJSON *rf_alarm = cJSON_GetObjectItem(values, "alarm");
        cJSON *rf_type = cJSON_GetObjectItem(values, "type");

        bool rf_delete_mode = cJSON_IsString(rf_mode) && strcmp(rf_mode->valuestring, "delete");
        bool rf_alarm_var = cJSON_IsBool(rf_alarm) && cJSON_IsTrue(rf_alarm);

        if (rf_delete_mode)
        {
            if (cJSON_IsNumber(rf_serial))
            {
                um_rf433_config_remove_device(rf_serial->valueint);
            }
        }
        else
        {
            if (cJSON_IsNumber(rf_serial) && cJSON_IsString(rf_label) && cJSON_IsBool(rf_alarm) && cJSON_IsNumber(rf_type))
            {
                um_rf433_config_add_device(
                    rf_serial->valueint,
                    rf_type->valueint,
                    rf_label->valuestring,
                    rf_alarm_var);
            }
        }

#endif
    }
    else if (strcmp(setting->valuestring, "onewire") == 0)
    {
#if UM_FEATURE_ENABLED(ONEWIRE)
        const cJSON *ow_serial = cJSON_GetObjectItem(values, "serial");
        if (cJSON_IsString(ow_serial))
        {
            const um_onewire_sensor_config_t *ow_config_const = um_onewire_config_get(ow_serial->valuestring);
            if (ow_config_const != NULL)
            {
                um_onewire_sensor_config_t ow_config = *ow_config_const;

                cJSON *ow_active = cJSON_GetObjectItem(values, "active");

                bool ow_active_val = cJSON_IsBool(ow_active) && cJSON_IsTrue(ow_active);
                ow_config.active = ow_active_val;

                cJSON *ow_label = cJSON_GetObjectItem(values, "label");
                if (cJSON_IsString(ow_label) && strlen(ow_label->valuestring) > 0)
                {
                    um_helpers_copy_utf8(ow_config.label, sizeof(ow_config.label), ow_label->valuestring);
                }

                cJSON *ow_calibration = cJSON_GetObjectItem(values, "calibration");
                if (cJSON_IsNumber(ow_calibration))
                {
                    ow_config.calibration = ow_calibration->valuedouble;
                }

                um_onewire_config_update(ow_serial->valuestring, &ow_config);
                um_onewire_config_apply(); // commit
            }
        }
#endif
    }
    return ESP_OK;
}

#if UM_FEATURE_ENABLED(WEBHOOKS)
static esp_err_t um_webserver_post_webhooks_test(httpd_req_t *req, cJSON *input, cJSON **output)
{
    (void)req;
    (void)input;

    cJSON *payload = cJSON_CreateObject();
    if (!payload)
    {
        return ESP_ERR_NO_MEM;
    }

    char *hostname = NULL;
    um_helpers_get_hostname(&hostname);

    cJSON_AddStringToObject(payload, "device", hostname ? hostname : "umni-uni-unknown");
    cJSON_AddNumberToObject(payload, "timestamp", um_helpers_get_real_timestamp_ms());
    cJSON_AddStringToObject(payload, "event", "test");
    cJSON_AddStringToObject(payload, "capability", "webhooks");
    cJSON_AddNullToObject(payload, "serial");
    cJSON_AddStringToObject(payload, "identifier", "test");
    cJSON_AddNumberToObject(payload, "value", 1);

    free(hostname);

    char *body = cJSON_PrintUnformatted(payload);
    cJSON_Delete(payload);

    if (!body)
    {
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = um_webhooks_send_sync(body, 3000);
    free(body);

    if (err != ESP_OK)
    {
        return err;
    }

    *output = cJSON_CreateObject();
    if (!*output)
    {
        return ESP_ERR_NO_MEM;
    }

    cJSON_AddStringToObject(*output, "message", "Test webhook sent successfully");
    return ESP_OK;
}
#endif

/**
 * @brief Обработчик для общих настроек системы (POST)
 *
 * JSON формат:
 * {
 *   // Системные настройки
 *   "title": "My Device",        // до 64 байт, без <>&"'`\ и управляющих символов
 *   "username": "admin",
 *   "password": "1234",
 *   "ntp": "pool.ntp.org",
 *   "timezone": "MSK-3",
 *   "socket_port": 514,
 *   "token": "secret_token",
 *
 *   // Настройки сети
 *   "network_mode": 1,           // 1-ETH, 2-WIFI_AP, 3-WIFI_STA
 *
 *   // Настройки WiFi STA
 *   "wifi_sta_ssid": "MyWiFi",
 *   "wifi_sta_password": "pass123",
 *   "wifi_sta_ip_type": 1,       // 1-DHCP, 2-STATIC
 *   "wifi_sta_ip": "192.168.1.100",
 *   "wifi_sta_netmask": "255.255.255.0",
 *   "wifi_sta_gateway": "192.168.1.1",
 *   "wifi_sta_dns": "8.8.8.8",
 *
 *   // Настройки WiFi AP
 *   "wifi_ap_ssid": "UMNI_AP",
 *   "wifi_ap_password": "",
 *   "wifi_ap_channel": 6,
 *   "wifi_ap_max_connections": 4,
 *   "wifi_ap_hidden": false,
 *
 *   // Настройки Ethernet
 *   "eth_ip_type": 1,            // 1-DHCP, 2-STATIC
 *   "eth_ip": "192.168.1.100",
 *   "eth_netmask": "255.255.255.0",
 *   "eth_gateway": "192.168.1.1",
 *   "eth_dns": "8.8.8.8"
 * }
 */
static bool um_webserver_is_valid_ipv4(const char *value)
{
    esp_ip4_addr_t addr = {0};
    return value != NULL && value[0] != '\0' &&
           esp_netif_str_to_ip4(value, &addr) == ESP_OK && addr.addr != 0;
}

/**
 * @brief Проверяет IPv4-поле запроса: если поле передано строкой, оно должно быть валидным.
 * Пустая строка допустима только для необязательных полей (DNS).
 */
static esp_err_t um_webserver_validate_ipv4_field(cJSON *input, const char *key, bool allow_empty)
{
    cJSON *item = cJSON_GetObjectItem(input, key);
    if (item == NULL || !cJSON_IsString(item))
        return ESP_OK;

    if (item->valuestring[0] == '\0')
        return allow_empty ? ESP_OK : ESP_ERR_INVALID_ARG;

    return um_webserver_is_valid_ipv4(item->valuestring) ? ESP_OK : ESP_ERR_INVALID_ARG;
}

static uint8_t um_webserver_effective_ip_type(cJSON *input, const char *field, const char *nvs_key)
{
    cJSON *item = cJSON_GetObjectItem(input, field);
    if (cJSON_IsNumber(item) && item->valueint >= UM_NVS_IP_TYPE_DHCP &&
        item->valueint <= UM_NVS_IP_TYPE_STATIC)
    {
        return (uint8_t)item->valueint;
    }

    int8_t stored = UM_NVS_IP_TYPE_DHCP;
    if (um_nvs_read_i8(nvs_key, &stored) != ESP_OK)
        return UM_NVS_IP_TYPE_DHCP;

    return (uint8_t)stored;
}

/**
 * @brief Проверяет, что для статического режима есть валидные адреса
 * (в запросе или уже сохранённые в NVS).
 */
static bool um_webserver_has_valid_static_config(cJSON *input, const char *ip_field, const char *ip_key,
                                                 const char *netmask_field, const char *netmask_key,
                                                 const char *gateway_field, const char *gateway_key)
{
    const char *fields[] = {ip_field, netmask_field, gateway_field};
    const char *keys[] = {ip_key, netmask_key, gateway_key};

    for (int i = 0; i < 3; i++)
    {
        cJSON *item = cJSON_GetObjectItem(input, fields[i]);
        if (cJSON_IsString(item))
        {
            if (!um_webserver_is_valid_ipv4(item->valuestring))
                return false;
            continue;
        }

        char *stored = NULL;
        if (um_nvs_read_str(keys[i], &stored) != ESP_OK || stored == NULL)
            return false;

        bool valid = um_webserver_is_valid_ipv4(stored);
        free(stored);
        if (!valid)
            return false;
    }

    return true;
}

static bool um_webserver_has_network_fields(cJSON *input)
{
    static const char *fields[] = {
        "network_mode",
        "eth_ip_type", "eth_ip", "eth_netmask", "eth_gateway", "eth_dns",
        "wifi_sta_ip_type", "wifi_sta_ip", "wifi_sta_netmask", "wifi_sta_gateway",
        "wifi_sta_dns", "wifi_sta_ssid", "wifi_sta_password"};

    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++)
    {
        if (cJSON_GetObjectItem(input, fields[i]) != NULL)
            return true;
    }

    return false;
}

static esp_err_t um_webserver_validate_network_config(cJSON *input)
{
    // Если запрос не меняет сетевые настройки, валидацию пропускаем
    if (!um_webserver_has_network_fields(input))
        return ESP_OK;

    // Любые переданные непустые адреса должны быть валидными IPv4
    if (um_webserver_validate_ipv4_field(input, "eth_ip", true) != ESP_OK ||
        um_webserver_validate_ipv4_field(input, "eth_netmask", true) != ESP_OK ||
        um_webserver_validate_ipv4_field(input, "eth_gateway", true) != ESP_OK ||
        um_webserver_validate_ipv4_field(input, "eth_dns", true) != ESP_OK)
    {
        ESP_LOGW(REST_TAG, "Invalid Ethernet IP configuration");
        return ESP_ERR_INVALID_ARG;
    }

    if (um_webserver_validate_ipv4_field(input, "wifi_sta_ip", true) != ESP_OK ||
        um_webserver_validate_ipv4_field(input, "wifi_sta_netmask", true) != ESP_OK ||
        um_webserver_validate_ipv4_field(input, "wifi_sta_gateway", true) != ESP_OK ||
        um_webserver_validate_ipv4_field(input, "wifi_sta_dns", true) != ESP_OK)
    {
        ESP_LOGW(REST_TAG, "Invalid WiFi STA IP configuration");
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t eth_type = um_webserver_effective_ip_type(input, "eth_ip_type", UM_NVS_KEY_ETH_TYPE);
    if (eth_type == UM_NVS_IP_TYPE_STATIC &&
        !um_webserver_has_valid_static_config(input, "eth_ip", UM_NVS_KEY_ETH_IP,
                                              "eth_netmask", UM_NVS_KEY_ETH_NETMASK,
                                              "eth_gateway", UM_NVS_KEY_ETH_GATEWAY))
    {
        ESP_LOGW(REST_TAG, "Static Ethernet IP requires valid ip/netmask/gateway");
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t wifi_type = um_webserver_effective_ip_type(input, "wifi_sta_ip_type", UM_NVS_KEY_WIFI_TYPE);
    if (wifi_type == UM_NVS_IP_TYPE_STATIC &&
        !um_webserver_has_valid_static_config(input, "wifi_sta_ip", UM_NVS_KEY_WIFI_IP,
                                              "wifi_sta_netmask", UM_NVS_KEY_WIFI_NETMASK,
                                              "wifi_sta_gateway", UM_NVS_KEY_WIFI_GATEWAY))
    {
        ESP_LOGW(REST_TAG, "Static WiFi IP requires valid ip/netmask/gateway");
        return ESP_ERR_INVALID_ARG;
    }

    cJSON *ssid = cJSON_GetObjectItem(input, "wifi_sta_ssid");
    if (cJSON_IsString(ssid) && strlen(ssid->valuestring) > 32)
    {
        ESP_LOGW(REST_TAG, "WiFi SSID must not exceed 32 bytes");
        return ESP_ERR_INVALID_ARG;
    }

    cJSON *password = cJSON_GetObjectItem(input, "wifi_sta_password");
    if (cJSON_IsString(password) && password->valuestring[0] != '\0' &&
        (strlen(password->valuestring) < 8 || strlen(password->valuestring) > 63))
    {
        ESP_LOGW(REST_TAG, "WiFi password must be 8..63 characters or empty");
        return ESP_ERR_INVALID_ARG;
    }

    return ESP_OK;
}

static esp_err_t um_webserver_configuration_handler(httpd_req_t *req, cJSON *input, cJSON **output)
{
    esp_err_t validation = um_webserver_validate_network_config(input);
    if (validation != ESP_OK)
    {
        return validation;
    }
    // ========== СИСТЕМНЫЕ НАСТРОЙКИ ==========

    bool change_credentials = false;
    cJSON *set_credentials = cJSON_GetObjectItem(input, "set_credentials");
    if (cJSON_IsBool(set_credentials))
    {
        change_credentials = cJSON_IsTrue(set_credentials);
    }

    bool change_token = false;
    cJSON *set_token = cJSON_GetObjectItem(input, "set_token");
    if (cJSON_IsBool(set_token))
    {
        change_token = cJSON_IsTrue(set_token);
    }

    cJSON *title = cJSON_GetObjectItem(input, "title");
    if (cJSON_IsString(title) && strlen(title->valuestring) > 0)
    {
        if (um_helpers_validate_title(title->valuestring) != ESP_OK)
        {
            ESP_LOGW(REST_TAG, "Title rejected: invalid characters or length");
            return ESP_ERR_INVALID_ARG;
        }
        um_nvs_write_str(UM_NVS_KEY_TITLE, title->valuestring);
        ESP_LOGI(REST_TAG, "Title saved: %s", title->valuestring);

        esp_err_t mdns_err = um_mdns_update_title();
        if (mdns_err != ESP_OK && mdns_err != ESP_ERR_INVALID_STATE)
            ESP_LOGW(REST_TAG, "mDNS title update failed: %s", esp_err_to_name(mdns_err));
    }

    if (change_credentials)
    {
        cJSON *username = cJSON_GetObjectItem(input, "username");
        if (cJSON_IsString(username) && strlen(username->valuestring) > 0)
        {
            um_nvs_write_str(UM_NVS_KEY_USERNAME, username->valuestring);
            ESP_LOGI(REST_TAG, "Username saved");
        }
        else
        {
            um_nvs_delete_key(UM_NVS_KEY_USERNAME);
        }

        cJSON *password = cJSON_GetObjectItem(input, "password");
        if (cJSON_IsString(password) && strlen(password->valuestring) > 0)
        {
            um_nvs_write_str(UM_NVS_KEY_PASSWORD, password->valuestring);
            ESP_LOGI(REST_TAG, "Password saved");
        }
        else
        {
            um_nvs_delete_key(UM_NVS_KEY_PASSWORD);
        }
    }

    cJSON *ntp = cJSON_GetObjectItem(input, "ntp");
    if (cJSON_IsString(ntp) && strlen(ntp->valuestring) > 0)
    {
        um_nvs_write_str(UM_NVS_KEY_NTP, ntp->valuestring);
        ESP_LOGI(REST_TAG, "NTP saved: %s", ntp->valuestring);
    }

    cJSON *timezone = cJSON_GetObjectItem(input, "timezone");
    if (cJSON_IsString(timezone) && strlen(timezone->valuestring) > 0)
    {
        um_nvs_write_str(UM_NVS_KEY_TIMEZONE, timezone->valuestring);
        ESP_LOGI(REST_TAG, "Timezone saved: %s", timezone->valuestring);

        esp_err_t tz_err = um_helpers_apply_timezone();
        if (tz_err != ESP_OK)
            ESP_LOGW(REST_TAG, "Failed to apply timezone: %s", esp_err_to_name(tz_err));
    }

    cJSON *socket_port = cJSON_GetObjectItem(input, "socket_port");
    if (cJSON_IsNumber(socket_port) && socket_port->valueint > 0 && socket_port->valueint < 65535)
    {
        um_nvs_write_u16(UM_NVS_KEY_SOCKET_PORT, (uint16_t)socket_port->valueint);
        ESP_LOGI(REST_TAG, "Socket port saved: %d", socket_port->valueint);
    }

    if (change_token)
    {
        cJSON *token = cJSON_GetObjectItem(input, "token");
        if (cJSON_IsString(token) && strlen(token->valuestring) > 10)
        {
            um_nvs_write_str(UM_NVS_KEY_WEBSERVER_TOKEN, token->valuestring);
            um_sockets_set_syslog_token(token->valuestring);
            ESP_LOGI(REST_TAG, "Webserver token saved");
        }
        else
        {
            um_nvs_delete_key(UM_NVS_KEY_WEBSERVER_TOKEN);
            um_sockets_set_syslog_token(NULL);
        }
    }

    // ========== НАСТРОЙКИ СЕТИ ==========

    cJSON *network_mode = cJSON_GetObjectItem(input, "network_mode");
    if (cJSON_IsNumber(network_mode))
    {
        uint8_t mode = (uint8_t)network_mode->valueint;
        if (mode >= 1 && mode <= 3)
        {
            um_nvs_set_network_mode(mode);
            ESP_LOGI(REST_TAG, "Network mode saved: %d", mode);
        }
    }

    // ========== НАСТРОЙКИ WIFI STA ==========

    cJSON *wifi_sta_ssid = cJSON_GetObjectItem(input, "wifi_sta_ssid");
    if (cJSON_IsString(wifi_sta_ssid) && strlen(wifi_sta_ssid->valuestring) > 0)
    {
        um_nvs_set_wifi_sta_ssid(wifi_sta_ssid->valuestring);
        ESP_LOGI(REST_TAG, "WiFi STA SSID saved: %s", wifi_sta_ssid->valuestring);
    }

    cJSON *wifi_sta_password = cJSON_GetObjectItem(input, "wifi_sta_password");
    if (cJSON_IsString(wifi_sta_password))
    {
        um_nvs_set_wifi_sta_password(wifi_sta_password->valuestring);
        ESP_LOGI(REST_TAG, "WiFi STA password saved");
    }

    cJSON *wifi_sta_ip_type = cJSON_GetObjectItem(input, "wifi_sta_ip_type");
    if (cJSON_IsNumber(wifi_sta_ip_type))
    {
        uint8_t type = (uint8_t)wifi_sta_ip_type->valueint;
        if (type >= 1 && type <= 2)
        {
            um_nvs_set_wifi_type(type);
            ESP_LOGI(REST_TAG, "WiFi STA IP type saved: %d", type);
        }
    }

    cJSON *wifi_sta_ip = cJSON_GetObjectItem(input, "wifi_sta_ip");
    if (cJSON_IsString(wifi_sta_ip) && strlen(wifi_sta_ip->valuestring) > 0)
    {
        um_nvs_set_wifi_ip(wifi_sta_ip->valuestring);
        ESP_LOGI(REST_TAG, "WiFi STA IP saved: %s", wifi_sta_ip->valuestring);
    }

    cJSON *wifi_sta_netmask = cJSON_GetObjectItem(input, "wifi_sta_netmask");
    if (cJSON_IsString(wifi_sta_netmask) && strlen(wifi_sta_netmask->valuestring) > 0)
    {
        um_nvs_set_wifi_netmask(wifi_sta_netmask->valuestring);
        ESP_LOGI(REST_TAG, "WiFi STA netmask saved: %s", wifi_sta_netmask->valuestring);
    }

    cJSON *wifi_sta_gateway = cJSON_GetObjectItem(input, "wifi_sta_gateway");
    if (cJSON_IsString(wifi_sta_gateway) && strlen(wifi_sta_gateway->valuestring) > 0)
    {
        um_nvs_set_wifi_gateway(wifi_sta_gateway->valuestring);
        ESP_LOGI(REST_TAG, "WiFi STA gateway saved: %s", wifi_sta_gateway->valuestring);
    }

    cJSON *wifi_sta_dns = cJSON_GetObjectItem(input, "wifi_sta_dns");
    if (cJSON_IsString(wifi_sta_dns) && strlen(wifi_sta_dns->valuestring) > 0)
    {
        um_nvs_set_wifi_dns(wifi_sta_dns->valuestring);
        ESP_LOGI(REST_TAG, "WiFi STA DNS saved: %s", wifi_sta_dns->valuestring);
    }

    // ========== НАСТРОЙКИ WIFI AP ==========
    // SSID точки доступа всегда берётся из hostname устройства, поэтому
    // wifi_ap_ssid/wifi_ap_password не сохраняем: раньше они писались в
    // STA-ключи и молча ломали подключение к внешней сети.
    if (cJSON_GetObjectItem(input, "wifi_ap_ssid") != NULL ||
        cJSON_GetObjectItem(input, "wifi_ap_password") != NULL)
    {
        ESP_LOGW(REST_TAG, "wifi_ap_* ignored: AP SSID is derived from hostname");
    }

    // ========== НАСТРОЙКИ ETHERNET ==========

    cJSON *eth_ip_type = cJSON_GetObjectItem(input, "eth_ip_type");
    if (cJSON_IsNumber(eth_ip_type))
    {
        uint8_t type = (uint8_t)eth_ip_type->valueint;
        if (type >= 1 && type <= 2)
        {
            um_nvs_set_eth_type(type);
            ESP_LOGI(REST_TAG, "Ethernet IP type saved: %d", type);
        }
    }

    cJSON *eth_ip = cJSON_GetObjectItem(input, "eth_ip");
    if (cJSON_IsString(eth_ip) && strlen(eth_ip->valuestring) > 0)
    {
        um_nvs_set_eth_ip(eth_ip->valuestring);
        ESP_LOGI(REST_TAG, "Ethernet IP saved: %s", eth_ip->valuestring);
    }

    cJSON *eth_netmask = cJSON_GetObjectItem(input, "eth_netmask");
    if (cJSON_IsString(eth_netmask) && strlen(eth_netmask->valuestring) > 0)
    {
        um_nvs_set_eth_netmask(eth_netmask->valuestring);
        ESP_LOGI(REST_TAG, "Ethernet netmask saved: %s", eth_netmask->valuestring);
    }

    cJSON *eth_gateway = cJSON_GetObjectItem(input, "eth_gateway");
    if (cJSON_IsString(eth_gateway) && strlen(eth_gateway->valuestring) > 0)
    {
        um_nvs_set_eth_gateway(eth_gateway->valuestring);
        ESP_LOGI(REST_TAG, "Ethernet gateway saved: %s", eth_gateway->valuestring);
    }

    cJSON *eth_dns = cJSON_GetObjectItem(input, "eth_dns");
    if (cJSON_IsString(eth_dns) && strlen(eth_dns->valuestring) > 0)
    {
        um_nvs_set_eth_dns(eth_dns->valuestring);
        ESP_LOGI(REST_TAG, "Ethernet DNS saved: %s", eth_dns->valuestring);
    }

    *output = cJSON_CreateObject();
    cJSON_AddStringToObject(*output, "message", "Configuration saved successfully");
    cJSON_AddBoolToObject(*output, "need_reboot", true); // Флаг, что нужна перезагрузка

    return ESP_OK;
}

/**
 * @brief GET обработчик для получения всех настроек системы
 *
 * Возвращает JSON со всеми настройками
 */
static esp_err_t um_webserver_get_configuration(httpd_req_t *req, cJSON **output)
{
    cJSON *data = cJSON_CreateObject();
    if (!data)
    {
        return ESP_ERR_NO_MEM;
    }

    // ========== СИСТЕМНЫЕ НАСТРОЙКИ ==========

    char *title = NULL;
    if (um_nvs_read_str(UM_NVS_KEY_TITLE, &title) == ESP_OK && title)
    {
        cJSON_AddStringToObject(data, "title", title);
        free(title);
    }
    else
    {
        cJSON_AddNullToObject(data, "title");
    }

    char *username = NULL;
    if (um_nvs_read_str(UM_NVS_KEY_USERNAME, &username) == ESP_OK && username)
    {
        cJSON_AddStringToObject(data, "username", username);
        free(username);
    }
    else
    {
        cJSON_AddNullToObject(data, "username");
    }

    // Пароль не возвращаем для безопасности
    cJSON_AddNullToObject(data, "password");

    char *ntp = NULL;
    if (um_nvs_read_str(UM_NVS_KEY_NTP, &ntp) == ESP_OK && ntp)
    {
        cJSON_AddStringToObject(data, "ntp", ntp);
        free(ntp);
    }
    else
    {
        cJSON_AddNullToObject(data, "ntp");
    }

    char *timezone = NULL;
    if (um_nvs_read_str(UM_NVS_KEY_TIMEZONE, &timezone) == ESP_OK && timezone)
    {
        cJSON_AddStringToObject(data, "timezone", timezone);
        free(timezone);
    }
    else
    {
        cJSON_AddNullToObject(data, "timezone");
    }

    uint16_t socket_port = 0;
    if (um_nvs_read_u16(UM_NVS_KEY_SOCKET_PORT, &socket_port) == ESP_OK && socket_port > 0)
    {
        cJSON_AddNumberToObject(data, "socket_port", socket_port);
    }
    else
    {
        cJSON_AddNullToObject(data, "socket_port");
    }

    char *token = NULL;
    if (um_nvs_read_str(UM_NVS_KEY_WEBSERVER_TOKEN, &token) == ESP_OK && token && strlen(token) > 0)
    {
        cJSON_AddStringToObject(data, "token", token);
        free(token);
    }
    else
    {
        cJSON_AddNullToObject(data, "token");
    }

    // ========== НАСТРОЙКИ СЕТИ ==========

    uint8_t network_mode = 0;
    if (um_nvs_read_i8(UM_NVS_KEY_NETWORK_MODE, (int8_t *)&network_mode) == ESP_OK && network_mode > 0)
    {
        cJSON_AddNumberToObject(data, "network_mode", network_mode);
    }
    else
    {
        cJSON_AddNullToObject(data, "network_mode");
    }

    // ========== НАСТРОЙКИ WIFI STA ==========

    char *wifi_sta_ssid = NULL;
    if (um_nvs_read_str(UM_NVS_KEY_WIFI_STA_SSID, &wifi_sta_ssid) == ESP_OK && wifi_sta_ssid && strlen(wifi_sta_ssid) > 0)
    {
        cJSON_AddStringToObject(data, "wifi_sta_ssid", wifi_sta_ssid);
        free(wifi_sta_ssid);
    }
    else
    {
        cJSON_AddNullToObject(data, "wifi_sta_ssid");
    }

    // Пароль не возвращаем
    cJSON_AddNullToObject(data, "wifi_sta_password");

    uint8_t wifi_sta_ip_type = 0;
    if (um_nvs_read_i8(UM_NVS_KEY_WIFI_TYPE, (int8_t *)&wifi_sta_ip_type) == ESP_OK && wifi_sta_ip_type > 0)
    {
        cJSON_AddNumberToObject(data, "wifi_sta_ip_type", wifi_sta_ip_type);
    }
    else
    {
        cJSON_AddNullToObject(data, "wifi_sta_ip_type");
    }

    char *wifi_sta_ip = NULL;
    if (um_nvs_read_str(UM_NVS_KEY_WIFI_IP, &wifi_sta_ip) == ESP_OK && wifi_sta_ip && strlen(wifi_sta_ip) > 0)
    {
        cJSON_AddStringToObject(data, "wifi_sta_ip", wifi_sta_ip);
        free(wifi_sta_ip);
    }
    else
    {
        cJSON_AddNullToObject(data, "wifi_sta_ip");
    }

    char *wifi_sta_netmask = NULL;
    if (um_nvs_read_str(UM_NVS_KEY_WIFI_NETMASK, &wifi_sta_netmask) == ESP_OK && wifi_sta_netmask && strlen(wifi_sta_netmask) > 0)
    {
        cJSON_AddStringToObject(data, "wifi_sta_netmask", wifi_sta_netmask);
        free(wifi_sta_netmask);
    }
    else
    {
        cJSON_AddNullToObject(data, "wifi_sta_netmask");
    }

    char *wifi_sta_gateway = NULL;
    if (um_nvs_read_str(UM_NVS_KEY_WIFI_GATEWAY, &wifi_sta_gateway) == ESP_OK && wifi_sta_gateway && strlen(wifi_sta_gateway) > 0)
    {
        cJSON_AddStringToObject(data, "wifi_sta_gateway", wifi_sta_gateway);
        free(wifi_sta_gateway);
    }
    else
    {
        cJSON_AddNullToObject(data, "wifi_sta_gateway");
    }

    char *wifi_sta_dns = NULL;
    if (um_nvs_read_str(UM_NVS_KEY_WIFI_DNS, &wifi_sta_dns) == ESP_OK && wifi_sta_dns && strlen(wifi_sta_dns) > 0)
    {
        cJSON_AddStringToObject(data, "wifi_sta_dns", wifi_sta_dns);
        free(wifi_sta_dns);
    }
    else
    {
        cJSON_AddNullToObject(data, "wifi_sta_dns");
    }

    // ========== НАСТРОЙКИ WIFI AP ==========

    // SSID точки доступа совпадает с hostname устройства
    char *hostname = NULL;
    if (um_helpers_get_hostname(&hostname) == ESP_OK && hostname != NULL)
    {
        cJSON_AddStringToObject(data, "wifi_ap_ssid", hostname);
        free(hostname);
    }
    else
    {
        cJSON_AddNullToObject(data, "wifi_ap_ssid");
    }
    cJSON_AddNullToObject(data, "wifi_ap_password"); // Пароль не возвращаем

    // ========== НАСТРОЙКИ ETHERNET ==========

    uint8_t eth_ip_type = 0;
    if (um_nvs_read_i8(UM_NVS_KEY_ETH_TYPE, (int8_t *)&eth_ip_type) == ESP_OK && eth_ip_type > 0)
    {
        cJSON_AddNumberToObject(data, "eth_ip_type", eth_ip_type);
    }
    else
    {
        cJSON_AddNullToObject(data, "eth_ip_type");
    }

    char *eth_ip = NULL;
    if (um_nvs_read_str(UM_NVS_KEY_ETH_IP, &eth_ip) == ESP_OK && eth_ip && strlen(eth_ip) > 0)
    {
        cJSON_AddStringToObject(data, "eth_ip", eth_ip);
        free(eth_ip);
    }
    else
    {
        cJSON_AddNullToObject(data, "eth_ip");
    }

    char *eth_netmask = NULL;
    if (um_nvs_read_str(UM_NVS_KEY_ETH_NETMASK, &eth_netmask) == ESP_OK && eth_netmask && strlen(eth_netmask) > 0)
    {
        cJSON_AddStringToObject(data, "eth_netmask", eth_netmask);
        free(eth_netmask);
    }
    else
    {
        cJSON_AddNullToObject(data, "eth_netmask");
    }

    char *eth_gateway = NULL;
    if (um_nvs_read_str(UM_NVS_KEY_ETH_GATEWAY, &eth_gateway) == ESP_OK && eth_gateway && strlen(eth_gateway) > 0)
    {
        cJSON_AddStringToObject(data, "eth_gateway", eth_gateway);
        free(eth_gateway);
    }
    else
    {
        cJSON_AddNullToObject(data, "eth_gateway");
    }

    char *eth_dns = NULL;
    if (um_nvs_read_str(UM_NVS_KEY_ETH_DNS, &eth_dns) == ESP_OK && eth_dns && strlen(eth_dns) > 0)
    {
        cJSON_AddStringToObject(data, "eth_dns", eth_dns);
        free(eth_dns);
    }
    else
    {
        cJSON_AddNullToObject(data, "eth_dns");
    }

#if UM_FEATURE_ENABLED(WEBHOOKS)
    cJSON_AddBoolToObject(data, "webhook_en", um_webhooks_is_enabled());

    char *webhook_url = um_webhooks_get_url();
    if (webhook_url != NULL)
    {
        cJSON_AddStringToObject(data, "webhook_url", webhook_url);
        free(webhook_url);
    }
    else
    {
        cJSON_AddNullToObject(data, "webhook_url");
    }
#endif

    *output = data;
    return ESP_OK;
}

#if UM_FEATURE_ENABLED(WIFI)
const char *get_auth_mode_name(uint8_t authmode)
{
    switch (authmode)
    {
    case 0:
        return "Open";
    case 1:
        return "WEP";
    case 2:
        return "WPA-PSK";
    case 3:
        return "WPA2-PSK";
    case 4:
        return "WPA/WPA2";
    case 5:
        return "Enterprise";
    case 6:
        return "WPA3-PSK";
    case 7:
        return "WPA2/WPA3";
    case 8:
        return "WAPI";
    default:
        return "Unknown";
    }
}

static esp_err_t um_webserver_get_wifi_networks(httpd_req_t *req, cJSON **output)
{
    cJSON *res = cJSON_CreateArray();

#if UM_FEATURE_ENABLED(WIFI)

    uint16_t ap_count = 0;
    wifi_ap_record_t *aps = um_wifi_scan(&ap_count);

    if (aps && ap_count > 0)
    {

        for (int i = 0; i < ap_count; i++)
        {
            cJSON *net = cJSON_CreateObject();
            cJSON_AddStringToObject(net, "ssid", (const char *)aps[i].ssid);
            cJSON_AddNumberToObject(net, "rssi", aps[i].rssi);
            cJSON_AddNumberToObject(net, "channel", aps[i].primary);
            cJSON_AddNumberToObject(net, "authmode", aps[i].authmode);
            cJSON_AddStringToObject(net, "authmode_name", get_auth_mode_name(aps[i].authmode));

            cJSON_AddItemToArray(res, net);
            ESP_LOGI("SCAN", "  %d. %s | RSSI: %d | Channel: %d | Auth: %d",
                     i + 1,
                     aps[i].ssid,
                     aps[i].rssi,
                     aps[i].primary,
                     aps[i].authmode);
        }

        *output = res;

        free(aps);
    }
    else
    {
        ESP_LOGW("SCAN", "No networks found");
    }

#endif

    return ESP_OK;
}
#endif // UM_FEATURE_ENABLED(WIFI)

/**
 * @brief Проверяет, что образ собран для этого устройства (сравнивается project_name из esp_app_desc_t)
 */
static bool ota_image_is_for_this_device(const uint8_t *buf, size_t len)
{
    const size_t desc_offset = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t);
    if (len < desc_offset + sizeof(esp_app_desc_t))
        return false;

    esp_app_desc_t desc;
    memcpy(&desc, buf + desc_offset, sizeof(desc));
    if (desc.magic_word != ESP_APP_DESC_MAGIC_WORD)
        return false;

    const esp_app_desc_t *self = esp_app_get_description();
    return strncmp(desc.project_name, self->project_name, sizeof(desc.project_name)) == 0;
}

/**
 * @brief POST /api/ota/update - Обновление прошивки по воздуху
 *
 * Принимает бинарный файл прошивки и выполняет OTA обновление
 * НЕ использует um_webserver_base_post_handler, т.к. работает с бинарными данными
 */
static esp_err_t um_webserver_ota_update_handler(httpd_req_t *req, const uint8_t *expected_hash)
{
    esp_err_t err = ESP_OK;
    esp_ota_handle_t ota_handle = 0;
    const esp_partition_t *ota_partition = NULL;
    uint8_t *ota_buffer = NULL;
    size_t total_received = 0;
    int remaining = 0;

    ESP_LOGI(OTA_TAG, "Starting OTA update. Size: %zu bytes", req->content_len);

    // Проверяем размер
    if (req->content_len == 0)
    {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Empty request\"}");
        return ESP_FAIL;
    }

    if (req->content_len > OTA_MAX_FILE_SIZE)
    {
        httpd_resp_set_status(req, "413 Payload Too Large");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"File too large. Max size: 5MB\"}");
        return ESP_FAIL;
    }

    // Выделяем буфер
    ota_buffer = malloc(OTA_BUFFER_SIZE);
    if (!ota_buffer)
    {
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Out of memory\"}");
        return ESP_FAIL;
    }

    // Получаем OTA партицию
    ota_partition = esp_ota_get_next_update_partition(NULL);
    if (!ota_partition)
    {
        ESP_LOGE(OTA_TAG, "Failed to get OTA partition");
        free(ota_buffer);
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"No OTA partition found\"}");
        return ESP_FAIL;
    }

    ESP_LOGI(OTA_TAG, "OTA partition: %s (offset: 0x%x, size: %d)",
             ota_partition->label, ota_partition->address, ota_partition->size);

    // Читаем начало образа и проверяем, что прошивка для этого устройства
    size_t head_size = (req->content_len < OTA_BUFFER_SIZE) ? req->content_len : OTA_BUFFER_SIZE;
    size_t head_read = 0;
    while (head_read < head_size)
    {
        int received = httpd_req_recv(req, (char *)ota_buffer + head_read, head_size - head_read);
        if (received <= 0)
        {
            ESP_LOGE(OTA_TAG, "Receive error while reading image header: %d", received);
            free(ota_buffer);
            httpd_resp_set_status(req, "500 Internal Server Error");
            httpd_resp_set_type(req, "application/json");
            httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Failed to receive data\"}");
            return ESP_FAIL;
        }
        head_read += received;
    }

    if (!ota_image_is_for_this_device(ota_buffer, head_read))
    {
        ESP_LOGE(OTA_TAG, "Firmware image is not for this device");
        free(ota_buffer);
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Firmware is not for this device\"}");
        return ESP_FAIL;
    }

    // SPI-драйвер Ethernet (W5500) выделяет DMA-буферы на каждую транзакцию.
    // При фрагментации этой памяти во время записи OTA возможен сбой, поэтому не начинаем.
    if (heap_caps_get_largest_free_block(MALLOC_CAP_DMA) < OTA_MIN_DMA_BLOCK)
    {
        ESP_LOGE(OTA_TAG, "Not enough DMA-capable memory for OTA");
        free(ota_buffer);
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Not enough memory, try again later\"}");
        return ESP_FAIL;
    }

#if UM_FEATURE_ENABLED(BUZZER)
    um_buzzer_beep_in_task(1, 60, 0);
#endif

    // Начинаем OTA
    err = esp_ota_begin(ota_partition, OTA_SIZE_UNKNOWN, &ota_handle);
    if (err != ESP_OK)
    {
        ESP_LOGE(OTA_TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        free(ota_buffer);
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Failed to start OTA\"}");
        return ESP_FAIL;
    }

    mbedtls_md_context_t md_ctx;
    mbedtls_md_init(&md_ctx);
    const mbedtls_md_info_t *md_info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    bool md_started = false;
    if (expected_hash &&
        mbedtls_md_setup(&md_ctx, md_info, 0) == 0 &&
        mbedtls_md_starts(&md_ctx) == 0)
        md_started = true;

    int last_progress = -1;

    err = esp_ota_write(ota_handle, ota_buffer, head_read);
    if (err != ESP_OK)
    {
        ESP_LOGE(OTA_TAG, "esp_ota_write failed: %s", esp_err_to_name(err));
        esp_ota_abort(ota_handle);
        free(ota_buffer);
        mbedtls_md_free(&md_ctx);
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Failed to write OTA data\"}");
        return ESP_FAIL;
    }
    if (md_started)
        mbedtls_md_update(&md_ctx, ota_buffer, head_read);
    total_received = head_read;

    // Принимаем данные чанками и записываем в OTA
    while (total_received < req->content_len)
    {
        remaining = req->content_len - total_received;
        int recv_size = (remaining < OTA_BUFFER_SIZE) ? remaining : OTA_BUFFER_SIZE;

        int received = httpd_req_recv(req, (char *)ota_buffer, recv_size);
        if (received <= 0)
        {
            if (received == HTTPD_SOCK_ERR_TIMEOUT)
            {
                ESP_LOGW(OTA_TAG, "Receive timeout, aborting...");
            }
            else
            {
                ESP_LOGE(OTA_TAG, "Receive error: %d", received);
            }
            esp_ota_abort(ota_handle);
            free(ota_buffer);
            mbedtls_md_free(&md_ctx);
            httpd_resp_set_status(req, "500 Internal Server Error");
            httpd_resp_set_type(req, "application/json");
            httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Failed to receive data\"}");
            return ESP_FAIL;
        }

        err = esp_ota_write(ota_handle, ota_buffer, received);
        if (err != ESP_OK)
        {
            ESP_LOGE(OTA_TAG, "esp_ota_write failed: %s", esp_err_to_name(err));
            esp_ota_abort(ota_handle);
            free(ota_buffer);
            mbedtls_md_free(&md_ctx);
            httpd_resp_set_status(req, "500 Internal Server Error");
            httpd_resp_set_type(req, "application/json");
            httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Failed to write OTA data\"}");
            return ESP_FAIL;
        }

        if (md_started)
            mbedtls_md_update(&md_ctx, ota_buffer, received);

        total_received += received;

        // Выводим прогресс по окончанию
        if (req->content_len > 0)
        {
            int progress = (total_received * 100) / req->content_len;
            if (progress % 20 == 0 && progress > 0 && progress != last_progress)
            {
                last_progress = progress;
                ESP_LOGI(OTA_TAG, "OTA progress: %d%% (%zu/%zu bytes)",
                         progress, total_received, req->content_len);
            }
        }
    }

    ESP_LOGI(OTA_TAG, "OTA data received: %zu bytes", total_received);

    if (md_started)
    {
        uint8_t computed[32];
        mbedtls_md_finish(&md_ctx, computed);
        if (mbedtls_ct_memcmp(computed, expected_hash, 32) != 0)
        {
            ESP_LOGE(OTA_TAG, "OTA body hash mismatch, aborting");
            esp_ota_abort(ota_handle);
            free(ota_buffer);
            mbedtls_md_free(&md_ctx);
            httpd_resp_set_status(req, "400 Bad Request");
            httpd_resp_set_type(req, "application/json");
            httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Body hash mismatch\"}");
            return ESP_FAIL;
        }
    }

    // Завершаем OTA операцию
    err = esp_ota_end(ota_handle);
    if (err != ESP_OK)
    {
        ESP_LOGE(OTA_TAG, "esp_ota_end failed: %s", esp_err_to_name(err));
        free(ota_buffer);
        mbedtls_md_free(&md_ctx);
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Failed to finalize OTA\"}");
        return ESP_FAIL;
    }

    // Устанавливаем загрузочную партицию
    err = esp_ota_set_boot_partition(ota_partition);
    if (err != ESP_OK)
    {
        ESP_LOGE(OTA_TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(err));
        free(ota_buffer);
        mbedtls_md_free(&md_ctx);
        httpd_resp_set_status(req, "500 Internal Server Error");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Failed to set boot partition\"}");
        return ESP_FAIL;
    }

    free(ota_buffer);
    mbedtls_md_free(&md_ctx);

    // Формируем успешный ответ (в стиле вашего кода)
    httpd_resp_set_status(req, "200 OK");
    httpd_resp_set_type(req, "application/json");

    cJSON *root = cJSON_CreateObject();
    if (root)
    {
        cJSON_AddBoolToObject(root, "success", true);
        cJSON_AddStringToObject(root, "message", "Update successful. Device will reboot in 5 seconds...");
        cJSON_AddNumberToObject(root, "bytes_written", total_received);

        char *response = cJSON_PrintUnformatted(root);
        if (response)
        {
            httpd_resp_sendstr(req, response);
            free(response);
        }
        else
        {
            httpd_resp_sendstr(req, "{\"success\":true,\"message\":\"Update successful\"}");
        }
        cJSON_Delete(root);
    }
    else
    {
        httpd_resp_sendstr(req, "{\"success\":true,\"message\":\"Update successful\"}");
    }

    ESP_LOGI(OTA_TAG, "OTA update successful! Rebooting in 5 seconds...");
#if UM_FEATURE_ENABLED(BUZZER)
    um_buzzer_beep_in_task(2, 60, 60);
#endif

    // Перезагрузка (используем вашу существующую функцию um_restart)
    xTaskCreatePinnedToCore(um_restart, "ota_restart", UM_RESTART_TASK_STACK, NULL, 2, NULL, 0);

    return ESP_OK;
}

/**
 * @brief Обертка для OTA обработчика с проверкой авторизации
 */
static esp_err_t ota_handler_wrapper(httpd_req_t *req)
{
    const uint8_t *expected_hash = NULL;
    uint8_t hash_buf[32];

    // Проверяем авторизацию: Bearer-токен либо admin-HMAC (с хэшем тела)
    if (!check_auth(req))
    {
        bool authorized = false;
#if UM_FEATURE_ENABLED(TRUST)
        um_auth_ctx_t actx = {.kind = UM_AUTH_NONE};
        if (um_trust_verify_stream(req, &actx, hash_buf) == ESP_OK &&
            actx.kind == UM_AUTH_LOCAL)
        {
            expected_hash = hash_buf;
            authorized = true;
        }
#else
        (void)hash_buf;
#endif
        if (!authorized)
        {
            httpd_resp_set_status(req, "401 Unauthorized");
            httpd_resp_set_type(req, "application/json");
            httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Unauthorized\"}");
            return ESP_FAIL;
        }
    }

    // Вызываем OTA обработчик
    s_ota_in_progress = true;
    esp_err_t ota_err = um_webserver_ota_update_handler(req, expected_hash);
    s_ota_in_progress = false;
    return ota_err;
}

/**
 * @brief Обработчик для статических файлов
 */
static esp_err_t um_webserver_static_handler(httpd_req_t *req)
{
    ESP_LOGD(REST_TAG, "Statix file query: %s", req->uri);

    // Возвращаем тестовую HTML страницу
    httpd_resp_set_type(req, "text/html");
    httpd_resp_sendstr(req, TEST_HTML);

    return ESP_OK;
}

esp_err_t um_webserver_mark_ota(void)
{
    return esp_ota_mark_app_valid_cancel_rollback();
}

/**
 * @brief Инициализация веб-сервера
 */
esp_err_t um_webserver_start(void)
{
    if (server)
    {
        return ESP_OK;
    }

    ESP_LOGI(WEBSERVER_TAG, "Starting web-server");

    // Чистим возможные остатки после неудачного предыдущего старта
    um_webserver_free_uri_ctxs();
    free(s_rest_context);
    s_rest_context = NULL;

    // Конфигурация сервера
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();

    char *base_path = "/";

    REST_CHECK(base_path, "wrong base path", err);
    s_rest_context = calloc(1, sizeof(*s_rest_context));
    REST_CHECK(s_rest_context, "No memory for rest context", err);
    strlcpy(s_rest_context->base_path, base_path, sizeof(s_rest_context->base_path));

    config.uri_match_fn = httpd_uri_match_wildcard;
    /* 31 статическая регистрация + TRUST/proxy + wildcard-слоты.
     * 20+10 уже не хватало: httpd молча пропускал последние хендлеры. */
    config.max_uri_handlers = 64;
    ESP_LOGI(REST_TAG, "HTTP max_uri_handlers=%d", config.max_uri_handlers);
    config.stack_size = 8192;
    config.max_open_sockets = CONFIG_LWIP_MAX_SOCKETS - 3; // Максимум открытых сокетов (по умолчанию CONFIG_LWIP_MAX_SOCKETS)
    config.lru_purge_enable = true;                        // Включить LRU очистку старых соединений
    config.recv_wait_timeout = 5;                          // Таймаут приема (сек)
    config.send_wait_timeout = 5;                          // Таймаут отправки (сек)
    config.keep_alive_enable = false;                      // Отключить Keep-Alive (освобождает сокеты)

    // Запуск сервера
    esp_err_t ret = httpd_start(&server, &config);
    REST_CHECK(ret == ESP_OK, "Start server failed", err_start);
    if (ret != ESP_OK)
    {
        ESP_LOGE(WEBSERVER_TAG, "Web-server start error: %s", esp_err_to_name(ret));
        return ret;
    }

    um_webserver_register_get("/api/systeminfo", get_systeminfo);
    um_webserver_register_get("/api/diagnostics/tasks", get_task_watermarks);
    um_webserver_register_get("/api/conf", get_config_data);
    um_webserver_register_get("/api/reboot", um_webserver_reboot_handler);
    um_webserver_register_post("/api/switch", um_webserver_on_off_handler);
    um_webserver_register_post("/api/beep", um_webserver_beep_handler);
#if UM_FEATURE_ENABLED(OPENTHERM)
    um_webserver_register_post("/api/opentherm/reset", um_webserver_opentherm_reset_handler);
#endif
    um_webserver_register_post("/api/settings", um_webserver_save_settings_handler);
#if UM_FEATURE_ENABLED(WEBHOOKS)
    um_webserver_register_post("/api/webhooks/test", um_webserver_post_webhooks_test);
#endif
    um_webserver_register_post("/api/state", um_webserver_state_handler);
    um_webserver_register_post("/api/configuration", um_webserver_configuration_handler);
    um_webserver_register_get("/api/configuration", um_webserver_get_configuration);
#if UM_FEATURE_ENABLED(LOG)
    httpd_uri_t log_uri = {
        .uri = "/api/log",
        .method = HTTP_GET,
        .handler = um_webserver_log_handler,
        .user_ctx = NULL};
    httpd_register_uri_handler(server, &log_uri);
    um_webserver_register_delete("/api/log", um_webserver_delete_log);
#endif
#if UM_FEATURE_ENABLED(WIFI)
    um_webserver_register_get("/api/wifi/scan", um_webserver_get_wifi_networks);
#endif
    um_webserver_register_post("/api/rf/scan", um_webserver_get_rf433_scan);

    um_webserver_register_get("/api/automations", um_webserver_get_automations);
    um_webserver_register_post("/api/automations", um_webserver_post_automations);
    um_webserver_register_post("/api/automations/*", um_webserver_post_automations_active);
    um_webserver_register_put("/api/automations/*", um_webserver_put_automations);
    um_webserver_register_delete("/api/automations/*", um_webserver_delete_automations);

    um_webserver_register_get("/api/cron", um_webserver_get_cron);
    um_webserver_register_put("/api/cron", um_webserver_put_cron);

    um_webserver_register_get("/api/consts", um_webserver_get_consts);
    um_webserver_register_post("/api/consts", um_webserver_post_consts);
    um_webserver_register_get("/api/consts/*", um_webserver_get_const);
    um_webserver_register_put("/api/consts/*", um_webserver_put_consts);
    um_webserver_register_delete("/api/consts/*", um_webserver_delete_consts);

#if UM_FEATURE_ENABLED(DASHBOARD)
    um_webserver_register_get("/api/dashboard", um_webserver_get_dashboard);
    um_webserver_register_get("/api/dashboard/state", um_webserver_get_dashboard_state);
    um_webserver_register_post("/api/dashboard/pages", um_webserver_post_dashboard_page);
    um_webserver_register_put("/api/dashboard/pages/*", um_webserver_put_dashboard_page);
    um_webserver_register_delete("/api/dashboard/pages/*", um_webserver_delete_dashboard_page);
    um_webserver_register_put("/api/dashboard/order", um_webserver_put_dashboard_order);
    um_webserver_register_post("/api/dashboard/set", um_webserver_post_dashboard_set);
    um_webserver_register_post("/api/dashboard/reset", um_webserver_post_dashboard_reset);
#endif

#if UM_FEATURE_ENABLED(TRUST)
    um_webserver_register_get("/api/trust/pairs", um_trust_ws_pairs_list);
    um_webserver_register_post("/api/trust/pair/generate", um_trust_ws_pair_generate);
    um_webserver_register_post("/api/trust/pair/consume", um_trust_ws_pair_consume);
    um_webserver_register_post("/api/trust/confirm", um_trust_ws_pair_confirm);
    um_webserver_register_delete("/api/trust/peer", um_trust_ws_peer_delete);
    um_webserver_register_put("/api/trust/peer", um_trust_ws_peer_update);
    um_webserver_register_post("/api/trust/peer/state", um_trust_ws_peer_state);
    um_webserver_register_post("/api/trust/peer/switch", um_trust_ws_peer_switch);
    um_webserver_register_post("/api/trust/peer/opentherm", um_trust_ws_peer_opentherm);
    um_webserver_register_post("/api/trust/peer/rf/scan", um_trust_ws_peer_rf_scan);
#endif

    httpd_uri_t ota_uri = {
        .uri = "/api/ota/update",
        .method = HTTP_POST,
        .handler = ota_handler_wrapper,
        .user_ctx = NULL};
    httpd_register_uri_handler(server, &ota_uri);

    /* Внимание: catch-all GET-шаблон с маской регистрируется отдельно, через
     * um_webserver_register_static_fallback(), самым последним — иначе он
     * перехватывает GET-хендлеры, зарегистрированные позже него. */

    ESP_LOGI(WEBSERVER_TAG, "Web-server started successfully");

    return ESP_OK;
err_start:
    server = NULL;
    free(s_rest_context);
    s_rest_context = NULL;
    um_webserver_free_uri_ctxs();
err:
    return ESP_FAIL;
}

esp_err_t um_webserver_register_static_fallback(void)
{
    if (!server || !s_rest_context)
        return ESP_ERR_INVALID_ARG;

    // Обработчик для корневого пути (статический HTML)
    httpd_uri_t root_uri = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = um_webserver_static_handler,
        .user_ctx = s_rest_context};
    esp_err_t err = httpd_register_uri_handler(server, &root_uri);
    if (err != ESP_OK && err != ESP_ERR_HTTPD_HANDLER_EXISTS)
        return err;

    // Catch-all для SPA. Регистрируется последним: в esp_http_server
    // побеждает первый подходящий хендлер, поэтому точные API-маршруты
    // должны быть зарегистрированы до него.
    httpd_uri_t index_uri = {
        .uri = "/*",
        .method = HTTP_GET,
        .handler = um_webserver_static_handler,
        .user_ctx = s_rest_context};
    err = httpd_register_uri_handler(server, &index_uri);
    if (err != ESP_OK && err != ESP_ERR_HTTPD_HANDLER_EXISTS)
        return err;

    return ESP_OK;
}

/**
 * @brief Остановка веб-сервера
 */
esp_err_t um_webserver_stop(void)
{
    if (server)
    {
        ESP_LOGI(WEBSERVER_TAG, "Stopping web-server");
        httpd_stop(server);
        server = NULL;
    }

    // IDF не освобождает user_ctx хендлеров — делаем это сами
    free(s_rest_context);
    s_rest_context = NULL;
    um_webserver_free_uri_ctxs();

    return ESP_OK;
}

#else // UM_FEATURE_ENABLED(WEBSERVER)

// Заглушки, если фича отключена
esp_err_t um_webserver_start(void) { return ESP_OK; }
esp_err_t um_webserver_stop(void) { return ESP_OK; }

#endif // UM_FEATURE_ENABLED(WEBSERVER)