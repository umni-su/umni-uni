// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

#include <string.h>
#include <stdlib.h>
#include "esp_mac.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_netif.h"
#include "esp_heap_caps.h"
#include "lwip/ip_addr.h"
#include "um_helpers.h"
#include "um_nvs.h"
#include "esp_sntp.h"
#include "time.h"
#include "um_capabilities.h"
#include "um_storage.h"
#include "mdns.h"

#define DEVICE_NAME_PREFIX "umni-"
#define DEVICE_NAME_MAX_LEN 32
#define UM_MDNS_API_SERVICE "_umni_api"
#define UM_MDNS_API_PROTO "_tcp"

static const char *TAG = "helpers";
static const char *MDNS_TAG = "mdns";

bool s_time_synced = false;
static volatile bool s_ntp_synced = false; // подтверждено колбэком SNTP
bool s_mdns_init = false;

/** Вызывается lwIP/SNTP при каждой успешной синхронизации времени. */
static void ntp_sync_callback(struct timeval *tv)
{
    (void)tv;
    if (!s_ntp_synced)
    {
        s_ntp_synced = true;
        ESP_LOGI(TAG, "NTP time synchronized");
    }
}

/** Применить часовой пояс из NVS к localtime_r(). */
esp_err_t um_helpers_apply_timezone(void)
{
    char *timezone = NULL;
    esp_err_t err = um_nvs_get_timezone(&timezone);
    if (err != ESP_OK || !timezone || !timezone[0])
    {
        if (timezone)
            free(timezone);

        /* Ключа ещё нет: um_nvs_initialize_with_defaults() не вызывается,
         * а без явного TZ newlib считает время по UTC. Из-за этого cron
         * срабатывает со сдвигом на часовой пояс (правило "0 20" — в 23:00
         * по Москве). Применяем и сохраняем документированное значение по
         * умолчанию, чтобы оно было видно и редактируемо в настройках. */
        setenv("TZ", UM_NVS_DEFAULT_TIMEZONE, 1);
        tzset();

        esp_err_t save = um_nvs_set_timezone(UM_NVS_DEFAULT_TIMEZONE);
        if (save != ESP_OK)
        {
            ESP_LOGW(TAG, "Timezone is not set, using default %s (save failed: %s)",
                     UM_NVS_DEFAULT_TIMEZONE, esp_err_to_name(save));
        }
        else
        {
            ESP_LOGW(TAG, "Timezone is not set, applied default %s",
                     UM_NVS_DEFAULT_TIMEZONE);
        }
        return ESP_OK;
    }

    setenv("TZ", timezone, 1);
    tzset();
    ESP_LOGI(TAG, "Timezone applied: %s", timezone);
    free(timezone);
    return ESP_OK;
}

// Инициализация SNTP
void um_helpers_time_init(void)
{
    if (s_time_synced)
        return;
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    um_helpers_apply_timezone();
    char *ntp_server = NULL;
    um_nvs_get_ntp(&ntp_server);
    if (ntp_server != NULL)
    {
        ESP_LOGI(TAG, "Initializing SNTP %s...", ntp_server);
        esp_sntp_setservername(0, ntp_server);
    }
    else
    {
        ESP_LOGI(TAG, "Initializing SNTP with default server");
        esp_sntp_setservername(0, "0.ru.pool.ntp.org");
    }

    esp_sntp_setservername(1, "1.ru.pool.ntp.org");
    esp_sntp_setservername(2, "2.ru.pool.ntp.org");

    esp_sntp_set_time_sync_notification_cb(ntp_sync_callback);
    esp_sntp_init();

    // Ждем синхронизации
    time_t now = 0;
    struct tm timeinfo = {0};
    int retry = 0;
    const int max_retry = 10;

    while (timeinfo.tm_year < (2020 - 1900) && ++retry < max_retry)
    {
        ESP_LOGI(TAG, "Waiting for system time to be set... (%d/%d)", retry, max_retry);
        vTaskDelay(pdMS_TO_TICKS(2000));
        time(&now);
        localtime_r(&now, &timeinfo);
    }

    if (retry < max_retry)
    {
        s_time_synced = true;
        s_ntp_synced = true;
        char time_str[64];
        strftime(time_str, sizeof(time_str), "%Y-%m-%d %H:%M:%S", &timeinfo);
        ESP_LOGI(TAG, "Time synchronized: %s", time_str);
    }
    else
    {
        ESP_LOGW(TAG, "Failed to sync time, using uptime (relative timestamps)");
        // Время всё ещё пригодно для timestamp-ов trust, но NTP не подтверждён:
        // планировщик cron продолжит ожидать колбэк синхронизации.
        s_time_synced = true;
    }
}

