// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

#ifndef UM_WEBHOOKS_H
#define UM_WEBHOOKS_H

#include "base_config.h"
#include <stdbool.h>
#include "esp_err.h"

#if UM_FEATURE_ENABLED(WEBHOOKS)

#include "cJSON.h"

#ifdef __cplusplus
extern "C"
{
#endif

    /**
     * @brief Запустить фоновую задачу отправки вебхуков
     *
     * Создаёт очередь и задачу-воркер. Вызывается лениво при первом
     * включённом событии; безопасно вызывать повторно.
     *
     * @return esp_err_t ESP_OK при успехе
     */
    esp_err_t um_webhooks_init(void);

    /**
     * @brief Подготовить только мьютекс ленивой инициализации.
     *
     * Вызывается из app_main до создания задач. Очередь и воркер при этом
     * не создаются: они появятся при первом включённом событии.
     */
    esp_err_t um_webhooks_preinit(void);

    /**
     * @brief Проверить, включены ли вебхуки
     *
     * @return true - вебхуки включены, false - выключены или ошибка
     */
    bool um_webhooks_is_enabled(void);

    /**
     * @brief Получить URL вебхука
     *
     * @return char* URL вебхука (нужно освободить через free()), или NULL если не задан
     */
    char *um_webhooks_get_url(void);

    /**
     * @brief Проверить корректность URL вебхука
     *
     * Допускаются только http:// и https:// с непустым хостом, без пробелов.
     *
     * @param url URL для проверки
     * @return true - URL корректен
     */
    bool um_webhooks_validate_url(const char *url);

    /**
     * @brief Отправить POST запрос с JSON строкой
     *
     * Неблокирующий вызов: строка копируется в очередь и отправляется
     * фоновой задачей. Если вебхуки выключены — сразу ESP_OK.
     *
     * @param json_string JSON строка для отправки (может быть NULL)
     * @return esp_err_t ESP_OK при постановке в очередь, иначе ошибка
     */
    esp_err_t um_webhooks_post_string(const char *json_string);

    /**
     * @brief Отправить POST запрос с cJSON объектом
     *
     * @param json cJSON объект для отправки (может быть NULL)
     * @return esp_err_t ESP_OK при постановке в очередь, иначе ошибка
     */
    esp_err_t um_webhooks_post_json(cJSON *json);

    /**
     * @brief Отправить GET запрос (параметры в URL)
     *
     * @param query_string строка запроса (например "?param1=value1&param2=value2")
     * @return esp_err_t ESP_OK при успехе, иначе ошибка
     */
    esp_err_t um_webhooks_get(const char *query_string);

    /**
     * @brief Отправить GET запрос (параметры в URL)
     *
     * @param query_string строка запроса (например "?param1=value1&param2=value2")
     * @param timeout_ms таймаут в миллисекундах (0 - использовать умолчание)
     * @return esp_err_t ESP_OK при успехе, иначе ошибка
     */
    esp_err_t um_webhooks_get_timeout(const char *query_string, int timeout_ms);

    /**
     * @brief Отправить POST запрос с JSON строкой (с таймаутом)
     *
     * @param json_string JSON строка для отправки
     * @param timeout_ms таймаут в миллисекундах (0 - использовать умолчание)
     * @return esp_err_t ESP_OK при постановке в очередь, иначе ошибка
     */
    esp_err_t um_webhooks_post_string_timeout(const char *json_string, int timeout_ms);

    /**
     * @brief Отправить POST запрос с cJSON объектом (с таймаутом)
     *
     * @param json cJSON объект для отправки
     * @param timeout_ms таймаут в миллисекундах (0 - использовать умолчание)
     * @return esp_err_t ESP_OK при постановке в очередь, иначе ошибка
     */
    esp_err_t um_webhooks_post_json_timeout(cJSON *json, int timeout_ms);

    /**
     * @brief Синхронно отправить POST с JSON строкой
     *
     * Используется для проверки настроек (тестовая отправка). Блокирует
     * вызывающую задачу до ответа или таймаута.
     *
     * @param json_string JSON строка для отправки
     * @param timeout_ms таймаут в миллисекундах (0 - использовать умолчание)
     * @return esp_err_t ESP_OK только при HTTP 2xx
     */
    esp_err_t um_webhooks_send_sync(const char *json_string, int timeout_ms);

#ifdef __cplusplus
}
#endif

#endif

#endif
