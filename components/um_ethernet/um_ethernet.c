// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

#include "um_ethernet.h"
#include "um_events.h"
#include <string.h>
#include <stdlib.h>

static const char *TAG = "ethernet_basic";
static esp_netif_t *eth_netif = NULL;
static esp_eth_handle_t *eth_handles = NULL;
static uint8_t eth_port_cnt = 0;
static um_eth_config_t current_config = {.mode = UM_ETH_MODE_DHCP};
static bool is_initialized = false;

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

static esp_err_t apply_static_ip(void)
{
    esp_ip4_addr_t ip4 = {0};
    esp_ip4_addr_t mask4 = {0};
    esp_ip4_addr_t gw4 = {0};

    if (!parse_ipv4(current_config.ip, &ip4) ||
        !parse_ipv4(current_config.netmask, &mask4) ||
        !parse_ipv4(current_config.gateway, &gw4))
    {
        ESP_LOGE(TAG, "Invalid static IPv4 config: ip=%s netmask=%s gateway=%s",
                 current_config.ip, current_config.netmask, current_config.gateway);
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = esp_netif_dhcpc_stop(eth_netif);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED)
    {
        ESP_LOGW(TAG, "Failed to stop DHCP client: %s", esp_err_to_name(err));
    }

    esp_netif_ip_info_t ip_info = {0};
    ip_info.ip.addr = ip4.addr;
    ip_info.netmask.addr = mask4.addr;
    ip_info.gw.addr = gw4.addr;

    err = esp_netif_set_ip_info(eth_netif, &ip_info);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to set static IP: %s", esp_err_to_name(err));
        esp_netif_dhcpc_start(eth_netif);
        return err;
    }

    if (current_config.dns[0] != '\0')
    {
        esp_ip4_addr_t dns4 = {0};
        if (parse_ipv4(current_config.dns, &dns4))
        {
            esp_netif_dns_info_t dns_info = {0};
            dns_info.ip.type = ESP_IPADDR_TYPE_V4;
            dns_info.ip.u_addr.ip4.addr = dns4.addr;
            err = esp_netif_set_dns_info(eth_netif, ESP_NETIF_DNS_MAIN, &dns_info);
            if (err != ESP_OK)
                ESP_LOGW(TAG, "Failed to set DNS %s: %s", current_config.dns, esp_err_to_name(err));
        }
        else
        {
            ESP_LOGW(TAG, "Invalid DNS server ignored: %s", current_config.dns);
        }
    }

    ESP_LOGI(TAG, "Static IP configured: %s netmask %s gateway %s",
             current_config.ip, current_config.netmask, current_config.gateway);
    return ESP_OK;
}

static void apply_dhcp(void)
{
    esp_err_t err = esp_netif_dhcpc_start(eth_netif);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED)
    {
        ESP_LOGE(TAG, "Failed to start DHCP client: %s", esp_err_to_name(err));
        return;
    }

    ESP_LOGI(TAG, "DHCP enabled");
}

static void apply_ip_config(void)
{
    if (!eth_netif)
        return;

    if (current_config.mode == UM_ETH_MODE_STATIC)
    {
        if (apply_static_ip() != ESP_OK)
        {
            ESP_LOGW(TAG, "Static IP not applied, falling back to DHCP");
            apply_dhcp();
        }
    }
    else
    {
        apply_dhcp();
    }
}

static void eth_disconnect_event_handler(void *handler_args, esp_event_base_t event_base,
                                         int32_t event_id, void *event_data)
{
    ESP_LOGW(TAG, "Ethernet disconnected");
    um_event_publish(UMNI_EVENT_ETH_DISCONNECTED, NULL, 0, portMAX_DELAY);
}

