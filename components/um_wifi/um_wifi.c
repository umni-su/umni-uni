// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

#include "sdkconfig.h"
#include "base_config.h"

#if UM_FEATURE_ENABLED(WIFI)

// um_wifi.c
#include "um_wifi.h"
#include "um_events.h"
#include "esp_event.h"

static const char *TAG = "wifi_basic";
static esp_netif_t *sta_netif = NULL;
static esp_netif_t *ap_netif = NULL;
static um_wifi_config_t current_config = {0};
static bool is_initialized = false;
static bool sta_connected = false;

#define MAC2STR_UM(mac) (mac)[0], (mac)[1], (mac)[2], (mac)[3], (mac)[4], (mac)[5]
#define MACSTR_UM "%02x:%02x:%02x:%02x:%02x:%02x"

// Обработчики для um_events
static void wifi_event_disconnected_handler(void *arg, esp_event_base_t event_base,
                                            int32_t event_id, void *event_data)
{
    uint8_t reason = 0;
    if (event_data != NULL)
    {
        wifi_event_sta_disconnected_t *disconnected = (wifi_event_sta_disconnected_t *)event_data;
        reason = disconnected->reason;
    }

    sta_connected = false;
    ESP_LOGW(TAG, "WiFi STA disconnected, reason: %d, retrying...", reason);
    um_event_publish(UMNI_EVENT_WIFI_DISCONNECTED, NULL, 0, portMAX_DELAY);
    esp_wifi_connect();
}

static void wifi_event_sta_start_handler(void *arg, esp_event_base_t event_base,
                                         int32_t event_id, void *event_data)
{
    ESP_LOGI(TAG, "WiFi STA started, connecting...");
    esp_wifi_connect();
}

static void wifi_event_sta_connected_handler(void *arg, esp_event_base_t event_base,
                                             int32_t event_id, void *event_data)
{
    ESP_LOGI(TAG, "WiFi STA connected to AP");
    um_event_publish(UMNI_EVENT_WIFI_CONNECTED, NULL, 0, portMAX_DELAY);
}

static void wifi_event_ap_start_handler(void *arg, esp_event_base_t event_base,
                                        int32_t event_id, void *event_data)
{
    ESP_LOGI(TAG, "WiFi AP started");
}

static void wifi_event_ap_stop_handler(void *arg, esp_event_base_t event_base,
                                       int32_t event_id, void *event_data)
{
    ESP_LOGI(TAG, "WiFi AP stopped");
}

static void wifi_event_ap_staconnected_handler(void *arg, esp_event_base_t event_base,
                                               int32_t event_id, void *event_data)
{
    if (event_data == NULL)
    {
        ESP_LOGD(TAG, "AP station connected event with NULL data");
        return;
    }

    wifi_event_ap_staconnected_t *event = (wifi_event_ap_staconnected_t *)event_data;
    ESP_LOGI(TAG, "Station " MACSTR_UM " joined", MAC2STR_UM(event->mac));
}

static void wifi_event_ap_stadisconnected_handler(void *arg, esp_event_base_t event_base,
                                                  int32_t event_id, void *event_data)
{
    if (event_data == NULL)
    {
        ESP_LOGD(TAG, "AP station disconnected event with NULL data");
        um_event_publish(UMNI_EVENT_WIFI_DISCONNECTED, NULL, 0, portMAX_DELAY);
        return;
    }

    wifi_event_ap_stadisconnected_t *event = (wifi_event_ap_stadisconnected_t *)event_data;
    ESP_LOGI(TAG, "Station " MACSTR_UM " left", MAC2STR_UM(event->mac));
    um_event_publish(UMNI_EVENT_WIFI_DISCONNECTED, NULL, 0, portMAX_DELAY);
}

