// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

#include "um_network.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "um_dio.h"
#include "um_nvs.h"
#include "base_config.h"
#if UM_FEATURE_ENABLED(ETHERNET)
#include "um_ethernet.h"
#endif
#if UM_FEATURE_ENABLED(WIFI)
#include "um_wifi.h"
#endif

#include <string.h>
#include <stdlib.h>

static const char *TAG = "network";

uint8_t network_mode = 0;
um_eth_config_t eth_config;
#if UM_FEATURE_ENABLED(WIFI)
um_wifi_config_t wifi_config;
#endif

static bool has_valid_ipv4(const char *str)
{
    esp_ip4_addr_t addr = {0};
    return str != NULL && str[0] != '\0' &&
           esp_netif_str_to_ip4(str, &addr) == ESP_OK && addr.addr != 0;
}

static void load_hostname_into(char *dst, size_t dst_size)
{
    char *hostname = NULL;

    if (dst == NULL || dst_size == 0)
        return;

    dst[0] = '\0';
    if (um_nvs_get_hostname(&hostname) == ESP_OK && hostname != NULL)
    {
        strlcpy(dst, hostname, dst_size);
    }
    free(hostname);
}

#if UM_FEATURE_ENABLED(WIFI)
static void load_wifi_sta_config_from_nvs(um_wifi_config_t *config)
{
    char *ssid = NULL;
    char *password = NULL;
    uint8_t ip_type = 0;

    load_hostname_into(config->hostname, sizeof(config->hostname));

    // Получаем SSID/пароль из NVS
    um_nvs_get_wifi_sta_ssid(&ssid);
    um_nvs_get_wifi_sta_password(&password);
    um_nvs_get_wifi_type(&ip_type);

    // Используем hostname как SSID
    if (ssid && strlen(ssid) > 0)
    {
        strncpy(config->sta.ssid, ssid, sizeof(config->sta.ssid) - 1);
        config->sta.ssid[sizeof(config->sta.ssid) - 1] = '\0';
    }
    else
    {
        // Если hostname нет, используем дефолтный
        ESP_LOGW(TAG, "No ssid in NVS, using default SSID");
        strcpy(config->sta.ssid, "UMNI_Wifi");
    }

    // Копируем пароль
    strncpy(config->sta.password, password ? password : "", sizeof(config->sta.password) - 1);
    config->sta.password[sizeof(config->sta.password) - 1] = '\0';

    // Настройка IP
    if (ip_type == UM_NVS_IP_TYPE_STATIC)
    {
        char *ip = NULL, *netmask = NULL, *gateway = NULL, *dns = NULL;
        um_nvs_get_wifi_ip(&ip);
        um_nvs_get_wifi_netmask(&netmask);
        um_nvs_get_wifi_gateway(&gateway);
        um_nvs_get_wifi_dns(&dns);

        if (has_valid_ipv4(ip) && has_valid_ipv4(netmask) && has_valid_ipv4(gateway))
        {
            config->ip_mode = UM_WIFI_IP_STATIC;
            strlcpy(config->ip, ip, sizeof(config->ip));
            strlcpy(config->netmask, netmask, sizeof(config->netmask));
            strlcpy(config->gateway, gateway, sizeof(config->gateway));
            if (has_valid_ipv4(dns))
                strlcpy(config->dns, dns, sizeof(config->dns));
            else if (dns && dns[0] != '\0')
                ESP_LOGW(TAG, "Invalid static DNS ignored: %s", dns);
        }
        else
        {
            ESP_LOGW(TAG, "Incomplete static IP for WiFi STA, falling back to DHCP");
            config->ip_mode = UM_WIFI_IP_DHCP;
        }

        free(ip);
        free(netmask);
        free(gateway);
        free(dns);
    }
    else
    {
        config->ip_mode = UM_WIFI_IP_DHCP;
    }

    free(ssid);
    free(password);
}

static void load_wifi_ap_config_from_nvs(um_wifi_config_t *config)
{
    char *password = NULL;

    // SSID точки доступа берётся из hostname устройства
    load_hostname_into(config->hostname, sizeof(config->hostname));
    um_nvs_get_wifi_sta_password(&password);

    if (config->hostname[0] != '\0')
    {
        strlcpy(config->ap.ssid, config->hostname, sizeof(config->ap.ssid));
    }
    else
    {
        // Дефолтный SSID если hostname не задан
        strlcpy(config->ap.ssid, "UMNI_Config", sizeof(config->ap.ssid));
    }

    if (password != NULL && strlen(password) >= 8)
    {
        strlcpy(config->ap.password, password, sizeof(config->ap.password));
    }
    else
    {
        if (password != NULL && password[0] != '\0')
        {
            ESP_LOGW(TAG, "AP password is shorter than 8 chars, starting open AP");
        }
        config->ap.password[0] = '\0';
    }

    config->ap.channel = 6;
    /* AP — резервный режим для настройки; двух клиентов достаточно и это
     * заметно снижает per-station буферы WiFi. */
    config->ap.max_connections = 2;
    config->ap.hidden = false;

    free(password);
}
#endif // UM_FEATURE_ENABLED(WIFI)

