// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

#include <stdio.h>
#include <math.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "esp_system.h"
#include "base_config.h"
#include "um_events.h"
#include "um_storage.h"
#include "um_nvs.h"
#include "um_capabilities.h"
#include "um_helpers.h"
#include "um_sockets.h"
#include "um_backup.h"

#include "esp_heap_caps.h"
#include "esp_heap_trace.h"
#include "rom/ets_sys.h"
#ifdef CONFIG_HEAP_TRACING_STANDALONE
#define NUM_RECORDS 300
static heap_trace_record_t s_trace_records[NUM_RECORDS];
#endif

#if UM_FEATURE_ENABLED(LOG)
#include "um_log.h"
#endif
#include "um_network.h"
#include "um_automations.h"
#include "um_consts.h"

#if UM_FEATURE_ENABLED(DASHBOARD)
#include "um_dashboard.h"
#endif

#if UM_FEATURE_ENABLED(CRON)
#include "um_cron.h"
#endif

#if UM_FEATURE_ENABLED(WEBHOOKS)
#include "um_webhooks.h"
#endif

#if UM_FEATURE_ENABLED(OPENCOLLECTORS)
#include "um_opencollectors.h"
#endif

#if UM_FEATURE_ENABLED(BUZZER)
#include "um_buzzer.h"
#endif

#if UM_FEATURE_ENABLED(ALARM)
#include "um_alarm.h"
#endif

#if UM_FEATURE_ENABLED(INPUTS) || UM_FEATURE_ENABLED(OUTPUTS)
#include "um_dio.h"
#include "um_dio_config.h"
#endif

#if UM_FEATURE_ENABLED(OPENTHERM)
#include "um_opentherm.h"
#include "um_ot.h"
#endif

#if UM_FEATURE_ENABLED(WEBSERVER)
#include "um_webserver.h"
#endif

#if UM_FEATURE_ENABLED(ONEWIRE)
#include "um_onewire.h"
#include "um_onewire_config.h"
#endif

#if UM_FEATURE_ENABLED(NTC1) || UM_FEATURE_ENABLED(NTC2) || UM_FEATURE_ENABLED(AI1) || UM_FEATURE_ENABLED(AI2)
#include "um_adc_common.h"
#endif

#if UM_FEATURE_ENABLED(NTC1) || UM_FEATURE_ENABLED(NTC2)
#include "um_ntc.h"
#include "um_ntc_config.h"
#endif

#if UM_FEATURE_ENABLED(AI1) || UM_FEATURE_ENABLED(AI2)
#include "um_adc.h"
#include "um_adc_config.h"
#endif

#if UM_FEATURE_ENABLED(RF433)
#include "um_rf433.h"
#include "um_rf433_config.h"
#endif

#if UM_FEATURE_ENABLED(TRUST)
#include "um_trust.h"
#include "um_peer_events.h"
#endif

static const char *TAG = "main";

static bool has_connection = false;
static bool eth_connected = false;
static bool wifi_connected = false;

char *hostname = NULL;

TaskHandle_t um_sensors_task_handle = NULL;

// ========== ОЧЕРЕДЬ ДЛЯ СЕНСОРОВ ==========
static QueueHandle_t sensor_queue = NULL;
static TaskHandle_t publisher_task_handle = NULL;

static void um_log_task_stack(const char *name, TaskHandle_t handle)
{
    if (handle == NULL)
    {
        return;
    }

    UBaseType_t watermark = uxTaskGetStackHighWaterMark(handle);
    /* На ESP32 StackType_t = uint8_t, поэтому watermark уже в байтах. */
    ESP_LOGD("STACK", "%-16s watermark: %4u bytes free (min ever)",
             name, (unsigned)watermark);
}

/* Диагностика: если free heap ушёл в новый минимум, фиксируем это раз в цикл
 * опроса датчиков. В отличие от HTTP-трейса, ловит просадки от WiFi/AP,
 * syslog и фоновых задач. */