static void ip_event_got_ip_handler(void *arg, esp_event_base_t event_base,
                                    int32_t event_id, void *event_data)
{
    if (event_data == NULL)
    {
        ESP_LOGE(TAG, "Got IP event with NULL data");
        return;
    }

    ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;

    // Проверка, что это IP для STA (не для AP)
    if (event->esp_netif != sta_netif)
    {
        ESP_LOGD(TAG, "Got IP event for non-STA interface, ignoring");
        return;
    }

    sta_connected = true;
    ESP_LOGI(TAG, "WiFi STA Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
    um_event_publish(UMNI_EVENT_WIFI_CONNECTED, NULL, 0, portMAX_DELAY);
}

static void ip_event_ap_staipassigned_handler(void *arg, esp_event_base_t event_base,
                                              int32_t event_id, void *event_data)
{
    if (event_data == NULL)
    {
        ESP_LOGD(TAG, "AP assigned IP event with NULL data");
        return;
    }

    ESP_LOGI(TAG, "AP assigned IP to station");
}

static bool parse_ipv4(const char *str, esp_ip4_addr_t *out)
{
    if (str == NULL || str[0] == '\0' || out == NULL)
        return false;

    return esp_netif_str_to_ip4(str, out) == ESP_OK && out->addr != 0;
}

static void apply_hostname(esp_netif_t *netif, const char *hostname)
{
    if (netif == NULL || hostname == NULL || hostname[0] == '\0')
        return;

    esp_err_t err = esp_netif_set_hostname(netif, hostname);
    if (err != ESP_OK)
    {
        ESP_LOGW(TAG, "Failed to set hostname %s: %s", hostname, esp_err_to_name(err));
    }
    else
    {
        ESP_LOGI(TAG, "Hostname set: %s", hostname);
    }
}

static esp_err_t apply_static_ip(esp_netif_t *netif, const char *ip, const char *netmask,
                                 const char *gateway, const char *dns)
{
    esp_ip4_addr_t ip4 = {0};
    esp_ip4_addr_t mask4 = {0};
    esp_ip4_addr_t gw4 = {0};

    if (!parse_ipv4(ip, &ip4) || !parse_ipv4(netmask, &mask4) || !parse_ipv4(gateway, &gw4))
    {
        ESP_LOGE(TAG, "Invalid static IPv4 config: ip=%s netmask=%s gateway=%s",
                 ip ? ip : "(null)", netmask ? netmask : "(null)", gateway ? gateway : "(null)");
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = esp_netif_dhcpc_stop(netif);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED)
    {
        ESP_LOGW(TAG, "Failed to stop DHCP client: %s", esp_err_to_name(err));
    }

    esp_netif_ip_info_t ip_info = {0};
    ip_info.ip.addr = ip4.addr;
    ip_info.netmask.addr = mask4.addr;
    ip_info.gw.addr = gw4.addr;

    err = esp_netif_set_ip_info(netif, &ip_info);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to set static IP: %s", esp_err_to_name(err));
        esp_netif_dhcpc_start(netif);
        return err;
    }

    if (dns && dns[0] != '\0')
    {
        esp_ip4_addr_t dns4 = {0};
        if (parse_ipv4(dns, &dns4))
        {
            esp_netif_dns_info_t dns_info = {0};
            dns_info.ip.type = ESP_IPADDR_TYPE_V4;
            dns_info.ip.u_addr.ip4.addr = dns4.addr;
            err = esp_netif_set_dns_info(netif, ESP_NETIF_DNS_MAIN, &dns_info);
            if (err != ESP_OK)
                ESP_LOGW(TAG, "Failed to set DNS %s: %s", dns, esp_err_to_name(err));
        }
        else
        {
            ESP_LOGW(TAG, "Invalid DNS server ignored: %s", dns);
        }
    }

    ESP_LOGI(TAG, "Static IP configured: %s netmask %s gateway %s", ip, netmask, gateway);
    return ESP_OK;
}

static void apply_dhcp(esp_netif_t *netif)
{
    esp_err_t err = esp_netif_dhcpc_start(netif);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED)
    {
        ESP_LOGE(TAG, "Failed to start DHCP client: %s", esp_err_to_name(err));
        return;
    }

    ESP_LOGI(TAG, "DHCP enabled");
}

static void setup_sta(void)
{
    if (current_config.mode == UM_WIFI_MODE_STA || current_config.mode == UM_WIFI_MODE_APSTA)
    {
        wifi_config_t wifi_config = {0};
        strlcpy((char *)wifi_config.sta.ssid, current_config.sta.ssid, sizeof(wifi_config.sta.ssid));
        strlcpy((char *)wifi_config.sta.password, current_config.sta.password, sizeof(wifi_config.sta.password));
        if (strlen(current_config.sta.password) == 0)
        {
            wifi_config.sta.threshold.authmode = WIFI_AUTH_OPEN;
        }
        else
        {
            wifi_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
        }

        // Проверка что SSID не пустой
        if (strlen(current_config.sta.ssid) == 0)
        {
            ESP_LOGW(TAG, "STA SSID is empty, skipping STA configuration");
            return;
        }

        esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to set STA config: %s", esp_err_to_name(err));
            return;
        }

        ESP_LOGI(TAG, "STA configured: %s", current_config.sta.ssid);
    }
}

