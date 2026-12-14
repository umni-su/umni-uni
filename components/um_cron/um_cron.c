// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <math.h>
#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"

#include "base_config.h"
#include "um_cron.h"

static const char *TAG = "cron";

#if UM_FEATURE_ENABLED(CRON)

#include "um_storage.h"
#include "um_capabilities.h"
#include "um_helpers.h"
#include "um_consts.h"

#if UM_FEATURE_ENABLED(OUTPUTS)
#include "um_dio.h"
#endif
#if UM_FEATURE_ENABLED(OC1) || UM_FEATURE_ENABLED(OC2)
#include "um_opencollectors.h"
#endif
#if UM_FEATURE_ENABLED(OPENTHERM)
#include "um_opentherm.h"
#endif

#define CRON_FILE "/spiffs/cron.json"

#define CRON_TASK_STACK 4096
#define CRON_TASK_PRIORITY 2
#define CRON_NTP_POLL_MS 2000
#define CRON_WAIT_LOG_MS 60000 // раз в минуту сообщать, что ждём NTP

#define FLAG_ACTIVE 0x01
#define FLAG_DOM_ANY 0x02
#define FLAG_DOW_ANY 0x04

#define ACT_BOOL 0
#define ACT_SET 1
#define ACT_TOGGLE 2
#define ACT_CONST_NUM 3
#define ACT_CONST_BOOL 4

#define SUB_NONE 0
#define SUB_CH 1
#define SUB_DHW 2
#define SUB_CH_SP 3
#define SUB_DHW_SP 4

typedef struct
{
    uint8_t cap;
    uint8_t subtype;
    uint8_t kind;
    uint8_t value;
    uint8_t cref; // 0 = литерал, иначе индекс+1 в таблице имён констант
    double value_d; // значение для ACT_CONST_NUM/ACT_CONST_BOOL
} um_cron_action_t;

typedef struct
{
    char name[UM_CRON_NAME_MAX];
    char expr[UM_CRON_EXPR_MAX];
    uint64_t minute_bits;
    uint32_t hour_bits;
    uint32_t dom_bits;
    uint16_t month_bits;
    uint8_t dow_bits;
    uint8_t flags;
    uint8_t action_count;
    um_cron_action_t actions[UM_CRON_MAX_ACTIONS];
} um_cron_rule_t;

static um_cron_rule_t s_rules[UM_CRON_MAX_RULES];
static uint8_t s_rule_count = 0;

/* Таблица имён констант, на которые ссылаются уставки. */
static char s_refs[UM_CONSTS_MAX][UM_CONSTS_NAME_MAX];
/* Снимок ссылок на минуту срабатывания, чтобы смена конфига не влияла
 * на уже собранный snapshot действий. */
static char s_exec_refs[UM_CONSTS_MAX][UM_CONSTS_NAME_MAX];
static uint8_t s_ref_count = 0;
static uint8_t s_exec_ref_count = 0;

static SemaphoreHandle_t s_lock = NULL;
static TaskHandle_t s_task = NULL;
static int64_t s_last_minute = -1;
static volatile bool s_skip_minute = false;
static bool s_stack_logged = false;

/* Диагностика последнего срабатывания (защищено s_lock). */
static um_cron_status_t s_status;

static const char *parse_uint(const char *p, int min, int max, int *out)
{
    if (!p || *p < '0' || *p > '9')
        return NULL;
    int value = 0;
    while (*p >= '0' && *p <= '9')
    {
        value = value * 10 + (*p - '0');
        if (value > 10000)
            return NULL;
        p++;
    }
    if (value < min || value > max)
        return NULL;
    *out = value;
    return p;
}

static esp_err_t parse_piece(const char *s, int min, int max, uint64_t *bits)
{
    int start = 0;
    int stop = 0;
    int step = 1;
    const char *p = parse_uint(s, min, max, &start);
    if (!p)
        return ESP_ERR_INVALID_ARG;
    stop = start;
    if (*p == '-')
    {
        p = parse_uint(p + 1, min, max, &stop);
        if (!p || stop < start)
            return ESP_ERR_INVALID_ARG;
    }
    if (*p == '/')
    {
        p = parse_uint(p + 1, 1, max - min + 1, &step);
        if (!p)
            return ESP_ERR_INVALID_ARG;
    }
    if (*p != '\0')
        return ESP_ERR_INVALID_ARG;
    for (int v = start; v <= stop; v += step)
        *bits |= (1ULL << v);
    return ESP_OK;
}

static esp_err_t parse_field(const char *field, int min, int max,
                             uint64_t *bits, bool *any)
{
    *bits = 0;
    if (any)
        *any = false;
    if (!field || !*field)
        return ESP_ERR_INVALID_ARG;

    char segment[24];
    const char *p = field;
    while (*p)
    {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        if (len == 0 || len >= sizeof(segment))
            return ESP_ERR_INVALID_ARG;
        memcpy(segment, p, len);
        segment[len] = '\0';

        if (segment[0] == '*')
        {
            int step = 1;
            if (segment[1] == '/')
            {
                const char *end = parse_uint(segment + 2, 1, max - min + 1, &step);
                if (!end || *end != '\0')
                    return ESP_ERR_INVALID_ARG;
            }
            else if (segment[1] != '\0')
            {
                return ESP_ERR_INVALID_ARG;
            }
            for (int v = min; v <= max; v += step)
                *bits |= (1ULL << v);
            if (any)
                *any = true;
        }
        else if (parse_piece(segment, min, max, bits) != ESP_OK)
        {
            return ESP_ERR_INVALID_ARG;
        }
        p = comma ? comma + 1 : p + len;
    }
    return *bits ? ESP_OK : ESP_ERR_INVALID_ARG;
}

