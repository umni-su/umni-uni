// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

#ifndef UM_AUTOMATIONS_H
#define UM_AUTOMATIONS_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "cJSON.h"

#ifdef __cplusplus
extern "C"
{
#endif

#define UM_AUTOMATIONS_MAX_RULES 20   // Максимум правил
#define UM_AUTOMATIONS_MAX_ACTIONS 5  // Максимум действий на правило
#define UM_AUTOMATIONS_MAX_TERMS 4    // Максимум условий в if.rules
#define UM_AUTOMATIONS_MAX_PEERS 8    // Peer-ов, используемых в автоматизациях
#define UM_AUTOMATIONS_PEER_ID_MAX 32 // Длина ID устройства

    typedef enum
    {
        UM_AUTO_OP_EQUAL,
        UM_AUTO_OP_GREATER,
        UM_AUTO_OP_LESS,
        UM_AUTO_OP_GREATER_EQUAL,
        UM_AUTO_OP_LESS_EQUAL
    } um_automation_op_t;

    /**
     * Одно условие. peer_idx == 0 означает локальное устройство,
     * иначе — индекс в таблице peer-ов автоматизаций.
     */
    typedef struct
    {
        uint8_t peer_idx;
        uint32_t cap;     // UM_CAP_*
        char subtype[32]; // serial onewire, "ch"/"dhw" и т.д.
        um_automation_op_t op;
        double value;      // Пороговое значение
        double hysteresis; // Гистерезис, 0 = выключен
        /* Необязательные границы правдоподобного значения.
         * NAN — граница не задана, проверка не выполняется. */
        double min_value;
        double max_value;
    } um_automation_term_t;

    /** Условие правила: тип any (ИЛИ) или all (И), список условий в if.rules. */
    typedef struct
    {
        bool use_or; // true = any, false = all
        uint8_t term_count;
        um_automation_term_t terms[UM_AUTOMATIONS_MAX_TERMS];
    } um_automation_condition_t;

    /** Действие в then/else. peer_idx == 0 — локальное устройство. */
    typedef struct
    {
        uint32_t cap;     // UM_CAP_*
        char subtype[8];  // "ch" / "dhw" для opentherm
        uint8_t action;   // 0 или 1
        uint8_t peer_idx; // 0 = локально
    } um_automation_action_t;

    typedef struct
    {
        uint32_t id;
        bool active; // false — правило загружено, но не обрабатывается
        um_automation_condition_t condition;
        uint8_t then_count;
        um_automation_action_t then_actions[UM_AUTOMATIONS_MAX_ACTIONS];
        uint8_t else_count;
        um_automation_action_t else_actions[UM_AUTOMATIONS_MAX_ACTIONS];
    } um_automation_rule_t;

    /**
     * @brief Инициализация модуля автоматизаций.
     *        Загружает правила, подписывается на события и запускает
     *        фоновые задачи для peer-действий и peer-датчиков.
     * @return ESP_OK или код ошибки
     */
    esp_err_t um_automations_init(void);

    /**
     * @brief Перезагрузить правила из файла
     */
    esp_err_t um_automations_reload(void);

    /**
     * @brief Сохранить текущие правила в файл
     */
    esp_err_t um_automations_save(void);

    /**
     * @brief Добавить новое правило из JSON-объекта
     * @param rule_json JSON с полями if (type + rules), then и необязательным else
     * @return ESP_OK или код ошибки
     */
    esp_err_t um_automations_add_rule(cJSON *rule_json);

    /**
     * @brief Удалить правило по ID
     */
    esp_err_t um_automations_remove_rule(uint32_t id);

    /**
     * @brief Обновить существующее правило
     * @param id ID правила
     * @param rule_json Новые данные
     */
    esp_err_t um_automations_update_rule(uint32_t id, cJSON *rule_json);

    /**
     * @brief Включить/выключить правило без перезагрузки (live)
     * @param id ID правила
     * @param active true — обрабатывать, false — пропускать
     * @return ESP_OK, ESP_ERR_NOT_FOUND если правила нет
     */
    esp_err_t um_automations_set_rule_active(uint32_t id, bool active);

    /**
     * @brief Получить JSON со всеми правилами (для API)
     * @return Строка JSON, нужно освободить free()
     */
    char *um_automations_get_config_json(void);

    /**
     * @brief Автоматизации включены (инверсия NVS-флага `autdis`)
     */
    bool um_automations_is_enabled(void);

#ifdef __cplusplus
}
#endif

#endif // UM_AUTOMATIONS_H
