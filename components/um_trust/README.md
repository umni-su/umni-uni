# UM Trust — компонент доверительного управления (mesh)

Компонент доверительного управления для устройств UMNI на ESP-IDF. Позволяет нескольким ESP32 объединяться в доверенную сеть: сопряжаться по одноразовому коду, подписывать взаимные HTTP-запросы HMAC-SHA256 и удалённо управлять возможностями (capabilities) друг друга с разграничением прав.

## Возможности

- ✅ Попарная (mesh) модель доверия между устройствами
- ✅ Сопряжение по одноразовому коду (PSK, base32, TTL 5 минут)
- ✅ HMAC-SHA256 подпись запросов + защита от replay (nonce) и от подмены времени (±60 с)
- ✅ Разграничение прав по capability (`inp1…6`, `out1…8`, `ntc1…2`, `adc1…2`, `oc1…2`, `onewire`, `rf433`, `opentherm`, `buzzer`)
- ✅ Определение IP peer'а по `device_id` через mDNS (`_umni_api._tcp`) с кэшем адреса
- ✅ Хранение конфигурации в `/spiffs/trust.json` с автосохранением
- ✅ Взаимный handshake при сопряжении (обе стороны добавляют друг друга)
- ✅ REST API для управления доверенными устройствами и правами

## Зависимости

- ESP-IDF v5.5.2+ (проверено на v6.0.0 / mbedTLS 4)
- `cJSON`, `um_nvs`, `um_storage`, `um_capabilities`, `um_helpers`, `um_sockets`
- `mbedtls` (HMAC-SHA256, constant-time compare)
- `esp_http_server`, `esp_http_client`, `esp_netif`

## Включение

Функция управляется опцией Kconfig `CONFIG_UM_FEATURE_TRUST` (по умолчанию `n`). Для `umni-c1` она включена в `configs/sdkconfig.defaults.umni-c1`:

```
CONFIG_UM_FEATURE_TRUST=y
```

Инициализация в `main.c` **после** `um_nvs_init()` и `um_storage_init()`:

```c
#if UM_FEATURE_ENABLED(TRUST)
    um_trust_init();
#endif
```

## Модели авторизации

Каждый HTTP-запрос к `/api/*` попадает под одну из трёх моделей:

| Режим               | Константа       | Как получается                                                                                                                     | Права                                      |
| ------------------- | --------------- | ---------------------------------------------------------------------------------------------------------------------------------- | ------------------------------------------ |
| **Нет авторизации** | `UM_AUTH_NONE`  | Конфигурационный режим (перемычка) или токен не задан                                                                              | Ограничено (см. `check_auth`)              |
| **Локальный админ** | `UM_AUTH_LOCAL` | Bearer-токен (`Authorization: Bearer <token>` / `?token=`) **или** Admin-HMAC (`X-UMNI-Device: admin` + подпись вебсервер-токеном) | Полный доступ ко всем эндпоинтам           |
| **Peer-устройство** | `UM_AUTH_PEER`  | Подпись HMAC-SHA256 общим секретомpeer-а (`X-UMNI-Device: <device_id>`)                                                            | Права проверяются через `um_trust_enforce` |

Admin-HMAC использует вебсервер-токен из NVS (ключ `httptoken`) как HMAC-ключ. Подробности — в `components/um_trust/HMAC_ADMIN.md`.

Для UDP-событий (`um_peer_events`, порт 5140) используется тот же PSK пары, но
свой canonical string (`method="UDP"`, `path="/event"`): `um_trust_sign()` на
отправителе и `um_trust_verify_datagram()` на приёмнике. HTTP-токен в этой
схеме не участвует.

## Архитектура

```
                    mDNS (_umni_api._tcp)
   ┌─────────────┐   ───────────────────   ┌─────────────┐
   │ Device A    │   HMAC-SHA256           │ Device B    │
   │ (владелец)  │   X-UMNI-Device/Ts/     │ (peer)      │
   └─────────────┐   Nonce / Signature     └─────────────┘
                  └──────────────────────→┘
```

## Схема подписи (peer и admin-HMAC)

Каноническая строка (каждое поле с новой строки):

```
UMNI1
<METHOD>
<PATH>
<TIMESTAMP_MS>
<NONCE_HEX>
SHA256(body)_HEX
```

Заголовки запроса:

