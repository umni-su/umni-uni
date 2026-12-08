// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

#ifndef UM_CRON_H
#define UM_CRON_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "cJSON.h"

#ifdef __cplusplus
extern "C"
{
#endif

#define UM_CRON_MAX_RULES 16   // Максимум правил расписания
#define UM_CRON_MAX_ACTIONS 8  // Максимум действий в одном правиле
#define UM_CRON_NAME_MAX 24    // Максимальная длина имени правила
#define UM_CRON_EXPR_MAX 32    // Максимальная длина cron-выражения

    /**
     * @brief Инициализация планировщика.
     *        Загружает правила из /spiffs/cron.json и создаёт фоновую задачу,
     *        которая ждёт подтверждённой синхронизации времени по NTP.
     * @return ESP_OK или код ошибки
     */
    esp_err_t um_cron_init(void);

    /**
     * @brief Перечитать правила из файла
     */
    esp_err_t um_cron_reload(void);

    /**
     * @brief Сохранить текущие правила в файл
     */
    esp_err_t um_cron_save(void);

    /**
     * @brief Заменить весь конфиг массивом правил из JSON
     * @param root JSON-массив правил
     * @return ESP_OK или код ошибки
     */
    esp_err_t um_cron_set_config(cJSON *root);

    /**
     * @brief Получить JSON со всеми правилами (для API)
     * @return Строка JSON, нужно освободить free()
     */
    char *um_cron_get_config_json(void);

    /**
     * @brief Ссылается ли расписание на константу (для защиты удаления).
     */
    bool um_cron_has_const_ref(const char *name);

#ifdef __cplusplus
}
#endif

#endif // UM_CRON_H
