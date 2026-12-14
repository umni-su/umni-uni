// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

#include <string.h>
#include <stdlib.h>
#include <math.h>

#include "um_automations.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"

#include "um_storage.h"
#include "um_nvs.h"
#include "um_events.h"
#include "um_capabilities.h"
#include "um_trust.h"
#include "base_config.h"
#include "um_dio.h"
#include "um_opencollectors.h"
#include "um_opentherm.h"

static const char *TAG = "um_automations";

#define AUTOMATIONS_FILE "/spiffs/automations.json"

#define PEER_LOCAL 0
#define PEER_INVALID 0xFF

#define PEER_STALE_AFTER_MS 90000
/* Локальные датчики публикуются раз в 60 с; 3 мин — запас на сбои чтения. */
#define LOCAL_SENSOR_STALE_AFTER_MS 180000
#define PEER_WATCHDOG_TICK_MS 10000
#define PEER_ACTION_QUEUE_SIZE 16
/* auto_act выполняет peer-действия (HTTP-клиент + cJSON + обновление trust).
 * Watermark в простое не показателен; 4096 оказалось мало при реальном
 * peer-действии. 8192 — с запасом, не уменьшать без нагрузочного теста. */
#define PEER_ACTION_STACK 8192
#define PEER_WATCHDOG_STACK 3072

/* ---- состояние модуля ---- */
static um_automation_rule_t s_rules[UM_AUTOMATIONS_MAX_RULES];
static uint8_t s_rule_count = 0;

/* Компактная таблица ID peer-ов. Индекс 0 зарезервирован за локальным устройством. */
static char s_peer_ids[UM_AUTOMATIONS_MAX_PEERS][UM_AUTOMATIONS_PEER_ID_MAX];
static uint8_t s_peer_count = 0;

/* Состояние условий. Массивы статические, без аллокаций в рантайме. */
static bool s_term_valid[UM_AUTOMATIONS_MAX_RULES][UM_AUTOMATIONS_MAX_TERMS];
static bool s_term_state[UM_AUTOMATIONS_MAX_RULES][UM_AUTOMATIONS_MAX_TERMS];
static float s_term_value[UM_AUTOMATIONS_MAX_RULES][UM_AUTOMATIONS_MAX_TERMS];
static int64_t s_term_ts_ms[UM_AUTOMATIONS_MAX_RULES][UM_AUTOMATIONS_MAX_TERMS];
static bool s_rule_state[UM_AUTOMATIONS_MAX_RULES];
/* false — правило ещё ни разу не вычислялось на достоверных данных */
static bool s_rule_state_init[UM_AUTOMATIONS_MAX_RULES];

static SemaphoreHandle_t s_lock = NULL;
static QueueHandle_t s_peer_action_q = NULL;
static volatile bool s_network_up = false;
static bool s_enabled = true;

typedef struct
{
    uint8_t peer_idx;
    uint32_t cap;
    char subtype[8];
    uint8_t action;
} peer_action_t;

/* ------------------------------------------------------------------ */
/* Утилиты                                                             */
/* ------------------------------------------------------------------ */

static int64_t now_ms(void)
{
    return (int64_t)(esp_timer_get_time() / 1000);
}

static const char *peer_id_by_idx(uint8_t idx)
{
    if (idx == PEER_LOCAL || idx > s_peer_count)
        return "";
    return s_peer_ids[idx - 1];
}

static uint8_t peer_find_idx(const char *id)
{
    if (!id || !id[0])
        return PEER_LOCAL;
    for (uint8_t i = 0; i < s_peer_count; i++)
    {
        if (strcmp(s_peer_ids[i], id) == 0)
            return (uint8_t)(i + 1);
    }
    return PEER_LOCAL;
}

/** Интернирует ID в компактную таблицу. 0 = локально, 0xFF = ошибка. */
static uint8_t peer_intern(const char *id)
{
    if (!id || !id[0])
        return PEER_LOCAL;
    size_t len = strlen(id);
    if (len >= UM_AUTOMATIONS_PEER_ID_MAX)
    {
        ESP_LOGW(TAG, "Peer id is too long, skipped: %s", id);
        return PEER_INVALID;
    }

    uint8_t existing = peer_find_idx(id);
    if (existing != PEER_LOCAL)
        return existing;

    if (s_peer_count >= UM_AUTOMATIONS_MAX_PEERS)
    {
        ESP_LOGW(TAG, "Too many peers in automations (max %d), skipped: %s",
                 UM_AUTOMATIONS_MAX_PEERS, id);
        return PEER_INVALID;
    }

    strcpy(s_peer_ids[s_peer_count], id);
    s_peer_count++;
    return s_peer_count;
}

static void clear_rule_state(uint8_t idx)
{
    if (idx >= UM_AUTOMATIONS_MAX_RULES)
        return;
    s_rule_state[idx] = false;
    s_rule_state_init[idx] = false;
    for (int t = 0; t < UM_AUTOMATIONS_MAX_TERMS; t++)
    {
        s_term_valid[idx][t] = false;
        s_term_state[idx][t] = false;
        s_term_value[idx][t] = 0.0f;
        s_term_ts_ms[idx][t] = 0;
    }
}

static void clear_all_state(void)
{
    for (int i = 0; i < UM_AUTOMATIONS_MAX_RULES; i++)
        clear_rule_state((uint8_t)i);
}

static uint32_t next_rule_id_locked(void)
{
    uint32_t max_id = 0;
    for (uint8_t i = 0; i < s_rule_count; i++)
    {
        if (s_rules[i].id > max_id)
            max_id = s_rules[i].id;
    }
    return max_id + 1;
}

static bool cap_is_sensor(uint32_t cap)
{
    return cap == UM_CAP_ONEWIRE || cap == UM_CAP_NTC1 || cap == UM_CAP_NTC2 ||
           cap == UM_CAP_AI1 || cap == UM_CAP_AI2 || cap == UM_CAP_ADC ||
           cap == UM_CAP_OPENTHERM ||
           (cap >= UM_CAP_INP1 && cap <= UM_CAP_INP6) ||
           (cap >= UM_CAP_OUT1 && cap <= UM_CAP_OUT8) ||
           cap == UM_CAP_OC1 || cap == UM_CAP_OC2;
}

static bool cap_is_action(uint32_t cap)
{
    return (cap >= UM_CAP_OUT1 && cap <= UM_CAP_OUT8) ||
           cap == UM_CAP_OC1 || cap == UM_CAP_OC2 ||
           cap == UM_CAP_OPENTHERM;
}

static const char *safe_cap_name(uint32_t cap)
{
    const char *name = um_capabilities_get_name((um_capability_t)cap);
    return name ? name : "unknown";
}

static bool subtype_matches(const char *rule_subtype, const char *event_subtype)
{
    if (!rule_subtype || rule_subtype[0] == 0)
        return true;
    if (!event_subtype || event_subtype[0] == 0)
        return false;
    return strcmp(rule_subtype, event_subtype) == 0;
}