| Заголовок            | Значение                                                                                                     |
| -------------------- | ------------------------------------------------------------------------------------------------------------ |
| `X-UMNI-Device`      | `device_id` отправителя (для админа — зарезервировано `admin`)                                               |
| `X-UMNI-Timestamp`   | Unix-время в мс (проверка окна ±60 000 мс, требуется NTP)                                                    |
| `X-UMNI-Nonce`       | 16 случайных байт в hex (32 символа); повтор запрещён (replay-кольцо на 64 записи)                           |
| `X-UMNI-Signature`   | HMAC-SHA256 (hex, 64 симв.) от канонической строки ключом = secret peer-а (или вебсервер-токеном для админа) |
| `X-UMNI-Body-SHA256` | только для OTA — хэш прошивки, подписывается вместо тела                                                     |

## Сопряжение (pairing) — полный цикл

Устройства **A и B добавляют друг друга одновременно**. После успешного сопряжения у обоих в trust.json появляется запись о второй стороне, но **с пустым списком прав** — права выдаются отдельным шагом (см. раздел «Права»).

### Последовательность

```
Устройство A                          Устройство B
   │                                       │
   ├─ 1. POST /api/trust/pair/generate     │
   │   (Bearer/админ-HMAC, локально)       │
   │   └─ создаёт одноразовый секрет       │
   │   └─ возвращает "A:<base32>", TTL 5 мин│
   │                                       │
   │        pair-код "A:<base32>"           │
   │ ─────────────────────────────────────►│
   │                                       │
   │                                       ├─ 2. POST /api/trust/pair/consume
   │                                       │   (Bearer/админ-HMAC, локально на B)
   │                                       │   └─ декодирует id=A + секрет
   │                                       │   └─ сохраняет peer A (права = пусто)
   │                                       │   └─ вызывает A: POST /api/trust/confirm
   │                                       │       (подпись секретом A)
   │                                       │
   │         ◄─────────────────────────────┤
   │              confirm                  │
   │        POST /api/trust/confirm        │
   │   (A принимает «висящий» секрет B)    │
   │   └─ проверяет HMAC по слотам пар     │
   │   └─ сохраняет peer B (права = пусто) │
   │   └─ ответ {peer:"B", paired:true}    │
   │                                       │
   └─ обе стороны имеют共享 секрет и запись друг о друге
```

### Подробно по шагам

**Шаг 1 — генерация кода (устройство A, локальный админ):**

```http
POST /api/trust/pair/generate
Authorization: Bearer <webserver-токен A>

-> {"success":true,"data":{"pair":"umni-a:JBSWY3DPEHPK3PXP...","expires_in":300}}
```

Код формируется как `<device_id_A>:<base32(32 байта)>` и живёт 5 минут. До 4 кодов одновременно.

**Шаг 2 — приём кода и взаимный handshake (устройство B, локальный админ):**

```http
POST /api/trust/pair/consume
Authorization: Bearer <webserver-токен B>
Content-Type: application/json

{"pair":"umni-a:JBSWY3DPEHPK3PXP...","ip":"192.168.88.179","port":80}

-> {"success":true,"data":{"peer":"umni-a","confirmed":true}}
```

Поля `ip` и `port` необязательны, но рекомендуются: они задают адрес A для handshake, когда mDNS ещё не знает только что добавленного пира и кэш `last_ip` пуст. Без них B пытается резолвить A по mDNS/кэшу.

B сохраняет A как peer с общим секретом, затем сам вызывает `A: POST /api/trust/confirm` с подписью этим секретом. Если подтверждение прошло, обе стороны добавляют друг друга. Поле `confirmed` отражает, подтвердила ли сторона A handshake; при ошибке добавляется `confirm_error`.

**Шаг 3 — результат:** у A есть запись о B, у B — запись о A. Список прав у обоих пуст `[]`. Пока права не выданы, peer не может вызвать ни одного управляющего эндпоинта (кроме `/api/systeminfo`, который открыт для всех peers).

## Права (разграничение доступа)

### Кто выдаёт права

Права выдаёт **локальный администратор устройства-владельца ресурса** через `PUT /api/trust/peer` на том устройстве, к которому хочет получить доступ другой.

**Нет автоматической выдачи прав при сопряжении.** Permissions пусты. Устройство B не может само выдать себе права на A — только администратор A может разрешить B доступ к своим возможностям.