static void start_eth_with_nvs_config(void)
{
#if UM_FEATURE_ENABLED(ETHERNET)
    uint8_t eth_type = 0;
    um_nvs_get_eth_type(&eth_type);

    memset(&eth_config, 0, sizeof(eth_config));
    load_hostname_into(eth_config.hostname, sizeof(eth_config.hostname));

    if (eth_type == UM_NVS_IP_TYPE_STATIC)
    {
        char *eth_ip = NULL, *eth_netmask = NULL, *eth_gateway = NULL, *eth_dns = NULL;
        um_nvs_get_eth_ip(&eth_ip);
        um_nvs_get_eth_netmask(&eth_netmask);
        um_nvs_get_eth_gateway(&eth_gateway);
        um_nvs_get_eth_dns(&eth_dns);

        if (has_valid_ipv4(eth_ip) && has_valid_ipv4(eth_netmask) && has_valid_ipv4(eth_gateway))
        {
            eth_config.mode = UM_ETH_MODE_STATIC;
            strlcpy(eth_config.ip, eth_ip, sizeof(eth_config.ip));
            strlcpy(eth_config.netmask, eth_netmask, sizeof(eth_config.netmask));
            strlcpy(eth_config.gateway, eth_gateway, sizeof(eth_config.gateway));
            if (has_valid_ipv4(eth_dns))
                strlcpy(eth_config.dns, eth_dns, sizeof(eth_config.dns));
            else if (eth_dns && eth_dns[0] != '\0')
                ESP_LOGW(TAG, "Invalid static DNS ignored: %s", eth_dns);
        }
        else
        {
            ESP_LOGW(TAG, "Incomplete static IP for Ethernet, falling back to DHCP");
            eth_config.mode = UM_ETH_MODE_DHCP;
        }

        free(eth_ip);
        free(eth_netmask);
        free(eth_gateway);
        free(eth_dns);
    }
    else
    {
        eth_config.mode = UM_ETH_MODE_DHCP;
    }

    um_ethernet_init(&eth_config);
    ESP_LOGI(TAG, "Ethernet started in mode: %s",
             eth_config.mode == UM_ETH_MODE_STATIC ? "STATIC" : "DHCP");
#endif
}