static void setup_ap(void)
{
    if (current_config.mode == UM_WIFI_MODE_AP || current_config.mode == UM_WIFI_MODE_APSTA)
    {
        wifi_config_t wifi_config = {0};
        strlcpy((char *)wifi_config.ap.ssid, current_config.ap.ssid, sizeof(wifi_config.ap.ssid));
        strlcpy((char *)wifi_config.ap.password, current_config.ap.password, sizeof(wifi_config.ap.password));
        wifi_config.ap.ssid_len = strlen((char *)wifi_config.ap.ssid);
        wifi_config.ap.channel = current_config.ap.channel;
        wifi_config.ap.max_connection = current_config.ap.max_connections;

        // Изменяем authmode в зависимости от наличия пароля
        if (strlen(current_config.ap.password) == 0)
        {
            wifi_config.ap.authmode = WIFI_AUTH_OPEN;
        }
        else
        {
            wifi_config.ap.authmode = WIFI_AUTH_WPA2_PSK;
        }

        if (current_config.ap.hidden)
        {
            wifi_config.ap.ssid_hidden = 1;
        }

        ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_config));
        ESP_LOGI(TAG, "AP configured: %s, channel: %d, authmode: %s",
                 current_config.ap.ssid,
                 current_config.ap.channel,
                 strlen(current_config.ap.password) == 0 ? "OPEN" : "WPA2_PSK");
    }
}

static void register_event_handlers(void)
{
    // Регистрация обработчиков WiFi событий через um_events
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_START, wifi_event_sta_start_handler, NULL);
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_CONNECTED, wifi_event_sta_connected_handler, NULL);
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, wifi_event_disconnected_handler, NULL);
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_START, wifi_event_ap_start_handler, NULL);
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_STOP, wifi_event_ap_stop_handler, NULL);
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_STACONNECTED, wifi_event_ap_staconnected_handler, NULL);
    esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_AP_STADISCONNECTED, wifi_event_ap_stadisconnected_handler, NULL);

    // Регистрация обработчиков IP событий ТОЛЬКО для STA режима
    if (current_config.mode == UM_WIFI_MODE_STA || current_config.mode == UM_WIFI_MODE_APSTA)
    {
        esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, ip_event_got_ip_handler, NULL);
    }

    // Это событие для AP режима (когда клиенту выдан IP)
    if (current_config.mode == UM_WIFI_MODE_AP || current_config.mode == UM_WIFI_MODE_APSTA)
    {
        esp_event_handler_register(IP_EVENT, IP_EVENT_ASSIGNED_IP_TO_CLIENT, ip_event_ap_staipassigned_handler, NULL);
    }
}

static void unregister_event_handlers(void)
{
    esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_STA_START, wifi_event_sta_start_handler);
    esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_STA_CONNECTED, wifi_event_sta_connected_handler);
    esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, wifi_event_disconnected_handler);
    esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_AP_START, wifi_event_ap_start_handler);
    esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_AP_STOP, wifi_event_ap_stop_handler);
    esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_AP_STACONNECTED, wifi_event_ap_staconnected_handler);
    esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_AP_STADISCONNECTED, wifi_event_ap_stadisconnected_handler);

    if (current_config.mode == UM_WIFI_MODE_STA || current_config.mode == UM_WIFI_MODE_APSTA)
    {
        esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, ip_event_got_ip_handler);
    }

    if (current_config.mode == UM_WIFI_MODE_AP || current_config.mode == UM_WIFI_MODE_APSTA)
    {
        esp_event_handler_unregister(IP_EVENT, IP_EVENT_ASSIGNED_IP_TO_CLIENT, ip_event_ap_staipassigned_handler);
    }
}