### Набор прав (capability)

Право — это **имя capability из `um_capabilities.c`**. Строки `in`, `out`, `adc`, `oc`
больше не принимаются: используйте конкретные каналы. Исключение — групповые секции
`inputs`/`outputs` (только для `GET /api/conf`) и широкие capability `ntc`, `ai`,
`onewire`, `rf433`, `opentherm`, `buzzer`.

| Право (строка) | Что разрешает peer-устройству |
| -------------- | ----------------------------- |
| `inp1` … `inp6` | `POST /api/state` (`capability: inpN`) и `GET /api/conf?section=inpN` |
| `out1` … `out8` | `POST /api/switch` (`mode:outputs`, `index:N`), `POST /api/state` (`capability: outN`) |
| `ntc1`, `ntc2` | `POST /api/state` (`capability: ntcN`), `GET /api/conf?section=ntcN` |
| `adc1`, `adc2` | `POST /api/state` (`capability: adcN`), `GET /api/conf?section=adcN`; алиас существующих `ai1`, `ai2` |
| `ai1`, `ai2`   | То же, что `adc1`/`adc2` (внутреннее имя capability) |
| `oc1`, `oc2`   | `POST /api/switch` (`mode:opencollectors`, `index:N`) |
| `inputs`, `outputs` | `GET /api/conf?section=inputs` / `?section=outputs` (групповые настройки) |
| `ntc`, `ai`    | `GET /api/conf?section=ntc` / `?section=ai` (все каналы) |
| `onewire`      | `POST /api/state` (`capability: onewire`), `GET /api/conf?section=onewire` |
| `rf433`        | `POST /api/rf/scan` |
| `buzzer`       | `POST /api/beep` |
| `opentherm`    | `POST /api/state` (`capability: opentherm`) |

### Как выдаются права (устройство A разрешает B)

```http
PUT /api/trust/peer
Authorization: Bearer <токен A>
Content-Type: application/json

{
  "id": "umni-b",
  "name": "Котельная B",
  "permissions": ["out1", "out2", "adc1", "ntc1"]
}

-> {"success":true,"data":{"id":"umni-b","name":"Котельная B","permissions":["out1","out2","adc1","ntc1"],...}}
```

После этого устройство B, подписывая запрос своим shared-секретом, может вызывать на A только те эндпоинты, которые покрываются правами `out1`, `out2`, `adc1`, `ntc1`.

Права хранятся в массиве `permissions` peer-а (макс. `UM_TRUST_PERMS_MAX = 24` строки, каждая до `UM_TRUST_PERM_LEN_MAX = 24` символов). Лимит увеличен с 16, чтобы вместить `inp1…6`, `out1…8`, `ntc1…2`, `adc1…2` и широкие capability одновременно.

## Управление состоянием и переключение (state / switch)

Оба эндпоинта вызываются **локальным админом устройства-инициатора**, который действует от имени доверенного peer-а. Устройство-инициатор подписанно своим shared-секретом к peer-у.

### Запрос состояния capability у peer

```http
POST /api/trust/peer/state
Authorization: Bearer <токен инициатора>
Content-Type: application/json

{
  "id": "umni-b",
  "capability": "ntc1"
}
```

Внутри устройство-инициатор вызывает `peer: POST /api/state {"capability":"ntc1"}` с подписью. Peer проверяет `um_trust_peer_has(инициатор, "ntc1")` — если права есть, возвращает состояние. Для `inpN`/`outN` теперь тоже работает: `/api/state` возвращает `{"state":{"value":true|false}}`.

### Переключение выхода у peer

```http
POST /api/trust/peer/switch
Authorization: Bearer <токен инициатора>
Content-Type: application/json

{
  "id": "umni-b",
  "mode": "outputs",
  "index": 1,
  "level": true
}
```

Внутри вызывается `peer: POST /api/switch {"mode":"outputs","index":1,"level":true}`. Peer проверяет конкретное право `out1` (для `mode:outputs, index:1`) или `oc1` (для `mode:opencollectors, index:1`). Общие права `out`/`oc` больше не используются.

`index` — 1-based (в коде `um_dio_set_output(idx-1, lvl)`).

### Котёл и RF433 через peer

