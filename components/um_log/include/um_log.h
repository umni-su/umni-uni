// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

/**
 * @file um_log.h
 * @brief Ограниченный журнал событий UMNI на базе ESP_LOG и SPIFFS
 *
 * Компонент перехватывает стандартный вывод ESP-IDF через
 * esp_log_set_vprintf(), поэтому все обычные ESP_LOGI/W/E автоматически
 * попадают в журнал. Оригинальный vprintf продолжает работать, UART-лог не меняется.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"
#include "esp_log.h"
#include "cJSON.h"
#include "base_config.h"

#ifdef __cplusplus
extern "C"
{
#endif

#if UM_FEATURE_ENABLED(LOG)
#define UM_LOG_LINE_MAX CONFIG_UM_CFG_LOG_LINE_MAX
#define UM_LOG_SLOTS    CONFIG_UM_CFG_LOG_RAM_SLOTS
#else
#define UM_LOG_LINE_MAX 96
#define UM_LOG_SLOTS    64
#endif

/**
 * @brief Инициализировать журнал и установить перехватчик ESP_LOG
 *
 * Должно вызываться после монтирования SPIFFS (um_storage_init).
 * При выключенной фиче UM_FEATURE_LOG функция ничего не делает и возвращает ESP_OK.
 */
esp_err_t um_log_init(void);

/**
 * @brief Получить последние записи в формате JSON для REST
 *
 * @param limit     максимум записей (0 или > UM_LOG_SLOTS => UM_LOG_SLOTS)
 * @param min_level минимальный уровень: ESP_LOG_ERROR / WARN / INFO
 * @return cJSON*   корневой объект, нужно освободить через cJSON_Delete()
 */
cJSON *um_log_to_json(uint16_t limit, esp_log_level_t min_level);

/**
 * @brief Колбэк для потоковой отдачи журнала.
 *
 * @param ctx  пользовательский контекст
 * @param data указатель на данные
 * @param len  длина данных
 * @return ESP_OK при успехе, иначе ошибку
 */
typedef esp_err_t (*um_log_emit_cb_t)(void *ctx, const char *data, size_t len);

/**
 * @brief Потоково отдать журнал в формате JSON.
 *
 * Не строит дерево cJSON на весь ответ: каждая запись сериализуется
 * отдельно и сразу отдаётся через emit. Подходит для HTTP chunked response.
 *
 * @param limit     максимум записей (0 или > UM_LOG_SLOTS => UM_LOG_SLOTS)
 * @param min_level минимальный уровень: ESP_LOG_ERROR / WARN / INFO
 * @param emit      колбэк отправки куска данных
 * @param ctx       контекст колбэка
 * @return ESP_OK при успехе
 */
esp_err_t um_log_stream_json(uint16_t limit, esp_log_level_t min_level,
                             um_log_emit_cb_t emit, void *ctx);

/**
 * @brief Очистить кольцо и оба файла журнала
 */
esp_err_t um_log_clear(void);

/**
 * @brief Синхронно сбросить накопленные записи на диск
 *
 * Используется только в фатальных путях и в shutdown-обработчике перед
 * esp_restart(). Обычный путь — асинхронная задача writer.
 */
void um_log_flush_sync(void);

/**
 * @brief Подготовить журнал к esp_restart(): остановить приём строк,
 * синхронно сбросить накопленное и больше не писать на диск.
 */
void um_log_shutdown(void);

/**
 * @brief Счётчики журнала
 *
 * @param total        всего принято записей с момента старта
 * @param dropped      потеряно из-за переполнения кольца
 * @param write_errors ошибок записи в SPIFFS
 */
void um_log_stats(uint32_t *total, uint32_t *dropped, uint32_t *write_errors);

/**
 * @brief Количество успешных сбросов журнала на диск с момента старта
 */
uint32_t um_log_get_flushes(void);

#ifdef __cplusplus
}
#endif