esp_err_t um_network_init(void)
{
    esp_err_t res = ESP_OK;
    bool config_state = false;

    // Состояние перемычки: true - режим конфигурации (перемычка снята/установлена?)
    // Уточним: config_state == false - перемычка установлена, режим конфигурации
    um_dio_get_config_state(&config_state);

    um_nvs_get_network_mode(&network_mode);

    if (network_mode == UM_NVS_NETWORK_MODE_NONE)
    {
        um_nvs_set_network_mode(UM_NVS_NETWORK_MODE_ETH);
        network_mode = UM_NVS_NETWORK_MODE_ETH;
    }

#if !UM_FEATURE_ENABLED(WIFI)
    /* Устройство могли перепрошить с WiFi-режимом в NVS: без WiFi-фичи
     * оставлять его без сети нельзя — принудительно переходим на Ethernet. */
    if (network_mode == UM_NVS_NETWORK_MODE_WIFI_AP ||
        network_mode == UM_NVS_NETWORK_MODE_WIFI_STA)
    {
        ESP_LOGW(TAG, "WiFi feature disabled, switching network mode to Ethernet");
        network_mode = UM_NVS_NETWORK_MODE_ETH;
        um_nvs_set_network_mode(network_mode);
    }
#endif

    // РЕЖИМ КОНФИГУРАЦИИ (перемычка установлена)
    if (!config_state)
    {
#if UM_FEATURE_ENABLED(WIFI)
        ESP_LOGW(TAG, "CONFIG MODE: Ethernet + WiFi AP (192.168.4.1)");
#else
        ESP_LOGW(TAG, "CONFIG MODE: Ethernet only (WiFi feature disabled)");
#endif

#if UM_FEATURE_ENABLED(ETHERNET)
        start_eth_with_nvs_config();
#endif

#if UM_FEATURE_ENABLED(WIFI)
        // Запускаем WiFi AP для конфигурации
        memset(&wifi_config, 0, sizeof(wifi_config));
        wifi_config.mode = UM_WIFI_MODE_AP;
        // AP всегда работает на 192.168.4.1 (адрес задаёт esp_netif по умолчанию),
        // поэтому статические поля ip/netmask/gateway здесь не используются.

        // SSID точки доступа берётся из hostname устройства
        load_hostname_into(wifi_config.hostname, sizeof(wifi_config.hostname));
        if (wifi_config.hostname[0] != '\0')
        {
            strlcpy(wifi_config.ap.ssid, wifi_config.hostname, sizeof(wifi_config.ap.ssid));
        }
        else
        {
            strlcpy(wifi_config.ap.ssid, "UMNI_Config", sizeof(wifi_config.ap.ssid));
        }
        wifi_config.ap.password[0] = '\0'; // Без пароля для простоты
        wifi_config.ap.channel = 6;
        /* Config-портал: реально нужен один клиент. Меньше клиентов —
         * меньше per-station/BA буферов в WiFi-драйвере. */
        wifi_config.ap.max_connections = 1;
        wifi_config.ap.hidden = false;

        um_wifi_init(&wifi_config);
        ESP_LOGI(TAG, "WiFi AP started on 192.168.4.1 with SSID: %s", wifi_config.ap.ssid);
#endif

        return ESP_OK;
    }

    // ШТАТНЫЙ РЕЖИМ (перемычка снята)
    ESP_LOGI(TAG, "NORMAL MODE: %s",
             network_mode == UM_NVS_NETWORK_MODE_ETH ? "Ethernet" : network_mode == UM_NVS_NETWORK_MODE_WIFI_AP ? "WiFi AP"
                                                                : network_mode == UM_NVS_NETWORK_MODE_WIFI_STA  ? "WiFi STA"
                                                                                                                : "Unknown");

    switch (network_mode)
    {
    case UM_NVS_NETWORK_MODE_ETH:
    {
#if UM_FEATURE_ENABLED(ETHERNET)
        start_eth_with_nvs_config();
#endif
        break;
    }

    case UM_NVS_NETWORK_MODE_WIFI_AP:
    {
#if UM_FEATURE_ENABLED(WIFI)
        memset(&wifi_config, 0, sizeof(wifi_config));
        wifi_config.mode = UM_WIFI_MODE_AP;

        load_wifi_ap_config_from_nvs(&wifi_config);

        um_wifi_init(&wifi_config);
        ESP_LOGI(TAG, "WiFi AP started with SSID: %s", wifi_config.ap.ssid);
#endif
        break;
    }

    case UM_NVS_NETWORK_MODE_WIFI_STA:
    {
#if UM_FEATURE_ENABLED(WIFI)
        memset(&wifi_config, 0, sizeof(wifi_config));
        wifi_config.mode = UM_WIFI_MODE_STA;

        load_wifi_sta_config_from_nvs(&wifi_config);

        um_wifi_init(&wifi_config);
        ESP_LOGI(TAG, "WiFi STA started, connecting to: %s", wifi_config.sta.ssid);
#endif
        break;
    }

    default:
        ESP_LOGW(TAG, "Unknown network mode: %d", network_mode);
        return ESP_ERR_INVALID_ARG;
    }

    return res;
}

esp_err_t um_network_stop(void)
{
    esp_err_t res = ESP_OK;
    bool config_state = false;

    um_dio_get_config_state(&config_state);
    um_nvs_get_network_mode(&network_mode);

    // В режиме конфигурации останавливаем оба интерфейса
    if (!config_state)
    {
#if UM_FEATURE_ENABLED(ETHERNET)
        um_ethernet_stop();
#endif
#if UM_FEATURE_ENABLED(WIFI)
        um_wifi_init(NULL);
#endif
        return ESP_OK;
    }

    // Штатный режим
    switch (network_mode)
    {
    case UM_NVS_NETWORK_MODE_ETH:
    {
#if UM_FEATURE_ENABLED(ETHERNET)
        um_ethernet_stop();
#endif
        break;
    }
    case UM_NVS_NETWORK_MODE_WIFI_AP:
    case UM_NVS_NETWORK_MODE_WIFI_STA:
    {
#if UM_FEATURE_ENABLED(WIFI)
        um_wifi_init(NULL);
#endif
        break;
    }
    default:
        ESP_LOGW(TAG, "Unknown network mode: %d", network_mode);
        return ESP_ERR_INVALID_ARG;
    }

    return res;
}