static esp_err_t parse_cron(const char *expr, um_cron_rule_t *rule)
{
    char buf[UM_CRON_EXPR_MAX];
    size_t len = expr ? strlen(expr) : 0;
    if (len == 0 || len >= sizeof(buf))
        return ESP_ERR_INVALID_ARG;
    memcpy(buf, expr, len + 1);

    char *fields[5];
    int count = 0;
    char *p = buf;
    while (*p && count < 5)
    {
        while (*p == ' ' || *p == '\t')
            p++;
        if (!*p)
            break;
        fields[count++] = p;
        while (*p && *p != ' ' && *p != '\t')
            p++;
        if (*p)
            *p++ = '\0';
    }
    while (*p == ' ' || *p == '\t')
        p++;
    if (count != 5 || *p != '\0')
        return ESP_ERR_INVALID_ARG;

    bool dom_any = false;
    bool dow_any = false;
    uint64_t minute_bits = 0;
    uint64_t hour_bits = 0;
    uint64_t dom_bits = 0;
    uint64_t month_bits = 0;
    uint64_t dow_bits = 0;

    if (parse_field(fields[0], 0, 59, &minute_bits, NULL) != ESP_OK ||
        parse_field(fields[1], 0, 23, &hour_bits, NULL) != ESP_OK ||
        parse_field(fields[2], 1, 31, &dom_bits, &dom_any) != ESP_OK ||
        parse_field(fields[3], 1, 12, &month_bits, NULL) != ESP_OK ||
        parse_field(fields[4], 0, 7, &dow_bits, &dow_any) != ESP_OK)
    {
        return ESP_ERR_INVALID_ARG;
    }

    rule->minute_bits = minute_bits;
    rule->hour_bits = (uint32_t)hour_bits;
    rule->dom_bits = (uint32_t)dom_bits;
    rule->month_bits = (uint16_t)month_bits;

    if (dow_bits & (1ULL << 7))
    {
        dow_bits |= 1ULL;
        dow_bits &= ~(1ULL << 7);
    }
    rule->dow_bits = (uint8_t)dow_bits;

    if (dom_any)
        rule->flags |= FLAG_DOM_ANY;
    if (dow_any)
        rule->flags |= FLAG_DOW_ANY;

    memcpy(rule->expr, expr, len + 1);
    return ESP_OK;
}

static const char *subtype_key(uint8_t subtype)
{
    switch (subtype)
    {
    case SUB_CH:
        return "ch";
    case SUB_DHW:
        return "dhw";
    case SUB_CH_SP:
        return "ch_sp";
    case SUB_DHW_SP:
        return "dhw_sp";
    default:
        return NULL;
    }
}

static bool ot_subtype_from_key(const char *key, uint8_t *subtype, uint8_t *kind)
{
    if (strcmp(key, "ch") == 0)
    {
        *subtype = SUB_CH;
        *kind = ACT_BOOL;
        return true;
    }
    if (strcmp(key, "dhw") == 0)
    {
        *subtype = SUB_DHW;
        *kind = ACT_BOOL;
        return true;
    }
    if (strcmp(key, "ch_sp") == 0)
    {
        *subtype = SUB_CH_SP;
        *kind = ACT_SET;
        return true;
    }
    if (strcmp(key, "dhw_sp") == 0)
    {
        *subtype = SUB_DHW_SP;
        *kind = ACT_SET;
        return true;
    }
    return false;
}

static um_capability_t cap_from_key(const char *key, uint8_t *subtype, uint8_t *kind)
{
    if (strlen(key) == 4 && strncmp(key, "out", 3) == 0 &&
        key[3] >= '1' && key[3] <= '8')
    {
        *subtype = SUB_NONE;
        *kind = ACT_BOOL;
        return (um_capability_t)(UM_CAP_OUT1 + (key[3] - '1'));
    }
    if (strcmp(key, "oc1") == 0)
    {
        *subtype = SUB_NONE;
        *kind = ACT_BOOL;
        return UM_CAP_OC1;
    }
    if (strcmp(key, "oc2") == 0)
    {
        *subtype = SUB_NONE;
        *kind = ACT_BOOL;
        return UM_CAP_OC2;
    }
    return UM_CAP_NONE;
}

static const char *safe_cap_name(um_capability_t cap)
{
    const char *name = um_capabilities_get_name(cap);
    return name ? name : "unknown";
}

typedef struct
{
    um_cron_rule_t *rule;
    char (*refs)[UM_CONSTS_NAME_MAX];
    uint8_t *ref_count;
} cron_parse_ctx_t;

static int ref_intern(cron_parse_ctx_t *ctx, const char *name)
{
    if (!ctx || !ctx->refs || !ctx->ref_count || !name || !name[0])
        return -1;
    if (strlen(name) >= UM_CONSTS_NAME_MAX)
    {
        ESP_LOGW(TAG, "Const name is too long: %s", name);
        return -1;
    }
    if (!um_consts_exists(name))
    {
        ESP_LOGW(TAG, "Unknown const in cron action: %s", name);
        return -1;
    }
    for (uint8_t i = 0; i < *ctx->ref_count; i++)
    {
        if (strcmp(ctx->refs[i], name) == 0)
            return (int)i;
    }
    if (*ctx->ref_count >= UM_CONSTS_MAX)
    {
        ESP_LOGW(TAG, "Too many const references (max %d)", UM_CONSTS_MAX);
        return -1;
    }
    strlcpy(ctx->refs[*ctx->ref_count], name, UM_CONSTS_NAME_MAX);
    return (int)(*ctx->ref_count)++;
}

