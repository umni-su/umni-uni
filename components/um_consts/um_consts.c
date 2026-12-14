// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "um_consts.h"
#include "um_events.h"
#include "um_storage.h"

static const char *TAG = "um_consts";

#define CONSTS_FILE "/spiffs/consts.json"

/* ---- состояние модуля ---- */
static um_const_t s_consts[UM_CONSTS_MAX];
static uint8_t s_count = 0;
static SemaphoreHandle_t s_lock = NULL;

/* ------------------------------------------------------------------ */
/* Утилиты                                                             */
/* ------------------------------------------------------------------ */

static int find_locked(const char *name)
{
    if (!name)
        return -1;
    for (uint8_t i = 0; i < s_count; i++)
    {
        if (strcmp(s_consts[i].name, name) == 0)
            return (int)i;
    }
    return -1;
}

static bool name_is_valid(const char *name)
{
    if (!name || !name[0])
        return false;
    size_t len = strlen(name);
    if (len >= UM_CONSTS_NAME_MAX)
        return false;
    char c = name[0];
    if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'))
        return false;
    for (size_t i = 1; i < len; i++)
    {
        c = name[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_'))
            return false;
    }
    return true;
}

static void copy_str(char *dst, size_t dst_size, const char *src)
{
    if (!dst || dst_size == 0)
        return;
    if (!src)
    {
        dst[0] = '\0';
        return;
    }
    strlcpy(dst, src, dst_size);
}

static bool value_in_range(const um_const_t *c, double v)
{
    if (c->type == UM_CONST_TYPE_BOOL)
        return (v == 0.0 || v == 1.0);
    if (isnan(v) || isinf(v))
        return false;
    if (c->has_min && v < c->min)
        return false;
    if (c->has_max && v > c->max)
        return false;
    return true;
}

static esp_err_t parse_type(cJSON *item, um_const_type_t *out)
{
    if (!out)
        return ESP_ERR_INVALID_ARG;
    if (!item)
    {
        *out = UM_CONST_TYPE_NUMBER;
        return ESP_OK;
    }
    if (!cJSON_IsString(item))
        return ESP_ERR_INVALID_ARG;
    if (strcmp(item->valuestring, "number") == 0)
    {
        *out = UM_CONST_TYPE_NUMBER;
        return ESP_OK;
    }
    if (strcmp(item->valuestring, "bool") == 0)
    {
        *out = UM_CONST_TYPE_BOOL;
        return ESP_OK;
    }
    return ESP_ERR_INVALID_ARG;
}

static esp_err_t parse_value(cJSON *item, um_const_type_t type, double *out)
{
    if (!item || !out)
        return ESP_ERR_INVALID_ARG;
    if (type == UM_CONST_TYPE_BOOL)
    {
        if (cJSON_IsBool(item))
        {
            *out = cJSON_IsTrue(item) ? 1.0 : 0.0;
            return ESP_OK;
        }
        if (cJSON_IsNumber(item) &&
            (item->valuedouble == 0.0 || item->valuedouble == 1.0))
        {
            *out = item->valuedouble;
            return ESP_OK;
        }
        return ESP_ERR_INVALID_ARG;
    }
    if (!cJSON_IsNumber(item))
        return ESP_ERR_INVALID_ARG;
    double v = item->valuedouble;
    if (isnan(v) || isinf(v))
        return ESP_ERR_INVALID_ARG;
    *out = v;
    return ESP_OK;
}

/**
 * @brief Разобрать определение константы.
 * @param item JSON-объект
 * @param base NULL при создании, существующая константа при обновлении
 * @param out результат
 */
static esp_err_t parse_def(cJSON *item, const um_const_t *base, um_const_t *out)
{
    if (!cJSON_IsObject(item) || !out)
        return ESP_ERR_INVALID_ARG;

    memset(out, 0, sizeof(*out));
    if (base)
        *out = *base;

    cJSON *jname = cJSON_GetObjectItem(item, "name");
    if (jname)
    {
        if (!cJSON_IsString(jname) || !name_is_valid(jname->valuestring))
            return ESP_ERR_INVALID_ARG;
        if (base && strcmp(base->name, jname->valuestring) != 0)
        {
            ESP_LOGW(TAG, "Renaming a const is not supported: %s -> %s",
                     base->name, jname->valuestring);
            return ESP_ERR_INVALID_ARG;
        }
        copy_str(out->name, sizeof(out->name), jname->valuestring);
    }
    else if (!base)
    {
        return ESP_ERR_INVALID_ARG;
    }

    cJSON *jtype = cJSON_GetObjectItem(item, "type");
    if (jtype)
    {
        um_const_type_t type;
        if (parse_type(jtype, &type) != ESP_OK)
            return ESP_ERR_INVALID_ARG;
        if (base && base->type != type)
        {
            ESP_LOGW(TAG, "Changing const type is not supported: %s", out->name);
            return ESP_ERR_INVALID_ARG;
        }
        out->type = type;
    }

    cJSON *jvalue = cJSON_GetObjectItem(item, "value");
    if (jvalue)
    {
        if (parse_value(jvalue, out->type, &out->value) != ESP_OK)
            return ESP_ERR_INVALID_ARG;
    }

    cJSON *jdefault = cJSON_GetObjectItem(item, "default");
    if (jdefault)
    {
        if (parse_value(jdefault, out->type, &out->default_value) != ESP_OK)
            return ESP_ERR_INVALID_ARG;
    }
    else if (!base)
    {
        out->default_value = out->value;
    }

    if (out->type == UM_CONST_TYPE_NUMBER)
    {
        struct
        {
            const char *key;
            double *dst;
            bool *flag;
        } bounds[] = {
            {"min", &out->min, &out->has_min},
            {"max", &out->max, &out->has_max},
            {"step", &out->step, &out->has_step},
        };

        for (size_t i = 0; i < sizeof(bounds) / sizeof(bounds[0]); i++)
        {
            cJSON *jb = cJSON_GetObjectItem(item, bounds[i].key);
            if (!jb)
                continue;
            if (cJSON_IsNull(jb))
            {
                *bounds[i].flag = false;
                *bounds[i].dst = 0.0;
                continue;
            }
            if (!cJSON_IsNumber(jb) || isnan(jb->valuedouble) ||
                isinf(jb->valuedouble))
                return ESP_ERR_INVALID_ARG;
            *bounds[i].dst = jb->valuedouble;
            *bounds[i].flag = true;
        }

        if (out->has_step && out->step <= 0.0)
            return ESP_ERR_INVALID_ARG;
        if (out->has_min && out->has_max && out->min > out->max)
        {
            ESP_LOGW(TAG, "Const %s: min > max", out->name);
            return ESP_ERR_INVALID_ARG;
        }
    }
    else
    {
        out->has_min = out->has_max = out->has_step = false;
    }

    cJSON *jdesc = cJSON_GetObjectItem(item, "description");
    if (jdesc)
    {
        if (cJSON_IsNull(jdesc))
            out->description[0] = '\0';
        else if (cJSON_IsString(jdesc) &&
                 strlen(jdesc->valuestring) < sizeof(out->description))
            copy_str(out->description, sizeof(out->description), jdesc->valuestring);
        else
            return ESP_ERR_INVALID_ARG;
    }

    cJSON *junit = cJSON_GetObjectItem(item, "unit");
    if (junit)
    {
        if (cJSON_IsNull(junit))
            out->unit[0] = '\0';
        else if (cJSON_IsString(junit) &&
                 strlen(junit->valuestring) < sizeof(out->unit))
            copy_str(out->unit, sizeof(out->unit), junit->valuestring);
        else
            return ESP_ERR_INVALID_ARG;
    }

    if (!value_in_range(out, out->value))
    {
        ESP_LOGW(TAG, "Const %s: value %.3f is out of range", out->name, out->value);
        return ESP_ERR_INVALID_ARG;
    }
    if (out->type == UM_CONST_TYPE_NUMBER && out->has_min && out->default_value < out->min)
        return ESP_ERR_INVALID_ARG;
    if (out->type == UM_CONST_TYPE_NUMBER && out->has_max && out->default_value > out->max)
        return ESP_ERR_INVALID_ARG;

    return ESP_OK;
}

cJSON *um_consts_to_json(const um_const_t *c)
{
    if (!c || !c->name[0])
        return NULL;

    cJSON *obj = cJSON_CreateObject();
    if (!obj)
        return NULL;

    cJSON_AddStringToObject(obj, "name", c->name);
    cJSON_AddStringToObject(obj, "type",
                            c->type == UM_CONST_TYPE_BOOL ? "bool" : "number");
    if (c->type == UM_CONST_TYPE_BOOL)
    {
        cJSON_AddBoolToObject(obj, "value", c->value != 0.0);
        cJSON_AddBoolToObject(obj, "default", c->default_value != 0.0);
    }
    else
    {
        cJSON_AddNumberToObject(obj, "value", c->value);
        cJSON_AddNumberToObject(obj, "default", c->default_value);
        if (c->has_min)
            cJSON_AddNumberToObject(obj, "min", c->min);
        if (c->has_max)
            cJSON_AddNumberToObject(obj, "max", c->max);
        if (c->has_step)
            cJSON_AddNumberToObject(obj, "step", c->step);
    }
    if (c->unit[0])
        cJSON_AddStringToObject(obj, "unit", c->unit);
    if (c->description[0])
        cJSON_AddStringToObject(obj, "description", c->description);
    return obj;
}

/* ------------------------------------------------------------------ */
/* События                                                             */
/* ------------------------------------------------------------------ */

/* Вызывается только после xSemaphoreGive(), чтобы не держать lock. */
static void publish_after_unlock(const um_const_t *c, bool valid)
{
    if (!c)
        return;
    um_event_const_payload_t payload;
    memset(&payload, 0, sizeof(payload));
    copy_str(payload.name, sizeof(payload.name), c->name);
    payload.type = (uint8_t)c->type;
    payload.valid = valid;
    payload.value = valid ? c->value : 0.0;
    um_event_publish(UMNI_EVENT_CONST_CHANGED, &payload, sizeof(payload),
                     pdMS_TO_TICKS(100));
}

/* ------------------------------------------------------------------ */
/* Файл                                                                */
/* ------------------------------------------------------------------ */

static esp_err_t write_locked(const um_const_t *arr, uint8_t count)
{
    cJSON *root = cJSON_CreateArray();
    if (!root)
        return ESP_ERR_NO_MEM;

    for (uint8_t i = 0; i < count; i++)
    {
        cJSON *item = um_consts_to_json(&arr[i]);
        if (item)
            cJSON_AddItemToArray(root, item);
    }

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json)
        return ESP_ERR_NO_MEM;

    esp_err_t err = um_storage_write_json(CONSTS_FILE, json);
    free(json);
    if (err != ESP_OK)
        ESP_LOGE(TAG, "Failed to write consts file: %s", esp_err_to_name(err));
    return err;
}

