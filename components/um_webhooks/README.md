# UM Webhooks Component

Простой и легкий компонент для работы с вебхуками в ESP-IDF проектах. Поддерживает HTTP и HTTPS протоколы.

## Возможности

- ✅ Поддержка HTTP и HTTPS
- ✅ HTTPS с проверкой сертификата по корневым CA (публичный CMN-бандл)
- ✅ Проверка статуса вебхуков (включен/выключен)
- ✅ Автоматическое получение URL из NVS
- ✅ Отправка JSON (cJSON или строка)
- ✅ GET и POST запросы
- ✅ Минимальное потребление памяти
- ✅ Подробное логирование

## Зависимости

- ESP-IDF v4.4 или выше
- Компонент `um_nvs` для хранения конфигурации
- `cJSON` (встроен в ESP-IDF)

## HTTPS и проверка сертификата

Для `https://`-URL в конфиг `esp_http_client` подставляется
`.crt_bundle_attach = esp_crt_bundle_attach`, то есть TLS-соединение проверяется
по корневым CA из бандла (`CONFIG_MBEDTLS_CERTIFICATE_BUNDLE=y`). В проекте выбран
публичный набор `CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_CMN` (см.
`sdkconfig.defaults.esp32`) — это Let's Encrypt, DigiCert, Sectigo/Comodo,
GlobalSign, Google Trust и другие публичные CA.

Следствия:

- вебхуки на обычные публичные сервисы работают;
- **самоподписные сертификаты и внутренние CA не проходят проверку** — соединение
  завершится ошибкой TLS (`MBEDTLS_ERR_X509_CERT_VERIFY_FAILED`);
- для внутреннего CA нужен свой сертификат: либо `config.cert_pem` с PEM-строкой,
  либо `CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_NONE` +
  `CONFIG_MBEDTLS_CUSTOM_CERTIFICATE_BUNDLE` со своим бандлом.

> `skip_cert_common_name_check` в коде оставлен для совместимости с частью
> серверов, но подмену сертификата он не разрешает: цепочка всё равно должна
> сходиться к CA из бандла.

## Установка

1. Скопируйте компонент в папку `components/um_webhooks` вашего проекта
2. Добавьте зависимости в `CMakeLists.txt` проекта:

```cmake
set(EXTRA_COMPONENT_DIRS components/um_webhooks)

## Использование

```c

Базовый пример
c
#include "um_webhooks.h"

void app_main(void)
{
    // Проверяем статус
    if (um_webhooks_is_enabled()) {
        printf("Webhooks are enabled!\n");
        
        // Получаем URL
        char *url = um_webhooks_get_url();
        if (url) {
            printf("Webhook URL: %s\n", url);
            free(url);
        }
    }
}

// Простой GET
um_webhooks_get(NULL);

// GET с параметрами
um_webhooks_get("?status=online&uptime=3600");

// GET с HTTPS
// URL должен быть сохранен как https://example.com/webhook
um_webhooks_get("?action=ping");

//Отправка строки напрямую
um_webhooks_post_string("{\"message\":\"Hello, World!\"}");

Отправка простого уведомления
c
// Создаем JSON
cJSON *data = cJSON_CreateObject();
cJSON_AddStringToObject(data, "event", "device_startup");
cJSON_AddNumberToObject(data, "uptime", seconds);
cJSON_AddStringToObject(data, "status", "online");

// Отправляем
esp_err_t err = um_webhooks_post_json(data);
if (err == ESP_OK) {
    printf("Webhook sent successfully\n");
}

// Очищаем память
cJSON_Delete(data);

// Отправка данных сенсора
void send_sensor_data(float temperature, float humidity)
{
    cJSON *data = cJSON_CreateObject();
    cJSON *sensor = cJSON_CreateObject();
    
    cJSON_AddNumberToObject(sensor, "temp", temperature);
    cJSON_AddNumberToObject(sensor, "hum", humidity);
    cJSON_AddItemToObject(data, "sensor", sensor);
    cJSON_AddStringToObject(data, "device_id", "esp32_01");
    
    um_webhooks_post_json(data);
    cJSON_Delete(data);
}
```