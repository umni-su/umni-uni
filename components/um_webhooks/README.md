# UM Webhooks Component

Отправка событий устройства на внешний HTTP-сервис. Поддерживаются HTTP и
HTTPS, POST с JSON и GET с параметрами в query string.

## Возможности

- ✅ HTTP и HTTPS (проверка цепочки по публичному CMN-бандлу CA)
- ✅ Неблокирующая отправка: очередь фиксированного размера + фоновая задача
- ✅ Один повтор при ошибке доставки
- ✅ Защита по памяти: при нехватке heap событие отбрасывается без abort
- ✅ Включение/выключение и URL хранятся в NVS
- ✅ GET и POST, строка или `cJSON`
- ✅ Валидация URL перед сохранением и отправкой

## Зависимости

- ESP-IDF 6.0+
- Компонент `um_nvs` для хранения конфигурации
- `cJSON` (встроен в ESP-IDF)
- `CONFIG_MBEDTLS_CERTIFICATE_BUNDLE=y` (в проекте —
  `CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_CMN=y`)

## Настройки

| Ключ NVS | Смысл |
| --- | --- |
| `whk` | Вебхуки включены (`1`/`0`) |
| `whkurl` | Полный URL, включая `http://` или `https://` |

Запись через REST:

```json
POST /api/settings
{"setting": "webhook", "values": {"en": true, "url": "https://example.com/hook"}}
```

Чтение текущих значений: `GET /api/configuration` → поля `webhook_en` и
`webhook_url`.

URL валидируется: допускаются только `http://` и `https://` с непустым хостом,
без пробелов, длиной до 1023 байт. Пустая строка удаляет URL из NVS.

## API

Заголовок: `include/um_webhooks.h`.

| Функция | Описание |
| --- | --- |
| `esp_err_t um_webhooks_init(void)` | Создать очередь и фоновую задачу. Вызывается лениво — при первом включённом событии; при выключенных вебхуках память не занимается |
| `bool um_webhooks_is_enabled(void)` | Включены ли вебхуки |
| `char *um_webhooks_get_url(void)` | URL из NVS, освободить `free()` |
| `bool um_webhooks_validate_url(const char *url)` | Проверка `http(s)://host` |
| `esp_err_t um_webhooks_post_string(json)` | Поставить POST-строку в очередь (не блокирует) |
| `esp_err_t um_webhooks_post_json(cJSON *json)` | Поставить POST-объект в очередь |
| `esp_err_t um_webhooks_send_sync(json, ms)` | Синхронная отправка (тест из REST) |
| `esp_err_t um_webhooks_get(query)` | GET с параметрами в query string |
| `..._get_timeout(query, ms)` | GET с явным таймаутом |
| `..._post_string_timeout(json, ms)` | POST-строка с таймаутом |
| `..._post_json_timeout(json, ms)` | POST-объект с таймаутом |

```c
if (um_webhooks_is_enabled()) {
    cJSON *data = cJSON_CreateObject();
    cJSON_AddStringToObject(data, "event", "device_startup");
    cJSON_AddNumberToObject(data, "uptime", (double)(esp_timer_get_time() / 1000000));
    cJSON_AddStringToObject(data, "status", "online");

    um_webhooks_post_json(data);   // вернётся сразу
    cJSON_Delete(data);
}
```

`um_webhooks_post_json()` не освобождает объект — это делает вызывающий.
`timeout_ms = 0` означает значение по умолчанию (5 с).

## Очередь и память

- Очередь — 16 слотов по 384 байта (≈6 КБ). Создаётся **лениво**: только
  при первом событии, когда вебхуки включены. Пока галочка выключена, ни
  очередь, ни задача `um_webhook` (стек 8 КБ) не выделяются.
- Payload одного события ограничен 383 байтами (типовое событие датчика ~190 Б).
- Callback'и публикаторов не блокируются сетью: строка копируется в очередь.
- При переполнении событие отбрасывается (с предупреждением в лог), очередь не
  растёт.
- Перед постановкой в очередь и перед TLS-отправкой проверяется свободный heap.
  Если памяти мало — событие пропускается без abort.
- HTTP-клиент использует буферы 1024/2048 и не держит keep-alive.
- При ошибке доставки выполняется один повтор через 1 с.

## Payload

Событие датчика:

```json
{
  "device": "umni-c1-a1b2c3",
  "timestamp": 1730000000000,
  "event": "sensor_changed",
  "capability": "onewire",
  "serial": "28FF64A1B2C3D4E5",
  "identifier": "28FF64A1B2C3D4E5",
  "value": 23.5
}
```

Особенности:

- `timestamp` — epoch в миллисекундах; если время ещё не синхронизировано по
  NTP, используется uptime в миллисекундах;
- `serial` — `null` для датчиков/линий без серийного номера;
- `identifier` — серийный номер, а при его отсутствии — имя capability;
- `value` — число (для дискретных входов/выходов `0` или `1`).

Сейчас вебхуки отправляются для: 1-Wire, NTC, AI1/AI2, дискретных входов и
выходов, OpenCollectors, RF433 и OpenTherm. Событие тестовой отправки содержит
`"event": "test"`.

## Фильтрация в прошивке

`publish_sensor_data()` в `main/main.c` не ставит в очередь syslog/webhook
неизменные значения периодических датчиков:

- 1-Wire и NTC — порог **0.1 °C**;
- AI — порог **41 отсчёт** (~1 % от 12-битного ADC);
- при отсутствии изменений — heartbeat раз в **5 минут**.

Сбой чтения датчика событий не генерирует. Фильтр стоит на пути в
`syslog`/`webhook`: шина событий не фильтруется, поэтому `um_automations` и
peer-синхронизация получают события с прежней частотой.

## Тестовая отправка

```http
POST /api/webhooks/test
```

Синхронно отправляет тестовый payload на сохранённый URL и возвращает
`success: true` только при HTTP 2xx. Эндпоинт защищён обычной авторизацией
`um_webserver`.

## HTTPS и сертификаты

Для `https://`-URL в конфиг `esp_http_client` подставляется
`.crt_bundle_attach = esp_crt_bundle_attach`, то есть TLS-соединение проверяется
по корневым CA из бандла (`CONFIG_MBEDTLS_CERTIFICATE_BUNDLE=y`). В проекте выбран
публичный набор `CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_CMN` (см.
`sdkconfig.defaults.esp32`) — Let's Encrypt, DigiCert, Sectigo/Comodo,
GlobalSign, Google Trust и другие публичные CA.

Следствия:

- вебхуки на обычные публичные сервисы работают;
- **самоподписные сертификаты и внутренние CA не проходят проверку** —
  соединение завершится ошибкой TLS (`MBEDTLS_ERR_X509_CERT_VERIFY_FAILED`);
- для внутреннего CA нужен свой сертификат: либо `config.cert_pem` с PEM-строкой,
  либо `CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_DEFAULT_NONE` +
  `CONFIG_MBEDTLS_CUSTOM_CERTIFICATE_BUNDLE` со своим бандлом.

## Ограничения

- **Один URL.** Нельзя настроить несколько получателей одновременно.
- **Нет подписи.** В отличие от syslog и `um_trust`, тело вебхука не
  подписывается; используйте HTTPS и секрет в URL/заголовке на стороне сервера.
- **Доставка не гарантируется.** Один повтор; при недоступном сервере событие
  теряется, а не копится в памяти.
- **TLS требует памяти.** HTTPS-соединение заметно дороже HTTP по heap и времени;
  при низком heap отправка пропускается.
- **Самоподписные сертификаты не поддерживаются** без пересборки с другим
  бандлом.