static um_automation_op_t op_from_string(const char *op_str)
{
    if (!op_str)
        return UM_AUTO_OP_EQUAL;
    if (strcmp(op_str, ">") == 0)
        return UM_AUTO_OP_GREATER;
    if (strcmp(op_str, "<") == 0)
        return UM_AUTO_OP_LESS;
    if (strcmp(op_str, ">=") == 0)
        return UM_AUTO_OP_GREATER_EQUAL;
    if (strcmp(op_str, "<=") == 0)
        return UM_AUTO_OP_LESS_EQUAL;
    return UM_AUTO_OP_EQUAL;
}

static const char *op_to_string(um_automation_op_t op)
{
    switch (op)
    {
    case UM_AUTO_OP_GREATER:
        return ">";
    case UM_AUTO_OP_LESS:
        return "<";
    case UM_AUTO_OP_GREATER_EQUAL:
        return ">=";
    case UM_AUTO_OP_LESS_EQUAL:
        return "<=";
    default:
        return "==";
    }
}

static bool evaluate_condition(um_automation_op_t op, double sensor_value,
                               double threshold, double hysteresis, bool prev_state)
{
    switch (op)
    {
    case UM_AUTO_OP_EQUAL:
        return fabs(sensor_value - threshold) < 1e-6;
    case UM_AUTO_OP_GREATER:
        return sensor_value > (prev_state ? threshold - hysteresis : threshold);
    case UM_AUTO_OP_GREATER_EQUAL:
        return sensor_value >= (prev_state ? threshold - hysteresis : threshold);
    case UM_AUTO_OP_LESS:
        return sensor_value < (prev_state ? threshold + hysteresis : threshold);
    case UM_AUTO_OP_LESS_EQUAL:
        return sensor_value <= (prev_state ? threshold + hysteresis : threshold);
    default:
        return false;
    }
}

/* ------------------------------------------------------------------ */
/* Парсинг / сериализация                                              */
/* ------------------------------------------------------------------ */

static esp_err_t parse_rhs(cJSON *value, um_automation_term_t *out)
{
    if (!value)
        return ESP_ERR_INVALID_ARG;

    if (cJSON_IsNumber(value))
    {
        out->value = value->valuedouble;
        out->value_const[0] = '\0';
        return ESP_OK;
    }

    /* Строка в value — имя локальной константы. */
    if (cJSON_IsString(value) && value->valuestring[0])
    {
        if (strlen(value->valuestring) >= sizeof(out->value_const))
        {
            ESP_LOGW(TAG, "Const name is too long: %s", value->valuestring);
            return ESP_ERR_INVALID_ARG;
        }
        strlcpy(out->value_const, value->valuestring, sizeof(out->value_const));
        out->value = 0.0;
        return ESP_OK;
    }

    return ESP_ERR_INVALID_ARG;
}

static esp_err_t parse_term(cJSON *json, um_automation_term_t *out)
{
    if (!cJSON_IsObject(json) || !out)
        return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    out->min_value = NAN;
    out->max_value = NAN;

    cJSON *peer = cJSON_GetObjectItem(json, "peer");
    if (peer && cJSON_IsString(peer) && peer->valuestring[0])
    {
        out->peer_idx = peer_intern(peer->valuestring);
        if (out->peer_idx == PEER_INVALID)
            return ESP_ERR_INVALID_ARG;
        if (um_trust_get(peer->valuestring) == NULL)
            ESP_LOGW(TAG, "Peer %s is not paired yet", peer->valuestring);
    }

    cJSON *value = cJSON_GetObjectItem(json, "value");
    cJSON *op = cJSON_GetObjectItem(json, "op");
    out->op = cJSON_IsString(op) ? op_from_string(op->valuestring) : UM_AUTO_OP_EQUAL;

    /* Условие по локальной константе: {"const":"UM_PUMP_STATE","op":"==","value":1} */
    cJSON *src = cJSON_GetObjectItem(json, "const");
    if (src)
    {
        if (!cJSON_IsString(src) || !src->valuestring[0] ||
            strlen(src->valuestring) >= sizeof(out->subtype))
        {
            ESP_LOGW(TAG, "Invalid const condition name");
            return ESP_ERR_INVALID_ARG;
        }
        if (out->peer_idx != PEER_LOCAL)
        {
            ESP_LOGW(TAG, "Const condition cannot use peer");
            return ESP_ERR_INVALID_ARG;
        }
        strlcpy(out->subtype, src->valuestring, sizeof(out->subtype));
        out->flags |= UM_AUTO_TERM_SOURCE_CONST;
        return parse_rhs(value, out);
    }

    cJSON *cap = cJSON_GetObjectItem(json, "capability");
    cJSON *subtype = cJSON_GetObjectItem(json, "subtype");
    if (!cJSON_IsString(cap))
        return ESP_ERR_INVALID_ARG;

    um_capability_t c = um_capabilities_get_by_name(cap->valuestring);
    if (c == UM_CAP_NONE || !cap_is_sensor(c))
    {
        ESP_LOGW(TAG, "Condition capability is not a sensor: %s", cap->valuestring);
        return ESP_ERR_INVALID_ARG;
    }
    out->cap = c;

    esp_err_t rhs_err = parse_rhs(value, out);
    if (rhs_err != ESP_OK)
        return rhs_err;

    /* Для OpenTherm subtype обязателен: без него события ch и dhw
     * перезаписывали бы один и тот же терм. */
    if (c == UM_CAP_OPENTHERM)
    {
        const char *ot_subtype = cJSON_IsString(subtype) ? subtype->valuestring : NULL;
        if (!ot_subtype ||
            (strcmp(ot_subtype, "ch") != 0 && strcmp(ot_subtype, "dhw") != 0))
        {
            ESP_LOGW(TAG, "OpenTherm condition requires subtype 'ch' or 'dhw', skipped");
            return ESP_ERR_INVALID_ARG;
        }
    }

    cJSON *hyst = cJSON_GetObjectItem(json, "hysteresis");
    if (cJSON_IsNumber(hyst))
        out->hysteresis = hyst->valuedouble;

    /* Старые правила без min/max остаются полностью совместимыми. */
    cJSON *minv = cJSON_GetObjectItem(json, "min");
    cJSON *maxv = cJSON_GetObjectItem(json, "max");
    double parsed_min = cJSON_IsNumber(minv) ? minv->valuedouble : NAN;
    double parsed_max = cJSON_IsNumber(maxv) ? maxv->valuedouble : NAN;
    if (!isnan(parsed_min) && !isnan(parsed_max) && parsed_min > parsed_max)
    {
        ESP_LOGW(TAG, "Condition min > max, range ignored: %s", cap->valuestring);
        parsed_min = NAN;
        parsed_max = NAN;
    }
    out->min_value = parsed_min;
    out->max_value = parsed_max;

    if (cJSON_IsString(subtype) && subtype->valuestring[0])
    {
        strncpy(out->subtype, subtype->valuestring, sizeof(out->subtype) - 1);
        out->subtype[sizeof(out->subtype) - 1] = 0;
    }
    return ESP_OK;
}