static void init_internal(um_wifi_config_t *config)
{
    if (config)
    {
        current_config = *config;
    }

    // Инициализация сетевого стека
    esp_netif_init();

    // Создание netif для STA
    if (current_config.mode == UM_WIFI_MODE_STA || current_config.mode == UM_WIFI_MODE_APSTA)
    {
        sta_netif = esp_netif_create_default_wifi_sta();
        if (sta_netif == NULL)
        {
            ESP_LOGE(TAG, "Failed to create STA netif");
            return;
        }

        // Hostname должен быть задан до старта DHCP-клиента
        apply_hostname(sta_netif, current_config.hostname);

        if (current_config.ip_mode == UM_WIFI_IP_STATIC)
        {
            esp_err_t ip_err = apply_static_ip(sta_netif, current_config.ip, current_config.netmask,
                                               current_config.gateway, current_config.dns);
            if (ip_err != ESP_OK)
            {
                ESP_LOGW(TAG, "Static IP not applied, falling back to DHCP");
                apply_dhcp(sta_netif);
            }
        }
        else
        {
            apply_dhcp(sta_netif);
        }
    }

    // Создание netif для AP
    if (current_config.mode == UM_WIFI_MODE_AP || current_config.mode == UM_WIFI_MODE_APSTA)
    {
        ap_netif = esp_netif_create_default_wifi_ap();
        // AP всегда работает на 192.168.4.1 (см. um_network); hostname задаём
        // только для единообразия, на выдачу адресов клиентам он не влияет.
        apply_hostname(ap_netif, current_config.hostname);
    }

    wifi_init_config_t wifi_init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wifi_init_cfg));

    // Регистрация обработчиков через um_events
    register_event_handlers();

    // ВАЖНО: сначала устанавливаем режим
    ESP_ERROR_CHECK(esp_wifi_set_mode(current_config.mode));

    // ПОТОМ настраиваем интерфейсы
    setup_sta();
    setup_ap();

    ESP_ERROR_CHECK(esp_wifi_start());

    is_initialized = true;
    ESP_LOGI(TAG, "WiFi initialized in mode: %d", current_config.mode);
    vTaskDelay(pdMS_TO_TICKS(2000));
}

static void stop_internal(void)
{
    if (!is_initialized)
    {
        return;
    }

    ESP_LOGI(TAG, "Stopping WiFi...");

    unregister_event_handlers();

    esp_err_t err = esp_wifi_stop();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_INIT)
    {
        ESP_LOGW(TAG, "esp_wifi_stop failed: %s", esp_err_to_name(err));
    }

    err = esp_wifi_deinit();
    if (err != ESP_OK && err != ESP_ERR_WIFI_NOT_INIT)
    {
        ESP_LOGW(TAG, "esp_wifi_deinit failed: %s", esp_err_to_name(err));
    }

    if (sta_netif)
    {
        esp_netif_destroy(sta_netif);
        sta_netif = NULL;
    }
    if (ap_netif)
    {
        esp_netif_destroy(ap_netif);
        ap_netif = NULL;
    }

    is_initialized = false;
    sta_connected = false;
    memset(&current_config, 0, sizeof(current_config));
}

void um_wifi_init(um_wifi_config_t *config)
{
    if (config == NULL || config->mode == UM_WIFI_MODE_NULL)
    {
        stop_internal();
        return;
    }

    if (is_initialized)
    {
        stop_internal();
    }

    init_internal(config);
}

void um_wifi_reinit(um_wifi_config_t *config)
{
    um_wifi_init(config);
}

void um_wifi_disconnect(void)
{
    if (!is_initialized)
        return;

    if (current_config.mode == UM_WIFI_MODE_STA || current_config.mode == UM_WIFI_MODE_APSTA)
    {
        esp_wifi_disconnect();
        sta_connected = false;
        ESP_LOGI(TAG, "STA disconnected");
        um_event_publish(UMNI_EVENT_WIFI_DISCONNECTED, NULL, 0, portMAX_DELAY);
    }

    if (current_config.mode == UM_WIFI_MODE_AP || current_config.mode == UM_WIFI_MODE_APSTA)
    {
        esp_wifi_stop();
        esp_wifi_start();
        ESP_LOGI(TAG, "AP restarted");
    }
}

char *um_wifi_get_sta_ip(void)
{
    if (!sta_netif || !(current_config.mode == UM_WIFI_MODE_STA || current_config.mode == UM_WIFI_MODE_APSTA))
        return NULL;

    esp_netif_ip_info_t ip_info;
    if (esp_netif_get_ip_info(sta_netif, &ip_info) != ESP_OK)
    {
        return NULL;
    }

    char *ip_str = malloc(16);
    if (ip_str)
    {
        sprintf(ip_str, IPSTR, IP2STR(&ip_info.ip));
    }
    return ip_str;
}

char *um_wifi_get_ap_ip(void)
{
    if (!ap_netif || !(current_config.mode == UM_WIFI_MODE_AP || current_config.mode == UM_WIFI_MODE_APSTA))
        return NULL;

    esp_netif_ip_info_t ip_info;
    if (esp_netif_get_ip_info(ap_netif, &ip_info) != ESP_OK)
    {
        return NULL;
    }

    char *ip_str = malloc(16);
    if (ip_str)
    {
        sprintf(ip_str, IPSTR, IP2STR(&ip_info.ip));
    }
    return ip_str;
}

