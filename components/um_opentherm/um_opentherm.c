// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

#include "esp_log.h"
#include "esp_event.h"
#include "freertos/FreeRTOS.h"

#include "base_config.h"
#include "um_switch_guard.h"
#include "um_nvs.h"
#include "um_events.h"
#include "um_capabilities.h"
#include "um_opentherm.h"
#include "cJSON.h"

// CONFIG_UM_CFG_OT_IN_GPIO=26
// CONFIG_UM_CFG_OT_OUT_GPIO=25

#if UM_FEATURE_ENABLED(OPENTHERM)

#define ESP_INTR_FLAG_DEFAULT 0

// Тайминги (в миллисекундах)
#define OT_KEEPALIVE_INTERVAL_MS 500       // Максимальный интервал между статусами мастера (ID 0)
#define OT_STATUS_PRINT_INTERVAL_MS 300000 // Полный статус в лог раз в 5 минут
#define OT_SLAVE_REFRESH_MS 1800000        // Паспорт котла раз в 30 минут
#define OT_CONFIG_READ_INTERVAL_MS 3600000 // Конфигурация каждый час
#define OT_CONFIG_RETRY_MS 30000           // Повтор при невалидном ответе через 30 с
#define OT_MAIN_LOOP_DELAY_MS 500          // Основная задержка цикла
#define OT_ERROR_RETRY_DELAY_MS 5000       // Задержка при ошибке
#define OT_COMMAND_TIMEOUT_MS 100          // Таймаут команды
#define OT_FAULT_READ_INTERVAL_MS 5000     // Не чаще раза в 5 с читать детали ошибки (ID 5/115)
#define OT_FAULT_LOG_INTERVAL_MS 300000    // Не чаще раза в 5 минут писать про ложный fault
#define OT_RESET_COOLDOWN_MS 10000         // Пауза между командами сброса ошибки

static bool communication_established = false;
static uint8_t comm_fail_count = 0;
#define COMM_FAIL_LIMIT 3

static uint8_t targetDHWTemp = 59;
static uint8_t targetCHTemp = 60;
static bool otEnabled = false;
static volatile int pending_modulation = -1;

/* Сброс ошибки выполняет только задача OT — HTTP-задача лишь ставит флаг. */
static volatile bool reset_requested = false;
static TickType_t last_reset_tick = 0;

bool enableCentralHeating = true;
bool enableHotWater = true;
bool enableCooling = false;
bool enableOutsideTemperatureCompensation = false;
bool enableCentralHeating2 = false;

static const char *TAG = "opentherm";

/* Компактное состояние фичи для журнала: R/W, R или "-". */
static const char *ot_feature_mode(bool read, bool write)
{
    if (read && write)
        return "R/W";
    if (read)
        return "R";
    return "-";
}

static um_ot_data_t ot_data;

/* Защита от частого включения/отключения CH и DHW (по одному guard на канал) */
static um_switch_guard_t ot_enable_guard[2];
static portMUX_TYPE ot_enable_guard_mux = portMUX_INITIALIZER_UNLOCKED;

TaskHandle_t ot_handle = NULL;

open_therm_response_status_t ot_response_status;

bool is_busy = false;
bool initialized = false;

unsigned long status;

static unsigned char task_count = 0;
static unsigned char task_count_max_to_send_data = 120; // ~30 секунд при цикле 250 мс

// Флаги для отслеживания изменений (keep-alive не требует отдельного флага)
static bool last_ch_en = false;
static bool last_dhw_en = false;
static bool last_otc_en = false;
static bool last_cooling_en = false;
static bool last_ch2_en = false;
static float last_ch_sp = 0;
static float last_dhw_sp = 0;

static TickType_t last_sensor_read = 0;

/* Детали ошибки читаются редко: каждый запрос — отдельный обмен по шине. */
static TickType_t last_fault_read = 0;
static bool fault_logged = false;
static TickType_t last_false_fault_log = 0;

/* Время последней отправки статуса мастера (ID 0). Котёл считает связь
 * потерянной, если статус не приходит несколько секунд, поэтому во время
 * длинных чтений конфигурации/паспорта вставляем keep-alive. */
static TickType_t last_status_sent = 0;

// Счетчик ошибок подряд
static uint8_t consecutive_errors = 0;
#define MAX_CONSECUTIVE_ERRORS 5

// Флаг первого запуска для чтения конфигурации
static bool first_run = true;

typedef enum
{
    SENSOR_IDLE = 0,
    SENSOR_BOILER_TEMP,
    SENSOR_RETURN_TEMP,
    SENSOR_DHW_TEMP,
    SENSOR_DHW_SETPOINT,
    SENSOR_FLOW_RATE,
    SENSOR_MODULATION,
    SENSOR_PRESSURE,
    SENSOR_OUTSIDE_TEMP,
    SENSOR_CH2_FLOW,
    SENSOR_PRINT_STATUS,
    SENSOR_DONE
} sensor_state_t;

static sensor_state_t sensor_state = SENSOR_BOILER_TEMP;

static void um_ot_print_sensor_status(void)
{
    ESP_LOGD(TAG, "OT: CH=%s DHW=%s Flame=%s Fault=%s Diag=%s",
             ot_data.central_heating_active ? "ON" : "OFF",
             ot_data.hot_water_active ? "ON" : "OFF",
             ot_data.flame_on ? "ON" : "OFF",
             ot_data.is_fault ? "YES" : "NO",
             ot_data.diagnostic ? "YES" : "NO");
    ESP_LOGD(TAG, "OT: T_ch=%.1f T_ret=%.1f T_dhw=%.1f T_out=%.1f",
             ot_data.boiler_temperature, ot_data.return_temperature,
             ot_data.dhw_temperature, ot_data.outside_temperature);
    ESP_LOGD(TAG, "OT: mod=%.1f%% P=%.1fbar F=%.1fl/min cap=%dkW min=%d%%",
             ot_data.modulation, ot_data.pressure, ot_data.flow_rate,
             ot_data.cap_mod.kw, ot_data.cap_mod.min_modulation);
}

void um_opentherm_event_handler(void *handler_arg, esp_event_base_t base, int32_t id, void *event_data)
{
    if (id != UMNI_EVENT_OPENTHERM_CH_ON && id != UMNI_EVENT_OPENTHERM_CH_OFF)
    {
        return;
    }
    bool ch_en = (id == UMNI_EVENT_OPENTHERM_CH_ON);

    um_ot_update_state(ch_en, ot_data.dhw_sp, ot_data.ch_sp);
    ESP_LOGD(TAG, "OT CH triggered by event. OT is %s", ch_en ? "ON" : "OFF");
}

/**
 * @brief Отправить статус мастера (ID 0) и запомнить время отправки.
 */
static unsigned long ot_send_status_raw(void)
{
    unsigned long response = esp_ot_set_boiler_status(
        enableCentralHeating,
        enableHotWater,
        enableCooling,
        enableOutsideTemperatureCompensation,
        enableCentralHeating2);
    last_status_sent = xTaskGetTickCount();
    return response;
}

/**
 * @brief Отправить статус мастера, если пауза превысила OT_KEEPALIVE_INTERVAL_MS.
 *
 * Вызывается между запросами длинных чтений (паспорт, конфигурация, detection),
 * чтобы ID 0 не пропадал с шины на секунды: иначе котёл фиксирует потерю
 * связи, хотя обмены продолжаются.
 */
static void ot_keepalive(void)
{
    if (last_status_sent != 0 &&
        (xTaskGetTickCount() - last_status_sent) < pdMS_TO_TICKS(OT_KEEPALIVE_INTERVAL_MS))
    {
        return;
    }
    if (!esp_ot_is_valid_response(ot_send_status_raw()))
        ESP_LOGD(TAG, "Keep-alive status failed");
}

/**
 * @brief Чтение конфигурации котла (ID 3, 125, 127).
 *
 * Вызывается после каждого успешного обмена статусом, поэтому конфигурация
 * остаётся актуальной без отдельного таймера.
 */
