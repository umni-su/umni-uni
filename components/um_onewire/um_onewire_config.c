// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

#include <math.h>
#include "um_onewire_config.h"
#include "um_storage.h"
#include "um_helpers.h"
#include <string.h>
#include <esp_log.h>

static const char *TAG = "um_onewire_config";

// Хранилище конфигураций
static um_onewire_sensor_config_t sensor_configs[ONEWIRE_MAX_SENSORS];
static uint8_t config_count = 0;
static const char *ow_config_path = "/spiffs/onewire.json";

// Вспомогательная функция для поиска конфигурации
static um_onewire_sensor_config_t *find_config(const char *serial)
{
    for (int i = 0; i < config_count; i++)
    {
        if (strcmp(sensor_configs[i].serial, serial) == 0)
        {
            return &sensor_configs[i];
        }
    }
    return NULL;
}

esp_err_t um_onewire_config_load()
{

    // Проверяем существование файла
    if (!um_storage_file_exists(ow_config_path))
    {
        ESP_LOGW(TAG, "Config file %s not found, creating default", ow_config_path);
        return um_onewire_config_create_default();
    }

    // Способ 2: Более безопасный
    char *config = um_storage_read_json_string(ow_config_path);
    if (config != NULL)
    {
        // Парсим JSON
        cJSON *root = cJSON_Parse(config);
        if (root == NULL)
        {
            ESP_LOGE(TAG, "Failed to parse JSON config");
            return ESP_ERR_INVALID_RESPONSE;
        }

        // Очищаем старые конфигурации
        config_count = 0;
        memset(sensor_configs, 0, sizeof(sensor_configs));

        // Читаем массив датчиков
        cJSON *sensor_array = cJSON_GetObjectItem(root, "sensors");
        if (cJSON_IsArray(sensor_array))
        {
            cJSON *sensor_item = NULL;
            cJSON_ArrayForEach(sensor_item, sensor_array)
            {
                if (config_count >= ONEWIRE_MAX_SENSORS)
                {
                    ESP_LOGW(TAG, "Too many sensors in config, max is %d", ONEWIRE_MAX_SENSORS);
                    break;
                }

                um_onewire_sensor_config_t *config = &sensor_configs[config_count];

                // Читаем обязательные поля
                cJSON *sn = cJSON_GetObjectItem(sensor_item, "sn");
                cJSON *label = cJSON_GetObjectItem(sensor_item, "label");

                if (cJSON_IsString(sn) && cJSON_IsString(label))
                {
                    strncpy(config->serial, sn->valuestring, sizeof(config->serial) - 1);
                    um_helpers_copy_utf8(config->label, sizeof(config->label), label->valuestring);

                    // Читаем опциональные поля
                    cJSON *location = cJSON_GetObjectItem(sensor_item, "location");
                    if (cJSON_IsString(location))
                    {
                        um_helpers_copy_utf8(config->location, sizeof(config->location), location->valuestring);
                    }

                    cJSON *active = cJSON_GetObjectItem(sensor_item, "active");
                    config->active = (active && cJSON_IsBool(active)) ? cJSON_IsTrue(active) : true;

                    cJSON *calibration = cJSON_GetObjectItem(sensor_item, "calibration");
                    config->calibration = (calibration && cJSON_IsNumber(calibration)) ? calibration->valuedouble : 0.0f;

                    ESP_LOGI(TAG, "Loaded config for %s: '%s' (active: %s)",
                             config->serial, config->label, config->active ? "yes" : "no");

                    config_count++;
                }
            }
        }
        free(config); // Освобождаем
        cJSON_Delete(root);
        ESP_LOGI(TAG, "Loaded %d sensor configurations", config_count);
        return ESP_OK;
    }
    return ESP_FAIL;
}

esp_err_t um_onewire_config_save()
{
    // Создаем JSON объект
    cJSON *root = cJSON_CreateObject();
    cJSON *sensors_array = cJSON_CreateArray();

    // Добавляем все конфигурации
    for (int i = 0; i < config_count; i++)
    {
        const um_onewire_sensor_config_t *config = &sensor_configs[i];

        cJSON *sensor = cJSON_CreateObject();
        cJSON_AddStringToObject(sensor, "sn", config->serial);
        cJSON_AddStringToObject(sensor, "label", config->label);

        if (strlen(config->location) > 0)
        {
            cJSON_AddStringToObject(sensor, "location", config->location);
        }

        cJSON_AddBoolToObject(sensor, "active", config->active);

        double rounded_calibration = roundf(config->calibration * 10.0f) / 10.0f;
        cJSON_AddNumberToObject(sensor, "calibration", rounded_calibration);

        cJSON_AddItemToArray(sensors_array, sensor);
    }

    cJSON_AddItemToObject(root, "sensors", sensors_array);

    // Преобразуем в строку
    char *json_str = cJSON_PrintUnformatted(root);
    if (json_str == NULL)
    {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }

    // Сохраняем в файл
    esp_err_t ret = um_storage_write_json(ow_config_path, json_str);

    free(json_str);
    cJSON_Delete(root);

    if (ret == ESP_OK)
    {
        ESP_LOGI(TAG, "Saved %d sensor configurations to %s", config_count, ow_config_path);
    }

    return ret;
}