static esp_err_t parse_condition(cJSON *if_obj, um_automation_condition_t *out)
{
    if (!cJSON_IsObject(if_obj) || !out)
        return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));

    cJSON *type = cJSON_GetObjectItem(if_obj, "type");
    cJSON *arr = cJSON_GetObjectItem(if_obj, "rules");
    if (!cJSON_IsString(type) || !cJSON_IsArray(arr))
    {
        if (cJSON_GetObjectItem(if_obj, "any") || cJSON_GetObjectItem(if_obj, "all"))
            ESP_LOGW(TAG, "Old if.any/if.all format is no longer supported; use if.type + if.rules");
        else
            ESP_LOGW(TAG, "Condition must have string 'type' (any|all) and array 'rules'");
        return ESP_ERR_INVALID_ARG;
    }

    if (strcmp(type->valuestring, "any") == 0)
        out->use_or = true;
    else if (strcmp(type->valuestring, "all") == 0)
        out->use_or = false;
    else
    {
        ESP_LOGW(TAG, "Invalid condition type: %s (expected any|all)", type->valuestring);
        return ESP_ERR_INVALID_ARG;
    }

    int n = cJSON_GetArraySize(arr);
    if (n < 1 || n > UM_AUTOMATIONS_MAX_TERMS)
    {
        ESP_LOGW(TAG, "Condition term count %d is out of range (1..%d)", n,
                 UM_AUTOMATIONS_MAX_TERMS);
        return ESP_ERR_INVALID_ARG;
    }

    out->term_count = (uint8_t)n;
    for (int i = 0; i < n; i++)
    {
        esp_err_t err = parse_term(cJSON_GetArrayItem(arr, i), &out->terms[i]);
        if (err != ESP_OK)
            return err;
    }
    return ESP_OK;
}

static esp_err_t parse_actions(cJSON *arr, um_automation_action_t *out, uint8_t *count,
                               bool required)
{
    if (!count)
        return ESP_ERR_INVALID_ARG;
    *count = 0;
    if (!arr)
        return required ? ESP_ERR_INVALID_ARG : ESP_OK;
    if (!cJSON_IsArray(arr))
        return ESP_ERR_INVALID_ARG;

    int n = cJSON_GetArraySize(arr);
    if (n > UM_AUTOMATIONS_MAX_ACTIONS)
    {
        ESP_LOGW(TAG, "Too many actions (%d), truncating to %d", n,
                 UM_AUTOMATIONS_MAX_ACTIONS);
        n = UM_AUTOMATIONS_MAX_ACTIONS;
    }
    if (required && n == 0)
        return ESP_ERR_INVALID_ARG;

    for (int i = 0; i < n; i++)
    {
        cJSON *act = cJSON_GetArrayItem(arr, i);
        if (!cJSON_IsObject(act))
            continue;

        cJSON *cap = cJSON_GetObjectItem(act, "capability");
        cJSON *action = cJSON_GetObjectItem(act, "action");
        if (!cJSON_IsString(cap) || !cJSON_IsNumber(action))
            continue;
        um_capability_t c = um_capabilities_get_by_name(cap->valuestring);
        if (c == UM_CAP_NONE || !cap_is_action(c))
        {
            ESP_LOGW(TAG, "Action capability is not executable: %s", cap->valuestring);
            continue;
        }

        um_automation_action_t *dst = &out[*count];
        memset(dst, 0, sizeof(*dst));
        dst->cap = c;
        dst->action = action->valueint != 0 ? 1 : 0;

        cJSON *peer = cJSON_GetObjectItem(act, "peer");
        if (peer && cJSON_IsString(peer) && peer->valuestring[0])
        {
            dst->peer_idx = peer_intern(peer->valuestring);
            if (dst->peer_idx == PEER_INVALID)
                continue;
            if (um_trust_get(peer->valuestring) == NULL)
                ESP_LOGW(TAG, "Peer %s is not paired yet", peer->valuestring);
        }

        cJSON *subtype = cJSON_GetObjectItem(act, "subtype");
        if (cJSON_IsString(subtype) && subtype->valuestring[0])
        {
            strncpy(dst->subtype, subtype->valuestring, sizeof(dst->subtype) - 1);
            dst->subtype[sizeof(dst->subtype) - 1] = 0;
        }
        (*count)++;
    }

    if (required && *count == 0)
        return ESP_ERR_INVALID_ARG;
    return ESP_OK;
}

static esp_err_t parse_rule(cJSON *json, um_automation_rule_t *out)
{
    if (!cJSON_IsObject(json) || !out)
        return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    /* Обратная совместимость: правила без поля active считаются активными */
    out->active = true;

    cJSON *id = cJSON_GetObjectItem(json, "id");
    if (cJSON_IsNumber(id))
        out->id = (uint32_t)id->valueint;
    else
        out->id = 0; // вызывающий присвоит следующий ID

    cJSON *active = cJSON_GetObjectItem(json, "active");
    if (cJSON_IsBool(active))
        out->active = cJSON_IsTrue(active);
    else if (cJSON_IsNumber(active))
        out->active = (active->valueint != 0);

    esp_err_t err = parse_condition(cJSON_GetObjectItem(json, "if"), &out->condition);
    if (err != ESP_OK)
        return err;

    err = parse_actions(cJSON_GetObjectItem(json, "then"),
                        out->then_actions, &out->then_count, true);
    if (err != ESP_OK)
        return err;

    err = parse_actions(cJSON_GetObjectItem(json, "else"),
                        out->else_actions, &out->else_count, false);
    return err;
}

static cJSON *condition_to_json(const um_automation_condition_t *c)
{
    cJSON *obj = cJSON_CreateObject();
    if (!obj)
        return NULL;
    cJSON_AddStringToObject(obj, "type", c->use_or ? "any" : "all");

    cJSON *arr = cJSON_CreateArray();
    if (!arr)
    {
        cJSON_Delete(obj);
        return NULL;
    }
    cJSON_AddItemToObject(obj, "rules", arr);

    for (int i = 0; i < c->term_count; i++)
    {
        const um_automation_term_t *t = &c->terms[i];
        cJSON *item = cJSON_CreateObject();
        if (!item)
            continue;
        if (t->flags & UM_AUTO_TERM_SOURCE_CONST)
        {
            cJSON_AddStringToObject(item, "const", t->subtype);
        }
        else
        {
            const char *pid = peer_id_by_idx(t->peer_idx);
            if (pid[0])
                cJSON_AddStringToObject(item, "peer", pid);
            cJSON_AddStringToObject(item, "capability", safe_cap_name(t->cap));
            if (t->subtype[0])
                cJSON_AddStringToObject(item, "subtype", t->subtype);
        }
        cJSON_AddStringToObject(item, "op", op_to_string(t->op));
        if (t->value_const[0])
            cJSON_AddStringToObject(item, "value", t->value_const);
        else
            cJSON_AddNumberToObject(item, "value", t->value);
        if (t->hysteresis > 0.0f)
            cJSON_AddNumberToObject(item, "hysteresis", t->hysteresis);
        /* Не выставляем поля, которых не было в исходном правиле. */
        if (!isnan(t->min_value))
            cJSON_AddNumberToObject(item, "min", t->min_value);
        if (!isnan(t->max_value))
            cJSON_AddNumberToObject(item, "max", t->max_value);
        cJSON_AddItemToArray(arr, item);
    }
    return obj;
}