static esp_err_t add_const_action(cron_parse_ctx_t *ctx, const char *name,
                                  cJSON *value)
{
    um_cron_rule_t *rule = ctx ? ctx->rule : NULL;
    if (!rule || !name || !name[0] || !value)
        return ESP_ERR_INVALID_ARG;
    if (rule->action_count >= UM_CRON_MAX_ACTIONS)
    {
        ESP_LOGW(TAG, "Too many actions in rule %s, skipping const", rule->name);
        return ESP_ERR_NO_MEM;
    }

    um_const_t c;
    if (um_consts_get(name, &c) != ESP_OK)
    {
        ESP_LOGW(TAG, "Rule %s: unknown const %s", rule->name, name);
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t kind;
    double v;
    if (c.type == UM_CONST_TYPE_BOOL)
    {
        if (cJSON_IsBool(value))
            v = cJSON_IsTrue(value) ? 1.0 : 0.0;
        else if (cJSON_IsNumber(value) &&
                 (value->valuedouble == 0.0 || value->valuedouble == 1.0))
            v = value->valuedouble;
        else
        {
            ESP_LOGW(TAG, "Rule %s: const %s must be boolean", rule->name, name);
            return ESP_ERR_INVALID_ARG;
        }
        kind = ACT_CONST_BOOL;
    }
    else
    {
        if (!cJSON_IsNumber(value) || !isfinite(value->valuedouble))
        {
            ESP_LOGW(TAG, "Rule %s: const %s must be a number", rule->name, name);
            return ESP_ERR_INVALID_ARG;
        }
        v = value->valuedouble;
        if ((c.has_min && v < c.min) || (c.has_max && v > c.max))
        {
            ESP_LOGW(TAG, "Rule %s: const %s value %.3f is out of range",
                     rule->name, name, v);
            return ESP_ERR_INVALID_ARG;
        }
        kind = ACT_CONST_NUM;
    }

    int ref = ref_intern(ctx, name);
    if (ref < 0)
        return ESP_ERR_INVALID_ARG;

    uint8_t cref = (uint8_t)(ref + 1);
    for (uint8_t i = 0; i < rule->action_count; i++)
    {
        const um_cron_action_t *a = &rule->actions[i];
        if ((a->kind == ACT_CONST_NUM || a->kind == ACT_CONST_BOOL) &&
            a->cref == cref)
        {
            ESP_LOGW(TAG, "Rule %s: duplicate const action %s", rule->name, name);
            return ESP_ERR_INVALID_ARG;
        }
    }

    um_cron_action_t dst;
    memset(&dst, 0, sizeof(dst));
    dst.kind = kind;
    dst.cref = cref;
    dst.value_d = v;
    rule->actions[rule->action_count++] = dst;
    return ESP_OK;
}

static esp_err_t fill_action(cron_parse_ctx_t *ctx, um_capability_t cap,
                             uint8_t subtype, uint8_t kind,
                             cJSON *value, um_cron_action_t *dst){
    if (!um_capabilities_has(cap))
    {
        ESP_LOGW(TAG, "Capability %s is not enabled, skipping action", safe_cap_name(cap));
        return ESP_ERR_NOT_SUPPORTED;
    }
    memset(dst, 0, sizeof(*dst));
    dst->cap = (uint8_t)cap;
    dst->subtype = subtype;
    dst->kind = kind;

    if (kind == ACT_BOOL)
    {
        if (cJSON_IsString(value) && value->valuestring &&
            strcmp(value->valuestring, "toggle") == 0)
        {
            dst->kind = ACT_TOGGLE;
            dst->value = 0;
            return ESP_OK;
        }
        if (cJSON_IsBool(value))
            dst->value = cJSON_IsTrue(value) ? 1 : 0;
        else if (cJSON_IsNumber(value))
            dst->value = value->valueint != 0 ? 1 : 0;
        else
        {
            ESP_LOGW(TAG, "Action %s must be boolean or \"toggle\"", safe_cap_name(cap));
            return ESP_ERR_INVALID_ARG;
        }
    }
    else
    {
        /* Строка в уставке — имя локальной константы, значение берётся
         * в момент срабатывания расписания. */
        if (cJSON_IsString(value) && value->valuestring && value->valuestring[0])
        {
            int ref = ref_intern(ctx, value->valuestring);
            if (ref < 0)
                return ESP_ERR_INVALID_ARG;
            dst->cref = (uint8_t)(ref + 1);
            dst->value = 0;
            return ESP_OK;
        }
        if (!cJSON_IsNumber(value))
        {
            ESP_LOGW(TAG, "Setpoint for %s must be a number or const name",
                     safe_cap_name(cap));
            return ESP_ERR_INVALID_ARG;
        }
        int temp = (int)value->valuedouble;
        if (temp < 0)
            temp = 0;
        if (temp > 100)
            temp = 100;
        dst->value = (uint8_t)temp;
    }
    return ESP_OK;
}

static esp_err_t add_action(cron_parse_ctx_t *ctx, um_capability_t cap,
                            uint8_t subtype, uint8_t kind, cJSON *value)
{
    um_cron_rule_t *rule = ctx ? ctx->rule : NULL;
    if (!rule)
        return ESP_ERR_INVALID_ARG;
    if (rule->action_count >= UM_CRON_MAX_ACTIONS)
    {
        ESP_LOGW(TAG, "Too many actions in rule %s, skipping", rule->name);
        return ESP_ERR_NO_MEM;
    }
    um_cron_action_t dst;
    esp_err_t err = fill_action(ctx, cap, subtype, kind, value, &dst);
    if (err != ESP_OK)
        return err;
    rule->actions[rule->action_count++] = dst;
    return ESP_OK;
}

static esp_err_t parse_actions(cJSON *actions, cron_parse_ctx_t *ctx)
{
    if (!cJSON_IsObject(actions) || !ctx || !ctx->rule)
        return ESP_ERR_INVALID_ARG;

    um_cron_rule_t *rule = ctx->rule;
    esp_err_t first_err = ESP_OK;

    for (cJSON *item = actions->child; item; item = item->next)
    {
        const char *key = item->string;
        if (!key)
            continue;

        if (strcmp(key, "const") == 0)
        {
            if (!cJSON_IsObject(item))
            {
                ESP_LOGW(TAG, "Rule %s: const actions must be an object", rule->name);
                continue;
            }
            for (cJSON *cv = item->child; cv; cv = cv->next)
            {
                if (!cv->string)
                    continue;
                esp_err_t err = add_const_action(ctx, cv->string, cv);
                if (err != ESP_OK && first_err == ESP_OK)
                    first_err = err;
                if (rule->action_count >= UM_CRON_MAX_ACTIONS)
                    break;
            }
        }
        else if (strcmp(key, "opentherm") == 0)
        {
            if (!cJSON_IsObject(item))
            {
                ESP_LOGW(TAG, "Rule %s: opentherm actions must be an object", rule->name);
                continue;
            }
            for (cJSON *ot = item->child; ot; ot = ot->next)
            {
                uint8_t subtype = SUB_NONE;
                uint8_t kind = ACT_BOOL;
                if (!ot_subtype_from_key(ot->string ? ot->string : "", &subtype, &kind))
                {
                    ESP_LOGW(TAG, "Rule %s: unknown opentherm action %s",
                             rule->name, ot->string ? ot->string : "?");
                    continue;
                }
                esp_err_t err = add_action(ctx, UM_CAP_OPENTHERM, subtype, kind, ot);
                if (err != ESP_OK && first_err == ESP_OK)
                    first_err = err;
                if (rule->action_count >= UM_CRON_MAX_ACTIONS)
                    break;
            }
        }
        else
        {
            uint8_t subtype = SUB_NONE;
            uint8_t kind = ACT_BOOL;
            um_capability_t cap = cap_from_key(key, &subtype, &kind);
            if (cap == UM_CAP_NONE)
            {
                ESP_LOGW(TAG, "Rule %s: unknown action capability %s", rule->name, key);
                continue;
            }
            esp_err_t err = add_action(ctx, cap, subtype, kind, item);
            if (err != ESP_OK && first_err == ESP_OK)
                first_err = err;
        }
        if (rule->action_count >= UM_CRON_MAX_ACTIONS)
            break;
    }

    /* Ошибки разбора действий нельзя проглатывать: иначе PUT вернёт успех,
     * а правило сохранится без части действий (например, без const).
     * Выключенная в прошивке capability — не ошибка, такое действие
     * по-прежнему пропускается с предупреждением. */
    if (first_err != ESP_OK && first_err != ESP_ERR_NOT_SUPPORTED)
        return first_err;

    return rule->action_count > 0 ? ESP_OK : ESP_ERR_INVALID_ARG;
}

static esp_err_t parse_rule(cJSON *item, um_cron_rule_t *out, cron_parse_ctx_t *ctx)
{
    if (!cJSON_IsObject(item) || !out || !ctx)
        return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    ctx->rule = out;

    cJSON *name = cJSON_GetObjectItem(item, "name");
    if (!cJSON_IsString(name) || !name->valuestring[0])
        return ESP_ERR_INVALID_ARG;
    strncpy(out->name, name->valuestring, sizeof(out->name) - 1);
    out->name[sizeof(out->name) - 1] = '\0';

    cJSON *active = cJSON_GetObjectItem(item, "active");
    if (!active || cJSON_IsTrue(active) || (cJSON_IsNumber(active) && active->valueint != 0))
        out->flags |= FLAG_ACTIVE;

    cJSON *expr = cJSON_GetObjectItem(item, "cron");
    if (!cJSON_IsString(expr) || parse_cron(expr->valuestring, out) != ESP_OK)
    {
        ESP_LOGW(TAG, "Rule %s: invalid cron expression", out->name);
        return ESP_ERR_INVALID_ARG;
    }
    return parse_actions(cJSON_GetObjectItem(item, "actions"), ctx);
}

static bool resolve_setpoint(const um_cron_action_t *action, uint8_t *out)
{
    if (!action || !out)
        return false;
    int value = action->value;
    if (action->cref)
    {
        if (action->cref > s_exec_ref_count)
            return false;
        const char *name = s_exec_refs[action->cref - 1];
        double v = 0.0;
        if (um_consts_get_value(name, &v) != ESP_OK)
        {
            ESP_LOGW(TAG, "Const %s is not found, setpoint skipped", name);
            return false;
        }
        value = (int)v;
    }
    if (value < 0)
        value = 0;
    if (value > 100)
        value = 100;
    *out = (uint8_t)value;
    return true;
}

static void execute_action(const um_cron_action_t *action)
{
    if (action->kind == ACT_CONST_NUM || action->kind == ACT_CONST_BOOL)
        return;

    if (action->subtype == SUB_NONE)
    {
#if UM_FEATURE_ENABLED(OUTPUTS)
        if (action->cap >= UM_CAP_OUT1 && action->cap <= UM_CAP_OUT8)
        {
            um_do_port_index_t index = (um_do_port_index_t)(action->cap - UM_CAP_OUT1);
            if (action->kind == ACT_TOGGLE)
            {
                esp_err_t err = um_dio_toggle_output((uint8_t)index);
                ESP_LOGI(TAG, "Toggle output %d: %s", (int)index + 1, esp_err_to_name(err));
            }
            else
            {
                um_dio_set_output(index, action->value ? DO_HIGH : DO_LOW);
            }
            return;
        }
#endif
#if UM_FEATURE_ENABLED(OC1)
        if (action->cap == UM_CAP_OC1)
        {
            if (action->kind == ACT_TOGGLE)
            {
                esp_err_t err = um_opencollectors_toggle(UM_OC_CHANNEL_1);
                ESP_LOGI(TAG, "Toggle OC1: %s", esp_err_to_name(err));
            }
            else
                um_opencollectors_set(UM_OC_CHANNEL_1,
                                      action->value ? UM_OC_STATE_ON : UM_OC_STATE_OFF);
            return;
        }
#endif
#if UM_FEATURE_ENABLED(OC2)
        if (action->cap == UM_CAP_OC2)
        {
            if (action->kind == ACT_TOGGLE)
            {
                esp_err_t err = um_opencollectors_toggle(UM_OC_CHANNEL_2);
                ESP_LOGI(TAG, "Toggle OC2: %s", esp_err_to_name(err));
            }
            else
                um_opencollectors_set(UM_OC_CHANNEL_2,
                                      action->value ? UM_OC_STATE_ON : UM_OC_STATE_OFF);
            return;
        }
#endif
        return;
    }

#if UM_FEATURE_ENABLED(OPENTHERM)
    if (action->cap == UM_CAP_OPENTHERM)
    {
        switch (action->subtype)
        {
        case SUB_CH:
            if (action->kind == ACT_TOGGLE)
            {
                um_ot_data_t data = um_ot_get_data();
                ESP_LOGI(TAG, "Toggle OpenTherm CH -> %d", !data.ch_en);
                um_ot_set_ch_en(!data.ch_en);
            }
            else
            {
                um_ot_set_ch_en(action->value != 0);
            }
            break;
        case SUB_DHW:
            if (action->kind == ACT_TOGGLE)
            {
                um_ot_data_t data = um_ot_get_data();
                ESP_LOGI(TAG, "Toggle OpenTherm DHW -> %d", !data.dhw_en);
                um_ot_set_dhw_en(!data.dhw_en);
            }
            else
            {
                um_ot_set_dhw_en(action->value != 0);
            }
            break;
        case SUB_CH_SP:
        {
            uint8_t setpoint = 0;
            if (resolve_setpoint(action, &setpoint))
                um_ot_set_ch_setpoint(setpoint);
            break;
        }
        case SUB_DHW_SP:
        {
            uint8_t setpoint = 0;
            if (resolve_setpoint(action, &setpoint))
                um_ot_set_dhw_setpoint(setpoint);
            break;
        }
        default:
            break;
        }
    }
#endif
}

static bool rule_matches(const um_cron_rule_t *rule, const struct tm *tm)
{
    if (!(rule->flags & FLAG_ACTIVE))
        return false;
    if (!((rule->minute_bits >> tm->tm_min) & 1ULL))
        return false;
    if (!((rule->hour_bits >> tm->tm_hour) & 1ULL))
        return false;
    if (!((rule->month_bits >> (tm->tm_mon + 1)) & 1ULL))
        return false;

    bool dom_ok = (tm->tm_mday >= 1 && tm->tm_mday <= 31) &&
                  ((rule->dom_bits >> tm->tm_mday) & 1ULL);
    bool dow_ok = (rule->dow_bits >> tm->tm_wday) & 1ULL;
    bool dom_any = (rule->flags & FLAG_DOM_ANY) != 0;
    bool dow_any = (rule->flags & FLAG_DOW_ANY) != 0;

    bool date_ok = (!dom_any && !dow_any) ? (dom_ok || dow_ok) : (dom_ok && dow_ok);
    return date_ok;
}

static void cron_status_set_error(const char *err)
{
    if (!s_lock)
        return;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(200)) != pdTRUE)
        return;
    strlcpy(s_status.last_error, err ? err : "", sizeof(s_status.last_error));
    xSemaphoreGive(s_lock);
}