char *um_wifi_get_mac(um_wifi_mode_t iface)
{
    uint8_t mac[6];
    esp_err_t err;

    if (iface == UM_WIFI_MODE_STA)
        err = esp_wifi_get_mac(WIFI_IF_STA, mac);
    else if (iface == UM_WIFI_MODE_AP)
        err = esp_wifi_get_mac(WIFI_IF_AP, mac);
    else
        return NULL;

    if (err != ESP_OK)
        return NULL;

    char *mac_str = malloc(18);
    if (mac_str)
    {
        sprintf(mac_str, MACSTR_UM, MAC2STR_UM(mac));
    }
    return mac_str;
}

bool um_wifi_is_sta_connected(void)
{
    return sta_connected;
}

wifi_ap_record_t *um_wifi_scan(uint16_t *count)
{
    bool need_cleanup = false;
    bool mode_restore_needed = false;
    wifi_mode_t previous_mode = WIFI_MODE_NULL;

    // Если WiFi не инициализирован - временно инициализируем в режиме STA
    if (!is_initialized)
    {
        ESP_LOGI(TAG, "WiFi not initialized, temporary init for scanning...");

        // Инициализация сетевого стека (если ещё не инициализирован)
        esp_netif_init();

        // Создаём временный netif для STA
        sta_netif = esp_netif_create_default_wifi_sta();

        wifi_init_config_t wifi_init_cfg = WIFI_INIT_CONFIG_DEFAULT();
        esp_err_t err = esp_wifi_init(&wifi_init_cfg);
        if (err != ESP_OK)
        {
            ESP_LOGE(TAG, "Failed to init WiFi for scan: %s", esp_err_to_name(err));
            return NULL;
        }

        // Устанавливаем режим STA
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
        ESP_ERROR_CHECK(esp_wifi_start());

        need_cleanup = true;
        is_initialized = true;

        // Даём время на инициализацию
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    else
    {
        // Запоминаем текущий режим, чтобы восстановить после сканирования
        esp_wifi_get_mode(&previous_mode);

        // Если режим не STA и не APSTA - временно переключаемся в STA
        if (previous_mode != WIFI_MODE_STA && previous_mode != WIFI_MODE_APSTA)
        {
            ESP_LOGI(TAG, "Temporarily switching from mode %d to STA for scanning...", previous_mode);
            ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
            vTaskDelay(pdMS_TO_TICKS(200));
            mode_restore_needed = true;
        }
    }

    // Запуск сканирования
    wifi_scan_config_t scan_config = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = true,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time = {
            .active = {
                .min = 100,
                .max = 300}}};

    esp_err_t scan_err = esp_wifi_scan_start(&scan_config, true);
    if (scan_err != ESP_OK)
    {
        ESP_LOGE(TAG, "Scan start failed: %s", esp_err_to_name(scan_err));

        // Восстанавливаем режим если нужно
        if (mode_restore_needed)
        {
            esp_wifi_set_mode(previous_mode);
        }

        // Если мы временно инициализировали WiFi - чистим за собой
        if (need_cleanup)
        {
            esp_wifi_stop();
            esp_wifi_deinit();
            if (sta_netif)
            {
                esp_netif_destroy(sta_netif);
                sta_netif = NULL;
            }
            is_initialized = false;
        }

        return NULL;
    }

    // Получаем результаты
    ESP_ERROR_CHECK(esp_wifi_scan_get_ap_num(count));

    wifi_ap_record_t *records = NULL;
    if (*count > 0)
    {
        records = malloc(sizeof(wifi_ap_record_t) * (*count));
        if (records)
        {
            ESP_ERROR_CHECK(esp_wifi_scan_get_ap_records(count, records));
            ESP_LOGI(TAG, "Scan completed, found %d APs", *count);
        }
    }
    else
    {
        ESP_LOGW(TAG, "No APs found");
    }

    // Восстанавливаем режим если временно переключали
    if (mode_restore_needed)
    {
        ESP_LOGI(TAG, "Restoring WiFi mode to %d", previous_mode);
        esp_wifi_set_mode(previous_mode);
    }

    // Если мы временно инициализировали WiFi - чистим за собой
    if (need_cleanup)
    {
        ESP_LOGI(TAG, "Cleaning up temporary WiFi...");
        esp_wifi_stop();
        esp_wifi_deinit();
        if (sta_netif)
        {
            esp_netif_destroy(sta_netif);
            sta_netif = NULL;
        }
        is_initialized = false;
    }

    return records;
}

#endif // UM_FEATURE_ENABLED(WIFI)