static void actions_to_json(cJSON *arr, const um_automation_action_t *actions, uint8_t count)
{
    for (int i = 0; i < count; i++)
    {
        cJSON *act = cJSON_CreateObject();
        if (!act)
            continue;
        const char *pid = peer_id_by_idx(actions[i].peer_idx);
        if (pid[0])
            cJSON_AddStringToObject(act, "peer", pid);
        cJSON_AddStringToObject(act, "capability", safe_cap_name(actions[i].cap));
        if (actions[i].subtype[0])
            cJSON_AddStringToObject(act, "subtype", actions[i].subtype);
        cJSON_AddNumberToObject(act, "action", actions[i].action);
        cJSON_AddItemToArray(arr, act);
    }
}

static cJSON *build_rules_json(const um_automation_rule_t *rules, uint8_t count)
{
    cJSON *root = cJSON_CreateArray();
    if (!root)
        return NULL;

    for (uint8_t i = 0; i < count; i++)
    {
        const um_automation_rule_t *r = &rules[i];
        cJSON *obj = cJSON_CreateObject();
        if (!obj)
            continue;
        cJSON_AddNumberToObject(obj, "id", r->id);
        cJSON_AddBoolToObject(obj, "active", r->active);
        cJSON_AddItemToObject(obj, "if", condition_to_json(&r->condition));

        cJSON *then_arr = cJSON_CreateArray();
        actions_to_json(then_arr, r->then_actions, r->then_count);
        cJSON_AddItemToObject(obj, "then", then_arr);

        if (r->else_count > 0)
        {
            cJSON *else_arr = cJSON_CreateArray();
            actions_to_json(else_arr, r->else_actions, r->else_count);
            cJSON_AddItemToObject(obj, "else", else_arr);
        }
        cJSON_AddItemToArray(root, obj);
    }
    return root;
}

/* ------------------------------------------------------------------ */
/* Выполнение                                                          */
/* ------------------------------------------------------------------ */

static esp_err_t execute_local_action(uint32_t cap, const char *subtype, uint8_t action)
{
    if (cap >= UM_CAP_OUT1 && cap <= UM_CAP_OUT8)
    {
        uint8_t idx = (uint8_t)(cap - UM_CAP_OUT1);
        esp_err_t err = um_dio_set_output((um_do_port_index_t)idx, action ? DO_HIGH : DO_LOW);
        if (err == ESP_OK)
            ESP_LOGI(TAG, "Set output %d to %d", idx + 1, action);
        else
            ESP_LOGW(TAG, "Set output %d to %d failed: %s",
                     idx + 1, action, esp_err_to_name(err));
        return err;
    }
#if UM_FEATURE_ENABLED(OC1)
    if (cap == UM_CAP_OC1)
    {
        esp_err_t err = um_opencollectors_set(UM_OC_CHANNEL_1, action ? UM_OC_STATE_ON : UM_OC_STATE_OFF);
        if (err == ESP_OK)
            ESP_LOGI(TAG, "Set OC1 to %d", action);
        else
            ESP_LOGW(TAG, "Set OC1 to %d failed: %s", action, esp_err_to_name(err));
        return err;
    }
#endif
#if UM_FEATURE_ENABLED(OC2)
    if (cap == UM_CAP_OC2)
    {
        esp_err_t err = um_opencollectors_set(UM_OC_CHANNEL_2, action ? UM_OC_STATE_ON : UM_OC_STATE_OFF);
        if (err == ESP_OK)
            ESP_LOGI(TAG, "Set OC2 to %d", action);
        else
            ESP_LOGW(TAG, "Set OC2 to %d failed: %s", action, esp_err_to_name(err));
        return err;
    }
#endif
    if (cap == UM_CAP_OPENTHERM)
    {
        /* До um_ot_init() ot_data ещё не загружен из NVS: early-return в
         * um_ot_set_ch_en() выглядел бы как успех, но состояние не применилось. */
        if (!um_ot_is_initialized())
        {
            ESP_LOGW(TAG, "Set OpenTherm %s skipped: not initialized",
                     subtype ? subtype : "NULL");
            return ESP_ERR_INVALID_STATE;
        }

        esp_err_t err;
        if (subtype && strcmp(subtype, "ch") == 0)
            err = um_ot_set_ch_en(action != 0);
        else if (subtype && strcmp(subtype, "dhw") == 0)
            err = um_ot_set_dhw_en(action != 0);
        else
        {
            ESP_LOGW(TAG, "Unknown OpenTherm subtype: %s", subtype ? subtype : "NULL");
            return ESP_ERR_INVALID_ARG;
        }
        if (err == ESP_OK)
            ESP_LOGI(TAG, "Set OpenTherm %s to %d", subtype, action);
        else
            ESP_LOGW(TAG, "Set OpenTherm %s to %d failed: %s",
                     subtype, action, esp_err_to_name(err));
        return err;
    }
    // rf433 как action будет добавлен отдельно
    ESP_LOGW(TAG, "Unsupported local action capability: %s", safe_cap_name(cap));
    return ESP_ERR_NOT_SUPPORTED;
}

/** Задел под будущий push/syslog. Пока публикуем событие и пишем лог. */
static void report_peer_unavailable(const char *peer_id, uint32_t cap,
                                    const char *subtype, esp_err_t err)
{
    ESP_LOGW(TAG, "Peer unavailable: id=%s cap=%s subtype=%s err=%s",
             peer_id ? peer_id : "?",
             safe_cap_name(cap),
             subtype ? subtype : "",
             esp_err_to_name(err));

    um_event_peer_unavailable_payload_t payload;
    memset(&payload, 0, sizeof(payload));
    if (peer_id)
        strncpy(payload.peer_id, peer_id, sizeof(payload.peer_id) - 1);
    payload.capability = (uint8_t)cap;
    if (subtype)
        strncpy(payload.subtype, subtype, sizeof(payload.subtype) - 1);
    payload.err = (int)err;
    payload.age_ms = 0;

    // TODO: подключить push / syslog (um_webhooks, um_sockets),
    // подписавшись на UMNI_EVENT_PEER_UNAVAILABLE.
    um_event_publish(UMNI_EVENT_PEER_UNAVAILABLE, &payload, sizeof(payload), 0);
}