static void load_locked(void)
{
    s_count = 0;

    char *json = um_storage_read_json_string(CONSTS_FILE);
    if (!json)
    {
        ESP_LOGI(TAG, "No consts file, starting empty");
        return;
    }

    cJSON *root = cJSON_Parse(json);
    free(json);
    if (!cJSON_IsArray(root))
    {
        ESP_LOGW(TAG, "Invalid consts file, ignoring");
        cJSON_Delete(root);
        return;
    }

    int size = cJSON_GetArraySize(root);
    if (size > UM_CONSTS_MAX)
    {
        ESP_LOGW(TAG, "Too many consts (%d), truncating to %d", size, UM_CONSTS_MAX);
        size = UM_CONSTS_MAX;
    }

    for (int i = 0; i < size; i++)
    {
        um_const_t def;
        if (parse_def(cJSON_GetArrayItem(root, i), NULL, &def) != ESP_OK)
        {
            ESP_LOGW(TAG, "Skipping invalid const #%d", i);
            continue;
        }
        if (find_locked(def.name) >= 0)
        {
            ESP_LOGW(TAG, "Duplicate const '%s', skipped", def.name);
            continue;
        }
        s_consts[s_count++] = def;
    }
    cJSON_Delete(root);
}

/* ------------------------------------------------------------------ */
/* Инициализация/сохранение                                            */
/* ------------------------------------------------------------------ */