static void um_log_heap_min(void)
{
    static size_t s_last_min = (size_t)-1;
    size_t min_free = esp_get_minimum_free_heap_size();

    if (min_free >= s_last_min)
        return;

    s_last_min = min_free;
    ESP_LOGW("MEM", "min=%u free=%u largest=%u",
             (unsigned)min_free,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
}

static void um_log_known_task_stacks(void)
{
    static const char *task_names[] = {
        "sensor_pub",
        "um_main_device",
        "auto_act",
        "auto_wd",
        "peer_evt",
        "peer_pub",
        "um_log",
        "rf433_task",
        "rf433_recv",
        "cron",
        "alarm_task",
        "rf433_search",
        "opentherm",
        "buzzer_task",
        "input_monitor",
        "sys_evt",
        "Tmr Svc",
        "httpd",
        "tiT",
    };

    ESP_LOGD("STACK", "==== FreeRTOS stack watermarks ====");

    um_log_task_stack("sensor_pub", publisher_task_handle);
    um_log_task_stack("um_main_device", um_sensors_task_handle);

#if INCLUDE_xTaskGetHandle == 1
    for (size_t i = 0; i < sizeof(task_names) / sizeof(task_names[0]); i++)
    {
        TaskHandle_t handle = xTaskGetHandle(task_names[i]);
        if (handle == NULL || handle == publisher_task_handle || handle == um_sensors_task_handle)
        {
            continue;
        }
        um_log_task_stack(task_names[i], handle);
    }
#else
    ESP_LOGD("STACK", "xTaskGetHandle unavailable (INCLUDE_xTaskGetHandle!=1)");
#endif

    ESP_LOGD("STACK", "Free heap: %lu, min free heap: %lu",
             (unsigned long)esp_get_free_heap_size(),
             (unsigned long)esp_get_minimum_free_heap_size());

    size_t free_dma = heap_caps_get_free_size(MALLOC_CAP_DMA);
    size_t min_dma = heap_caps_get_minimum_free_size(MALLOC_CAP_DMA);
    size_t largest_dma = heap_caps_get_largest_free_block(MALLOC_CAP_DMA);

    if (free_dma < 16 * 1024 || largest_dma < 8 * 1024)
    {
        ESP_LOGW("DMA_STAT", "free=%u, min=%u, max_block=%u",
                 (unsigned)free_dma, (unsigned)min_dma, (unsigned)largest_dma);
    }
    else
    {
        ESP_LOGD("DMA_STAT", "free=%u, min=%u, max_block=%u",
                 (unsigned)free_dma, (unsigned)min_dma, (unsigned)largest_dma);
    }
}

typedef struct
{
    um_capability_t cap;
    char category[32];
    char serial[32];
    double value;
    bool use_webhooks;
} sensor_queue_item_t;

// Задача-обработчик очереди
static void publisher_task(void *pvParameters)
{
    sensor_queue_item_t item;

    while (1)
    {
        if (xQueueReceive(sensor_queue, &item, portMAX_DELAY))
        {
            if (!has_connection)
                continue;

            cJSON *json_data = cJSON_CreateObject();
            if (!json_data)
                continue;

            const char *cap_str = um_capabilities_get_name(item.cap);
            char *hostname = NULL;
            um_helpers_get_hostname(&hostname);

            cJSON_AddStringToObject(json_data, "device", hostname ? hostname : "umni-uni-unknown");
            cJSON_AddNumberToObject(json_data, "timestamp", um_helpers_get_real_timestamp_ms());
            cJSON_AddStringToObject(json_data, "event", "sensor_changed");
            cJSON_AddStringToObject(json_data, "capability", item.category);

            if (strlen(item.serial) == 0)
            {
                cJSON_AddNullToObject(json_data, "serial");
                cJSON_AddStringToObject(json_data, "identifier", cap_str);
            }
            else
            {
                cJSON_AddStringToObject(json_data, "serial", item.serial);
                cJSON_AddStringToObject(json_data, "identifier", item.serial);
            }
            cJSON_AddNumberToObject(json_data, "value", item.value);

            char *data = cJSON_PrintUnformatted(json_data);
            if (data)
            {
                um_sockets_send_syslog(item.category, data);
#if UM_FEATURE_ENABLED(WEBHOOKS)
                if (item.use_webhooks)
                {
                    um_webhooks_post_string(data);
                }
#endif
                free(data);
            }
            cJSON_Delete(json_data);
            free(hostname);
        }
    }
}

// Функция публикации (просто отправляет в очередь)
//
// Для периодически опрашиваемых датчиков (1-Wire, NTC, AI) не публикуем
// неизменные значения каждую минуту: только при заметном изменении или
// heartbeat раз в 5 минут. Фильтр стоит здесь, поэтому затрагивает только
// syslog/webhooks; шина событий (automations, peer) не меняется.
#define UM_PUB_FILTER_SLOTS 24
#define UM_PUB_TEMP_DELTA 0.1
#define UM_PUB_AI_DELTA 41.0
#define UM_PUB_HEARTBEAT_MS (5ULL * 60ULL * 1000ULL)

typedef struct
{
    um_capability_t cap;
    char serial[32];
    double last_value;
    uint64_t last_sent_ms;
    bool used;
} um_pub_filter_entry_t;

static um_pub_filter_entry_t s_pub_filter[UM_PUB_FILTER_SLOTS];

static bool um_pub_should_send(um_capability_t cap, const char *serial, double value)
{
    double delta;

    /* 1-Wire без серийного номера нельзя различить по ключу — не фильтруем. */
    if (cap == UM_CAP_ONEWIRE && (serial == NULL || serial[0] == '\0'))
    {
        return true;
    }

    switch (cap)
    {
    case UM_CAP_ONEWIRE:
    case UM_CAP_NTC1:
    case UM_CAP_NTC2:
        delta = UM_PUB_TEMP_DELTA; // °C
        break;
    case UM_CAP_AI1:
    case UM_CAP_AI2:
        delta = UM_PUB_AI_DELTA; // ~1% от 12-битного ADC
        break;
    default:
        return true; // входы/выходы/OC/OpenTherm/RF433 уже событийные
    }

    const char *key_serial = serial ? serial : "";
    uint64_t now_ms = (uint64_t)(esp_timer_get_time() / 1000);

    um_pub_filter_entry_t *slot = NULL;
    um_pub_filter_entry_t *free_slot = NULL;

    for (size_t i = 0; i < UM_PUB_FILTER_SLOTS; i++)
    {
        um_pub_filter_entry_t *entry = &s_pub_filter[i];

        if (!entry->used)
        {
            if (free_slot == NULL)
                free_slot = entry;
            continue;
        }

        if (entry->cap == cap && strcmp(entry->serial, key_serial) == 0)
        {
            slot = entry;
            break;
        }
    }

    if (slot == NULL)
    {
        if (free_slot == NULL)
        {
            // Таблица заполнена — лучше отправить, чем потерять событие.
            return true;
        }

        slot = free_slot;
        slot->used = true;
        slot->cap = cap;
        strncpy(slot->serial, key_serial, sizeof(slot->serial) - 1);
        slot->serial[sizeof(slot->serial) - 1] = '\0';
        slot->last_value = value;
        slot->last_sent_ms = now_ms;
        return true;
    }

    bool changed = isnan(value) || isnan(slot->last_value) ||
                   fabs(value - slot->last_value) >= delta;

    if (!changed && (now_ms - slot->last_sent_ms) < UM_PUB_HEARTBEAT_MS)
    {
        return false;
    }

    slot->last_value = value;
    slot->last_sent_ms = now_ms;
    return true;
}

static void publish_sensor_data(um_capability_t cap, char *category,
                                const char *serial, double value, bool use_webhooks)
{
    if (!has_connection)
        return;
    if (sensor_queue == NULL)
        return;

    if (!um_pub_should_send(cap, serial, value))
    {
        ESP_LOGD(TAG, "Skip unchanged %s %s: %.2f",
                 category, serial ? serial : "-", value);
        return;
    }

    sensor_queue_item_t item;
    item.cap = cap;
    item.value = value;
    item.use_webhooks = use_webhooks;

    // Безопасное копирование строк
    strncpy(item.category, category, sizeof(item.category) - 1);
    item.category[sizeof(item.category) - 1] = '\0';

    if (serial && strlen(serial) > 0)
    {
        strncpy(item.serial, serial, sizeof(item.serial) - 1);
        item.serial[sizeof(item.serial) - 1] = '\0';
    }
    else
    {
        item.serial[0] = '\0';
    }

    // Отправляем в очередь (неблокирующая)
    if (xQueueSend(sensor_queue, &item, 0) != pdTRUE)
    {
        ESP_LOGW(TAG, "Sensor queue full, dropping data");
    }
}

// Обработчик событий (тоже отправляет в очередь)
void um_main_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    switch (id)
    {
    case UMNI_EVENT_SENSOR_CHANGED:
    {
        um_event_sensor_payload_t *payload = (um_event_sensor_payload_t *)data;
        if (payload && payload->category)
        {
            publish_sensor_data(
                (um_capability_t)payload->capability,
                payload->category,
                payload->serial,
                payload->value,
                payload->use_webhooks);
        }
        break;
    }
    case UM_EVENT_RF433_SCAN:
        um_event_sensor_payload_t *payload = (um_event_sensor_payload_t *)data;
        if (payload)
        {
            ESP_LOGW(TAG, "RF433 scan device new event: serial - %s, value - %f", payload->serial, payload->value);

            cJSON *json_data = cJSON_CreateObject();

            const char *cap_str = um_capabilities_get_name(payload->capability);
            char *hostname = NULL;
            um_helpers_get_hostname(&hostname);

            cJSON_AddStringToObject(json_data, "device", hostname ? hostname : "umni-uni-unknown");
            cJSON_AddNumberToObject(json_data, "timestamp", um_helpers_get_real_timestamp_ms());
            cJSON_AddStringToObject(json_data, "capability", payload->category);

            if (strlen(payload->serial) == 0)
            {
                cJSON_AddNullToObject(json_data, "serial");
                cJSON_AddStringToObject(json_data, "identifier", cap_str);
            }
            else
            {
                cJSON_AddStringToObject(json_data, "serial", payload->serial);
                cJSON_AddStringToObject(json_data, "identifier", payload->serial);
            }
            cJSON_AddNumberToObject(json_data, "value", payload->value);

            char *data = cJSON_PrintUnformatted(json_data);

            if (data)
            {
                um_sockets_send_syslog("rf433_scan", data);
                free(data);
            }
            cJSON_Delete(json_data);
            free(hostname);
        }
        break;
    default:
        break;
    }
}