/* true — все действия удалось применить (или они уже были в нужном состоянии). */
static bool dispatch_actions_locked(const um_automation_rule_t *rule, bool condition_true)
{
    if (!s_enabled)
        return false;
    if (!rule || !rule->active)
        return true;

    const um_automation_action_t *actions = condition_true ? rule->then_actions : rule->else_actions;
    uint8_t count = condition_true ? rule->then_count : rule->else_count;
    bool ok = true;

    for (int i = 0; i < count; i++)
    {
        const um_automation_action_t *act = &actions[i];
        if (act->peer_idx == PEER_LOCAL)
        {
            if (execute_local_action(act->cap,
                                     act->subtype[0] ? act->subtype : NULL,
                                     act->action) != ESP_OK)
            {
                ok = false;
            }
            continue;
        }

        if (!s_peer_action_q)
        {
            ok = false;
            continue;
        }
        peer_action_t item = {
            .peer_idx = act->peer_idx,
            .cap = act->cap,
            .action = act->action,
        };
        strncpy(item.subtype, act->subtype, sizeof(item.subtype) - 1);
        if (xQueueSend(s_peer_action_q, &item, 0) != pdTRUE)
        {
            ESP_LOGW(TAG, "Peer action queue is full, dropped action for %s",
                     peer_id_by_idx(act->peer_idx));
            ok = false;
        }
    }
    return ok;
}

/* Периодические локальные датчики: их молчание означает потерю данных.
 * OpenTherm и состояния выходов публикуются только по изменению — к ним
 * таймаут применять нельзя, иначе правило выключит насосы просто потому,
 * что котел долго не менял уставку. */
static bool cap_is_periodic_sensor(uint32_t cap)
{
#if UM_FEATURE_ENABLED(ONEWIRE)
    if (cap == UM_CAP_ONEWIRE)
        return true;
#endif
#if UM_FEATURE_ENABLED(NTC1) || UM_FEATURE_ENABLED(NTC2)
    if (cap == UM_CAP_NTC1 || cap == UM_CAP_NTC2)
        return true;
#endif
#if UM_FEATURE_ENABLED(AI1) || UM_FEATURE_ENABLED(AI2)
    if (cap == UM_CAP_AI1 || cap == UM_CAP_AI2)
        return true;
#endif
    return false;
}

static bool term_value_in_range(const um_automation_term_t *term, float value)
{
    if (!isnan(term->min_value) && value < term->min_value)
        return false;
    if (!isnan(term->max_value) && value > term->max_value)
        return false;
    return true;
}

static bool term_is_stale(uint8_t rule_idx, uint8_t term_idx, int64_t now)
{
    const um_automation_term_t *term = &s_rules[rule_idx].condition.terms[term_idx];
    if (term->flags & UM_AUTO_TERM_SOURCE_CONST)
        return false; // константа — не измерение, не устаревает
    if (!s_term_valid[rule_idx][term_idx])
        return false;

    uint32_t timeout;
    if (term->peer_idx == PEER_LOCAL)
    {
        if (!cap_is_periodic_sensor(term->cap))
            return false;
        timeout = LOCAL_SENSOR_STALE_AFTER_MS;
    }
    else
    {
        timeout = PEER_STALE_AFTER_MS;
    }
    return now - s_term_ts_ms[rule_idx][term_idx] > timeout;
}

static bool resolve_threshold(const um_automation_term_t *term, double *out)
{
    if (!term || !out)
        return false;
    if (term->value_const[0])
    {
        if (um_consts_get_value(term->value_const, out) != ESP_OK)
        {
            ESP_LOGW(TAG, "Const '%s' is not found, condition is invalid",
                     term->value_const);
            return false;
        }
        return true;
    }
    *out = term->value;
    return true;
}

static void update_term_locked(uint8_t rule_idx, uint8_t term_idx, float value)
{
    um_automation_term_t *term = &s_rules[rule_idx].condition.terms[term_idx];

    /* Значение вне заданных границ считается недостоверным: не обновляем
     * термин, чтобы его timestamp продолжал стареть и eventual-но вызвал
     * тот же fail-safe, что и отсутствие событий. */
    if (!term_value_in_range(term, value))
    {
        ESP_LOGW(TAG, "Rule %u term %d value %.2f outside allowed range, ignored",
                 s_rules[rule_idx].id, term_idx, value);
        return;
    }

    double threshold;
    if (!resolve_threshold(term, &threshold))
    {
        s_term_valid[rule_idx][term_idx] = false;
        s_term_state[rule_idx][term_idx] = false;
        return;
    }

    bool prev = s_term_state[rule_idx][term_idx];
    s_term_value[rule_idx][term_idx] = value;
    s_term_ts_ms[rule_idx][term_idx] = now_ms();
    s_term_valid[rule_idx][term_idx] = true;
    s_term_state[rule_idx][term_idx] =
        evaluate_condition(term->op, value, threshold, term->hysteresis, prev);
}

static void recompute_rules_locked(void)
{
    int64_t now = now_ms();

    for (uint8_t i = 0; i < s_rule_count; i++)
    {
        if (!s_rules[i].active)
            continue;
        const um_automation_condition_t *cond = &s_rules[i].condition;
        bool overall = cond->use_or ? false : true;
        bool any_valid = false;

        for (int t = 0; t < cond->term_count; t++)
        {
            if (term_is_stale(i, t, now))
            {
                s_term_valid[i][t] = false;
                s_term_state[i][t] = false;
                ESP_LOGW(TAG, "Rule %u term %d is stale, treating as false", s_rules[i].id, t);
            }

            if (s_term_valid[i][t])
                any_valid = true;

            bool term_state = s_term_valid[i][t] ? s_term_state[i][t] : false;
            if (cond->use_or)
                overall = overall || term_state;
            else
                overall = overall && term_state;
        }

        /*
         * Первое вычисление после старта/пересохранения/активации должно
         * применить текущее состояние условия, даже если оно совпадает с
         * начальным false. Иначе после OTA тёплый onewire не выключил бы
         * котел: перехода false->false просто не было.
         */
        bool first_eval = !s_rule_state_init[i] && any_valid;
        if (first_eval || overall != s_rule_state[i])
        {
            s_rule_state[i] = overall;
            ESP_LOGI(TAG, "Rule %u -> %s%s", s_rules[i].id,
                     overall ? "then" : "else", first_eval ? " (initial)" : "");
            if (dispatch_actions_locked(&s_rules[i], overall))
                s_rule_state_init[i] = true;
            else
                ESP_LOGI(TAG, "Rule %u action not applied, retry on next event", s_rules[i].id);
        }
    }
}

/* Засевает термы, у которых источник — локальная константа. */
static void seed_const_terms_locked(void)
{
    int64_t now = now_ms();

    for (uint8_t i = 0; i < s_rule_count; i++)
    {
        const um_automation_condition_t *cond = &s_rules[i].condition;
        for (int t = 0; t < cond->term_count; t++)
        {
            const um_automation_term_t *term = &cond->terms[t];
            if (!(term->flags & UM_AUTO_TERM_SOURCE_CONST))
                continue;

            double value = 0.0;
            double threshold = 0.0;
            if (um_consts_get_value(term->subtype, &value) != ESP_OK ||
                !resolve_threshold(term, &threshold))
            {
                s_term_valid[i][t] = false;
                s_term_state[i][t] = false;
                continue;
            }

            bool prev = s_term_state[i][t];
            s_term_value[i][t] = (float)value;
            s_term_ts_ms[i][t] = now;
            s_term_valid[i][t] = true;
            s_term_state[i][t] =
                evaluate_condition(term->op, value, threshold, term->hysteresis, prev);
        }
    }
}