static void cron_status_set_fire(int64_t unix_ts, const struct tm *tm,
                                 uint16_t actions)
{
    if (!s_lock || !tm)
        return;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(200)) != pdTRUE)
        return;
    s_status.last_fire_unix = unix_ts;
    s_status.last_fire_actions = actions;
    strftime(s_status.last_fire_local, sizeof(s_status.last_fire_local),
             "%Y-%m-%d %H:%M:%S", tm);
    xSemaphoreGive(s_lock);
}

static void cron_task(void *arg)
{
    (void)arg;

    /* Ожидание NTP видно в журнале: без него задача просто молчит, и это
     * выглядит как «cron не работает». */
    TickType_t wait_started = xTaskGetTickCount();
    TickType_t last_wait_log = wait_started;
    while (!um_helpers_is_ntp_synced())
    {
        TickType_t now_tick = xTaskGetTickCount();
        if ((now_tick - last_wait_log) >= pdMS_TO_TICKS(CRON_WAIT_LOG_MS))
        {
            last_wait_log = now_tick;
            ESP_LOGW(TAG, "Waiting for NTP sync before scheduling (%d rule(s), %u s)",
                     s_rule_count, (unsigned)((now_tick - wait_started) / configTICK_RATE_HZ));
        }
        vTaskDelay(pdMS_TO_TICKS(CRON_NTP_POLL_MS));
    }

    time_t now = time(NULL);
    s_last_minute = (int64_t)(now / 60);
    ESP_LOGI(TAG, "Cron started after NTP sync, timestamp=%lld", (long long)now);

    while (1)
    {
        now = time(NULL);
        int64_t delay_s = 60 - (int64_t)(now % 60);
        if (delay_s < 1)
            delay_s = 1;
        if (delay_s > 60)
            delay_s = 60;
        vTaskDelay(pdMS_TO_TICKS((uint32_t)delay_s * 1000));

        now = time(NULL);
        int64_t minute = (int64_t)(now / 60);
        bool skip_current = s_skip_minute;
        s_skip_minute = false;
        if (minute <= s_last_minute || skip_current)
        {
            if (skip_current)
            {
                struct tm skipped;
                if (localtime_r(&now, &skipped) != NULL)
                {
                    ESP_LOGI(TAG, "Minute %02d:%02d skipped after config reload",
                             skipped.tm_hour, skipped.tm_min);
                }
            }
            s_last_minute = minute;
            continue;
        }
        s_last_minute = minute;

        struct tm timeinfo;
        if (localtime_r(&now, &timeinfo) == NULL)
            continue;

        um_cron_action_t snapshot[UM_CRON_MAX_ACTIONS];
        uint8_t total = 0;

        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(500)) == pdTRUE)
        {
            for (uint8_t i = 0; i < s_rule_count; i++)
            {
                if (!rule_matches(&s_rules[i], &timeinfo))
                    continue;
                for (uint8_t j = 0; j < s_rules[i].action_count; j++)
                {
                    if (total >= UM_CRON_MAX_ACTIONS)
                        break;
                    snapshot[total++] = s_rules[i].actions[j];
                }
            }
            memcpy(s_exec_refs, s_refs, sizeof(s_refs));
            s_exec_ref_count = s_ref_count;
            xSemaphoreGive(s_lock);
        }
        else
        {
            ESP_LOGW(TAG, "Rules lock timeout, skipping minute");
            continue;
        }

        um_const_set_t const_sets[UM_CRON_MAX_ACTIONS];
        size_t const_count = 0;

        for (uint8_t i = 0; i < total; i++)
        {
            const um_cron_action_t *action = &snapshot[i];
            if (action->kind != ACT_CONST_NUM && action->kind != ACT_CONST_BOOL)
                continue;
            if (!action->cref || action->cref > s_exec_ref_count ||
                const_count >= UM_CRON_MAX_ACTIONS)
                continue;
            const_sets[const_count].name = s_exec_refs[action->cref - 1];
            const_sets[const_count].value = action->value_d;
            const_count++;
        }

        if (const_count > 0)
        {
            cron_status_set_error(NULL);
            esp_err_t err = um_consts_set_values(const_sets, const_count);
            if (err != ESP_OK)
            {
                ESP_LOGW(TAG, "Failed to apply %u const(s): %s",
                         (unsigned)const_count, esp_err_to_name(err));
                cron_status_set_error(esp_err_to_name(err));
            }
            else
            {
                /* Имена и значения в логе: иначе не понять, что именно
                 * записалось, а RAM-журнал быстро вытесняется. */
                char applied[80];
                size_t off = 0;
                applied[0] = '\0';
                for (size_t i = 0; i < const_count && off < sizeof(applied); i++)
                {
                    int n = snprintf(applied + off, sizeof(applied) - off,
                                     "%s%s=%g", i ? " " : "",
                                     const_sets[i].name, const_sets[i].value);
                    if (n < 0)
                        break;
                    off += (size_t)n;
                }
                ESP_LOGI(TAG, "Applied %u const(s): %s",
                         (unsigned)const_count, applied);
            }
        }

        for (uint8_t i = 0; i < total; i++)
        {
            const um_cron_action_t *action = &snapshot[i];
            if (action->kind == ACT_CONST_NUM || action->kind == ACT_CONST_BOOL)
                continue;
            execute_action(action);
        }

        if (total > 0)
        {
            ESP_LOGI(TAG, "Fired %d action(s) at %02d:%02d",
                     total, timeinfo.tm_hour, timeinfo.tm_min);
            cron_status_set_fire((int64_t)now, &timeinfo, total);
        }

        if (!s_stack_logged)
        {
            ESP_LOGI(TAG, "Cron task stack high-water: %u bytes",
                     (unsigned)uxTaskGetStackHighWaterMark(NULL));
            s_stack_logged = true;
        }
    }
}