Конфигурация котла задаётся через уже существующий `POST /api/settings` с секцией `opentherm`. Прокси `um_trust` сам оборачивает переданные поля в `{"setting":"opentherm","values":{...}}` — отдельного `/api/opentherm` нет.

Для peer-доступа используйте прокси (права `opentherm` / `rf433` выдаются на целевом устройстве):

```bat
curl -s -X POST http://192.168.88.179/api/trust/peer/opentherm -H "Authorization: Bearer Sa27za11NOV" -H "Content-Type: application/json" -d "{\"id\":\"umni-4803a0\",\"ch_en\":true,\"ch_sp\":60}"
curl -s -X POST http://192.168.88.179/api/trust/peer/rf/scan -H "Authorization: Bearer Sa27za11NOV" -H "Content-Type: application/json" -d "{\"id\":\"umni-4803a0\",\"mode\":true}"
```

Можно также передать уже готовый объект `values`:

```bat
curl -s -X POST http://192.168.88.179/api/trust/peer/opentherm -H "Authorization: Bearer Sa27za11NOV" -H "Content-Type: application/json" -d "{\"id\":\"umni-4803a0\",\"values\":{\"ch_en\":true,\"ch_sp\":60}}"
```

На целевом устройстве проверяется право `opentherm` только для секции `opentherm`; все остальные секции `/api/settings` для peer по-прежнему запрещены.

### Задержка peer-запросов

`um_trust_call_peer()` сначала берёт последний известный IP из кэша (свежесть `UM_TRUST_IP_TTL_MS = 5 мин`), поэтому повторные вызовы не ждут mDNS. Принудительный `mdns_query_ptr` (до 2 с) выполняется только если кэш отсутствует/устарел **или** первая попытка завершилась ошибкой — тогда делается одна повторная попытка. Кэш обновляется из входящих UDP-событий и при принудительном mDNS-резолве через REST. Фонового mDNS-таймера у `um_trust` нет; в `Tmr Svc` остался только discovery-таймер `um_sockets`, для которого стек увеличен до 4096 байт.

В логах виден разбор задержки:

```
I (...) um_trust: Peer umni-4803a0 /api/state resolve=0 ms, http=12 ms, body=234 bytes (HTTP 200)
```

## Удаление trusted device (unpair)

```http
DELETE /api/trust/peer?id=umni-b
Authorization: Bearer <токен устройства-владельца>

-> {"success":true,"data":{"id":"umni-b"}}
```

Удаляет запись о peer **только с этой стороны** (односторонне). Чтобы полностью разорвать доверие, удаление нужно выполнить **на обоих устройствах**: на A удалить B, на B удалить A. Автоматического уведомления peer-а об удалении нет. После удаления старый shared-секрет стирается, подписанные запросы от удалённого устройства перестают проходить `um_trust_verify_body` ( peer не найден → `ESP_ERR_NOT_FOUND`).

## Все REST API um_trust

| Метод  | Путь                       | Доступ               | Тело запроса                         | Описание                                                                                     |
| ------ | -------------------------- | -------------------- | ------------------------------------ | -------------------------------------------------------------------------------------------- |
| GET    | `/api/trust/pairs`         | **local**            | —                                    | Список всех доверенных устройств с их правами, именами, IP, датами                           |
| POST   | `/api/trust/pair/generate` | **local**            | —                                    | Сгенерировать одноразовый код сопряжения (`pair`, `expires_in=300`)                          |
| POST   | `/api/trust/pair/consume`  | **local**            | `{"pair":"A:<base32>","ip":"...","port":80}` | Принять код, сохранить peer, инициировать взаимный confirm (`ip`/`port` необязательны)      |
| POST   | `/api/trust/confirm`       | **peer** (handshake) | —                                    | Принять «висящий» секрет от устройства, зарегистрировав его как peer (только в ходе pairing) |
| PUT    | `/api/trust/peer`          | **local**            | `{"id","name?","permissions":[...]}` | Обновить имя и/или права доверенного устройства                                              |
| DELETE | `/api/trust/peer?id=<id>`  | **local**            | —                                    | Удалить доверенное устройство                                                                |
| POST   | `/api/trust/peer/state`    | **local**            | `{"id","capability"}`                | Запросить состояние capability у peer (вызов peer: `/api/state`)                             |
| POST   | `/api/trust/peer/switch`   | **local**            | `{"id","mode","index","level"}`      | Переключить выход/OC у peer (вызов peer: `/api/switch`)                                      |
| POST   | `/api/trust/peer/opentherm`| **local**            | `{"id","ch_en"?,"ch_sp"?,"dhw_en"?,"dhw_sp"?,"mod"?,"otc_en"?,...}` | Изменить уставки котла у peer (вызов peer: `/api/settings`, секция `opentherm`, право `opentherm`) |
| POST   | `/api/trust/peer/rf/scan`  | **local**            | `{"id","mode"}`                      | Управление сканированием RF433 у peer (вызов peer: `/api/rf/scan`, право `rf433`)            |