/* Реакция на изменение/удаление константы.
 *
 * Пересчитываем ВСЕ термы, зависящие от констант, а не только совпавшие по
 * имени: cron может менять несколько констант пакетом, и к моменту первого
 * события все значения уже финальные. Так автоматизация не срабатывает на
 * промежуточном состоянии.
 */
static void handle_const_changed_locked(const um_event_const_payload_t *p)
{
    (void)p;
    bool changed = false;
    int64_t now = now_ms();

    for (uint8_t i = 0; i < s_rule_count; i++)
    {
        if (!s_rules[i].active)
            continue;

        um_automation_condition_t *cond = &s_rules[i].condition;
        for (int t = 0; t < cond->term_count; t++)
        {
            um_automation_term_t *term = &cond->terms[t];
            bool is_source = (term->flags & UM_AUTO_TERM_SOURCE_CONST) != 0;
            bool is_rhs = term->value_const[0] != 0;
            if (!is_source && !is_rhs)
                continue;

            double threshold = 0.0;
            if (!resolve_threshold(term, &threshold))
            {
                if (s_term_valid[i][t])
                {
                    s_term_valid[i][t] = false;
                    s_term_state[i][t] = false;
                    changed = true;
                }
                continue;
            }

            double value = 0.0;
            bool have_value = false;
            if (is_source)
            {
                if (um_consts_get_value(term->subtype, &value) != ESP_OK)
                {
                    if (s_term_valid[i][t])
                    {
                        s_term_valid[i][t] = false;
                        s_term_state[i][t] = false;
                        changed = true;
                    }
                    continue;
                }
                have_value = true;
            }
            else if (s_term_valid[i][t])
            {
                value = s_term_value[i][t];
                have_value = true;
            }

            if (!have_value)
                continue;

            bool prev = s_term_state[i][t];
            if (is_source)
            {
                s_term_value[i][t] = (float)value;
                s_term_ts_ms[i][t] = now;
                s_term_valid[i][t] = true;
            }
            s_term_state[i][t] =
                evaluate_condition(term->op, value, threshold, term->hysteresis, prev);
            changed = true;
        }
    }

    if (changed)
        recompute_rules_locked();
}

static bool update_terms_locked(uint8_t peer_idx, uint32_t cap,
                                const char *subtype, float value)
{
    bool updated = false;
    for (uint8_t i = 0; i < s_rule_count; i++)
    {
        if (!s_rules[i].active)
            continue;
        for (int t = 0; t < s_rules[i].condition.term_count; t++)
        {
            um_automation_term_t *term = &s_rules[i].condition.terms[t];
            if (term->peer_idx != peer_idx || term->cap != cap)
                continue;
            if (!subtype_matches(term->subtype, subtype))
                continue;
            update_term_locked(i, (uint8_t)t, value);
            updated = true;
        }
    }
    return updated;
}

/* ------------------------------------------------------------------ */
/* Фоновые задачи                                                      */
/* ------------------------------------------------------------------ */

static void peer_action_task(void *arg)
{
    (void)arg;
    if (!s_enabled)
        return;

    peer_action_t item;

    while (xQueueReceive(s_peer_action_q, &item, portMAX_DELAY) == pdTRUE)
    {
        while (!s_network_up)
            vTaskDelay(pdMS_TO_TICKS(500));

        char peer_id[UM_AUTOMATIONS_PEER_ID_MAX] = {0};
        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE)
        {
            strncpy(peer_id, peer_id_by_idx(item.peer_idx), sizeof(peer_id) - 1);
            xSemaphoreGive(s_lock);
        }
        if (!peer_id[0])
            continue;

        esp_err_t err = um_trust_peer_execute_action(
            peer_id, item.cap, item.subtype[0] ? item.subtype : NULL, item.action);
        if (err != ESP_OK)
            report_peer_unavailable(peer_id, item.cap,
                                    item.subtype[0] ? item.subtype : NULL, err);
    }
}

/* Watchdog для peer и периодических локальных датчиков: если событий долго
 * нет, термин помечается невалидным (false) и правило пересчитывается. */
static void peer_watchdog_task(void *arg)
{
    (void)arg;
    if (!s_enabled)
        return;

    while (1)
    {
        vTaskDelay(pdMS_TO_TICKS(PEER_WATCHDOG_TICK_MS));
        if (!s_enabled)
            continue;

        char stale_peer[UM_AUTOMATIONS_PEER_ID_MAX] = {0};
        uint32_t stale_cap = 0;
        char stale_subtype[32] = {0};
        bool have_stale_peer = false;
        bool changed = false;

        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE)
            continue;

        int64_t now = now_ms();
        for (uint8_t i = 0; i < s_rule_count; i++)
        {
            if (!s_rules[i].active)
                continue;
            for (int t = 0; t < s_rules[i].condition.term_count; t++)
            {
                um_automation_term_t *term = &s_rules[i].condition.terms[t];
                if (!term_is_stale(i, t, now))
                    continue;

                s_term_valid[i][t] = false;
                s_term_state[i][t] = false;
                changed = true;
                /* Для локального датчика публиковать "peer unavailable" не нужно:
                 * в логе уже есть "term N is stale". */
                if (!have_stale_peer && term->peer_idx != PEER_LOCAL)
                {
                    strlcpy(stale_peer, peer_id_by_idx(term->peer_idx), sizeof(stale_peer));
                    stale_cap = term->cap;
                    strlcpy(stale_subtype, term->subtype, sizeof(stale_subtype));
                    have_stale_peer = true;
                }
            }
        }
        if (changed)
            recompute_rules_locked();
        xSemaphoreGive(s_lock);

        if (have_stale_peer && stale_peer[0])
            report_peer_unavailable(stale_peer, stale_cap,
                                    stale_subtype[0] ? stale_subtype : NULL, ESP_ERR_TIMEOUT);
    }
}

/* ------------------------------------------------------------------ */
/* Обработчики событий                                                 */
/* ------------------------------------------------------------------ */

static void automations_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    if (!s_enabled)
        return;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE)
        return;

    if (id == UMNI_EVENT_SENSOR_CHANGED && data)
    {
        um_event_sensor_payload_t *payload = (um_event_sensor_payload_t *)data;
        if (payload->serial)
            update_terms_locked(PEER_LOCAL, payload->capability, payload->serial, payload->value);
        else
            update_terms_locked(PEER_LOCAL, payload->capability, NULL, payload->value);
        recompute_rules_locked();
    }
    else if (id == UMNI_EVENT_PEER_SENSOR_CHANGED && data)
    {
        um_event_peer_sensor_payload_t *payload = (um_event_peer_sensor_payload_t *)data;
        if (!payload->peer_id[0])
        {
            xSemaphoreGive(s_lock);
            return;
        }

        uint8_t idx = peer_find_idx(payload->peer_id);
        if (idx == PEER_LOCAL)
            idx = peer_intern(payload->peer_id);
        if (idx == PEER_INVALID)
        {
            xSemaphoreGive(s_lock);
            return;
        }

        update_terms_locked(idx, payload->capability,
                            payload->subtype[0] ? payload->subtype : NULL,
                            payload->value);
        recompute_rules_locked();
    }
    else if (id == UMNI_EVENT_CONST_CHANGED && data)
    {
        handle_const_changed_locked((const um_event_const_payload_t *)data);
    }

    xSemaphoreGive(s_lock);
}