// Функция получения реального timestamp в миллисекундах
uint64_t um_helpers_get_real_timestamp_ms(void)
{
    if (s_time_synced)
    {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        return (uint64_t)tv.tv_sec * 1000 + (uint64_t)tv.tv_usec / 1000;
    }
    else
    {
        // Fallback на относительное время
        return esp_timer_get_time() / 1000;
    }
}

// Проверка синхронизации времени
bool um_helpers_is_time_synced(void)
{
    return s_time_synced;
}

// Подтверждённая синхронизация по NTP (используется cron).
bool um_helpers_is_ntp_synced(void)
{
    return s_ntp_synced;
}

/**
 * @brief Получает информацию о всех сетевых интерфейсах
 */
int um_helpers_get_network_interfaces(um_network_interface_info_t *interfaces, int max_count)
{
    if (!interfaces || max_count <= 0)
    {
        return 0;
    }

    int count = 0;
    esp_netif_t *netif = esp_netif_next_unsafe(NULL);

    while (netif != NULL && count < max_count)
    {
        esp_netif_ip_info_t ip_info;
        if (esp_netif_get_ip_info(netif, &ip_info) == ESP_OK)
        {
            um_network_interface_info_t *info = &interfaces[count];
            const char *ifkey = esp_netif_get_ifkey(netif);
            const char *desc = esp_netif_get_desc(netif);

            // Красиво именуем интерфейс для вывода
            if (strstr(ifkey, "STA"))
            {
                strncpy(info->interface_name, "wifi_sta", sizeof(info->interface_name));
            }
            else if (strstr(ifkey, "AP"))
            {
                strncpy(info->interface_name, "wifi_ap", sizeof(info->interface_name));
            }
            else if (strstr(ifkey, "ETH"))
            {
                strncpy(info->interface_name, "ethernet", sizeof(info->interface_name));
            }
            else
            {
                // Если ключ специфичный (как у W5500), копируем как есть
                strncpy(info->interface_name, ifkey, sizeof(info->interface_name));
            }

            esp_err_t mac_ret = ESP_FAIL;
            uint8_t mac[6] = {0};

            // Пытаемся получить MAC по типу интерфейса
            if (strstr(ifkey, "STA") || strstr(ifkey, "AP"))
            {
                // Для WiFi интерфейсов
                if (strstr(ifkey, "STA"))
                {
                    mac_ret = esp_read_mac(mac, ESP_MAC_WIFI_STA);
                }
                else if (strstr(ifkey, "AP"))
                {
                    mac_ret = esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
                }
            }
            else if (strstr(ifkey, "ETH") || (desc && strstr(desc, "eth")))
            {
                // Для Ethernet интерфейсов
                mac_ret = esp_read_mac(mac, ESP_MAC_ETH);
            }

            // Если не удалось получить MAC по типу, пробуем получить из netif
            if (mac_ret != ESP_OK)
            {
                // В ESP-IDF 5.5.2 можно попробовать получить MAC напрямую из netif
                // Это зависит от конкретной реализации интерфейса
                esp_netif_get_mac(netif, mac); // Некоторые версии имеют такую функцию
            }

            // Заполняем сетевые параметры
            snprintf(info->ip_address, sizeof(info->ip_address), IPSTR, IP2STR(&ip_info.ip));
            snprintf(info->netmask, sizeof(info->netmask), IPSTR, IP2STR(&ip_info.netmask));
            snprintf(info->gateway, sizeof(info->gateway), IPSTR, IP2STR(&ip_info.gw));
            snprintf(info->mac_address, sizeof(info->mac_address),
                     "%02x:%02x:%02x:%02x:%02x:%02x",
                     mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

            // Интерфейс считаем активным, если поднят линк и получен IP
            // Дополнительно можно проверить esp_netif_is_netif_up(netif)
            info->is_active = (ip_info.ip.addr != 0) ? 1 : 0;

            count++;
        }
        netif = esp_netif_next_unsafe(netif);
    }

    return count;
}

/**
 * @brief Получает информацию о доступной памяти
 */
int um_helpers_get_memory_info(um_memory_info_t *info)
{
    if (!info)
    {
        return -1;
    }

    // Реальные метрики heap: total — размер кучи, free/min — как в логах ESP-IDF
    info->total_heap = heap_caps_get_total_size(MALLOC_CAP_8BIT);
    info->free_heap = esp_get_free_heap_size();
    info->min_free_heap = esp_get_minimum_free_heap_size();

    return 0;
}

/**
 * @brief Генерирует имя устройства на основе MAC-адреса
 * @param prefix Префикс имени (например "umni-")
 * @param buffer Буфер для записи имени
 * @param buffer_size Размер буфера
 * @return char* Указатель на buffer или NULL при ошибке
 */
char *um_helpers_generate_device_name_from_mac(const char *prefix, char *buffer, size_t buffer_size)
{
    if (!buffer || buffer_size < 16)
    {
        return NULL;
    }

    uint8_t mac[6];

    // Получаем MAC-адрес
    esp_err_t ret = esp_read_mac(mac, ESP_MAC_WIFI_STA);
    if (ret != ESP_OK)
    {
        ret = esp_read_mac(mac, ESP_MAC_ETH);
        if (ret != ESP_OK)
        {
            ESP_LOGE("DEVICE_NAME", "Failed to read MAC address");
            return NULL;
        }
    }

    // Используем последние 3 байта MAC для уникальности
    const char *default_prefix = prefix ? prefix : "device-";

    snprintf(buffer, buffer_size, "%s%02x%02x%02x",
             default_prefix, mac[3], mac[4], mac[5]);

    return buffer;
}

/**
 * @brief Альтернативный вариант с полным MAC-адресом
 */
char *um_helpers_generate_device_name_full_mac(const char *prefix, char *buffer, size_t buffer_size)
{
    if (!buffer || buffer_size < 24)
    {
        return NULL;
    }

    uint8_t mac[6];

    esp_err_t ret = esp_read_mac(mac, ESP_MAC_WIFI_STA);
    if (ret != ESP_OK)
    {
        ret = esp_read_mac(mac, ESP_MAC_ETH);
        if (ret != ESP_OK)
        {
            ESP_LOGE("DEVICE_NAME", "Failed to read MAC address");
            return NULL;
        }
    }

    const char *default_prefix = prefix ? prefix : "device-";

    snprintf(buffer, buffer_size, "%s%02x%02x%02x%02x%02x%02x",
             default_prefix, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    return buffer;
}

esp_err_t um_helpers_get_systeminfo(cJSON **data)
{
    cJSON *systeminfo = cJSON_CreateObject();
    if (!systeminfo)
        return ESP_ERR_NO_MEM;
    cJSON *networks = cJSON_CreateArray();
    cJSON *heap = cJSON_CreateObject();

    char *hostname = NULL;
    char *title = NULL;
    if (um_nvs_get_hostname(&hostname) == ESP_OK && hostname)
    {
        cJSON_AddStringToObject(systeminfo, "hostname", hostname);
        free(hostname);
    }
    else
    {
        cJSON_AddStringToObject(systeminfo, "hostname", "unknown");
    }

    if (um_nvs_get_title(&title) == ESP_OK && title)
    {
        cJSON_AddStringToObject(systeminfo, "title", title);
        free(title);
    }
    else
    {
        cJSON_AddNullToObject(systeminfo, "title");
    }

    cJSON_AddStringToObject(systeminfo, "fw_ver", CONFIG_UMNI_FW_VERSION);
    cJSON_AddStringToObject(systeminfo, "device", UMNI_DEVICE);
    cJSON_AddNumberToObject(systeminfo, "uptime", esp_timer_get_time());
    cJSON_AddNumberToObject(systeminfo, "reset_reason", (int)esp_reset_reason());

    /* Время: локальное и UTC, часовой пояс и статус синхронизации по NTP.
     * Нужно, чтобы сдвиг расписания cron из-за неверного TZ было видно
     * сразу, без чтения логов. */
    cJSON *time_obj = cJSON_CreateObject();
    if (time_obj)
    {
        time_t now_ts = time(NULL);
        struct tm utc_tm;
        struct tm local_tm;
        char utc_str[24] = "";
        char local_str[24] = "";

        if (gmtime_r(&now_ts, &utc_tm) != NULL)
            strftime(utc_str, sizeof(utc_str), "%Y-%m-%d %H:%M:%S", &utc_tm);
        if (localtime_r(&now_ts, &local_tm) != NULL)
            strftime(local_str, sizeof(local_str), "%Y-%m-%d %H:%M:%S", &local_tm);

        char *tz = NULL;
        if (um_nvs_get_timezone(&tz) != ESP_OK)
            tz = NULL;

        cJSON_AddNumberToObject(time_obj, "unix", (double)now_ts);
        cJSON_AddStringToObject(time_obj, "utc", utc_str);
        cJSON_AddStringToObject(time_obj, "local", local_str);
        cJSON_AddStringToObject(time_obj, "tz", (tz && tz[0]) ? tz : "");
        cJSON_AddBoolToObject(time_obj, "time_synced", um_helpers_is_time_synced());
        cJSON_AddBoolToObject(time_obj, "ntp_synced", um_helpers_is_ntp_synced());
        cJSON_AddItemToObject(systeminfo, "time", time_obj);
        if (tz)
            free(tz);
    }

    char *cap_json = um_capabilities_get_json_array();
    if (cap_json)
    {
        cJSON *capabilities = cJSON_Parse(cap_json);
        if (capabilities)
        {
            if (cJSON_IsArray(capabilities))
            {
                // capabilities переходит под управление systeminfo
                cJSON_AddItemToObject(systeminfo, "capabilities", capabilities);
            }
            else
            {
                // Если не массив - удаляем
                cJSON_Delete(capabilities);
            }
        }
        free(cap_json);
    }

    bool automations_disabled = false;
    if (um_nvs_get_automations_disabled(&automations_disabled) != ESP_OK)
        automations_disabled = false;
    cJSON_AddBoolToObject(systeminfo, "automations_enabled", !automations_disabled);

    um_network_interface_info_t interfaces[3];
    int count = um_helpers_get_network_interfaces(interfaces, 3);

    for (int i = 0; i < count; i++)
    {
        cJSON *network_item = cJSON_CreateObject();
        cJSON_AddStringToObject(network_item, "name", interfaces[i].interface_name);
        cJSON_AddStringToObject(network_item, "mac", interfaces[i].mac_address);
        cJSON_AddStringToObject(network_item, "ip", interfaces[i].ip_address);
        cJSON_AddStringToObject(network_item, "mask", interfaces[i].netmask);
        cJSON_AddStringToObject(network_item, "gw", interfaces[i].gateway);
        cJSON_AddBoolToObject(network_item, "active", interfaces[i].is_active);
        cJSON_AddItemToArray(networks, network_item);
    }

    // Получаем информацию о памяти
    um_memory_info_t mem_info;
    if (um_helpers_get_memory_info(&mem_info) == 0)
    {
        cJSON_AddNumberToObject(heap, "total", mem_info.total_heap);
        cJSON_AddNumberToObject(heap, "free", mem_info.free_heap);
        cJSON_AddNumberToObject(heap, "min", mem_info.min_free_heap);
    }

    cJSON_AddItemToObject(systeminfo, "networks", networks);
    cJSON_AddItemToObject(systeminfo, "heap", heap);

    // Информация о SPIFFS (байты, проценты считает UI)
    size_t storage_total = 0;
    size_t storage_used = 0;
    bool storage_mounted = um_storage_is_mounted();
    cJSON *storage = cJSON_CreateObject();
    if (storage)
    {
        cJSON_AddBoolToObject(storage, "mounted", storage_mounted);
        if (storage_mounted &&
            um_storage_get_info(NULL, &storage_total, &storage_used) == ESP_OK)
        {
            cJSON_AddNumberToObject(storage, "total", (double)storage_total);
            cJSON_AddNumberToObject(storage, "used", (double)storage_used);
            cJSON_AddNumberToObject(storage, "free",
                                    (double)(storage_total > storage_used
                                                 ? storage_total - storage_used
                                                 : 0));
        }
        cJSON_AddItemToObject(systeminfo, "storage", storage);
    }

    *data = systeminfo;

    return ESP_OK;
}

esp_err_t um_helpers_get_hostname(char **hostname)
{
    return um_nvs_get_hostname(hostname);
}

esp_err_t um_helpers_mdns_init(void)
{
    if (s_mdns_init)
        return ESP_OK;
    ESP_LOGD(MDNS_TAG, "Initializing mDNS...");

    // Инициализируем mDNS
    esp_err_t err = mdns_init();
    if (err != ESP_OK)
    {
        ESP_LOGE(MDNS_TAG, "mDNS init failed: %d", err);
        return err;
    }

    char ready_host[DEVICE_NAME_MAX_LEN] = {0};

    // Получаем hostname из NVS (как в вашем коде)
    char *hostname = NULL;
    err = um_nvs_get_hostname(&hostname);

    if (err == ESP_OK && hostname != NULL && strlen(hostname) > 0)
    {
        // Используем сохранённый hostname
        mdns_hostname_set(hostname);
        strlcpy(ready_host, hostname, sizeof(ready_host));
        ESP_LOGD(MDNS_TAG, "Hostname set from NVS: %s.local", hostname);
        free(hostname);
    }
    else
    {
        // Генерируем из MAC как fallback
        char generated_name[DEVICE_NAME_MAX_LEN];
        um_helpers_generate_device_name_from_mac(DEVICE_NAME_PREFIX,
                                                 generated_name,
                                                 sizeof(generated_name));
        mdns_hostname_set(generated_name);
        strlcpy(ready_host, generated_name, sizeof(ready_host));
        ESP_LOGD(MDNS_TAG, "Hostname generated from MAC: %s.local", generated_name);
    }

    // Устанавливаем инстанс имя (friendly name)
    mdns_instance_name_set("UMNI Smart Controller");

    err = um_mdns_add_basic_services();
    err = um_mdns_add_discovery();

    ESP_LOGI(MDNS_TAG, "mDNS ready: %s.local, http:80", ready_host[0] ? ready_host : "unknown");
    s_mdns_init = true;
    return ESP_OK;
}

bool um_helpers_mdns_running(void)
{
    return s_mdns_init;
}

// Добавление базовых сервисов для обнаружения
esp_err_t um_mdns_add_basic_services(void)
{
    ESP_LOGD(MDNS_TAG, "Adding basic mDNS services...");

    // HTTP сервис (для веб-интерфейса)
    mdns_txt_item_t http_txt[] = {
        {"path", "/api/"},
        {"api_version", "1.0"}};

    esp_err_t err = mdns_service_add("UMNI Web Interface",
                                     "_http", "_tcp", 80,
                                     http_txt,
                                     sizeof(http_txt) / sizeof(http_txt[0]));
    if (err != ESP_OK)
    {
        ESP_LOGW(MDNS_TAG, "Failed to add HTTP service: %d", err);
    }

    ESP_LOGD(MDNS_TAG, "Basic services added");
    return ESP_OK;
}

// Универсальная функция добавления кастомного сервиса
esp_err_t um_mdns_add_service(const char *instance_name,
                              const char *service_type,
                              const char *proto,
                              uint16_t port,
                              um_mdns_txt_item_t *txt_items,
                              size_t txt_count)
{
    if (!service_type || !proto)
    {
        ESP_LOGE(MDNS_TAG, "Invalid parameters: service_type and proto required");
        return ESP_ERR_INVALID_ARG;
    }

    // Используем instance_name или hostname если не указан
    char *hostname = NULL;
    um_nvs_get_hostname(&hostname);

    if (!instance_name)
    {
        instance_name = hostname ? hostname : "UMNI Device";
    }

    // Конвертируем наш формат TXT в формат mdns
    mdns_txt_item_t *mdns_txt = NULL;
    if (txt_items && txt_count > 0)
    {
        mdns_txt = (mdns_txt_item_t *)malloc(sizeof(mdns_txt_item_t) * txt_count);
        if (!mdns_txt)
        {
            ESP_LOGE(MDNS_TAG, "Memory allocation failed");
            if (hostname)
                free(hostname);
            return ESP_ERR_NO_MEM;
        }

        for (size_t i = 0; i < txt_count; i++)
        {
            mdns_txt[i].key = txt_items[i].key;
            mdns_txt[i].value = txt_items[i].value;
        }
    }

    // Добавляем сервис
    esp_err_t err = mdns_service_add(instance_name,
                                     service_type,
                                     proto,
                                     port,
                                     mdns_txt,
                                     txt_count);

    if (mdns_txt)
        free(mdns_txt);
    if (hostname)
        free(hostname);

    if (err == ESP_OK)
    {
        ESP_LOGD(MDNS_TAG, "Service added: %s.%s.%s on port %d",
                 instance_name, service_type, proto, port);
    }
    else
    {
        ESP_LOGE(MDNS_TAG, "Failed to add service: %d", err);
    }

    return err;
}

static bool title_char_forbidden(unsigned char c)
{
    return c < 0x20 || c == 0x7F || c == '<' || c == '>' || c == '&' ||
           c == '"' || c == '\'' || c == '`' || c == '\\';
}

static size_t utf8_char_len(unsigned char c)
{
    if (c < 0x80)
        return 1;
    if (c >= 0xC2 && c <= 0xDF)
        return 2;
    if (c >= 0xE0 && c <= 0xEF)
        return 3;
    if (c >= 0xF0 && c <= 0xF4)
        return 4;
    return 0;
}

static bool utf8_sequence_valid(const unsigned char *p, size_t len)
{
    if (len == 3)
    {
        if (p[0] == 0xE0 && p[1] < 0xA0)
            return false;
        if (p[0] == 0xED && p[1] > 0x9F)
            return false;
    }
    else if (len == 4)
    {
        if (p[0] == 0xF0 && p[1] < 0x90)
            return false;
        if (p[0] == 0xF4 && p[1] > 0x8F)
            return false;
    }
    return true;
}

void um_helpers_copy_utf8(char *dst, size_t dst_size, const char *src)
{
    if (!dst || dst_size == 0)
        return;
    dst[0] = '\0';
    if (!src)
        return;

    const unsigned char *p = (const unsigned char *)src;
    size_t out = 0;
    while (*p)
    {
        size_t seq = utf8_char_len(*p);
        if (seq == 0)
        {
            p++;
            continue;
        }

        bool valid = true;
        for (size_t i = 1; i < seq; i++)
        {
            if (p[i] == '\0' || (p[i] & 0xC0) != 0x80)
            {
                valid = false;
                break;
            }
        }
        if (!valid || !utf8_sequence_valid(p, seq))
        {
            p++;
            continue;
        }

        if (out + seq >= dst_size)
            break;

        memcpy(dst + out, p, seq);
        out += seq;
        p += seq;
    }
    dst[out] = '\0';
}

// Обрезает неполный UTF-8 символ в конце строки длиной *n
static void title_cut_partial_utf8(char *s, size_t *n)
{
    size_t k = *n;
    while (k > 0 && ((unsigned char)s[k - 1] & 0xC0) == 0x80)
        k--;
    if (k == 0)
    {
        *n = 0;
        return;
    }
    unsigned char lead = (unsigned char)s[k - 1];
    size_t seq = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3
                                : lead >= 0xC0   ? 2
                                                 : 1;
    if ((k - 1) + seq > *n)
        *n = k - 1;
}

esp_err_t um_helpers_validate_title(const char *title)
{
    if (!title)
        return ESP_ERR_INVALID_ARG;

    size_t len = strlen(title);
    if (len == 0 || len > UM_TITLE_MAX_LEN)
        return ESP_ERR_INVALID_ARG;

    if (title[0] == ' ' || title[len - 1] == ' ')
        return ESP_ERR_INVALID_ARG;

    for (size_t i = 0; i < len; i++)
    {
        if (title_char_forbidden((unsigned char)title[i]))
            return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

esp_err_t um_helpers_sanitize_title(const char *in, char *out, size_t out_len)
{
    if (!in || !out || out_len == 0)
        return ESP_ERR_INVALID_ARG;

    size_t limit = out_len - 1;
    if (limit > UM_TITLE_MAX_LEN)
        limit = UM_TITLE_MAX_LEN;

    size_t n = 0;
    for (const char *p = in; *p; p++)
    {
        if (title_char_forbidden((unsigned char)*p))
            continue;
        if (n >= limit)
            break;
        out[n++] = *p;
    }
    title_cut_partial_utf8(out, &n);

    size_t start = 0;
    while (start < n && out[start] == ' ')
        start++;
    while (n > start && out[n - 1] == ' ')
        n--;

    if (start > 0)
        memmove(out, out + start, n - start);
    n -= start;
    out[n] = '\0';

    return n > 0 ? ESP_OK : ESP_ERR_NOT_FOUND;
}

static esp_err_t mdns_title_load(char *out, size_t out_len)
{
    char *title = NULL;
    if (um_nvs_get_title(&title) != ESP_OK || !title)
        return ESP_ERR_NOT_FOUND;

    esp_err_t err = um_helpers_sanitize_title(title, out, out_len);
    free(title);
    return err;
}

esp_err_t um_mdns_update_title(void)
{
    if (!s_mdns_init)
        return ESP_ERR_INVALID_STATE;

    char title[UM_TITLE_MAX_LEN + 1];
    if (mdns_title_load(title, sizeof(title)) != ESP_OK)
    {
        esp_err_t err = mdns_service_txt_item_remove(UM_MDNS_API_SERVICE, UM_MDNS_API_PROTO, "title");
        return err == ESP_ERR_NOT_FOUND ? ESP_OK : err;
    }

    return mdns_service_txt_item_set(UM_MDNS_API_SERVICE, UM_MDNS_API_PROTO, "title", title);
}

// Специальная функция для discovery (_umni_api._tcp)
esp_err_t um_mdns_add_discovery(void)
{
    // Получаем hostname для unique_id
    char *hostname = NULL;
    um_nvs_get_hostname(&hostname);

    char unique_id[64];
    char name[64];
    char title[UM_TITLE_MAX_LEN + 1];

    if (hostname)
    {
        snprintf(unique_id, sizeof(unique_id), "%s", hostname);
        snprintf(name, sizeof(name), "UMNI %s", hostname);
    }
    else
    {
        uint8_t mac[6];
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
        snprintf(unique_id, sizeof(unique_id), "umni_%02x%02x%02x", mac[3], mac[4], mac[5]);
        snprintf(name, sizeof(name), "UMNI Device");
    }

    um_mdns_txt_item_t discovery[] = {
        {"unique_id", unique_id},
        {"name", name},
        {"title", title}};

    size_t count = mdns_title_load(title, sizeof(title)) == ESP_OK ? 3 : 2;

    esp_err_t err = um_mdns_add_service(hostname,
                                        UM_MDNS_API_SERVICE,
                                        UM_MDNS_API_PROTO,
                                        80,
                                        discovery,
                                        count);

    if (hostname)
        free(hostname);

    return err;
}