esp_err_t um_consts_init(void)
{
    if (s_lock)
        return ESP_OK;

    s_lock = xSemaphoreCreateMutex();
    if (!s_lock)
    {
        ESP_LOGE(TAG, "Failed to allocate mutex");
        return ESP_ERR_NO_MEM;
    }

    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    load_locked();
    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "Consts initialized: %u (max %d)", (unsigned)s_count, UM_CONSTS_MAX);
    return ESP_OK;
}

esp_err_t um_consts_reload(void)
{
    if (!s_lock)
        return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    load_locked();
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t um_consts_save(void)
{
    if (!s_lock)
        return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    esp_err_t err = write_locked(s_consts, s_count);
    xSemaphoreGive(s_lock);
    return err;
}

/* ------------------------------------------------------------------ */
/* Чтение                                                              */
/* ------------------------------------------------------------------ */

size_t um_consts_count(void)
{
    if (!s_lock)
        return 0;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(500)) != pdTRUE)
        return 0;
    size_t count = s_count;
    xSemaphoreGive(s_lock);
    return count;
}

bool um_consts_exists(const char *name)
{
    if (!s_lock || !name || !name[0])
        return false;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(500)) != pdTRUE)
        return false;
    bool found = find_locked(name) >= 0;
    xSemaphoreGive(s_lock);
    return found;
}