static void clear_rules(void)
{
    memset(s_rules, 0, sizeof(s_rules));
    s_rule_count = 0;
    memset(s_refs, 0, sizeof(s_refs));
    s_ref_count = 0;
    s_skip_minute = true;
}

static cJSON *build_actions_json_locked(const um_cron_rule_t *rule,
                                        char (*refs)[UM_CONSTS_NAME_MAX])
{
    cJSON *obj = cJSON_CreateObject();
    if (!obj)
        return NULL;
    cJSON *ot = NULL;
    cJSON *const_obj = NULL;

    for (uint8_t i = 0; i < rule->action_count; i++)
    {
        const um_cron_action_t *action = &rule->actions[i];
        const char *ref_name = NULL;
        if (action->cref)
        {
            if (!refs || action->cref > UM_CONSTS_MAX)
                continue;
            ref_name = refs[action->cref - 1];
        }

        if (action->kind == ACT_CONST_NUM || action->kind == ACT_CONST_BOOL)
        {
            if (!ref_name || !ref_name[0])
                continue;
            if (!const_obj)
            {
                const_obj = cJSON_CreateObject();
                if (!const_obj)
                    break;
                cJSON_AddItemToObject(obj, "const", const_obj);
            }
            if (action->kind == ACT_CONST_BOOL)
                cJSON_AddBoolToObject(const_obj, ref_name, action->value_d != 0.0);
            else
                cJSON_AddNumberToObject(const_obj, ref_name, action->value_d);
            continue;
        }

        if (action->cap == UM_CAP_OPENTHERM)
        {
            const char *key = subtype_key(action->subtype);
            if (!key)
                continue;
            if (!ot)
            {
                ot = cJSON_CreateObject();
                if (!ot)
                    break;
                cJSON_AddItemToObject(obj, "opentherm", ot);
            }
            if (action->kind == ACT_TOGGLE)
                cJSON_AddStringToObject(ot, key, "toggle");
            else if (action->kind == ACT_BOOL)
                cJSON_AddBoolToObject(ot, key, action->value != 0);
            else if (ref_name)
                cJSON_AddStringToObject(ot, key, ref_name);
            else
                cJSON_AddNumberToObject(ot, key, action->value);
        }
        else
        {
            const char *key = safe_cap_name((um_capability_t)action->cap);
            if (action->kind == ACT_TOGGLE)
                cJSON_AddStringToObject(obj, key, "toggle");
            else if (action->kind == ACT_BOOL)
                cJSON_AddBoolToObject(obj, key, action->value != 0);
            else if (ref_name)
                cJSON_AddStringToObject(obj, key, ref_name);
            else
                cJSON_AddNumberToObject(obj, key, action->value);
        }
    }
    return obj;
}