void um_onewire_config_apply(void)
{
    const um_onewire_state_t *state = um_onewire_get_state();

    for (int i = 0; i < state->sensor_count; i++)
    {
        const um_onewire_sensor_t *sensor = &state->sensors[i];
        um_onewire_sensor_config_t *config = find_config(sensor->serial);

        if (config)
        {
            // ПРИМЕНЯЕМ КОНФИГ К СОСТОЯНИЮ ONEWIRE
            um_onewire_set_sensor_active(sensor->address, config->active);
            um_onewire_set_sensor_calibration(sensor->address, config->calibration);

            // Можно добавить логирование изменений
            bool current_active;
            double current_calib;

            um_onewire_get_sensor_active(sensor->address, &current_active);
            um_onewire_get_sensor_calibration(sensor->address, &current_calib);

            ESP_LOGI(TAG, "Config applied to %s: active=%s->%s, calib=%.2f->%.2f",
                     sensor->serial,
                     current_active ? "on" : "off",
                     config->active ? "on" : "off",
                     current_calib,
                     config->calibration);
        }
        else
        {
            // Создаём дефолтный конфиг для нового датчика
            // и сразу применяем его
            if (config_count < ONEWIRE_MAX_SENSORS)
            {
                um_onewire_sensor_config_t new_config = {
                    .active = true,
                    .calibration = 0.0f};
                strncpy(new_config.serial, sensor->serial, sizeof(new_config.serial) - 1);
                snprintf(new_config.label, sizeof(new_config.label), "Sensor %s", sensor->serial);

                // Сохраняем в массив конфигов
                sensor_configs[config_count] = new_config;
                config_count++;

                // Применяем к состоянию
                um_onewire_set_sensor_active(sensor->address, true);
                um_onewire_set_sensor_calibration(sensor->address, 0.0f);

                ESP_LOGI(TAG, "Created default config for new sensor %s", sensor->serial);
            }
        }
    }
}

char *um_onewire_config_read(void)
{
    return um_storage_read_json_string(ow_config_path);
}

esp_err_t um_onewire_config_update(const char *serial, const um_onewire_sensor_config_t *config)
{
    if (serial == NULL || config == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }

    um_onewire_sensor_config_t *existing_config = find_config(serial);
    if (existing_config)
    {
        // Обновляем существующую конфигурацию
        *existing_config = *config;
        strncpy(existing_config->serial, serial, sizeof(existing_config->serial) - 1);
        um_helpers_copy_utf8(existing_config->label, sizeof(existing_config->label), config->label);
        um_helpers_copy_utf8(existing_config->location, sizeof(existing_config->location), config->location);
        existing_config->active = config->active;
        existing_config->calibration = config->calibration;
        ESP_LOGI(TAG, "Updated config for %s, act: %d, cal: %0.1f", serial, existing_config->active, existing_config->calibration);
    }
    else
    {
        // Добавляем новую конфигурацию
        if (config_count >= ONEWIRE_MAX_SENSORS)
        {
            return ESP_ERR_NO_MEM;
        }

        sensor_configs[config_count] = *config;
        strncpy(sensor_configs[config_count].serial, serial, sizeof(sensor_configs[config_count].serial) - 1);
        um_helpers_copy_utf8(sensor_configs[config_count].label, sizeof(sensor_configs[config_count].label), config->label);
        um_helpers_copy_utf8(sensor_configs[config_count].location, sizeof(sensor_configs[config_count].location), config->location);
        config_count++;
        ESP_LOGI(TAG, "Added new config for %s", serial);
    }

    return ESP_OK;
}

const um_onewire_sensor_config_t *um_onewire_config_get(const char *serial)
{
    return find_config(serial);
}

esp_err_t um_onewire_config_create_default()
{
    // Создаем конфигурацию на основе найденных датчиков
    um_onewire_config_apply();
    return um_onewire_config_save();
}

char *um_onewire_get_all_sensors_json(void)
{
    const um_onewire_state_t *state = um_onewire_get_state();
    cJSON *root = cJSON_CreateArray();

    for (int i = 0; i < state->sensor_count; i++)
    {
        const um_onewire_sensor_t *sensor = &state->sensors[i];

        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "serial", sensor->serial);
        cJSON_AddNumberToObject(item, "type", sensor->type);
        cJSON_AddNumberToObject(item, "temperature", sensor->temperature);
        cJSON_AddBoolToObject(item, "active", sensor->active);
        cJSON_AddNumberToObject(item, "calibration", sensor->calibration);

        // Добавляем label из конфига если есть
        const um_onewire_sensor_config_t *config = um_onewire_config_get(sensor->serial);
        if (config && strlen(config->label) > 0)
        {
            cJSON_AddStringToObject(item, "label", config->label);
        }
        if (config && strlen(config->location) > 0)
        {
            cJSON_AddStringToObject(item, "location", config->location);
        }

        cJSON_AddItemToArray(root, item);
    }

    char *json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json_str;
}