esp_err_t um_consts_get(const char *name, um_const_t *out)
{
    if (!s_lock || !name || !out)
        return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(500)) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    int idx = find_locked(name);
    if (idx < 0)
    {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_FOUND;
    }
    *out = s_consts[idx];
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t um_consts_get_by_index(size_t index, um_const_t *out)
{
    if (!s_lock || !out)
        return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(500)) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    if (index >= s_count)
    {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_FOUND;
    }
    *out = s_consts[index];
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t um_consts_get_value(const char *name, double *out)
{
    if (!s_lock || !name || !out)
        return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(500)) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    int idx = find_locked(name);
    if (idx < 0)
    {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_FOUND;
    }
    *out = s_consts[idx].value;
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

esp_err_t um_consts_get_bool(const char *name, bool *out)
{
    if (!s_lock || !name || !out)
        return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(500)) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    int idx = find_locked(name);
    if (idx < 0)
    {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_FOUND;
    }
    if (s_consts[idx].type != UM_CONST_TYPE_BOOL)
    {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_ARG;
    }
    *out = s_consts[idx].value != 0.0;
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

char *um_consts_get_json(void)
{
    if (!s_lock)
        return NULL;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE)
        return NULL;

    cJSON *root = cJSON_CreateArray();
    if (root)
    {
        for (uint8_t i = 0; i < s_count; i++)
        {
            cJSON *item = um_consts_to_json(&s_consts[i]);
            if (item)
                cJSON_AddItemToArray(root, item);
        }
    }
    xSemaphoreGive(s_lock);

    if (!root)
        return NULL;

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json;
}

/* ------------------------------------------------------------------ */
/* Изменение                                                           */
/* ------------------------------------------------------------------ */