static cJSON *build_rules_json(const um_cron_rule_t *rules, uint8_t count,
                               char (*refs)[UM_CONSTS_NAME_MAX])
{
    cJSON *root = cJSON_CreateArray();
    if (!root)
        return NULL;

    for (uint8_t i = 0; i < count; i++)
    {
        const um_cron_rule_t *rule = &rules[i];
        cJSON *obj = cJSON_CreateObject();
        if (!obj)
            continue;
        cJSON_AddStringToObject(obj, "name", rule->name);
        cJSON_AddBoolToObject(obj, "active", (rule->flags & FLAG_ACTIVE) != 0);
        cJSON_AddStringToObject(obj, "cron", rule->expr);
        cJSON *actions = build_actions_json_locked(rule, refs);
        if (actions)
            cJSON_AddItemToObject(obj, "actions", actions);
        cJSON_AddItemToArray(root, obj);
    }
    return root;
}

static esp_err_t parse_config(cJSON *root, um_cron_rule_t *tmp,
                              char (*refs)[UM_CONSTS_NAME_MAX],
                              uint8_t *ref_count, uint8_t *out_count)
{
    if (!cJSON_IsArray(root) || !tmp || !refs || !ref_count || !out_count)
        return ESP_ERR_INVALID_ARG;

    uint8_t count = 0;
    uint8_t refs_used = 0;
    int size = cJSON_GetArraySize(root);
    if (size > UM_CRON_MAX_RULES)
    {
        ESP_LOGW(TAG, "Too many rules (%d), truncating to %d", size, UM_CRON_MAX_RULES);
        size = UM_CRON_MAX_RULES;
    }

    for (int i = 0; i < size; i++)
    {
        um_cron_rule_t rule;
        cron_parse_ctx_t ctx = {
            .rule = &rule,
            .refs = refs,
            .ref_count = &refs_used,
        };
        if (parse_rule(cJSON_GetArrayItem(root, i), &rule, &ctx) != ESP_OK)
        {
            ESP_LOGW(TAG, "Skipping invalid rule #%d", i);
            continue;
        }
        tmp[count++] = rule;
    }

    *out_count = count;
    *ref_count = refs_used;
    return ESP_OK;
}