// Обработчик события получения IP
void um_main_connected_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    bool was_connected = has_connection;

    switch (id)
    {
    case UMNI_EVENT_ETH_CONNECTED:
        eth_connected = true;
        break;
    case UMNI_EVENT_WIFI_CONNECTED:
        wifi_connected = true;
        break;
    default:
        return;
    }

    has_connection = eth_connected || wifi_connected;
    /* Сервисы уже запущены первым интерфейсом — второй лишь резервирует канал. */
    if (was_connected && has_connection)
    {
        return;
    }

    if (has_connection)
    {
        um_helpers_time_init();
        um_helpers_mdns_init();

        uint16_t socket_port = 0;
        esp_err_t sock_res = um_nvs_get_socket_port(&socket_port);
        if (sock_res != ESP_OK)
        {
            socket_port = UM_NVS_DEFAULT_SOCKET_PORT;
        }
        sock_res = um_sockets_init(socket_port);
        if (sock_res == ESP_OK)
        {
            ESP_LOGI(TAG, "Syslog started on %d", socket_port);
        }

#if UM_FEATURE_ENABLED(WEBSERVER)
        um_webserver_start();
        /* Raw-endpoint'ы api/storage живут вне um_webserver и должны
         * перерегистрироваться после каждого старта сервера. */
        um_backup_init();
        /* Catch-all GET-шаблон обязан быть последним, иначе перехватывает
         * API-хендлеры, зарегистрированные после старта сервера. */
        um_webserver_register_static_fallback();
#endif
    }
}

