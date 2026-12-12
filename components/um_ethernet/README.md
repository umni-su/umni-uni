```c
// DHCP
um_ethernet_init(NULL);

// Статический IP
um_eth_config_t config = {
    .mode = UM_ETH_MODE_STATIC,
    .hostname = "umni-c1-a1b2c3",
    .ip = "192.168.1.100",
    .netmask = "255.255.255.0",
    .gateway = "192.168.1.1",
    .dns = "8.8.8.8"
};
um_ethernet_init(&config);

// Переинициализация (NULL = сброс на DHCP)
config.mode = UM_ETH_MODE_DHCP;
um_ethernet_reinit(NULL);

// Получить текущий IP
char *ip = um_ethernet_get_ip();
if (ip) {
    ESP_LOGI(TAG, "Current IP: %s", ip);
    free(ip);
}
```

`hostname` (до 32 байт) применяется до старта DHCP-клиента: он уходит в
DHCP-опцию 12 (имя в аренде роутера) и используется mDNS. Если поле пустое,
действует `CONFIG_LWIP_LOCAL_HOSTNAME`.

Статический конфиг проверяется: пустые или невалидные ip/netmask/gateway
приводят к предупреждению и откату на DHCP. `dns` применяется для статического
режима; при DHCP серверы DNS приходят от DHCP.