static void got_ip_event_handler(void *arg, esp_event_base_t event_base,
                                 int32_t event_id, void *event_data)
{
    ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
    const esp_netif_ip_info_t *ip_info = &event->ip_info;

    ESP_LOGI(TAG, "Ethernet Got IP Address");
    ESP_LOGI(TAG, "IP: " IPSTR, IP2STR(&ip_info->ip));
    ESP_LOGI(TAG, "MASK: " IPSTR, IP2STR(&ip_info->netmask));
    ESP_LOGI(TAG, "GW: " IPSTR, IP2STR(&ip_info->gw));

    um_event_publish(UMNI_EVENT_ETH_CONNECTED, NULL, 0, portMAX_DELAY);
}

static void init_internal(um_eth_config_t *config)
{
    esp_err_t res;

    // Save config if provided, otherwise fall back to DHCP
    if (config)
    {
        current_config = *config;
    }
    else
    {
        memset(&current_config, 0, sizeof(current_config));
        current_config.mode = UM_ETH_MODE_DHCP;
    }

    // Init network stack
    ESP_ERROR_CHECK(esp_netif_init());
    res = esp_event_loop_create_default();
    if (res == ESP_ERR_INVALID_STATE)
    {
        ESP_LOGW(TAG, "Event bus already initialized");
    }

    // Init Ethernet driver
    ESP_ERROR_CHECK(ethernet_init_all(&eth_handles, &eth_port_cnt));

    // Create netif
    if (eth_port_cnt > 0)
    {
        esp_netif_config_t cfg = ESP_NETIF_DEFAULT_ETH();
        eth_netif = esp_netif_new(&cfg);
        if (eth_netif == NULL)
        {
            ESP_LOGE(TAG, "Failed to create Ethernet netif");
            return;
        }
        ESP_ERROR_CHECK(esp_netif_attach(eth_netif, esp_eth_new_netif_glue(eth_handles[0])));

        // Hostname должен быть задан до старта DHCP-клиента
        apply_hostname(eth_netif, current_config.hostname);
    }
    else
    {
        ESP_LOGE(TAG, "No Ethernet ports found");
        return;
    }

    // Register handlers
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, &got_ip_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(ETH_EVENT, ETHERNET_EVENT_DISCONNECTED, &eth_disconnect_event_handler, NULL));

    // Apply IP config before start
    apply_ip_config();

    // Start Ethernet
    for (int i = 0; i < eth_port_cnt; i++)
    {
        ESP_ERROR_CHECK(esp_eth_start(eth_handles[i]));
    }

    is_initialized = true;
}

void um_ethernet_init(um_eth_config_t *config)
{
    init_internal(config);
}

void um_ethernet_reinit(um_eth_config_t *config)
{
    if (!is_initialized)
    {
        um_ethernet_init(config);
        return;
    }

    um_ethernet_stop();

    // Reinit with new config
    init_internal(config);
}

void um_ethernet_stop(void)
{
    ESP_LOGI(TAG, "Stopping Ethernet...");

    // Stop ports
    for (int i = 0; i < eth_port_cnt; i++)
    {
        esp_eth_stop(eth_handles[i]);
    }

    // Destroy netif (also deletes the driver glue) before uninstalling driver
    if (eth_netif)
    {
        esp_netif_destroy(eth_netif);
        eth_netif = NULL;
    }

    if (eth_handles)
    {
        esp_err_t err = ethernet_deinit_all(eth_handles);
        if (err != ESP_OK)
        {
            ESP_LOGW(TAG, "Failed to deinitialize Ethernet driver: %s", esp_err_to_name(err));
        }
        eth_handles = NULL;
        eth_port_cnt = 0;
    }

    // Unregister handlers
    esp_event_handler_unregister(IP_EVENT, IP_EVENT_ETH_GOT_IP, &got_ip_event_handler);
    esp_event_handler_unregister(ETH_EVENT, ETHERNET_EVENT_DISCONNECTED, &eth_disconnect_event_handler);

    is_initialized = false;
}

char *um_ethernet_get_ip(void)
{
    if (!eth_netif)
        return NULL;

    esp_netif_ip_info_t ip_info;
    if (esp_netif_get_ip_info(eth_netif, &ip_info) != ESP_OK)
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