static void network_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)data;
    if (id == UMNI_EVENT_ETH_CONNECTED || id == UMNI_EVENT_WIFI_CONNECTED)
        s_network_up = true;
    else if (id == UMNI_EVENT_ETH_DISCONNECTED || id == UMNI_EVENT_WIFI_DISCONNECTED)
        s_network_up = false;
}

/* ------------------------------------------------------------------ */
/* Загрузка и публичный API                                            */
/* ------------------------------------------------------------------ */

static void load_rules_from_file(void)
{
    char *json_str = um_storage_read_json_string(AUTOMATIONS_FILE);
    if (!json_str)
    {
        ESP_LOGI(TAG, "No automations file, starting empty");
        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE)
        {
            s_rule_count = 0;
            s_peer_count = 0;
            clear_all_state();
            xSemaphoreGive(s_lock);
        }
        return;
    }

    cJSON *root = cJSON_Parse(json_str);
    free(json_str);
    if (!cJSON_IsArray(root))
    {
        ESP_LOGW(TAG, "Invalid automations file, ignoring");
        cJSON_Delete(root);
        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE)
        {
            s_rule_count = 0;
            s_peer_count = 0;
            clear_all_state();
            xSemaphoreGive(s_lock);
        }
        return;
    }

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        cJSON_Delete(root);
        return;
    }

    s_rule_count = 0;
    s_peer_count = 0;
    clear_all_state();

    int size = cJSON_GetArraySize(root);
    if (size > UM_AUTOMATIONS_MAX_RULES)
    {
        ESP_LOGW(TAG, "Too many rules (%d), truncating to %d", size, UM_AUTOMATIONS_MAX_RULES);
        size = UM_AUTOMATIONS_MAX_RULES;
    }

    for (int i = 0; i < size; i++)
    {
        um_automation_rule_t rule;
        if (parse_rule(cJSON_GetArrayItem(root, i), &rule) != ESP_OK)
        {
            ESP_LOGW(TAG, "Skipping invalid rule #%d (unsupported if format)", i);
            continue;
        }
        if (rule.id == 0)
            rule.id = next_rule_id_locked();
        s_rules[s_rule_count] = rule;
        s_rule_count++;
    }
    xSemaphoreGive(s_lock);
    cJSON_Delete(root);

    ESP_LOGI(TAG, "Loaded %d rules, %d peers", s_rule_count, s_peer_count);
}

bool um_automations_is_enabled(void)
{
    return s_enabled;
}

esp_err_t um_automations_init(void)
{
    bool disabled = false;
    if (um_nvs_get_automations_disabled(&disabled) != ESP_OK)
        disabled = false; // при ошибке NVS оставляем автоматизации включёнными
    s_enabled = !disabled;

    s_lock = xSemaphoreCreateMutex();
    if (!s_lock)
    {
        ESP_LOGE(TAG, "Failed to allocate mutex");
        return ESP_ERR_NO_MEM;
    }

    clear_all_state();
    load_rules_from_file();

    if (!s_enabled)
    {
        ESP_LOGI(TAG, "Automations disabled by NVS flag autdis=%d: rules loaded for API only, "
                      "subscriptions and tasks skipped",
                 (int)disabled);
        return ESP_OK;
    }

    s_peer_action_q = xQueueCreate(PEER_ACTION_QUEUE_SIZE, sizeof(peer_action_t));
    if (!s_peer_action_q)
    {
        ESP_LOGE(TAG, "Failed to allocate peer action queue");
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = um_event_subscribe(UMNI_EVENT_SENSOR_CHANGED, automations_event_handler, NULL);
    if (err != ESP_OK)
        ESP_LOGE(TAG, "Failed to subscribe to sensor events: %s", esp_err_to_name(err));

    err = um_event_subscribe(UMNI_EVENT_PEER_SENSOR_CHANGED, automations_event_handler, NULL);
    if (err != ESP_OK)
        ESP_LOGE(TAG, "Failed to subscribe to peer sensor events: %s", esp_err_to_name(err));

    err = um_event_subscribe(UMNI_EVENT_CONST_CHANGED, automations_event_handler, NULL);
    if (err != ESP_OK)
        ESP_LOGE(TAG, "Failed to subscribe to const changes: %s", esp_err_to_name(err));

    err = um_event_subscribe(UMNI_EVENT_ETH_CONNECTED, network_event_handler, NULL);
    if (err != ESP_OK)
        ESP_LOGW(TAG, "Failed to subscribe to ETH connected: %s", esp_err_to_name(err));
    err = um_event_subscribe(UMNI_EVENT_ETH_DISCONNECTED, network_event_handler, NULL);
    if (err != ESP_OK)
        ESP_LOGW(TAG, "Failed to subscribe to ETH disconnected: %s", esp_err_to_name(err));
    err = um_event_subscribe(UMNI_EVENT_WIFI_CONNECTED, network_event_handler, NULL);
    if (err != ESP_OK)
        ESP_LOGW(TAG, "Failed to subscribe to WIFI connected: %s", esp_err_to_name(err));
    err = um_event_subscribe(UMNI_EVENT_WIFI_DISCONNECTED, network_event_handler, NULL);
    if (err != ESP_OK)
        ESP_LOGW(TAG, "Failed to subscribe to WIFI disconnected: %s", esp_err_to_name(err));

    if (xTaskCreate(peer_action_task, "auto_act", PEER_ACTION_STACK, NULL, 2, NULL) != pdPASS)
    {
        ESP_LOGE(TAG, "Failed to create peer action task");
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(peer_watchdog_task, "auto_wd", PEER_WATCHDOG_STACK, NULL, 2, NULL) != pdPASS)
    {
        ESP_LOGE(TAG, "Failed to create peer watchdog task");
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "Automations initialized: %d rules, %d peers", s_rule_count, s_peer_count);
    return ESP_OK;
}

esp_err_t um_automations_reload(void)
{
    load_rules_from_file();
    /* После перечитывания правила на константах должны примениться сразу. */
    return um_automations_apply_initial();
}

esp_err_t um_automations_apply_initial(void)
{
    if (!s_lock)
        return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE)
        return ESP_ERR_TIMEOUT;

    if (s_enabled)
    {
        seed_const_terms_locked();
        recompute_rules_locked();
    }

    xSemaphoreGive(s_lock);
    return ESP_OK;
}