esp_err_t um_consts_set_values(const um_const_set_t *items, size_t count)
{
    if (!s_lock || !items || count == 0 || count > UM_CONSTS_MAX)
        return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE)
        return ESP_ERR_TIMEOUT;

    /* Сначала проверяем весь пакет, чтобы не применить его частично. */
    for (size_t i = 0; i < count; i++)
    {
        if (!items[i].name || !items[i].name[0])
        {
            xSemaphoreGive(s_lock);
            return ESP_ERR_INVALID_ARG;
        }
        int idx = find_locked(items[i].name);
        if (idx < 0)
        {
            xSemaphoreGive(s_lock);
            return ESP_ERR_NOT_FOUND;
        }
        double value = items[i].value;
        if (s_consts[idx].type == UM_CONST_TYPE_BOOL)
            value = (value != 0.0) ? 1.0 : 0.0;
        if (!value_in_range(&s_consts[idx], value))
        {
            ESP_LOGW(TAG, "Const %s: value %.3f is out of range", items[i].name, value);
            xSemaphoreGive(s_lock);
            return ESP_ERR_INVALID_ARG;
        }
    }

    um_const_t single;
    um_const_t *changed = &single;
    if (count > 1)
    {
        changed = malloc(count * sizeof(*changed));
        if (!changed)
        {
            xSemaphoreGive(s_lock);
            return ESP_ERR_NO_MEM;
        }
    }

    size_t changed_count = 0;
    um_const_t *tx = malloc(sizeof(s_consts));
    if (!tx)
    {
        if (count > 1)
            free(changed);
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }
    memcpy(tx, s_consts, sizeof(s_consts));

    for (size_t i = 0; i < count; i++)
    {
        int idx = find_locked(items[i].name);
        double value = items[i].value;
        if (tx[idx].type == UM_CONST_TYPE_BOOL)
            value = (value != 0.0) ? 1.0 : 0.0;
        if (fabs(tx[idx].value - value) < 1e-9)
            continue;

        tx[idx].value = value;

        /* Одинаковые имена в пакете: обновляем один снимок для события. */
        bool duplicate = false;
        for (size_t j = 0; j < changed_count; j++)
        {
            if (strcmp(changed[j].name, tx[idx].name) == 0)
            {
                changed[j] = tx[idx];
                duplicate = true;
                break;
            }
        }
        if (!duplicate)
            changed[changed_count++] = tx[idx];
    }

    if (changed_count == 0)
    {
        free(tx);
        if (count > 1)
            free(changed);
        xSemaphoreGive(s_lock);
        return ESP_OK;
    }

    esp_err_t err = write_locked(tx, s_count);
    if (err == ESP_OK)
        memcpy(s_consts, tx, sizeof(s_consts));

    free(tx);
    xSemaphoreGive(s_lock);

    if (err == ESP_OK)
    {
        for (size_t i = 0; i < changed_count; i++)
        {
            publish_after_unlock(&changed[i], true);
            ESP_LOGD(TAG, "Const %s = %.3f", changed[i].name, changed[i].value);
        }
    }

    if (count > 1)
        free(changed);
    return err;
}

esp_err_t um_consts_set_value(const char *name, double value)
{
    if (!name || !name[0])
        return ESP_ERR_INVALID_ARG;
    um_const_set_t item = {
        .name = name,
        .value = value,
    };
    return um_consts_set_values(&item, 1);
}

esp_err_t um_consts_set_bool(const char *name, bool value)
{
    um_const_t c;
    esp_err_t err = um_consts_get(name, &c);
    if (err != ESP_OK)
        return err;
    if (c.type != UM_CONST_TYPE_BOOL)
        return ESP_ERR_INVALID_ARG;
    return um_consts_set_value(name, value ? 1.0 : 0.0);
}