// Обработчик событий отключения от сети
void um_main_disconnected_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    switch (id)
    {
    case UMNI_EVENT_ETH_DISCONNECTED:
        eth_connected = false;
        break;
    case UMNI_EVENT_WIFI_DISCONNECTED:
        wifi_connected = false;
        break;
    default:
        return;
    }

    has_connection = eth_connected || wifi_connected;
    if (!has_connection)
    {
        um_sockets_deinit();
#if UM_FEATURE_ENABLED(WEBSERVER)
        um_webserver_stop();
        ESP_LOGI(TAG, "Stop webserver");
#endif
    }
}

// Чтение сенсоров
void um_main_device_handler(void *args)
{
#ifdef CONFIG_HEAP_TRACING_STANDALONE
    static int s_loop_num = 0;
#endif

    ESP_LOGI("SENSORS", "Start reading sensors");
    while (true)
    {
        um_log_heap_min();
#ifdef CONFIG_HEAP_TRACING_STANDALONE
        s_loop_num++;
        if (s_loop_num == 2) // Начало окна: 2-й цикл (~63-я секунда работы)
        {
            /* ALL: нужен и churn (частые malloc/free), и живые блоки.
             * Для чистого поиска утечек можно заменить на HEAP_TRACE_LEAKS. */
            heap_trace_start(HEAP_TRACE_ALL);
            ESP_LOGW("STACK", "heap trace ALL started, window 60s");
        }
        else if (s_loop_num == 3) // Конец окна: ровно один цикл ~60 с
        {
            heap_trace_stop();
            size_t count = heap_trace_get_count();
            heap_trace_record_t rec;
            size_t live_big = 0;
            size_t freed_big = 0;
            /* Индексы alloced_by/freed_by ограничены CONFIG_HEAP_TRACING_STACK_DEPTH:
             * при depth=2 обращение к alloced_by[2..5] попадало в freed_by/tailq
             * и выдавало освобождённые блоки за утечку. */
            heap_trace_summary_t summary = {0};
            heap_trace_summary(&summary);
            ets_printf("=== LOOP 2->3 BIG ALLOCS (count=%u, depth=%d, overflow=%u, allocs=%u, frees=%u) ===\n",
                       (unsigned)count, CONFIG_HEAP_TRACING_STACK_DEPTH,
                       (unsigned)summary.has_overflowed,
                       (unsigned)summary.total_allocations,
                       (unsigned)summary.total_frees);
            for (size_t i = 0; i < count; i++)
            {
                if (heap_trace_get(i, &rec) != ESP_OK || rec.size < 1024)
                {
                    continue;
                }
                if (rec.freed)
                {
                    freed_big++;
                }
                else
                {
                    live_big++;
                }
                ets_printf("BIG: size=%u addr=%p %s\n", (unsigned)rec.size, rec.address,
                           rec.freed ? "FREED" : "LIVE");
                for (int d = 0; d < CONFIG_HEAP_TRACING_STACK_DEPTH; d++)
                {
                    ets_printf("  alloc[%d]=%p\n", d, rec.alloced_by[d]);
                }
                if (rec.freed)
                {
                    for (int d = 0; d < 2 && d < CONFIG_HEAP_TRACING_STACK_DEPTH; d++)
                    {
                        ets_printf("  free[%d]=%p\n", d, rec.freed_by[d]);
                    }
                }
            }
            ets_printf("=== END LOOP 2->3: big live=%u, big freed=%u ===\n",
                       (unsigned)live_big, (unsigned)freed_big);
        }
#endif
#if UM_FEATURE_ENABLED(ONEWIRE)
        const um_onewire_state_t *onewire_state = um_onewire_get_state();
        if (onewire_state->initialized)
        {
            for (int i = 0; i < onewire_state->sensor_count; i++)
            {
                const um_onewire_sensor_t *sensor = &onewire_state->sensors[i];
                if (sensor->active)
                {
                    float ow_temp;
                    if (um_onewire_read_temperature(sensor->address, &ow_temp) == ESP_OK)
                    {
                        um_event_sensor_payload_t ow_payload = {
                            .category = UM_CATEGORY_ONEWIRE,
                            .capability = (uint8_t)UM_CAP_ONEWIRE,
                            .serial = sensor->serial,
                            .value = sensor->temperature,
                            .use_webhooks = true};
                        um_event_publish(UMNI_EVENT_SENSOR_CHANGED,
                                         &ow_payload,
                                         sizeof(um_event_sensor_payload_t),
                                         portMAX_DELAY);
                    }
                }
            }
        }
#endif

#if UM_FEATURE_ENABLED(NTC1)
        float temp1;
        if (um_ntc_read_temperature(UM_NTC_CHANNEL_1, &temp1) == ESP_OK)
        {
            um_event_sensor_payload_t ntc1_payload = {
                .category = UM_CATEGORY_NTC,
                .capability = (uint8_t)UM_CAP_NTC1,
                .serial = NULL,
                .value = temp1,
                .use_webhooks = true};
            um_event_publish(UMNI_EVENT_SENSOR_CHANGED,
                             &ntc1_payload,
                             sizeof(um_event_sensor_payload_t),
                             portMAX_DELAY);
        }
#endif

#if UM_FEATURE_ENABLED(NTC2)
        float temp2;
        if (um_ntc_read_temperature(UM_NTC_CHANNEL_2, &temp2) == ESP_OK)
        {
            um_event_sensor_payload_t ntc2_payload = {
                .category = UM_CATEGORY_NTC,
                .capability = (uint8_t)UM_CAP_NTC2,
                .serial = NULL,
                .value = temp2,
                .use_webhooks = true};
            um_event_publish(UMNI_EVENT_SENSOR_CHANGED,
                             &ntc2_payload,
                             sizeof(um_event_sensor_payload_t),
                             portMAX_DELAY);
        }
#endif

#if UM_FEATURE_ENABLED(AI1)
        int adc1;
        if (um_adc_read_raw(UM_ADC_CHANNEL_1, &adc1) == ESP_OK)
        {
            um_event_sensor_payload_t ai1_payload = {
                .category = UM_CATEGORY_AI,
                .capability = (uint8_t)UM_CAP_AI1,
                .serial = NULL,
                .value = adc1,
                .use_webhooks = true};
            um_event_publish(UMNI_EVENT_SENSOR_CHANGED,
                             &ai1_payload,
                             sizeof(um_event_sensor_payload_t),
                             portMAX_DELAY);
        }
#endif

#if UM_FEATURE_ENABLED(AI2)
        int adc2;
        if (um_adc_read_raw(UM_ADC_CHANNEL_2, &adc2) == ESP_OK)
        {
            um_event_sensor_payload_t ai2_payload = {
                .category = UM_CATEGORY_AI,
                .capability = (uint8_t)UM_CAP_AI2,
                .serial = NULL,
                .value = adc2,
                .use_webhooks = true};
            um_event_publish(UMNI_EVENT_SENSOR_CHANGED,
                             &ai2_payload,
                             sizeof(um_event_sensor_payload_t),
                             portMAX_DELAY);
        }
#endif
        um_log_known_task_stacks();

        vTaskDelay(60000 / portTICK_PERIOD_MS);
    }
    vTaskDelete(NULL);
}