static esp_err_t apply_config(cJSON *root)
{
    /* Staging только на время разбора: в BSS не держим вторую копию. */
    um_cron_rule_t *tx_rules = calloc(UM_CRON_MAX_RULES, sizeof(*tx_rules));
    char(*tx_refs)[UM_CONSTS_NAME_MAX] = calloc(UM_CONSTS_MAX, sizeof(*tx_refs));
    if (!tx_rules || !tx_refs)
    {
        free(tx_rules);
        free(tx_refs);
        return ESP_ERR_NO_MEM;
    }

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        free(tx_rules);
        free(tx_refs);
        return ESP_ERR_TIMEOUT;
    }

    uint8_t count = 0;
    uint8_t tx_ref_count = 0;
    esp_err_t err = parse_config(root, tx_rules, tx_refs, &tx_ref_count, &count);
    if (err != ESP_OK)
    {
        free(tx_rules);
        free(tx_refs);
        xSemaphoreGive(s_lock);
        return err;
    }

    memcpy(s_rules, tx_rules, sizeof(s_rules));
    s_rule_count = count;
    memcpy(s_refs, tx_refs, sizeof(s_refs));
    s_ref_count = tx_ref_count;
    s_skip_minute = true;
    free(tx_rules);
    free(tx_refs);
    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "Loaded %d cron rule(s), %u const ref(s)", count, s_ref_count);
    return ESP_OK;
}

static esp_err_t load_rules_from_file(void)
{
    char *json_str = um_storage_read_json_string(CRON_FILE);
    if (!json_str)
    {
        ESP_LOGI(TAG, "No cron config, starting empty");
        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE)
        {
            clear_rules();
            xSemaphoreGive(s_lock);
        }
        return ESP_OK;
    }

    cJSON *root = cJSON_Parse(json_str);
    free(json_str);

    if (!cJSON_IsArray(root))
    {
        ESP_LOGW(TAG, "Invalid cron config, ignoring");
        cJSON_Delete(root);
        if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) == pdTRUE)
        {
            clear_rules();
            xSemaphoreGive(s_lock);
        }
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = apply_config(root);
    cJSON_Delete(root);
    return err;
}