static bool um_ot_read_slave_configuration(void)
{
    ot_keepalive();
    unsigned long cfg_response = esp_ot_send_request(
        esp_ot_build_request(OT_READ_DATA, MSG_ID_S_CONFIG_S_MEMEBER_ID_CODE, 0));

    ot_keepalive();
    unsigned long ver_response = esp_ot_send_request(
        esp_ot_build_request(OT_READ_DATA, MSG_ID_OPENTERM_VERSION_SLAVE, 0));

    ot_keepalive();
    unsigned long product_response = esp_ot_send_request(
        esp_ot_build_request(OT_READ_DATA, MSG_ID_SLAVE_VERSION, 0));

    bool have_cfg = esp_ot_is_valid_response(cfg_response) &&
                    esp_ot_get_data_id(cfg_response) == MSG_ID_S_CONFIG_S_MEMEBER_ID_CODE;
    bool have_ver = esp_ot_is_valid_response(ver_response) &&
                    esp_ot_get_data_id(ver_response) == MSG_ID_OPENTERM_VERSION_SLAVE;
    bool have_product = esp_ot_is_valid_response(product_response) &&
                        esp_ot_get_data_id(product_response) == MSG_ID_SLAVE_VERSION;

    /* 0x00000000 — типичный признак неудачного/чужого ответа. */
    if (!have_product)
    {
        ESP_LOGW(TAG, "OT slave info invalid: cfg=%d ver=%d product=%d",
                 (int)have_cfg, (int)have_ver, (int)have_product);
        return false;
    }

    ot_data.slave_product_version = esp_ot_get_uint(product_response);
    if (have_ver)
        ot_data.slave_ot_version = esp_ot_get_float(ver_response);

    if (have_cfg)
    {
        uint16_t cfg = esp_ot_get_uint(cfg_response);
        uint8_t flags = (uint8_t)((cfg & 0xFF00) >> 8);
        ot_data.slave_config.dhw_present = (flags & (1 << 0)) != 0;
        ot_data.slave_config.control_type = (flags & (1 << 1)) ? 1 : 0;
        ot_data.slave_config.cooling_supported = (flags & (1 << 2)) != 0;
        ot_data.slave_config.dhw_config = (flags & (1 << 3)) != 0;
        ot_data.slave_config.pump_control_allowed = (flags & (1 << 4)) != 0;
        ot_data.slave_config.ch2_present = (flags & (1 << 5)) != 0;
    }
    else
    {
        /* Частичный ответ не должен обнулять уже известную конфигурацию. */
        ESP_LOGW(TAG, "OT slave config not read, keeping previous flags");
    }

    ESP_LOGI(TAG, "OT slave: ver=%.1f fw=%04lX",
             ot_data.slave_ot_version, ot_data.slave_product_version);
    ESP_LOGI(TAG, "OT features: ctrl=%s dhw=%s/%s ch2=%s cool=%s pump=%s",
             ot_data.slave_config.control_type == 0 ? "ON/OFF" : "MOD",
             ot_data.slave_config.dhw_present ? "yes" : "no",
             ot_data.slave_config.dhw_config ? "STORAGE" : "INSTANT",
             ot_data.slave_config.ch2_present ? "yes" : "no",
             ot_data.slave_config.cooling_supported ? "yes" : "no",
             ot_data.slave_config.pump_control_allowed ? "yes" : "no");

    /* ID 1 (control setpoint) обязателен по OpenTherm v2.2 §5.2.
     * Поддержка ID 56 (DHW setpoint) определяется отдельно в detection. */
    ot_data.supported.ch_setpoint = true;
    return true;
}

static void um_ot_read_one_sensor(void)
{
    if (!communication_established)
    {
        sensor_state = SENSOR_BOILER_TEMP;
        return;
    }

    switch (sensor_state)
    {
    case SENSOR_BOILER_TEMP:
        ot_data.boiler_temperature = esp_ot_get_boiler_temperature();
        sensor_state = SENSOR_RETURN_TEMP;
        break;

    case SENSOR_RETURN_TEMP:
        ot_data.return_temperature = esp_ot_get_return_temperature();
        sensor_state = SENSOR_DHW_TEMP;
        break;

    case SENSOR_DHW_TEMP:
        if (ot_data.slave_config.dhw_present)
        {
            ot_data.dhw_temperature = esp_ot_get_dhw_temperature();
        }
        sensor_state = SENSOR_DHW_SETPOINT;
        break;

    case SENSOR_DHW_SETPOINT:
        if (ot_data.slave_config.dhw_present)
        {
            ot_data.dhw_setpoint = esp_ot_get_dhw_setpoint();
        }
        sensor_state = SENSOR_FLOW_RATE;
        break;

    case SENSOR_FLOW_RATE:
        if (ot_data.slave_config.dhw_present)
        {
            ot_data.flow_rate = esp_ot_get_flow_rate();
        }
        sensor_state = SENSOR_MODULATION;
        break;

    case SENSOR_MODULATION:
        ot_data.modulation = esp_ot_get_modulation();
        sensor_state = SENSOR_PRESSURE;
        break;

    case SENSOR_PRESSURE:
        ot_data.pressure = esp_ot_get_pressure();
        sensor_state = SENSOR_OUTSIDE_TEMP;
        break;

    case SENSOR_OUTSIDE_TEMP:
        ot_data.outside_temperature = esp_ot_get_outside_temperature();
        sensor_state = SENSOR_CH2_FLOW;
        break;

    case SENSOR_CH2_FLOW:
        if (ot_data.slave_config.ch2_present)
        {
            ot_data.flow_rate_ch2 = esp_ot_get_ch2_flow();
        }
        sensor_state = SENSOR_PRINT_STATUS;
        break;

    case SENSOR_PRINT_STATUS:
        um_ot_print_sensor_status();       // отдельная функция для вывода
        sensor_state = SENSOR_BOILER_TEMP; // начинаем заново
        break;

    default:
        sensor_state = SENSOR_BOILER_TEMP;
        break;
    }
}

/**
 * @brief Периодическое чтение сенсоров (температуры, давление, модуляция)
 */
static void um_ot_read_sensors(void)
{
    // Если связь с котлом не установлена - пропускаем чтение
    if (!communication_established)
    {
        ESP_LOGD(TAG, "Skipping sensor read - no communication");
        return;
    }

    // Чтение основных сенсоров с задержками между вызовами
    ot_data.boiler_temperature = esp_ot_get_boiler_temperature();
    vTaskDelay(pdMS_TO_TICKS(20)); // Увеличена задержка
    taskYIELD();

    ot_data.return_temperature = esp_ot_get_return_temperature();
    vTaskDelay(pdMS_TO_TICKS(20));
    taskYIELD();

    if (ot_data.slave_config.dhw_present)
    {
        ot_data.dhw_temperature = esp_ot_get_dhw_temperature();
        vTaskDelay(pdMS_TO_TICKS(20));
        taskYIELD();

        ot_data.dhw_setpoint = esp_ot_get_dhw_setpoint();
        vTaskDelay(pdMS_TO_TICKS(20));
        taskYIELD();

        ot_data.flow_rate = esp_ot_get_flow_rate();
        vTaskDelay(pdMS_TO_TICKS(20));
        taskYIELD();
    }

    ot_data.modulation = esp_ot_get_modulation();
    vTaskDelay(pdMS_TO_TICKS(20));
    taskYIELD();

    ot_data.pressure = esp_ot_get_pressure();
    vTaskDelay(pdMS_TO_TICKS(20));
    taskYIELD();

    ot_data.outside_temperature = esp_ot_get_outside_temperature();
    vTaskDelay(pdMS_TO_TICKS(20));
    taskYIELD();

    if (ot_data.slave_config.ch2_present)
    {
        ot_data.flow_rate_ch2 = esp_ot_get_ch2_flow();
        vTaskDelay(pdMS_TO_TICKS(20));
        taskYIELD();
    }

    ESP_LOGI(TAG, "=== OPENTHERM STATUS ===");
    ESP_LOGI(TAG, "Boiler: CH=%s, DHW=%s, Flame=%s, Fault=%s, Diag=%s",
             ot_data.central_heating_active ? "ON" : "OFF",
             ot_data.hot_water_active ? "ON" : "OFF",
             ot_data.flame_on ? "ON" : "OFF",
             ot_data.is_fault ? "YES" : "NO",
             ot_data.diagnostic ? "YES" : "NO");
    ESP_LOGI(TAG, "Temps: CH=%.1f°C (set=%.0f), Return=%.1f°C (Δ=%.1f), DHW=%.1f°C (set=%.0f), Outside=%.1f°C",
             ot_data.boiler_temperature, targetCHTemp,
             ot_data.return_temperature, ot_data.boiler_temperature - ot_data.return_temperature,
             ot_data.dhw_temperature, targetDHWTemp,
             ot_data.outside_temperature);
    ESP_LOGI(TAG, "Params: Mod=%.1f%%, Press=%.1f bar, Flow=%.1f l/min",
             ot_data.modulation, ot_data.pressure, ot_data.flow_rate);
    ESP_LOGI(TAG, "Config: Type=%s, DHW=%s, Range CH=%d..%d°C, Cap=%dkW, MinMod=%d%%",
             ot_data.slave_config.control_type == 0 ? "MOD" : "ON/OFF",
             ot_data.slave_config.dhw_present ? "yes" : "no",
             ot_data.ch_min_max.min, ot_data.ch_min_max.max,
             ot_data.cap_mod.kw, ot_data.cap_mod.min_modulation);
    if (ot_data.is_fault)
    {
        ESP_LOGE(TAG, "FAULT: code=%d, diag=%d, service=%d, reset=%d",
                 ot_data.asf_flags.fault_code, ot_data.asf_flags.diag_code,
                 ot_data.asf_flags.is_service_request, ot_data.asf_flags.can_reset);
    }
    ESP_LOGI(TAG, "========================");
}