> **Важно:** все эндпоинты `/api/trust/*` кроме `/api/trust/confirm` доступны **только локальному админу** (Bearer или Admin-HMAC). Peer-устройство не может просматривать пары, менять права или удалять устройства — вернёт `403 Forbidden`. `/api/trust/confirm` — частный случай: вызывается только внутри handshake пары, enforce не применяется.

Примеры ответов:

```
GET /api/trust/pairs
-> {"success":true,"data":[
  {"id":"umni-b","name":"Котельная B","permissions":["out1","adc1"],"last_ip":"192.168.1.42","last_seen_ms":1719000000000,"created_at_ms":1718900000000}
]}

PUT /api/trust/peer
-> {"success":true,"data":{"id":"umni-b","permissions":["out1","adc1","ntc1"]}}
```

## Порядок выдачи прав — таблица ответственности

| Этап                            | Кто действует   | На каком устройстве     | Какое действие                                                  | Права peer                                                    |
| ------------------------------- | --------------- | ----------------------- | --------------------------------------------------------------- | ------------------------------------------------------------- |
| 1. Генерация кода               | локальный админ | Устройство A            | `POST /api/trust/pair/generate`                                 | — (код только создаёт предварительный слот секрета)           |
| 2. Потребление кода + handshake | локальный админ | Устройство B            | `POST /api/trust/pair/consume` → `POST /api/trust/confirm` на A | Обе стороны добавляют друг друга с **пустыми** правами `[]`   |
| 3. Выдача прав B на ресурсы A   | локальный админ | Устройство A            | `PUT /api/trust/peer {"id":"B","permissions":[...]}`            | B получает указанные права на A                               |
| 4. Выдача прав A на ресурсы B   | локальный админ | Устройство B            | `PUT /api/trust/peer {"id":"A","permissions":[...]}`            | A получает указанные права на B                               |
| 5. Управление peer              | локальный админ | Инициатор               | `POST /api/trust/peer/state` или `peer/switch`                  | Используются права, выданные инициатору на целевом устройстве |
| 6. Удаление                     | локальный админ | Каждая сторона отдельно | `DELETE /api/trust/peer?id=…`                                   | Peer удаляется со стороны инициатора удаления                 |

## C API (публичные функции)

```c
#include "um_trust.h"

// Жизненный цикл
esp_err_t um_trust_init(void);                // после um_nvs_init/um_storage_init
esp_err_t um_trust_flush(void);               // форсированная запись trust.json на диск

// Пееры
const um_trust_peer_t *um_trust_get(const char *peer_id);
int um_trust_list(const um_trust_peer_t **out, int max);
esp_err_t um_trust_add_or_update(const um_trust_peer_t *peer);
esp_err_t um_trust_remove(const char *peer_id);
esp_err_t um_trust_set_perms(const char *peer_id, const char *const *perms, int n);
bool um_trust_peer_has(const char *peer_id, const char *cap);
esp_err_t um_trust_update_ip(const char *peer_id, const char *ip, uint16_t port);

// Сопряжение
esp_err_t um_trust_pair_generate(char *out_str, size_t out_len);   // "A:<base32>"
esp_err_t um_trust_pair_consume(const char *pair_str, char *out_peer_id, size_t out_peer_id_len);

// Подтверждение handshake (вызывается веб-обработчиком /api/trust/confirm)
esp_err_t um_trust_pair_confirm(httpd_req_t *req, const uint8_t *body, size_t body_len, um_auth_ctx_t *ctx);

// HMAC / подпись
esp_err_t um_trust_sign(const um_trust_peer_t *peer, const char *method, const char *path,
                        const uint8_t *body, size_t body_len,
                        char *out_sig, size_t sig_len, char *out_ts, size_t ts_len,
                        char *out_nonce, size_t nonce_len);
esp_err_t um_trust_verify_body(httpd_req_t *req, const uint8_t *body, size_t body_len, um_auth_ctx_t *ctx);
esp_err_t um_trust_verify_stream(httpd_req_t *req, um_auth_ctx_t *ctx, uint8_t out_expected_hash[32]);

// Проверка прав (вызывается из обработчиков веб-сервера)
bool um_trust_enforce(const um_auth_ctx_t *ctx, httpd_req_t *req, cJSON *input);

// Вызов peer-устройства (подписанный HTTP)
esp_err_t um_trust_call_peer(const char *peer_id, const char *method, const char *path,
                             const char *body, char **resp_out);

// Web-server handlers (регистрируются в um_webserver)
esp_err_t um_trust_ws_pairs_list, um_trust_ws_pair_generate, um_trust_ws_pair_consume,
          um_trust_ws_pair_confirm, um_trust_ws_peer_delete, um_trust_ws_peer_update,
          um_trust_ws_peer_state, um_trust_ws_peer_switch;
```