esp_err_t um_cron_init(void)
{
    if (s_task)
        return ESP_OK;

    s_lock = xSemaphoreCreateMutex();
    if (!s_lock)
    {
        ESP_LOGE(TAG, "Failed to allocate mutex");
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = load_rules_from_file();
    if (err != ESP_OK)
    {
        vSemaphoreDelete(s_lock);
        s_lock = NULL;
        return err;
    }

    if (xTaskCreate(cron_task, "cron", CRON_TASK_STACK, NULL,
                    CRON_TASK_PRIORITY, &s_task) != pdPASS)
    {
        ESP_LOGE(TAG, "Failed to create cron task");
        s_task = NULL;
        vSemaphoreDelete(s_lock);
        s_lock = NULL;
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "Cron initialized: %d rule(s), task stack %d bytes",
             s_rule_count, CRON_TASK_STACK);
    return ESP_OK;
}

esp_err_t um_cron_reload(void)
{
    if (!s_lock)
        return ESP_ERR_INVALID_STATE;
    return load_rules_from_file();
}

static esp_err_t write_rules_json(const um_cron_rule_t *rules, uint8_t count,
                                  char (*refs)[UM_CONSTS_NAME_MAX])
{
    cJSON *root = build_rules_json(rules, count, refs);
    if (!root)
        return ESP_ERR_NO_MEM;

    char *json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json_str)
        return ESP_ERR_NO_MEM;

    esp_err_t err = um_storage_write_json(CRON_FILE, json_str);
    free(json_str);

    if (err != ESP_OK)
        ESP_LOGE(TAG, "Failed to write cron config: %s", esp_err_to_name(err));
    return err;
}

esp_err_t um_cron_save(void)
{
    if (!s_lock)
        return ESP_ERR_INVALID_STATE;

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    esp_err_t err = write_rules_json(s_rules, s_rule_count, s_refs);
    xSemaphoreGive(s_lock);

    return err;
}

esp_err_t um_cron_set_config(cJSON *root)
{
    if (!s_lock)
        return ESP_ERR_INVALID_STATE;

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE)
        return ESP_ERR_TIMEOUT;

    um_cron_rule_t *tx_rules = calloc(UM_CRON_MAX_RULES, sizeof(*tx_rules));
    char(*tx_refs)[UM_CONSTS_NAME_MAX] = calloc(UM_CONSTS_MAX, sizeof(*tx_refs));
    if (!tx_rules || !tx_refs)
    {
        free(tx_rules);
        free(tx_refs);
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }

    uint8_t count = 0;
    uint8_t tx_ref_count = 0;
    esp_err_t err = parse_config(root, tx_rules, tx_refs, &tx_ref_count, &count);
    if (err != ESP_OK)
    {
        free(tx_rules);
        free(tx_refs);
        xSemaphoreGive(s_lock);
        return err;
    }

    err = write_rules_json(tx_rules, count, tx_refs);
    if (err == ESP_OK)
    {
        memcpy(s_rules, tx_rules, sizeof(s_rules));
        s_rule_count = count;
        memcpy(s_refs, tx_refs, sizeof(s_refs));
        s_ref_count = tx_ref_count;
        s_skip_minute = true;
        ESP_LOGI(TAG, "Applied %d cron rule(s), %u const ref(s)", count, s_ref_count);
    }

    free(tx_rules);
    free(tx_refs);
    xSemaphoreGive(s_lock);
    return err;
}

char *um_cron_get_config_json(void)
{
    if (!s_lock)
        return NULL;

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE)
        return NULL;
    cJSON *root = build_rules_json(s_rules, s_rule_count, s_refs);
    xSemaphoreGive(s_lock);

    if (!root)
        return NULL;
    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json;
}

esp_err_t um_cron_get_status(um_cron_status_t *out)
{
    if (!out)
        return ESP_ERR_INVALID_ARG;
    if (!s_lock)
        return ESP_ERR_INVALID_STATE;

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(500)) != pdTRUE)
        return ESP_ERR_TIMEOUT;

    *out = s_status;
    out->rule_count = s_rule_count;
    out->const_ref_count = s_ref_count;
    xSemaphoreGive(s_lock);

    out->ntp_synced = um_helpers_is_ntp_synced();
    return ESP_OK;
}

bool um_cron_has_const_ref(const char *name)
{
    if (!name || !name[0] || !s_lock)
        return false;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE)
    {
        ESP_LOGW(TAG, "has_const_ref: lock timeout, assuming reference exists");
        return true;
    }

    bool found = false;
    for (uint8_t i = 0; i < s_rule_count && !found; i++)
    {
        const um_cron_rule_t *rule = &s_rules[i];
        for (uint8_t j = 0; j < rule->action_count; j++)
        {
            uint8_t cref = rule->actions[j].cref;
            if (cref && cref <= s_ref_count &&
                strcmp(s_refs[cref - 1], name) == 0)
            {
                found = true;
                break;
            }
        }
    }

    xSemaphoreGive(s_lock);
    return found;
}

#else

esp_err_t um_cron_init(void)
{
    ESP_LOGI(TAG, "Cron feature disabled");
    return ESP_OK;
}

esp_err_t um_cron_reload(void)
{
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t um_cron_save(void)
{
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t um_cron_set_config(cJSON *root)
{
    (void)root;
    return ESP_ERR_NOT_SUPPORTED;
}

char *um_cron_get_config_json(void)
{
    return NULL;
}

esp_err_t um_cron_get_status(um_cron_status_t *out)
{
    (void)out;
    return ESP_ERR_NOT_SUPPORTED;
}

bool um_cron_has_const_ref(const char *name)
{
    (void)name;
    return false;
}

#endif
