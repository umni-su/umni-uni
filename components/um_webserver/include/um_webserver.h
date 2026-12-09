// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

#pragma once
#include <fcntl.h>  // для open() и O_RDONLY
#include <unistd.h> // для read(), close()
#include "esp_err.h"
#include "base_config.h"
#include "esp_http_server.h"
#include "cJSON.h"

#define REST_CHECK(a, str, goto_tag, ...)                                              \
    do                                                                                 \
    {                                                                                  \
        if (!(a))                                                                      \
        {                                                                              \
            ESP_LOGE(REST_TAG, "%s(%d): " str, __FUNCTION__, __LINE__, ##__VA_ARGS__); \
            goto goto_tag;                                                             \
        }                                                                              \
    } while (0)

#define FILE_PATH_MAX 0

#define CHECK_FILE_EXTENSION(filename, ext) (strcasecmp(&filename[strlen(filename) - strlen(ext)], ext) == 0)

#ifdef __cplusplus
extern "C"
{
#endif

#if UM_FEATURE_ENABLED(WEBSERVER)

    esp_err_t um_webserver_base_get_handler(
        httpd_req_t *req,
        esp_err_t (*get_data)(httpd_req_t *, cJSON **));

    esp_err_t um_webserver_base_post_handler(
        httpd_req_t *req,
        esp_err_t (*process_data)(httpd_req_t *, cJSON *input, cJSON **output));

    esp_err_t um_webserver_register_get(const char *uri, esp_err_t (*handler)(httpd_req_t *, cJSON **));

    /**
     * @brief Зарегистрировать POST endpoint
     * @param uri URI endpoint (например "/api/data")
     * @param handler функция обработки (req, input_json, output_json)
     * @return esp_err_t
     */
    esp_err_t um_webserver_register_post(const char *uri,
                                         esp_err_t (*process_func)(httpd_req_t *, cJSON *, cJSON **));

    /**
     * @brief Зарегистрировать произвольный (raw) HTTP-обработчик без cJSON.
     *
     * Предназначено для потоковых операций: скачивание/загрузка файлов,
     * передача бинарных данных. В отличие от register_get/post/put/delete,
     * обработчик сам формирует заголовки и тело ответа.
     *
     * Авторизация: только локальный администратор (Bearer-токен, `?token=`
     * или режим конфигурации в `um_webserver`). Peer-запросы по HMAC
     * (`um_trust_verify_*`) к таким endpoint'ам не допускаются.
     *
     * @param uri     URI endpoint (например "/api/storage/file")
     * @param method  HTTP_GET / HTTP_POST / HTTP_PUT / HTTP_DELETE
     * @param handler обработчик, полностью формирующий ответ
     * @return esp_err_t
     */
    esp_err_t um_webserver_register_raw(const char *uri, httpd_method_t method,
                                        esp_err_t (*handler)(httpd_req_t *req));

    /**
     * @brief Зарегистрировать статические обработчики `/` и `GET *`.
     *
     * Должно вызываться **последним**, после регистрации всех REST-хендлеров:
     * catch-all GET-шаблон матчится раньше хендлеров, зарегистрированных позже
     * него (в esp_http_server порядок регистрации = приоритет).
     *
     * @return esp_err_t
     */
    esp_err_t um_webserver_register_static_fallback(void);

    /**
     * @brief Инициализация и запуск веб-сервера
     *
     * @return esp_err_t
     */
    esp_err_t um_webserver_start(void);

    /**
     * @brief Остановка веб-сервера
     *
     * @return esp_err_t
     */
    esp_err_t um_webserver_stop(void);

    esp_err_t um_webserver_mark_ota(void);

    bool um_webserver_is_ota_in_progress(void);

#endif // UM_FEATURE_ENABLED(WEBSERVER)

#ifdef __cplusplus
}
#endif