void shutdown_handler()
{
    ESP_LOGI(TAG, "Shutdown handler called. Performing cleanup...");
#if UM_FEATURE_ENABLED(INPUTS) || UM_FEATURE_ENABLED(OUTPUTS)
    um_dio_off_no_nvs();
#endif
#if UM_FEATURE_ENABLED(OPENCOLLECTORS)
    um_opencollectors_all_off();
#endif
    /* Запретить новые записи, дождаться текущей и размонтировать SPIFFS:
     * esp_restart() не должен оборвать переименование/fsync. Ожидание
     * ограничено, чтобы рестарт не завис на занятом мьютексе. */
    um_storage_shutdown(CONFIG_UM_CFG_FS_SHUTDOWN_TIMEOUT_MS);
}

void app_main(void)
{
#ifdef CONFIG_HEAP_TRACING_STANDALONE
    esp_err_t trace_err = heap_trace_init_standalone(s_trace_records, NUM_RECORDS);
    if (trace_err != ESP_OK)
    {
        ESP_LOGW(TAG, "heap trace init failed: %s", esp_err_to_name(trace_err));
    }
#endif

    um_webserver_mark_ota();

    ESP_LOGI(TAG, "========================================");
    ESP_LOGI(TAG, "Firmware Version: %s", CONFIG_UMNI_FW_VERSION);
    ESP_LOGI(TAG, "========================================");

    esp_register_shutdown_handler(shutdown_handler);

    um_capabilities_init();
    um_events_init();
    um_nvs_init();

    /* Политика хранения: mount без автоформата, деградация с дефолтами,
     * автоформат только после CONFIG_UM_CFG_FS_AUTO_FORMAT_AFTER неудач. */
    esp_err_t storage_err = um_storage_init("/spiffs", NULL, 8, false);
    if (storage_err != ESP_OK)
    {
        int8_t fs_fails = 0;
        if (um_nvs_read_i8("fsfail", &fs_fails) != ESP_OK || fs_fails < 0)
            fs_fails = 0;
        if (fs_fails < 127)
            fs_fails++;
        um_nvs_write_i8("fsfail", fs_fails);

        ESP_LOGE(TAG, "Storage unavailable (%s): degraded mode, fail #%d",
                 esp_err_to_name(storage_err), (int)fs_fails);

        if (fs_fails >= CONFIG_UM_CFG_FS_AUTO_FORMAT_AFTER)
        {
            ESP_LOGW(TAG, "Auto-format storage after %d failed mounts",
                     (int)fs_fails);
            esp_err_t fmt_err = um_storage_format(NULL);
            if (fmt_err == ESP_OK && !um_storage_is_mounted())
                fmt_err = um_storage_init("/spiffs", NULL, 8, false);
            if (fmt_err == ESP_OK)
                um_nvs_write_i8("fsfail", 0);
        }
    }
    else
    {
        um_nvs_write_i8("fsfail", 0);
    }

    /* Константы нужны правилам автоматизаций уже при их загрузке. */
    um_consts_init();
#if UM_FEATURE_ENABLED(DASHBOARD)
    um_dashboard_init();
#endif
#if UM_FEATURE_ENABLED(LOG)
    um_log_init();
    ESP_LOGI("boot", "UMNI %s, reset reason: %d",
             CONFIG_UMNI_FW_VERSION, (int)esp_reset_reason());
#endif
    um_nvs_get_hostname(&hostname);

#if UM_FEATURE_ENABLED(TRUST)
    um_trust_init();
#endif

    um_automations_init();

/* Подписки не должны уводить устройство в abort: ошибка логируется и меняет
 * только соответствующий поток событий. */
#define UM_SUBSCRIBE(event, handler)                                                      \
    do                                                                                    \
    {                                                                                     \
        esp_err_t err = um_event_subscribe((event), (handler), NULL);                     \
        if (err != ESP_OK)                                                                \
        {                                                                                 \
            ESP_LOGE(TAG, "subscribe %d failed: %s", (int)(event), esp_err_to_name(err)); \
        }                                                                                 \
    } while (0)

    UM_SUBSCRIBE(UMNI_EVENT_ANY, um_main_event_handler);

    UM_SUBSCRIBE(UMNI_EVENT_ETH_CONNECTED, um_main_connected_handler);
    UM_SUBSCRIBE(UMNI_EVENT_ETH_DISCONNECTED, um_main_disconnected_handler);

    UM_SUBSCRIBE(UMNI_EVENT_WIFI_CONNECTED, um_main_connected_handler);
    UM_SUBSCRIBE(UMNI_EVENT_WIFI_DISCONNECTED, um_main_disconnected_handler);

#undef UM_SUBSCRIBE

    // Создаем очередь для сенсоров
    sensor_queue = xQueueCreate(20, sizeof(sensor_queue_item_t));

    /* Воркер вебхуков создаётся лениво: при выключенной галочке не держим
     * 8 КБ стека и ~6 КБ очереди. Здесь готовим только статический мьютекс,
     * чтобы первый включённый enqueue не создал воркер дважды. */
#if UM_FEATURE_ENABLED(WEBHOOKS)
    if (um_webhooks_preinit() != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to initialize webhook lock");
    }
#endif

    // Создаем отдельную задачу для обработки очереди (СТЕК 8192 вместо 4096)
    xTaskCreate(publisher_task, "sensor_pub", 8192, NULL, 2, &publisher_task_handle);

// Загружаем информацию о перемычке (влияет на работу сети)
#if UM_FEATURE_ENABLED(INPUTS) || UM_FEATURE_ENABLED(OUTPUTS)
    um_dio_init();
#endif

    um_network_init();

#if UM_FEATURE_ENABLED(TRUST)
    /* UDP-сокеты можно создавать только после инициализации TCP/IP стека. */
    um_peer_events_init();
#endif

#if UM_FEATURE_ENABLED(NTC1) || UM_FEATURE_ENABLED(NTC2) || UM_FEATURE_ENABLED(AI1) || UM_FEATURE_ENABLED(AI2)
    esp_err_t ret_adc = um_adc_common_init();
    if (ret_adc != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to initialize ADC common");
    }
    else
    {
        adc_oneshot_unit_handle_t *adc_handle = &um_adc_common_handle;
#if UM_FEATURE_ENABLED(NTC1) || UM_FEATURE_ENABLED(NTC2)
        if (um_ntc_init(adc_handle) != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to initialize NTC");
        }
        um_ntc_set_all_enabled(true);
        um_ntc_store_init();
#endif
#if UM_FEATURE_ENABLED(AI1) || UM_FEATURE_ENABLED(AI2)
        if (um_adc_init(adc_handle) != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to initialize ADC");
        }
        um_adc_set_all_enabled(true);
#endif
    }
#endif

#if UM_FEATURE_ENABLED(OPENCOLLECTORS)
    um_opencollectors_init();
#endif
#if UM_FEATURE_ENABLED(BUZZER)
    um_buzzer_init();
#endif
#if UM_FEATURE_ENABLED(ALARM)
    um_alarm_init(UM_ALARM_EDGE_BOTH, false, false, 400);
#endif
#if UM_FEATURE_ENABLED(RF433)
    um_rf_433_init();
#endif
#if UM_FEATURE_ENABLED(ONEWIRE)
    esp_err_t ret = um_onewire_init();
    if (ret != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to initialize 1-Wire bus");
    }
    else
    {
        uint8_t sensor_count = um_onewire_scan();
        ESP_LOGI(TAG, "Found %d sensors", sensor_count);
        if (um_onewire_config_load() != ESP_OK)
        {
            um_onewire_config_create_default();
            um_onewire_config_load();
        }
        um_onewire_config_apply();
        um_onewire_config_save();
    }
#endif

    ESP_LOGI(TAG, "========================================");
    ESP_LOGI(TAG, "Application startup complete!");

#if UM_FEATURE_ENABLED(OPENTHERM)
    um_ot_init();
    //   ESP_LOGI(TAG, "Starting OpenTherm");

    // um_otrm_t *ot = um_otrm_create(26, 25, false);
    // um_otrm_begin(ot, NULL, NULL);

    // while (1)
    // {
    //     float ch_temp = um_otrm_get_boiler_temperature(ot);
    //     float dhw_temp = um_otrm_get_dhw_temperature(ot);

    //     if (um_otrm_get_last_response_status(ot) == UM_OTRM_RESPONSE_SUCCESS)
    //     {
    //         ESP_LOGI(TAG, "CH Temperature: %.2f °C", ch_temp);
    //         ESP_LOGI(TAG, "DHW Temperature: %.2f °C", dh_temp);

    //     }
    //     else
    //     {
    //         ESP_LOGE(TAG, "Failed to get temperature");
    //     }

    //     vTaskDelay(pdMS_TO_TICKS(1000));
    // }
#endif

    /* Датчики стартуют после OpenTherm: первое событие onewire должно
     * вычисляться против уже восстановленного из NVS ch_en. */
    /* Правила, построенные только на константах, не имеют событий датчиков:
     * применяем их после инициализации всех исполнительных устройств. */
    um_automations_apply_initial();

    xTaskCreatePinnedToCore(um_main_device_handler, "um_main_device_handler", 4096, NULL, 3, &um_sensors_task_handle, 1);

#if UM_FEATURE_ENABLED(CRON)
    // Планировщик стартует после готовности всех исполнительных устройств;
    // свою задачу он сам переведёт в рабочий режим после NTP-синхронизации.
    esp_err_t ret_cron = um_cron_init();
    if (ret_cron != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to initialize cron: %s", esp_err_to_name(ret_cron));
    }
#endif

    vTaskDelay(pdMS_TO_TICKS(1000));
    um_log_known_task_stacks();
}