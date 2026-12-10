// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

/**
 * @file um_dashboard.h
 * @brief Пользовательский дашборд: до 4 страниц с карточками-виджетами.
 *
 * Компонент хранит только layout (страницы, карточки, размеры, иконки) в
 * /spiffs/dashboard.json. Значения виджетов не хранятся: они резолвятся на
 * лету из um_consts и um_opentherm в um_dashboard_state_json().
 *
 * Источник карточки задаётся строкой src:
 *   - "const:<NAME>"  — именованная константа (уставка, флаг);
 *   - "ot:<field>"    — поле состояния OpenTherm (ch_sp, ch_en, flame_on …).
 *
 * Схема намеренно версионирована (version=1), чтобы позже можно было
 * добавить миграции без ломки развёрнутых устройств.
 */

#ifndef UM_DASHBOARD_H
#define UM_DASHBOARD_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "cJSON.h"
#include "sdkconfig.h"

#ifndef CONFIG_UM_CFG_DASHBOARD_PAGES_MAX
#define CONFIG_UM_CFG_DASHBOARD_PAGES_MAX 4
#endif
#ifndef CONFIG_UM_CFG_DASHBOARD_CARDS_MAX
#define CONFIG_UM_CFG_DASHBOARD_CARDS_MAX 12
#endif

#ifdef __cplusplus
extern "C"
{
#endif

#define UM_DASHBOARD_PAGES_MAX CONFIG_UM_CFG_DASHBOARD_PAGES_MAX
#define UM_DASHBOARD_CARDS_MAX CONFIG_UM_CFG_DASHBOARD_CARDS_MAX
#define UM_DASHBOARD_TITLE_MAX 48 // байт UTF-8, включая завершающий ноль
#define UM_DASHBOARD_ICON_MAX 24  // байт, включая завершающий ноль
#define UM_DASHBOARD_SRC_MAX 32   // "ot:boiler_temperature" / "const:<23>"
#define UM_DASHBOARD_ITEMS_MAX 8  // элементов в одном POST /api/dashboard/set
#define UM_DASHBOARD_VERSION 1

    /** Инициализация: загрузка /spiffs/dashboard.json, создание мьютекса. */
    esp_err_t um_dashboard_init(void);

    /** Layout целиком: {"version":1,"pages":[...]}. Освободить free(). */
    char *um_dashboard_get_json(void);

    /** Значения всех src из layout: {"version":1,"ts":...,"items":{…}}. */
    char *um_dashboard_state_json(void);

    /**
     * @brief Создать страницу. id назначает сервер (1..255).
     * @param page JSON-объект страницы без id (title/icon/cards)
     * @param out_id назначенный id
     */
    esp_err_t um_dashboard_page_add(cJSON *page, uint8_t *out_id);

    /** Заменить страницу целиком. */
    esp_err_t um_dashboard_page_put(uint8_t id, cJSON *page);

    /** Удалить страницу. */
    esp_err_t um_dashboard_page_delete(uint8_t id);

    /** Задать порядок страниц: JSON-массив id (перестановка всех страниц). */
    esp_err_t um_dashboard_set_order(cJSON *ids);

    /**
     * @brief Установить значения виджетов.
     *
     * @param items JSON-массив [{"src":"const:X","value":1}, …]
     * @param result JSON-объект {"items":{src:{ok,error?}}} (освободить cJSON_Delete)
     * @return ESP_OK, если запрос корректен (ошибки по элементам — в result)
     */
    esp_err_t um_dashboard_set_items(cJSON *items, cJSON **result);

    /** Удалить все страницы (файл сохраняется пустым). */
    esp_err_t um_dashboard_reset(void);

#ifdef __cplusplus
}
#endif

#endif // UM_DASHBOARD_H