bool um_automations_has_const_ref(const char *name)
{
    if (!name || !name[0] || !s_lock)
        return false;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        /* Не даём удалить константу, если не смогли проверить правила. */
        ESP_LOGW(TAG, "has_const_ref: lock timeout, assuming reference exists");
        return true;
    }

    bool found = false;
    for (uint8_t i = 0; i < s_rule_count && !found; i++)
    {
        const um_automation_condition_t *cond = &s_rules[i].condition;
        for (int t = 0; t < cond->term_count; t++)
        {
            const um_automation_term_t *term = &cond->terms[t];
            if ((term->flags & UM_AUTO_TERM_SOURCE_CONST) &&
                strcmp(term->subtype, name) == 0)
            {
                found = true;
                break;
            }
            if (term->value_const[0] && strcmp(term->value_const, name) == 0)
            {
                found = true;
                break;
            }
        }
    }

    xSemaphoreGive(s_lock);
    return found;
}

static esp_err_t write_rules_json(const um_automation_rule_t *rules, uint8_t count)
{
    cJSON *root = build_rules_json(rules, count);
    if (!root)
        return ESP_ERR_NO_MEM;

    char *json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json_str)
        return ESP_ERR_NO_MEM;

    esp_err_t err = um_storage_write_json(AUTOMATIONS_FILE, json_str);
    free(json_str);

    if (err == ESP_OK)
        ESP_LOGI(TAG, "Saved %d rules", count);
    else
        ESP_LOGE(TAG, "Failed to write automations file: %s", esp_err_to_name(err));
    return err;
}

esp_err_t um_automations_save(void)
{
    if (!s_lock)
        return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE)
        return ESP_ERR_TIMEOUT;

    esp_err_t err = write_rules_json(s_rules, s_rule_count);
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t um_automations_add_rule(cJSON *rule_json)
{
    if (!s_lock)
        return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE)
        return ESP_ERR_TIMEOUT;

    um_automation_rule_t rule;
    esp_err_t err = parse_rule(rule_json, &rule);
    if (err != ESP_OK)
    {
        xSemaphoreGive(s_lock);
        return err;
    }

    if (s_rule_count >= UM_AUTOMATIONS_MAX_RULES)
    {
        xSemaphoreGive(s_lock);
        ESP_LOGE(TAG, "Max rules reached (%d)", UM_AUTOMATIONS_MAX_RULES);
        return ESP_ERR_NO_MEM;
    }

    /* Staging только на время записи: не держим вторую копию правил в BSS. */
    um_automation_rule_t *next = malloc(sizeof(s_rules));
    if (!next)
    {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }
    memcpy(next, s_rules, sizeof(s_rules));
    if (rule.id == 0)
        rule.id = next_rule_id_locked();
    uint8_t count = s_rule_count + 1;
    next[s_rule_count] = rule;

    err = write_rules_json(next, count);
    if (err == ESP_OK)
    {
        memcpy(s_rules, next, sizeof(s_rules));
        s_rule_count = count;
        clear_rule_state(count - 1);
        /* Новое правило на константах должно примениться без событий датчиков. */
        seed_const_terms_locked();
        recompute_rules_locked();
    }

    free(next);
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t um_automations_remove_rule(uint32_t id)
{
    if (!s_lock)
        return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE)
        return ESP_ERR_TIMEOUT;

    int8_t target = -1;
    for (uint8_t i = 0; i < s_rule_count; i++)
    {
        if (s_rules[i].id == id)
        {
            target = (int8_t)i;
            break;
        }
    }
    if (target < 0)
    {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_FOUND;
    }

    um_automation_rule_t *next = malloc(sizeof(s_rules));
    if (!next)
    {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }
    memcpy(next, s_rules, sizeof(s_rules));
    for (uint8_t j = (uint8_t)target; j + 1 < s_rule_count; j++)
        next[j] = next[j + 1];
    uint8_t count = s_rule_count - 1;
    memset(&next[count], 0, sizeof(next[count]));

    esp_err_t err = write_rules_json(next, count);
    if (err == ESP_OK)
    {
        memcpy(s_rules, next, sizeof(s_rules));
        s_rule_count = count;
        clear_all_state();
        seed_const_terms_locked();
        recompute_rules_locked();
        ESP_LOGI(TAG, "Rule %u removed", id);
    }

    free(next);
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t um_automations_update_rule(uint32_t id, cJSON *rule_json)
{
    if (!s_lock)
        return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE)
        return ESP_ERR_TIMEOUT;

    um_automation_rule_t rule;
    esp_err_t err = parse_rule(rule_json, &rule);
    if (err != ESP_OK)
    {
        xSemaphoreGive(s_lock);
        return err;
    }

    int8_t target = -1;
    for (uint8_t i = 0; i < s_rule_count; i++)
    {
        if (s_rules[i].id == id)
        {
            target = (int8_t)i;
            break;
        }
    }
    if (target < 0)
    {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_FOUND;
    }

    /* PUT без поля active не должен случайно включить выключенное правило */
    cJSON *active = cJSON_GetObjectItem(rule_json, "active");
    if (!cJSON_IsBool(active) && !cJSON_IsNumber(active))
        rule.active = s_rules[target].active;
    rule.id = id;

    um_automation_rule_t *next = malloc(sizeof(s_rules));
    if (!next)
    {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }
    memcpy(next, s_rules, sizeof(s_rules));
    next[target] = rule;

    err = write_rules_json(next, s_rule_count);
    if (err == ESP_OK)
    {
        memcpy(s_rules, next, sizeof(s_rules));
        clear_rule_state((uint8_t)target);
        seed_const_terms_locked();
        recompute_rules_locked();
    }

    free(next);
    xSemaphoreGive(s_lock);
    return err;
}

esp_err_t um_automations_set_rule_active(uint32_t id, bool active)
{
    if (!s_lock)
        return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE)
        return ESP_ERR_TIMEOUT;

    int8_t target = -1;
    for (uint8_t i = 0; i < s_rule_count; i++)
    {
        if (s_rules[i].id == id)
        {
            target = (int8_t)i;
            break;
        }
    }
    if (target < 0)
    {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_FOUND;
    }

    um_automation_rule_t *next = malloc(sizeof(s_rules));
    if (!next)
    {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }
    memcpy(next, s_rules, sizeof(s_rules));
    next[target].active = active;

    esp_err_t err = write_rules_json(next, s_rule_count);
    if (err == ESP_OK)
    {
        memcpy(s_rules, next, sizeof(s_rules));
        /* При смене активности старое состояние условия больше недействительно */
        clear_rule_state((uint8_t)target);
        seed_const_terms_locked();
        recompute_rules_locked();
        ESP_LOGI(TAG, "Rule %u %s", id, active ? "activated" : "deactivated");
    }

    free(next);
    xSemaphoreGive(s_lock);
    return err;
}

char *um_automations_get_config_json(void)
{
    if (!s_lock)
        return NULL;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE)
        return NULL;
    cJSON *root = build_rules_json(s_rules, s_rule_count);
    xSemaphoreGive(s_lock);
    if (!root)
        return NULL;
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json;
}