esp_err_t um_consts_reset(const char *name)
{
    if (!s_lock || !name || !name[0])
        return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE)
        return ESP_ERR_TIMEOUT;

    int idx = find_locked(name);
    if (idx < 0)
    {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_FOUND;
    }

    double target = s_consts[idx].default_value;
    xSemaphoreGive(s_lock);

    return um_consts_set_value(name, target);
}

esp_err_t um_consts_add(cJSON *item)
{
    if (!item || !cJSON_IsObject(item))
        return ESP_ERR_INVALID_ARG;

    um_const_t def;
    esp_err_t err = parse_def(item, NULL, &def);
    if (err != ESP_OK)
        return err;

    if (!s_lock)
        return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE)
        return ESP_ERR_TIMEOUT;

    if (find_locked(def.name) >= 0)
    {
        ESP_LOGW(TAG, "Const '%s' already exists", def.name);
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_ARG;
    }
    if (s_count >= UM_CONSTS_MAX)
    {
        ESP_LOGE(TAG, "Max consts reached (%d)", UM_CONSTS_MAX);
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }

    um_const_t *tx = malloc(sizeof(s_consts));
    if (!tx)
    {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }
    memcpy(tx, s_consts, sizeof(s_consts));
    tx[s_count] = def;

    err = write_locked(tx, (uint8_t)(s_count + 1));
    if (err == ESP_OK)
    {
        memcpy(s_consts, tx, sizeof(s_consts));
        s_count++;
        ESP_LOGI(TAG, "Const %s added (type %s)", def.name,
                 def.type == UM_CONST_TYPE_BOOL ? "bool" : "number");
    }

    free(tx);
    xSemaphoreGive(s_lock);
    if (err == ESP_OK)
        publish_after_unlock(&def, true);
    return err;
}

esp_err_t um_consts_update(const char *name, cJSON *item)
{
    if (!s_lock || !name || !name[0] || !cJSON_IsObject(item))
        return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE)
        return ESP_ERR_TIMEOUT;

    int idx = find_locked(name);
    if (idx < 0)
    {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_FOUND;
    }

    um_const_t updated;
    esp_err_t err = parse_def(item, &s_consts[idx], &updated);
    if (err != ESP_OK)
    {
        xSemaphoreGive(s_lock);
        return err;
    }

    um_const_t *tx = malloc(sizeof(s_consts));
    if (!tx)
    {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }
    memcpy(tx, s_consts, sizeof(s_consts));
    tx[idx] = updated;

    err = write_locked(tx, s_count);
    if (err == ESP_OK)
    {
        memcpy(s_consts, tx, sizeof(s_consts));
        ESP_LOGD(TAG, "Const %s updated", name);
    }

    um_const_t snapshot = s_consts[idx];
    free(tx);
    xSemaphoreGive(s_lock);

    if (err == ESP_OK)
        publish_after_unlock(&snapshot, true);
    return err;
}

esp_err_t um_consts_remove(const char *name)
{
    if (!s_lock || !name || !name[0])
        return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(1000)) != pdTRUE)
        return ESP_ERR_TIMEOUT;

    int idx = find_locked(name);
    if (idx < 0)
    {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_FOUND;
    }

    um_const_t removed = s_consts[idx];

    um_const_t *tx = malloc(sizeof(s_consts));
    if (!tx)
    {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }
    memcpy(tx, s_consts, sizeof(s_consts));
    for (uint8_t i = (uint8_t)idx; i + 1 < s_count; i++)
        tx[i] = tx[i + 1];
    memset(&tx[s_count - 1], 0, sizeof(tx[0]));

    esp_err_t err = write_locked(tx, (uint8_t)(s_count - 1));
    if (err == ESP_OK)
    {
        memcpy(s_consts, tx, sizeof(s_consts));
        s_count--;
        ESP_LOGI(TAG, "Const %s removed", name);
    }

    free(tx);
    xSemaphoreGive(s_lock);
    if (err == ESP_OK)
        publish_after_unlock(&removed, false);
    return err;
}