static bool um_ot_read_min_max(open_therm_message_id_t id, esp_ot_min_max_t *out,
                               const char *name, bool log_invalid)
{
    for (int attempt = 0; attempt < 2; attempt++)
    {
        ot_keepalive();
        unsigned long response = esp_ot_send_request(
            esp_ot_build_request(OT_READ_DATA, id, 0));

        if (esp_ot_is_valid_response(response) &&
            esp_ot_get_data_id(response) == id)
        {
            uint16_t result = esp_ot_get_uint(response);
            uint8_t min = (uint8_t)(result & 0x00FF);
            uint8_t max = (uint8_t)((result & 0xFF00) >> 8);
            if (min <= 100 && max <= 100 && min <= max)
            {
                out->min = min;
                out->max = max;
                return true;
            }
            if (attempt == 1 && log_invalid)
                ESP_LOGW(TAG, "OT %s bounds invalid: min=%d max=%d raw=0x%04X",
                         name, min, max, result);
        }
        else if (attempt == 1 && log_invalid)
        {
            ESP_LOGW(TAG, "OT %s bounds invalid response: 0x%08lX id=%d",
                     name, response, (int)esp_ot_get_data_id(response));
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return false;
}

static bool um_ot_read_capacity(esp_ot_cap_mod_t *out)
{
    for (int attempt = 0; attempt < 3; attempt++)
    {
        ot_keepalive();
        unsigned long response = esp_ot_send_request(
            esp_ot_build_request(OT_READ_DATA, MSG_ID_MAX_CAPACITY_MIN_MOD_LEVEL, 0));

        if (esp_ot_is_valid_response(response) &&
            esp_ot_get_data_id(response) == MSG_ID_MAX_CAPACITY_MIN_MOD_LEVEL)
        {
            uint16_t result = esp_ot_get_uint(response);
            uint8_t min = (uint8_t)(result & 0x00FF);
            uint8_t kw = (uint8_t)((result & 0xFF00) >> 8);
            if (kw >= 1 && kw <= 100 && min <= 100)
            {
                out->kw = kw;
                out->min_modulation = min;
                return true;
            }
            if (attempt == 2)
                ESP_LOGW(TAG, "OT capacity invalid: kw=%d min=%d raw=0x%04X",
                         kw, min, result);
        }
        else if (attempt == 2)
        {
            ESP_LOGW(TAG, "OT capacity invalid response: 0x%08lX id=%d",
                     response, (int)esp_ot_get_data_id(response));
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return false;
}

/**
 * @brief Периодическое чтение конфигурационных параметров (bounds, capacity)
 */
static bool um_ot_read_configuration(void)
{
    bool ok = true;

    esp_ot_min_max_t ch;
    if (um_ot_read_min_max(MSG_ID_MAX_TSET_UB_MAX_TSET_LB, &ch, "CH", true))
        ot_data.ch_min_max = ch;
    else
        ok = false;
    vTaskDelay(pdMS_TO_TICKS(10));

    if (ot_data.slave_config.dhw_present)
    {
        esp_ot_min_max_t dhw;
        if (um_ot_read_min_max(MSG_ID_TDHW_SET_UBT_DHW_SET_LB, &dhw, "DHW", false))
            ot_data.dhw_min_max = dhw;
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    esp_ot_cap_mod_t cap;
    if (um_ot_read_capacity(&cap))
        ot_data.cap_mod = cap;
    else
        ok = false;
    vTaskDelay(pdMS_TO_TICKS(10));

    esp_ot_min_max_t curve;
    if (um_ot_read_min_max(MSG_ID_OTC_HEAT_CURVE_UL_BOUNDS, &curve, "curve", false))
        ot_data.curve_bounds = curve;

    if (ok)
    {
        ESP_LOGI(TAG, "OT config: CH=%d..%d DHW=%d..%d cap=%dkW min=%d%% curve=%d..%d",
                 ot_data.ch_min_max.min, ot_data.ch_min_max.max,
                 ot_data.dhw_min_max.min, ot_data.dhw_min_max.max,
                 ot_data.cap_mod.kw, ot_data.cap_mod.min_modulation,
                 ot_data.curve_bounds.min, ot_data.curve_bounds.max);
    }

    // Чтение максимальной уставки UM_OTRM_
    // ot_data.ch_max_setpoint = esp_ot_get_ch_max_setpoint();

    return ok;
}

/**
 * @brief Отправка статуса master (WRITE-DATA id=0)
 */
static bool um_ot_send_master_status(void)
{
    unsigned long response = ot_send_status_raw();

    open_therm_response_status_t resp_status = esp_ot_get_last_response_status();

    /* Ответ принимаем только на тот же data-id: иначе «опоздавший» кадр
     * другого обмена (например, ID 56) читается как статус, и его бит 0
     * даёт ложный fault. */
    if (resp_status == OT_STATUS_SUCCESS &&
        esp_ot_is_valid_response(response) &&
        esp_ot_get_data_id(response) == MSG_ID_STATUS)
    {
        // Связь установлена
        if (!communication_established)
        {
            communication_established = true;
            ot_data.adapter_success = true;
            ESP_LOGI(TAG, "Communication with boiler established");
        }
        comm_fail_count = 0;

        ot_data.central_heating_active = esp_ot_is_central_heating_active(response);
        ot_data.hot_water_active = esp_ot_is_hot_water_active(response);
        ot_data.flame_on = esp_ot_is_flame_on(response);
        ot_data.is_fault = esp_ot_is_fault(response);
        ot_data.diagnostic = esp_ot_is_diagnostic(response);

        return true;
    }

    // Логируем только первые ошибки
    if (comm_fail_count < COMM_FAIL_LIMIT)
    {
        ESP_LOGD(TAG, "Failed to send master status, response: %d", resp_status);
    }
    else if (comm_fail_count == COMM_FAIL_LIMIT)
    {
        ESP_LOGW(TAG, "No boiler detected, entering low-communication mode");
        communication_established = false;
        ot_data.adapter_success = false;
        if (reset_requested)
        {
            reset_requested = false;
            ot_data.reset_pending = false;
            ot_data.reset_result = UM_OT_RESET_FAILED;
        }
    }

    comm_fail_count++;
    return false;
}

/**
 * @brief Отправка уставки CH температуры
 */
static bool um_ot_send_ch_setpoint(float setpoint)
{
    // Проверка bounds
    if (setpoint < ot_data.ch_min_max.min)
        setpoint = ot_data.ch_min_max.min;
    if (setpoint > ot_data.ch_min_max.max)
        setpoint = ot_data.ch_min_max.max;

    bool result = esp_ot_set_boiler_temperature(setpoint);
    if (result)
    {
        ESP_LOGI(TAG, "CH setpoint sent: %.0f°C", setpoint);
    }
    else
    {
        ESP_LOGW(TAG, "Failed to send CH setpoint: %.0f°C", setpoint);
    }

    return result;
}

/**
 * @brief Отправка уставки DHW температуры
 */
static bool um_ot_send_dhw_setpoint(float setpoint)
{
    if (!ot_data.slave_config.dhw_present)
    {
        ESP_LOGD(TAG, "DHW not supported, skipping setpoint");
        return false;
    }

    // Проверка bounds
    if (setpoint < ot_data.dhw_min_max.min)
        setpoint = ot_data.dhw_min_max.min;
    if (setpoint > ot_data.dhw_min_max.max)
        setpoint = ot_data.dhw_min_max.max;

    bool result = esp_ot_set_dhw_setpoint(setpoint);
    if (result)
    {
        ESP_LOGI(TAG, "DHW setpoint sent: %.0f°C", setpoint);
    }
    else
    {
        ESP_LOGW(TAG, "Failed to send DHW setpoint: %.0f°C", setpoint);
    }

    return result;
}

/**
 * @brief Прочитать ASF-флаги ошибки (ID 5) и OEM-код (ID 115).
 *
 * @return true — ответ на ID 5 валиден (даже если флаги нулевые).
 */
static bool um_ot_read_asf_flags(esp_ot_asf_flags_t *out)
{
    if (!out)
        return false;

    ot_keepalive();
    unsigned long response = esp_ot_send_request(
        esp_ot_build_request(OT_READ_DATA, MSG_ID_ASF_FLAGS, 0));

    if (!esp_ot_is_valid_response(response) ||
        esp_ot_get_data_id(response) != MSG_ID_ASF_FLAGS)
    {
        return false;
    }

    uint16_t asf = esp_ot_get_uint(response);
    uint8_t codes = (uint8_t)((asf & 0xFF00) >> 8);

    memset(out, 0, sizeof(*out));
    out->fault_code = (char)(asf & 0x00FF);
    out->is_service_request = (codes & (1 << 0)) != 0;
    out->can_reset = (codes & (1 << 1)) != 0;
    out->is_low_water_press = (codes & (1 << 2)) != 0;
    out->is_gas_flame_fault = (codes & (1 << 3)) != 0;
    out->is_air_press_fault = (codes & (1 << 4)) != 0;
    out->is_water_over_temp = (codes & (1 << 5)) != 0;

    /* OEM diagnostic (ID 115) — отдельный обмен и есть не у всех котлов:
     * читаем только когда в ID 5 реально что-то выставлено. */
    if (asf != 0)
    {
        ot_keepalive();
        unsigned long diag_response = esp_ot_send_request(
            esp_ot_build_request(OT_READ_DATA, MSG_ID_OEM_DDIAGNOSTIC_CODE, 0));
        if (esp_ot_is_valid_response(diag_response) &&
            esp_ot_get_data_id(diag_response) == MSG_ID_OEM_DDIAGNOSTIC_CODE)
        {
            out->diag_code = esp_ot_get_uint(diag_response);
        }
    }
    return true;
}

/**
 * @brief Прочитать детали ошибки (ID 5 и ID 115).
 *
 * Вызывается только из задачи OT и не чаще OT_FAULT_READ_INTERVAL_MS,
 * чтобы не перегружать шину. Бит is_fault берётся из ID 0: если котёл
 * выставил его, а ASF-флаги нулевые (ID 5 не реализован или ответ битый),
 * срабатывание считается ложным — это защита, которая была до d7fe120.
 */
static void um_ot_refresh_faults(bool force)
{
    if (!ot_data.is_fault)
    {
        if (fault_logged)
            ESP_LOGI(TAG, "Fault cleared");
        fault_logged = false;
        return;
    }

    TickType_t now = xTaskGetTickCount();
    if (!force && last_fault_read != 0 &&
        (now - last_fault_read) < pdMS_TO_TICKS(OT_FAULT_READ_INTERVAL_MS))
    {
        return;
    }
    last_fault_read = now;

    esp_ot_asf_flags_t flags;
    if (!um_ot_read_asf_flags(&flags))
    {
        /* ID 5 не прочитан: состояние из ID 0 не трогаем. */
        if (force)
            ESP_LOGW(TAG, "Fault details unavailable");
        return;
    }

    ot_data.asf_flags = flags;
    ot_data.fault_code = (uint8_t)flags.fault_code;

    if (flags.fault_code == 0 && flags.diag_code == 0 &&
        !flags.is_service_request && !flags.can_reset &&
        !flags.is_low_water_press && !flags.is_gas_flame_fault &&
        !flags.is_air_press_fault && !flags.is_water_over_temp)
    {
        memset(&ot_data.asf_flags, 0, sizeof(ot_data.asf_flags));
        ot_data.fault_code = 0;
        ot_data.is_fault = false;
        fault_logged = false;

        if (last_false_fault_log == 0 ||
            (now - last_false_fault_log) >= pdMS_TO_TICKS(OT_FAULT_LOG_INTERVAL_MS))
        {
            last_false_fault_log = now;
            ESP_LOGW(TAG, "Fault false-positive (ASF flags are zero), ignored");
        }
        return;
    }

    if (fault_logged)
        return;
    fault_logged = true;

    ESP_LOGE(TAG, "Fault: code=%u diag=%u svc=%d rst=%d lwp=%d gas=%d air=%d ovt=%d",
             (unsigned)(uint8_t)flags.fault_code, flags.diag_code,
             flags.is_service_request, flags.can_reset,
             flags.is_low_water_press, flags.is_gas_flame_fault,
             flags.is_air_press_fault, flags.is_water_over_temp);
}

static bool um_ot_response_ok(void)
{
    return esp_ot_get_last_response_status() == OT_STATUS_SUCCESS;
}

/**
 * @brief Выполнить отложенный сброс ошибки.
 *
 * Вызывается только из задачи OT после успешного обмена статусом,
 * когда шина свободна. Один запрос — один обмен, без параллельных
 * обращений из HTTP-задачи.
 */
static void um_ot_process_reset(void)
{
    if (!reset_requested)
        return;

    reset_requested = false;
    last_reset_tick = xTaskGetTickCount();

    /* Свежие ASF-флаги: can_reset = котёл разрешает remote reset. */
    um_ot_refresh_faults(true);

    if (!ot_data.is_fault)
    {
        ot_data.reset_result = UM_OT_RESET_NO_FAULT;
        ESP_LOGW(TAG, "Reset skipped: no active fault");
    }
    else if (!ot_data.asf_flags.can_reset)
    {
        ot_data.reset_result = UM_OT_RESET_NOT_ALLOWED;
        ESP_LOGW(TAG, "Reset skipped: remote reset disabled by boiler");
    }
    else
    {
        unsigned long response = ot_reset();
        bool ok = um_ot_response_ok() && esp_ot_is_valid_response(response);

        ot_data.reset_result = ok ? UM_OT_RESET_OK : UM_OT_RESET_FAILED;
        if (ok)
            ESP_LOGI(TAG, "Reset command sent");
        else
            ESP_LOGW(TAG, "Reset command failed");
    }

    /* Снимаем pending последним: HTTP-обработчик ждёт именно этот момент. */
    ot_data.reset_pending = false;
}

void um_ot_update_state_from_nvs()
{
    um_nvs_get_ot_enabled(&otEnabled);
    um_nvs_get_ot_dhw_setpoint(&targetDHWTemp);
    um_nvs_get_ot_ch_setpoint(&targetCHTemp);
    um_nvs_get_ot_ch_enabled(&enableCentralHeating);
    um_nvs_get_ot_dhw_enabled(&enableHotWater);
    um_nvs_get_ot_modulation(&ot_data.mod);
    um_nvs_get_ot_outdoor_temp_comp(&enableOutsideTemperatureCompensation);
}

/**
 * @brief Основная задача управления OpenTherm
 */
void um_opentherm_control_task_handler(void *pvParameter)
{
    // Инициализация начальных значений из NVS

    um_ot_update_state_from_nvs();

    // Инициализация last-значений
    last_ch_en = enableCentralHeating;
    last_dhw_en = enableHotWater;
    last_otc_en = enableOutsideTemperatureCompensation;
    last_cooling_en = enableCooling;
    last_ch2_en = enableCentralHeating2;
    last_ch_sp = targetCHTemp;
    last_dhw_sp = targetDHWTemp;

    // Флаги состояния
    bool config_read_done = false;
    bool slave_read_done = false;
    bool last_enabled_state = false;
    TickType_t last_nvs_check_time = xTaskGetTickCount();
    TickType_t last_slave_attempt = 0;
    TickType_t last_slave_success = 0;
    TickType_t last_config_attempt = 0;
    TickType_t last_config_success = 0;
    TickType_t last_status_print = 0;
    int comm_ok_count = 0;

    ESP_LOGI(TAG, "OpenTherm control task started");

    // Инициализация
    esp_err_t err = esp_ot_init(
        CONFIG_UM_CFG_OT_IN_GPIO, 
        CONFIG_UM_CFG_OT_OUT_GPIO, 
        false, 
        NULL
    );
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Init failed: %d", err);
        return;
    }

    vTaskDelay(pdMS_TO_TICKS(1000));

    int success_count = 0;
    int fail_count = 0;

    // Добавьте переменную состояния в начало файла
    static int sensor_step = 0;

    /* Detection нельзя запускать до появления связи с котлом: иначе все
     * supported-флаги обнулятся и больше не обновятся до перезагрузки. */
    bool supported_detected = false;
    TickType_t last_detect_attempt = 0;

    while (1)
    {
        if (!otEnabled)
        {
            if (reset_requested)
            {
                reset_requested = false;
                ot_data.reset_pending = false;
                ot_data.reset_result = UM_OT_RESET_FAILED;
            }
            vTaskDelay(pdMS_TO_TICKS(4000));
            continue;
        }
        um_ot_send_master_status();
        if (um_ot_response_ok())
        {
            TickType_t now = xTaskGetTickCount();
            if (comm_ok_count < 10)
                comm_ok_count++;

            /* Сброс и чтение деталей ошибки — только здесь, в задаче OT. */
            if (reset_requested)
                um_ot_process_reset();
            else
                um_ot_refresh_faults(false);

            /* Паспорт котла и конфигурацию читаем после нескольких успешных
             * обменов, чтобы дать шине устояться. При ошибке — повтор через
             * 30 секунд, при успехе — обновление раз в 30/60 минут. */
            if (comm_ok_count >= 5)
            {
                if ((!slave_read_done ||
                     (now - last_slave_success) >= pdMS_TO_TICKS(OT_SLAVE_REFRESH_MS)) &&
                    (last_slave_attempt == 0 ||
                     (now - last_slave_attempt) >= pdMS_TO_TICKS(OT_CONFIG_RETRY_MS)))
                {
                    last_slave_attempt = now;
                    if (um_ot_read_slave_configuration())
                    {
                        bool first_slave_read = !slave_read_done;
                        slave_read_done = true;
                        last_slave_success = now;
                        if (first_slave_read)
                        {
                            /* После паспорта котла нужен повтор конфигурации,
                             * чтобы прочитать DHW bounds с учётом dhw_present. */
                            config_read_done = false;
                            last_config_attempt = 0;
                        }
                    }
                }

                if ((!config_read_done ||
                     (now - last_config_success) >= pdMS_TO_TICKS(OT_CONFIG_READ_INTERVAL_MS)) &&
                    (last_config_attempt == 0 ||
                     (now - last_config_attempt) >= pdMS_TO_TICKS(OT_CONFIG_RETRY_MS)))
                {
                    last_config_attempt = now;
                    if (um_ot_read_configuration())
                    {
                        config_read_done = true;
                        last_config_success = now;
                    }
                }
            }

            if (!supported_detected)
            {
                if (last_detect_attempt == 0 ||
                    (now - last_detect_attempt) >= pdMS_TO_TICKS(30000))
                {
                    last_detect_attempt = now;
                    if (um_ot_detect_supported_features() == ESP_OK)
                    {
                        supported_detected = true;
                    }
                }
            }

            //  Всегда отправляем уставки
            esp_ot_set_boiler_temperature(targetCHTemp);
            esp_ot_set_dhw_setpoint(targetDHWTemp);

            int mod = pending_modulation;
            if (mod >= 0)
            {
                pending_modulation = -1;
                esp_ot_set_modulation_level(mod);
            }

            // Читаем ОДИН сенсор за цикл (по очереди)
            switch (sensor_step)
            {
            case 0:

                ot_data.boiler_temperature = esp_ot_get_boiler_temperature();
                break;
            case 1:
                if (ot_data.slave_config.dhw_present)
                {
                    ot_data.dhw_temperature = esp_ot_get_dhw_temperature();
                }
                break;
            case 2:
                ot_data.modulation = esp_ot_get_modulation();
                break;
            case 3:
                ot_data.pressure = esp_ot_get_pressure();
                break;
            case 4:
                ot_data.return_temperature = esp_ot_get_return_temperature();
                break;
            case 5:
                ot_data.outside_temperature = esp_ot_get_outside_temperature();
                break;
            }

            /* Полный статус в журнал — не чаще раза в 5 минут.
             * Актуальные значения всегда доступны через REST /api/state. */
            if (last_status_print == 0 ||
                (now - last_status_print) >= pdMS_TO_TICKS(OT_STATUS_PRINT_INTERVAL_MS))
            {
                um_ot_print_sensor_status();
                last_status_print = now;
            }

            sensor_step++;
            if (sensor_step > 5)
            {
                sensor_step = 0;
            }
        }

        vTaskDelay(pdMS_TO_TICKS(OT_MAIN_LOOP_DELAY_MS)); // пауза между циклами
    }
    vTaskDelete(NULL);
}

// ============================================
// Публичные функции (API)
// ============================================

esp_err_t um_ot_set_boiler_status(
    bool enable_central_heating,
    bool enable_hot_water,
    bool enable_cooling,
    bool enable_outside_temperature_compensation,
    bool enable_central_heating2)
{
    enableCentralHeating = enable_central_heating;
    enableHotWater = enable_hot_water;
    enableCooling = enable_cooling;
    enableOutsideTemperatureCompensation = enable_outside_temperature_compensation;
    enableCentralHeating2 = enable_central_heating2;

    ot_data.ch_en = enableCentralHeating;

    // Статус будет отправлен в следующем цикле apply_pending_changes
    return ESP_OK;
}

void um_ot_set_ch_setpoint(uint8_t temp)
{
    if (ot_data.ch_sp == temp)
        return;

    if (temp > 100)
        temp = 100;
    targetCHTemp = temp;
    ot_data.ch_sp = targetCHTemp;
    um_nvs_write_i8(UM_NVS_KEY_OT_CH_SETPOINT, targetCHTemp);
    ESP_LOGI(TAG, "CH temperature requested: %.0f°C", temp);
}

void um_ot_set_dhw_setpoint(uint8_t temp)
{
    if (ot_data.dhw_sp == temp)
        return;
    if (temp > 100)
        temp = 100;
    targetDHWTemp = temp;
    ot_data.dhw_sp = targetDHWTemp;
    um_nvs_write_i8(UM_NVS_KEY_OT_DHW_SETPOINT, targetDHWTemp);
    ESP_LOGI(TAG, "DHW setpoint requested: %.0f°C", temp);
}

/**
 * Публикует изменение уставки CH/DHW как событие датчика, чтобы автоматизации
 * и peer-устройства могли использовать её в условии if.rules.
 * Значение: 1 = включено, 0 = выключено.
 */
static void um_ot_publish_enable_state(const char *subtype, bool state)
{
    um_event_sensor_payload_t payload = {
        .category = UM_CATEGORY_OPENTHERM,
        .capability = UM_CAP_OPENTHERM,
        .serial = subtype,
        .value = state ? 1.0f : 0.0f,
        .use_webhooks = false,
    };
    esp_err_t err = um_event_publish(UMNI_EVENT_SENSOR_CHANGED,
                                     &payload, sizeof(payload), 0);
    if (err != ESP_OK)
        ESP_LOGW(TAG, "Failed to publish OT %s state: %s",
                 subtype, esp_err_to_name(err));
}

void um_ot_init()
{
    um_event_subscribe(UMNI_EVENT_ANY, um_opentherm_event_handler, NULL);

    esp_ot_init(
        CONFIG_UM_CFG_OT_IN_GPIO,
        CONFIG_UM_CFG_OT_OUT_GPIO,
        false, // Master mode
        NULL);

    vTaskDelay(pdMS_TO_TICKS(500));

    // Инициализация структуры ot_data
    memset(&ot_data, 0, sizeof(um_ot_data_t));

    // Чтение начальных значений из NVS
    um_nvs_get_ot_dhw_enabled(&enableHotWater);
    um_nvs_get_ot_dhw_setpoint(&targetDHWTemp);
    um_nvs_get_ot_ch_enabled(&enableCentralHeating);
    um_nvs_get_ot_ch_setpoint(&targetCHTemp);

    uint8_t mod = 0;
    um_nvs_get_ot_modulation(&mod);
    uint8_t hcr = 0;
    um_nvs_get_ot_heating_curve_ratio(&hcr);

    ot_data.dhw_en = enableHotWater;
    ot_data.dhw_sp = targetDHWTemp;
    ot_data.ch_sp = targetCHTemp;
    ot_data.ch_en = enableCentralHeating;
    ot_data.mod = mod;
    ot_data.hcr = hcr;

    // Стартовое состояние уставок для автоматизаций и peer-устройств
    um_ot_publish_enable_state("ch", ot_data.ch_en);
    um_ot_publish_enable_state("dhw", ot_data.dhw_en);

    // Создание задачи управления
    xTaskCreatePinnedToCore(
        um_opentherm_control_task_handler,
        TAG,
        configMINIMAL_STACK_SIZE * 6, // Увеличен стек
        NULL,
        3, // Приоритет
        &ot_handle,
        0); // Ядро 1

    initialized = true;
    ESP_LOGI(TAG, "OpenTherm initialized");
}

bool um_ot_is_initialized(void)
{
    return initialized;
}

um_ot_data_t um_ot_get_data()
{
    return ot_data;
}

esp_err_t um_ot_reset_error(void)
{
    if (!initialized || !otEnabled)
        return ESP_ERR_INVALID_STATE;
    if (!ot_data.adapter_success || !ot_data.is_fault)
        return ESP_ERR_INVALID_STATE;
    if (reset_requested || ot_data.reset_pending)
        return ESP_ERR_INVALID_STATE;

    TickType_t now = xTaskGetTickCount();
    if (last_reset_tick != 0 &&
        (now - last_reset_tick) < pdMS_TO_TICKS(OT_RESET_COOLDOWN_MS))
    {
        ESP_LOGW(TAG, "Reset rejected: cooldown");
        return ESP_ERR_INVALID_STATE;
    }

    ot_data.reset_result = UM_OT_RESET_NONE;
    ot_data.reset_pending = true;
    reset_requested = true;
    ESP_LOGI(TAG, "Reset error queued");
    return ESP_OK;
}

void um_ot_set_active(bool state)
{
    if (otEnabled == state)
        return;
    um_nvs_set_ot_enabled(state);
    otEnabled = state;
    ot_data.ready = otEnabled;
}

esp_err_t um_ot_set_ch_en(bool state)
{
    if (ot_data.ch_en == state)
        return ESP_OK;

    portENTER_CRITICAL(&ot_enable_guard_mux);
    bool allowed = um_switch_guard_allow(&ot_enable_guard[0], CONFIG_UM_CFG_OT_MIN_GAP_MS);
    portEXIT_CRITICAL(&ot_enable_guard_mux);
    if (!allowed)
    {
        if (um_switch_guard_log_tick(&ot_enable_guard[0]))
        {
            ESP_LOGW(TAG, "CH switch rejected: min gap %d ms",
                     CONFIG_UM_CFG_OT_MIN_GAP_MS);
        }
        return ESP_ERR_INVALID_STATE;
    }

    um_nvs_write_i8(UM_NVS_KEY_OT_CH, state ? 1 : 0);
    enableCentralHeating = state;
    ot_data.ch_en = state;
    ESP_LOGI(TAG, "Central heating active: %d", state);
    um_ot_publish_enable_state("ch", state);
    return ESP_OK;
}

esp_err_t um_ot_set_dhw_en(bool state)
{
    if (ot_data.dhw_en == state)
        return ESP_OK;

    portENTER_CRITICAL(&ot_enable_guard_mux);
    bool allowed = um_switch_guard_allow(&ot_enable_guard[1], CONFIG_UM_CFG_OT_MIN_GAP_MS);
    portEXIT_CRITICAL(&ot_enable_guard_mux);
    if (!allowed)
    {
        if (um_switch_guard_log_tick(&ot_enable_guard[1]))
        {
            ESP_LOGW(TAG, "DHW switch rejected: min gap %d ms",
                     CONFIG_UM_CFG_OT_MIN_GAP_MS);
        }
        return ESP_ERR_INVALID_STATE;
    }

    um_nvs_write_i8(UM_NVS_KEY_OT_DHW, state ? 1 : 0);
    enableHotWater = state;
    ot_data.dhw_en = state;
    ESP_LOGI(TAG, "Hot water active: %d", state);
    um_ot_publish_enable_state("dhw", state);
    return ESP_OK;
}

void um_ot_set_ch2(bool state)
{
    if (ot_data.ch2_en == state)
        return;
    if (!ot_data.slave_config.ch2_present)
    {
        ESP_LOGW(TAG, "CH2 not supported by boiler");
        return;
    }
    enableCentralHeating2 = state;
    ot_data.ch2_en = state;
    um_nvs_write_i8(UM_NVS_KEY_OT_CH2, state ? 1 : 0);
    ESP_LOGI(TAG, "CH2 active: %d", state);
}

void um_ot_set_otc_en(bool state)
{
    if (ot_data.otc_en == state)
        return;
    um_nvs_write_i8(UM_NVS_KEY_OT_OTC, state ? 1 : 0);
    enableOutsideTemperatureCompensation = state;
    ot_data.otc_en = state;
    ESP_LOGI(TAG, "Outside temperature compensation: %d", state);
}

void um_ot_set_modulation_level(int level)
{
    if (ot_data.mod == (uint8_t)level)
        return;
    if (level < 0)
        level = 0;
    if (level > 100)
        level = 100;

    // Проверка поддержки!
    if (!ot_data.supported.modulation_write)
    {
        ESP_LOGW(TAG, "Modulation level write NOT supported by boiler, ignoring");
        return;
    }

    um_nvs_write_i8(UM_NVS_KEY_OT_MOD, level);
    ot_data.mod = level;
    pending_modulation = level;
    ESP_LOGI(TAG, "Modulation level queued: %d%%", level);
}

void um_ot_set_heat_curve_ratio(int ratio)
{
    if (ot_data.hcr == ratio)
        return;
    if (ratio < 0)
        ratio = 0;
    if (ratio > 100)
        ratio = 100;

    // Проверка поддержки!
    if (!ot_data.supported.heat_curve_write)
    {
        ESP_LOGW(TAG, "Heat curve ratio write NOT supported by boiler, ignoring");
        return;
    }

    um_nvs_write_i8(UM_NVS_KEY_OT_HCR, ratio);
    ot_data.hcr = ratio;
    ot_data.heat_curve_ratio = ratio;
    ESP_LOGI(TAG, "Heat curve ratio set: %d", ratio);
}

void um_ot_update_state(bool otch, int otdhwsp, int ottbsp)
{
    um_ot_set_ch_en(otch);

    targetCHTemp = ottbsp;
    ot_data.ch_sp = ottbsp;

    targetDHWTemp = otdhwsp;
    ot_data.dhw_sp = otdhwsp;

    ESP_LOGI(TAG, "State updated: CH=%d, CH_SP=%d°C, DHW_SP=%d°C",
             otch, ottbsp, otdhwsp);
}

/* ------------------------------------------------------------------ */
/* Свойства OpenTherm для /api/state                                  */
/* ------------------------------------------------------------------ */

static cJSON *um_ot_property_create(bool supported, bool readable, bool writable)
{
    cJSON *property = cJSON_CreateObject();
    if (property == NULL)
    {
        return NULL;
    }

    cJSON_AddBoolToObject(property, "supported", supported);
    cJSON_AddBoolToObject(property, "read", readable);
    cJSON_AddBoolToObject(property, "write", writable);
    return property;
}

static void um_ot_property_add_bool(cJSON *properties, const char *name,
                                    bool supported, bool readable, bool writable,
                                    bool value)
{
    if (properties == NULL)
    {
        return;
    }

    cJSON *property = um_ot_property_create(supported, readable, writable);
    if (property == NULL)
    {
        return;
    }

    if (supported)
    {
        cJSON_AddBoolToObject(property, "value", value);
    }
    else
    {
        cJSON_AddNullToObject(property, "value");
    }

    cJSON_AddItemToObject(properties, name, property);
}

static void um_ot_property_add_number(cJSON *properties, const char *name,
                                      bool supported, bool readable, bool writable,
                                      double value, const char *unit)
{
    if (properties == NULL)
    {
        return;
    }

    cJSON *property = um_ot_property_create(supported, readable, writable);
    if (property == NULL)
    {
        return;
    }

    if (supported)
    {
        cJSON_AddNumberToObject(property, "value", value);
    }
    else
    {
        cJSON_AddNullToObject(property, "value");
    }

    if (unit != NULL)
    {
        cJSON_AddStringToObject(property, "unit", unit);
    }

    cJSON_AddItemToObject(properties, name, property);
}

static void um_ot_property_add_number_range(cJSON *properties, const char *name,
                                            bool supported, bool readable, bool writable,
                                            double value, double min, double max,
                                            const char *unit)
{
    if (properties == NULL)
    {
        return;
    }

    cJSON *property = um_ot_property_create(supported, readable, writable);
    if (property == NULL)
    {
        return;
    }

    if (supported)
    {
        cJSON_AddNumberToObject(property, "value", value);
        if (max > min)
        {
            cJSON_AddNumberToObject(property, "min", min);
            cJSON_AddNumberToObject(property, "max", max);
        }
    }
    else
    {
        cJSON_AddNullToObject(property, "value");
    }

    if (unit != NULL)
    {
        cJSON_AddStringToObject(property, "unit", unit);
    }

    cJSON_AddItemToObject(properties, name, property);
}

/**
 * @brief Получить JSON-строку со всеми данными состояния OpenTherm
 * @return char* JSON-строка (должна быть освобождена через free() после использования)
 *         или NULL при ошибке
 *
 * ВНИМАНИЕ! Вызывающий обязан освободить память: free(json_string);
 */
const char *um_ot_reset_result_str(int result)
{
    switch (result)
    {
    case UM_OT_RESET_OK:
        return "ok";
    case UM_OT_RESET_NO_FAULT:
        return "no_fault";
    case UM_OT_RESET_NOT_ALLOWED:
        return "remote_reset_disabled";
    case UM_OT_RESET_FAILED:
        return "failed";
    default:
        return "none";
    }
}

char *um_ot_get_status_json(void)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL)
    {
        ESP_LOGE(TAG, "Failed to create JSON object");
        return NULL;
    }

    // Основные флаги состояния
    cJSON_AddBoolToObject(root, "en", otEnabled);
    cJSON_AddBoolToObject(root, "ready", ot_data.ready);
    cJSON_AddBoolToObject(root, "adapter_success", ot_data.adapter_success);
    cJSON_AddNumberToObject(root, "status_code", ot_data.status);

    // Управляющие параметры (что мы задаем)
    cJSON_AddBoolToObject(root, "ch_en", enableCentralHeating);
    cJSON_AddNumberToObject(root, "ch_sp", targetCHTemp);
    cJSON_AddBoolToObject(root, "dhw_en", enableHotWater);
    cJSON_AddNumberToObject(root, "dhw_sp", targetDHWTemp);
    cJSON_AddBoolToObject(root, "otc_en", enableOutsideTemperatureCompensation);
    cJSON_AddBoolToObject(root, "cool_en", enableCooling);
    cJSON_AddBoolToObject(root, "ch2_en", enableCentralHeating2);
    cJSON_AddNumberToObject(root, "mod", ot_data.mod);
    cJSON_AddNumberToObject(root, "hcr", ot_data.hcr);

    // Обратная связь от котла
    cJSON_AddBoolToObject(root, "ch_active", ot_data.central_heating_active);
    cJSON_AddBoolToObject(root, "dhw_active", ot_data.hot_water_active);
    cJSON_AddBoolToObject(root, "flame_on", ot_data.flame_on);
    cJSON_AddBoolToObject(root, "is_fault", ot_data.is_fault);
    cJSON_AddBoolToObject(root, "diagnostic", ot_data.diagnostic);

    // Сброс ошибки: доступен только при активной ошибке и разрешении котла
    bool reset_available = ot_data.adapter_success && ot_data.is_fault &&
                           ot_data.asf_flags.can_reset;
    cJSON_AddBoolToObject(root, "reset_available", reset_available);
    cJSON_AddBoolToObject(root, "reset_pending", ot_data.reset_pending);
    cJSON_AddStringToObject(root, "reset_result",
                            um_ot_reset_result_str(ot_data.reset_result));

    // Температуры
    cJSON_AddNumberToObject(root, "boiler_temperature", ot_data.boiler_temperature);
    cJSON_AddNumberToObject(root, "return_temperature", ot_data.return_temperature);
    cJSON_AddNumberToObject(root, "dhw_temperature", ot_data.dhw_temperature);
    cJSON_AddNumberToObject(root, "outside_temperature", ot_data.outside_temperature);
    // cJSON_AddNumberToObject(root, "dhw_setpoint", ot_data.dhw_setpoint);
    //  cJSON_AddNumberToObject(root, "ch_max_setpoint", ot_data.ch_max_setpoint);

    // Другие параметры
    cJSON_AddNumberToObject(root, "modulation", ot_data.modulation);
    cJSON_AddNumberToObject(root, "pressure", ot_data.pressure);
    cJSON_AddNumberToObject(root, "flow_rate", ot_data.flow_rate);
    cJSON_AddNumberToObject(root, "flow_rate_ch2", ot_data.flow_rate_ch2);
    cJSON_AddNumberToObject(root, "fault_code", (uint8_t)ot_data.fault_code);

    // Конфигурация котла (что поддерживает)
    cJSON *config = cJSON_CreateObject();
    if (config)
    {
        cJSON_AddStringToObject(config, "control_type",
                                ot_data.slave_config.control_type == 0 ? "ON/OFF" : "MODULATING");
        cJSON_AddBoolToObject(config, "dhw_present", ot_data.slave_config.dhw_present);
        cJSON_AddStringToObject(config, "dhw_config",
                                ot_data.slave_config.dhw_config ? "STORAGE_TANK" : "INSTANTANEOUS");
        cJSON_AddBoolToObject(config, "ch2_present", ot_data.slave_config.ch2_present);
        cJSON_AddBoolToObject(config, "cooling_supported", ot_data.slave_config.cooling_supported);
        cJSON_AddBoolToObject(config, "pump_control_allowed", ot_data.slave_config.pump_control_allowed);
        cJSON_AddNumberToObject(config, "slave_ot_version", ot_data.slave_ot_version);
        cJSON_AddNumberToObject(config, "slave_product_version", ot_data.slave_product_version);
        cJSON_AddItemToObject(root, "boiler_config", config);
    }

    // Диапазоны (bounds)
    cJSON *bounds = cJSON_CreateObject();
    if (bounds)
    {
        cJSON *ch_bounds = cJSON_CreateObject();
        cJSON_AddNumberToObject(ch_bounds, "min", ot_data.ch_min_max.min);
        cJSON_AddNumberToObject(ch_bounds, "max", ot_data.ch_min_max.max);
        cJSON_AddItemToObject(bounds, "ch", ch_bounds);

        cJSON *dhw_bounds = cJSON_CreateObject();
        cJSON_AddNumberToObject(dhw_bounds, "min", ot_data.dhw_min_max.min);
        cJSON_AddNumberToObject(dhw_bounds, "max", ot_data.dhw_min_max.max);
        cJSON_AddItemToObject(bounds, "dhw", dhw_bounds);

        cJSON *curve_bounds = cJSON_CreateObject();
        cJSON_AddNumberToObject(curve_bounds, "min", ot_data.curve_bounds.min);
        cJSON_AddNumberToObject(curve_bounds, "max", ot_data.curve_bounds.max);
        cJSON_AddItemToObject(bounds, "hcr", curve_bounds);

        cJSON_AddItemToObject(root, "bounds", bounds);
    }

    // ASF флаги ошибок (если есть)
    if (ot_data.is_fault)
    {
        cJSON *faults = cJSON_CreateObject();
        if (faults)
        {
            cJSON_AddBoolToObject(faults, "active", true);
            cJSON_AddBoolToObject(faults, "diagnostic", ot_data.diagnostic);
            cJSON_AddBoolToObject(faults, "service_request", ot_data.asf_flags.is_service_request);
            cJSON_AddBoolToObject(faults, "can_reset", ot_data.asf_flags.can_reset);
            cJSON_AddBoolToObject(faults, "low_water_pressure", ot_data.asf_flags.is_low_water_press);
            cJSON_AddBoolToObject(faults, "gas_flame_fault", ot_data.asf_flags.is_gas_flame_fault);
            cJSON_AddBoolToObject(faults, "air_pressure_fault", ot_data.asf_flags.is_air_press_fault);
            cJSON_AddBoolToObject(faults, "water_over_temp", ot_data.asf_flags.is_water_over_temp);
            cJSON_AddNumberToObject(faults, "oem_fault_code", (uint8_t)ot_data.asf_flags.fault_code);
            cJSON_AddNumberToObject(faults, "oem_diagnostic_code", ot_data.asf_flags.diag_code);
            cJSON_AddItemToObject(root, "faults", faults);
        }
    }

    bool connected = ot_data.adapter_success;
    bool dhw_present = ot_data.slave_config.dhw_present;
    bool ch2_present = ot_data.slave_config.ch2_present;
    bool cooling_supported = ot_data.slave_config.cooling_supported;

    cJSON *supported = cJSON_CreateObject();
    if (supported)
    {
        cJSON_AddBoolToObject(supported, "modulation_read", ot_data.supported.modulation);
        cJSON_AddBoolToObject(supported, "modulation_write", ot_data.supported.modulation_write);
        cJSON_AddBoolToObject(supported, "heat_curve_read", ot_data.supported.heat_curve);
        cJSON_AddBoolToObject(supported, "heat_curve_write", ot_data.supported.heat_curve_write);
        cJSON_AddBoolToObject(supported, "outside_temperature", ot_data.supported.outside_temp);
        cJSON_AddBoolToObject(supported, "return_temperature", ot_data.supported.return_temp);
        cJSON_AddBoolToObject(supported, "pressure", ot_data.supported.pressure);
        cJSON_AddBoolToObject(supported, "flow_rate", ot_data.supported.flow_rate);
        cJSON_AddBoolToObject(supported, "dhw_present", dhw_present);
        cJSON_AddBoolToObject(supported, "modulating", ot_data.slave_config.control_type != 0);

        /* Дополнительные свойства, которые нужны фронтенду для выбора
         * отображаемых элементов. ID 1 (Control setpoint) обязателен,
         * поэтому ch_setpoint считается поддержанным при наличии связи. */
        cJSON_AddBoolToObject(supported, "ch_setpoint", ot_data.supported.ch_setpoint);
        cJSON_AddBoolToObject(supported, "dhw_setpoint", ot_data.supported.dhw_setpoint);
        cJSON_AddBoolToObject(supported, "boiler_temperature", connected);
        cJSON_AddBoolToObject(supported, "dhw_temperature", connected && dhw_present);
        cJSON_AddBoolToObject(supported, "flame", connected);
        cJSON_AddBoolToObject(supported, "fault", connected);
        cJSON_AddBoolToObject(supported, "ch2_present", ch2_present);
        cJSON_AddBoolToObject(supported, "cooling_supported", cooling_supported);
        cJSON_AddBoolToObject(supported, "pump_control_allowed", ot_data.slave_config.pump_control_allowed);

        cJSON_AddItemToObject(root, "supported_features", supported);
    }

    /* Свойства с метаданными для чтения/записи.
     * Формат:
     *   "name": {
     *     "supported": bool,  // поддерживает ли котёл/режим
     *     "read": bool,       // можно ли прочитать
     *     "write": bool,      // можно ли записать/включить
     *     "value": <value|null>,
     *     "min"/"max": number, // только для записываемых с известным диапазоном
     *     "unit": string
     *   }
     */
    cJSON *properties = cJSON_CreateObject();
    if (properties)
    {
        bool ch_supported = connected && ot_data.supported.ch_setpoint;
        bool dhw_connected = connected && dhw_present;
        bool dhw_sp_supported = connected && ot_data.supported.dhw_setpoint;
        bool mod_supported = connected && ot_data.supported.modulation_write;
        bool hcr_supported = connected && ot_data.supported.heat_curve_write;
        bool modulation_supported = connected && ot_data.supported.modulation;
        bool return_temp_supported = connected && ot_data.supported.return_temp;
        bool outside_temp_supported = connected && ot_data.supported.outside_temp;
        bool pressure_supported = connected && ot_data.supported.pressure;
        bool flow_rate_supported = connected && ot_data.supported.flow_rate;
        bool ch2_supported = connected && ch2_present;
        bool cool_supported = connected && cooling_supported;

        um_ot_property_add_bool(properties, "ch_en", connected, true, true, enableCentralHeating);
        um_ot_property_add_bool(properties, "dhw_en", dhw_connected, true, true, enableHotWater);
        um_ot_property_add_number_range(properties, "ch_sp", ch_supported, true, true,
                                        ot_data.ch_sp,
                                        ot_data.ch_min_max.min, ot_data.ch_min_max.max, "C");
        um_ot_property_add_number_range(properties, "dhw_sp", dhw_sp_supported, true, true,
                                        ot_data.dhw_sp,
                                        ot_data.dhw_min_max.min, ot_data.dhw_min_max.max, "C");
        um_ot_property_add_bool(properties, "otc_en", outside_temp_supported, true, true,
                                enableOutsideTemperatureCompensation);
        um_ot_property_add_bool(properties, "ch2_en", ch2_supported, true, true,
                                enableCentralHeating2);
        um_ot_property_add_bool(properties, "cool_en", cool_supported, true, true, enableCooling);
        um_ot_property_add_number_range(properties, "mod", mod_supported, true, true,
                                        ot_data.mod, 0, 100, "%");
        um_ot_property_add_number_range(properties, "hcr", hcr_supported, true, true,
                                        ot_data.hcr,
                                        ot_data.curve_bounds.min, ot_data.curve_bounds.max, "C");

        um_ot_property_add_number(properties, "modulation", modulation_supported,
                                  true, false, ot_data.modulation, "%");
        um_ot_property_add_number(properties, "boiler_temperature", connected,
                                  true, false, ot_data.boiler_temperature, "C");
        um_ot_property_add_number(properties, "dhw_temperature", dhw_connected,
                                  true, false, ot_data.dhw_temperature, "C");
        um_ot_property_add_number(properties, "return_temperature", return_temp_supported,
                                  true, false, ot_data.return_temperature, "C");
        um_ot_property_add_number(properties, "outside_temperature", outside_temp_supported,
                                  true, false, ot_data.outside_temperature, "C");
        um_ot_property_add_number(properties, "pressure", pressure_supported,
                                  true, false, ot_data.pressure, "bar");
        um_ot_property_add_number(properties, "flow_rate", flow_rate_supported,
                                  true, false, ot_data.flow_rate, "l/min");
        um_ot_property_add_number(properties, "flow_rate_ch2", ch2_supported,
                                  true, false, ot_data.flow_rate_ch2, "C");

        um_ot_property_add_bool(properties, "ch_active", connected, true, false,
                                ot_data.central_heating_active);
        um_ot_property_add_bool(properties, "dhw_active", dhw_connected, true, false,
                                ot_data.hot_water_active);
        um_ot_property_add_bool(properties, "flame_on", connected, true, false, ot_data.flame_on);
        um_ot_property_add_bool(properties, "is_fault", connected, true, false, ot_data.is_fault);
        um_ot_property_add_number(properties, "status_code", connected,
                                  true, false, ot_data.status, NULL);

        cJSON_AddItemToObject(root, "properties", properties);
    }

    // Преобразуем в строку
    char *json_string = cJSON_PrintUnformatted(root);

    // Очищаем JSON объект (обязательно!)
    cJSON_Delete(root);

    if (json_string == NULL)
    {
        ESP_LOGE(TAG, "Failed to print JSON");
    }

    return json_string;
}

/**
 * @brief Определение поддерживаемых функций котла.
 *
 * Вызывать только при наличии связи с котлом. При ошибке ранее найденные
 * флаги не сбрасываются, а функция возвращает ошибку — вызывающий код может
 * повторить попытку позже.
 */
esp_err_t um_ot_detect_supported_features(void)
{
    ESP_LOGD(TAG, "=== Detecting boiler supported features ===");

    // Быстрая проверка - есть ли котел?
    ot_keepalive();
    esp_ot_send_request(esp_ot_build_request(OT_READ_DATA, MSG_ID_STATUS, 0));

    if (!um_ot_response_ok())
    {
        ESP_LOGW(TAG, "Boiler not responding, feature detection postponed");
        return ESP_ERR_TIMEOUT;
    }

    unsigned long response;
    open_therm_message_type_t msg_type;

    // ВАЖНО: Используем READ-only запросы, не меняем настройки котла!

    // 1. Проверяем модуляцию (ID=17) - ТОЛЬКО ЧТЕНИЕ
    ot_keepalive();
    response = esp_ot_send_request(esp_ot_build_request(OT_READ_DATA, MSG_ID_REL_MOD_LEVEL, 0));
    msg_type = esp_ot_get_message_type(response);
    ot_data.supported.modulation = (msg_type != OT_UNKNOWN_DATA_ID);
    ESP_LOGD(TAG, "Modulation read: %s", ot_data.supported.modulation ? "SUPPORTED" : "NOT supported");

    // 2. Проверяем поддержку записи макс. модуляции (ID=14) - НЕ ПИШЕМ!
    // Для проверки поддержки используем READ, а не WRITE!
    ot_keepalive();
    response = esp_ot_send_request(esp_ot_build_request(OT_READ_DATA, MSG_ID_MAX_REL_MOD_LEVEL_SETTING, 0));
    msg_type = esp_ot_get_message_type(response);
    ot_data.supported.modulation_write = (msg_type != OT_UNKNOWN_DATA_ID && msg_type != OT_DATA_INVALID);
    ESP_LOGD(TAG, "Modulation write: %s", ot_data.supported.modulation_write ? "SUPPORTED" : "NOT supported");

    // 3. Проверяем кривую нагрева (ID=58) - ТОЛЬКО ЧТЕНИЕ
    ot_keepalive();
    response = esp_ot_send_request(esp_ot_build_request(OT_READ_DATA, MSG_ID_OTC_CURVE_RATIO, 0));
    msg_type = esp_ot_get_message_type(response);
    ot_data.supported.heat_curve = (msg_type != OT_UNKNOWN_DATA_ID);
    ESP_LOGD(TAG, "Heat curve read: %s", ot_data.supported.heat_curve ? "SUPPORTED" : "NOT supported");

    // 4. Проверяем поддержку записи кривой нагрева - ТОЛЬКО ЧТЕНИЕ.
    // Поддержка записи определяется наличием bounds (ID 50).
    esp_ot_min_max_t bounds;
    if (um_ot_read_min_max(MSG_ID_OTC_HEAT_CURVE_UL_BOUNDS, &bounds, "curve", false))
        ot_data.supported.heat_curve_write = (bounds.min > 0 || bounds.max > 0);
    ESP_LOGD(TAG, "Heat curve write: %s", ot_data.supported.heat_curve_write ? "SUPPORTED" : "NOT supported");

    // 5. Проверяем уставку DHW (ID=56) - READ не меняет настройки
    ot_keepalive();
    response = esp_ot_send_request(esp_ot_build_request(OT_READ_DATA, MSG_ID_TDHW_SET, 0));
    msg_type = esp_ot_get_message_type(response);
    ot_data.supported.dhw_setpoint = ot_data.slave_config.dhw_present &&
                                     (msg_type != OT_UNKNOWN_DATA_ID);
    ESP_LOGD(TAG, "DHW setpoint: %s", ot_data.supported.dhw_setpoint ? "SUPPORTED" : "NOT supported");

    // 6. Проверяем датчики (только чтение) - OK
    ot_keepalive();
    response = esp_ot_send_request(esp_ot_build_request(OT_READ_DATA, MSG_ID_TOUTSIDE, 0));
    msg_type = esp_ot_get_message_type(response);
    ot_data.supported.outside_temp = (msg_type != OT_UNKNOWN_DATA_ID);
    ESP_LOGD(TAG, "OTC: %s", ot_data.supported.outside_temp ? "SUPPORTED" : "NOT supported");

    ot_keepalive();
    response = esp_ot_send_request(esp_ot_build_request(OT_READ_DATA, MSG_ID_TRET, 0));
    msg_type = esp_ot_get_message_type(response);
    ot_data.supported.return_temp = (msg_type != OT_UNKNOWN_DATA_ID);
    ESP_LOGD(TAG, "Return temperature %s", ot_data.supported.return_temp ? "SUPPORTED" : "NOT supported");

    ot_keepalive();
    response = esp_ot_send_request(esp_ot_build_request(OT_READ_DATA, MSG_ID_CH_PRESSURE, 0));
    msg_type = esp_ot_get_message_type(response);
    ot_data.supported.pressure = (msg_type != OT_UNKNOWN_DATA_ID);
    ESP_LOGD(TAG, "Pressure %s", ot_data.supported.pressure ? "SUPPORTED" : "NOT supported");

    ot_keepalive();
    response = esp_ot_send_request(esp_ot_build_request(OT_READ_DATA, MSG_ID_DHW_FLOW_RATE, 0));
    msg_type = esp_ot_get_message_type(response);
    ot_data.supported.flow_rate = (msg_type != OT_UNKNOWN_DATA_ID);
    ESP_LOGD(TAG, "Flow rate %s", ot_data.supported.flow_rate ? "SUPPORTED" : "NOT supported");

    // ID 1 (Control setpoint) обязателен по OpenTherm v2.2 §5.2.
    ot_data.supported.ch_setpoint = true;

    ESP_LOGI(TAG, "OT supported: mod=%s curve=%s dhw_sp=%s otc=%s ret=%s press=%s flow=%s",
             ot_feature_mode(ot_data.supported.modulation, ot_data.supported.modulation_write),
             ot_feature_mode(ot_data.supported.heat_curve, ot_data.supported.heat_curve_write),
             ot_data.supported.dhw_setpoint ? "Y" : "-",
             ot_data.supported.outside_temp ? "Y" : "-",
             ot_data.supported.return_temp ? "Y" : "-",
             ot_data.supported.pressure ? "Y" : "-",
             ot_data.supported.flow_rate ? "Y" : "-");
    return ESP_OK;
}

#endif // UM_FEATURE_ENABLED(OPENTHERM)