// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

/**
 * @file um_consts.h
 * @brief Именованные константы устройства (уставки, режимы, флаги).
 *
 * Константы — локальная сущность: хранятся в /spiffs/consts.json, меняются
 * только пользователем через REST API, используются в um_automations и
 * um_cron как значения/пороги. В сеть (peer, webhooks) не транслируются.
 */

#ifndef UM_CONSTS_H
#define UM_CONSTS_H

#include <stdbool.h>
#include <stddef.h>
#include "esp_err.h"
#include "cJSON.h"
#include "sdkconfig.h"

#ifndef CONFIG_UM_CFG_CONSTS_MAX
#define CONFIG_UM_CFG_CONSTS_MAX 20
#endif

#ifdef __cplusplus
extern "C"
{
#endif

#define UM_CONSTS_MAX CONFIG_UM_CFG_CONSTS_MAX
#define UM_CONSTS_NAME_MAX 24 // включая завершающий ноль
#define UM_CONSTS_DESC_MAX 48 // включая завершающий ноль
#define UM_CONSTS_UNIT_MAX 8  // включая завершающий ноль

    typedef enum
    {
        UM_CONST_TYPE_NUMBER = 0,
        UM_CONST_TYPE_BOOL = 1,
    } um_const_type_t;

    typedef struct
    {
        char name[UM_CONSTS_NAME_MAX];
        char description[UM_CONSTS_DESC_MAX];
        char unit[UM_CONSTS_UNIT_MAX];
        um_const_type_t type;
        double value;
        double default_value;
        double min;
        double max;
        double step;
        bool has_min;
        bool has_max;
        bool has_step;
    } um_const_t;

    /**
     * @brief Инициализация: загрузка /spiffs/consts.json, создание мьютекса.
     *        Должна вызываться до um_automations_init().
     */
    esp_err_t um_consts_init(void);

    /**
     * @brief Перечитать константы из файла.
     */
    esp_err_t um_consts_reload(void);

    /**
     * @brief Принудительно сохранить текущий набор констант в файл.
     */
    esp_err_t um_consts_save(void);

    /** @brief Есть ли константа с таким именем. */
    bool um_consts_exists(const char *name);

    /** @brief Скопировать константу по имени. */
    esp_err_t um_consts_get(const char *name, um_const_t *out);

    /** @brief Получить числовое значение (bool отдаётся как 0/1). */
    esp_err_t um_consts_get_value(const char *name, double *out);

    /** @brief Получить bool-значение (ошибка, если тип не bool). */
    esp_err_t um_consts_get_bool(const char *name, bool *out);

    /**
     * @brief Установить значение. Проверяет тип, диапазон, сохраняет файл
     *        и публикует UMNI_EVENT_CONST_CHANGED.
     */
    esp_err_t um_consts_set_value(const char *name, double value);

    /** @brief Установить значение bool-константы. */
    esp_err_t um_consts_set_bool(const char *name, bool value);

    /**
     * @brief Пакетно установить значения констант.
     *
     * Проверяет все элементы до применения, пишет файл один раз и публикует
     * UMNI_EVENT_CONST_CHANGED по каждой изменившейся константе. При ошибке
     * не применяет изменения частично.
     */
    typedef struct
    {
        const char *name;
        double value;
    } um_const_set_t;

    esp_err_t um_consts_set_values(const um_const_set_t *items, size_t count);

    /** @brief Сбросить значение в default. */
    esp_err_t um_consts_reset(const char *name);

    /** @brief Количество констант. */
    size_t um_consts_count(void);

    /** @brief Получить константу по индексу (для перебора). */
    esp_err_t um_consts_get_by_index(size_t index, um_const_t *out);

    /** @brief JSON-массив всех констант (освободить free()). */
    char *um_consts_get_json(void);

    /** @brief JSON-объект одной константы (освободить cJSON_Delete()). */
    cJSON *um_consts_to_json(const um_const_t *c);

    /**
     * @brief Добавить константу из JSON-объекта.
     *        Обязательно поле "name"; "type" — "number"|"bool" (по умолчанию number).
     */
    esp_err_t um_consts_add(cJSON *item);

    /**
     * @brief Обновить существующую константу из JSON-объекта.
     *        Можно передавать только "value" либо только метаданные.
     *        Переименование и смена типа запрещены.
     */
    esp_err_t um_consts_update(const char *name, cJSON *item);

    /** @brief Удалить константу по имени. */
    esp_err_t um_consts_remove(const char *name);

#ifdef __cplusplus
}
#endif

#endif // UM_CONSTS_H