Лимиты (из `um_trust.h`):

- `UM_TRUST_MAX_PEERS = 8` — максимум доверенных устройств
- `UM_TRUST_PERMS_MAX = 16` — максимум прав на одного peer-а
- `UM_TRUST_SECRET_LEN = 32` байт (секрет пары)
- `UM_TRUST_ID_MAX = 32` — длина device_id
- Код сопряжения живёт 5 минут; до 4 кодов同時

## Хранение

Конфигурация хранится в `/spiffs/trust.json` (версия `UM_TRUST_CONFIG_VERSION = 1`). Пример:

```json
{
  "version": 1,
  "peers": [
    {
      "id": "umni-b",
      "name": "Котельная B",
      "secret": "<hex 64 символов>",
      "permissions": ["out1", "adc1"],
      "last_ip": "192.168.1.42",
      "last_port": 80,
      "last_seen_ms": 1719000000000,
      "created_at_ms": 1718900000000
    }
  ]
}
```

Запись на диск происходит синхронно при добавлении/удалении peer-а, смене прав и **реальной смене `last_ip`/`last_port`** (при каждом UDP-событии файл не трогается). Запись идёт обычным `fopen("w")`: SPIFFS не поддерживает `rename` поверх существующего файла (`SPIFFS_ERR_CONFLICTING_NAME`), поэтому `.tmp`-схема не применяется. `last_seen_ms` живёт только в RAM. Фоновых таймеров у `um_trust` нет.

`last_ip` — строка до 45 символов (`UM_TRUST_IP_LEN = 46`). При сопряжении адрес берётся из `getpeername()` запроса `POST /api/trust/confirm`. ESP-IDF httpd при `CONFIG_LWIP_IPV6` слушает dual-stack сокет `AF_INET6`, поэтому IPv4-клиент приходит как `::ffff:a.b.c.d`: такой адрес приводится к обычному IPv4, для native IPv6 используется `inet_ntop()`. Раньше проверялся только `AF_INET`, и `last_ip` оставался пустым (`ip=-` в логе), пока peer не пришлёт UDP-событие. При переспаривании `last_seen_ms` теперь не переносится из старой записи, а `created_at_ms` и права сохраняются.

## Замечания по ESP-IDF v6.0 / mbedTLS 4

В ESP-IDF v6.0 legacy API `mbedtls_md_hmac()` и `mbedtls_ct_memcmp()` скрыты за `MBEDTLS_DECLARE_PRIVATE_IDENTIFIERS`. В `um_trust.c` этот макрос объявлен до подключения заголовков mbedTLS, а constant-time сравнение из `mbedtls/constant_time.h`.

## Связанные документы

- `components/um_trust/HMAC_ADMIN.md` — административный HMAC-доступ (вместо Bearer-токена), схема подписи, пример на Python.
- `components/um_trust/examples/rest_client.py` — готовый REST-клиент (admin HMAC / Bearer).
- `components/um_webserver/README.md` — базовый веб-сервер, регистрация хэндлеров.
- `components/um_capabilities/README.md` — перечень возможностей устройства (на quali можно выдавать права).
