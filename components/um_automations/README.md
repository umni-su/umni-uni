# um_automations

Правила автоматизаций ESP32. Хранятся в `/spiffs/automations.json`, управляются через REST:

- `GET /api/automations`
- `POST /api/automations`
- `PUT /api/automations/{id}`
- `DELETE /api/automations/{id}`
- `POST /api/automations/{id}/active` (live-включение/выключение правила)

```bash
curl -X POST http://192.168.88.179/api/automations/2/active \
  -H "Authorization: Bearer <токен>" \
  -H "Content-Type: application/json" \
  -d '{"active":false}'
```

## Инициализация

`um_automations_init()` загружает правила, подписывается на события датчиков и сети,
создаёт две фоновые задачи: отправку действий на peer и опрос peer-датчиков.

```c
#include "um_automations.h"

void app_main(void)
{
    um_storage_init("/spiffs", NULL, 5, true);
    um_events_init();
    um_capabilities_init();
    // um_trust_init() должен быть вызван до um_automations_init()
    ESP_ERROR_CHECK(um_automations_init());
}
```

## Формат правила

У каждого правила есть поле `active` (bool): `false` — правило загружено, но
не обрабатывается. Если поле отсутствует (старые файлы правил), правило
считается активным; при первом сохранении поле добавляется автоматически.

| Поле правила | Обязательно | Описание |
| --- | --- | --- |
| `id` | нет | присваивается при создании, если не задан |
| `active` | нет | `true` (по умолчанию) или `false` |
| `if`, `then`, `else` | да | условие и действия |

Условие `if` — объект с двумя обязательными полями:

| Поле `if` | Описание |
| --- | --- |
| `type` | `"any"` или `"all"` |
| `rules` | массив условий от 1 до 4 элементов |

- `"any"` — ИЛИ: правило срабатывает, если выполнено хотя бы одно условие;
- `"all"` — И: правило срабатывает, когда выполнены все условия.

`peer` опционален и есть как в условиях, так и в действиях. Если `peer` отсутствует,
равен `null` или пустой строке, используется локальное устройство.

```json
{
  "id": 1,
  "active": true,
  "if": {
    "type": "any",
    "rules": [
      {
        "capability": "onewire",
        "subtype": "8F00000054683728",
        "op": "<",
        "value": 24,
        "hysteresis": 0.5
      },
      {
        "peer": "umni-4803a0",
        "capability": "onewire",
        "subtype": "8F00000054683728",
        "op": "<",
        "value": 24,
        "hysteresis": 0.5
      }
    ]
  },
  "then": [
    { "capability": "out1", "action": 1 },
    { "capability": "out3", "action": 1, "peer": "umni-4803a0" },
    { "capability": "opentherm", "subtype": "ch", "action": 1, "peer": "umni-4803a0" }
  ],
  "else": [
    { "capability": "out1", "action": 0 },
    { "capability": "out3", "action": 0, "peer": "umni-4803a0" },
    { "capability": "opentherm", "subtype": "ch", "action": 0, "peer": "umni-4803a0" }
  ]
}
```

### Поля условия (элемент `if.rules`)

| Поле | Обязательно | Описание |
| --- | --- | --- |
| `capability` | да | Сенсор: `onewire`, `ntc1`, `ntc2`, `ai1`, `ai2`, `inp1..inp6`, `out1..out8`, `oc1`, `oc2`, `opentherm` |
| `op` | нет | `>`, `<`, `>=`, `<=`, `==` (по умолчанию `==`; `null` тоже даёт `==`) |
| `value` | да | Пороговое значение |
| `hysteresis` | нет | Гистерезис, по умолчанию 0 |
| `subtype` | нет* | serial 1-Wire; для OpenTherm обязательно `ch` или `dhw`; `null` = любой для остальных |
| `peer` | нет | ID доверенного устройства; `null`/отсутствует = локальный датчик |

`*` Для `capability: "opentherm"` условие без `subtype` (`ch`/`dhw`) отклоняется:
иначе события отопления и горячей воды перезаписывали бы один и тот же терм.

`capability: null` и `value: null` делают условие невалидным — такое правило
пропускается целиком.

### Условие по OpenTherm (`ch` / `dhw`)

`um_ot_set_ch_en()` / `um_ot_set_dhw_en()` публикуют изменение уставки как
`UMNI_EVENT_SENSOR_CHANGED` с `capability: "opentherm"` и `subtype: "ch"` / `"dhw"`;
значение `1` = включено, `0` = выключено. Стартовое состояние публикуется при
`um_ot_init()` из NVS. Это уставка включения, а не фактическая активность котла.

```json
{
  "if": {
    "type": "all",
    "rules": [
      { "capability": "opentherm", "subtype": "ch", "op": "==", "value": 1 },
      { "capability": "onewire", "subtype": "8F00000054683728", "op": "<", "value": 24 }
    ]
  },
  "then": [{ "capability": "out1", "action": 1 }],
  "else": [{ "capability": "out1", "action": 0 }]
}
```

Событие `ch`/`dhw` рассылается доверенным устройствам через `um_peer_events`
(нужно право `opentherm`), поэтому в условии можно указать `peer`.

### Поля действия (`then` / `else`)

| Поле | Обязательно | Описание |
| --- | --- | --- |
| `capability` | да | `out1..out8`, `oc1`, `oc2`, `opentherm` |
| `action` | да | `0` — выключить, `1` — включить |
| `subtype` | нет | `ch`/`dhw` для OpenTherm |
| `peer` | нет | ID доверенного устройства; `null`/отсутствует = локальное действие |

Поддержка `rf433` как действия будет добавлена отдельно.

## Старый формат

Не поддерживаются оба прежних вида:

1. `if: {"capability": ..., "op": ..., "value": ...}`;
2. `if: {"any": [...]}` / `if: {"all": [...]}`.

Такие правила при загрузке пропускаются с предупреждением в лог; загрузка остальных
правил и работа прошивки не нарушаются. Через REST они вернут
`{"success":false,"error":"Invalid arguments"}`. Перед прошивкой файлы
`/spiffs/automations.json` нужно привести к новому формату, например:

```json
{
  "if": {
    "type": "all",
    "rules": [
      { "capability": "ntc1", "op": ">", "value": 30.0 }
    ]
  },
  "then": [{ "capability": "out1", "action": 1 }],
  "else": [{ "capability": "out1", "action": 0 }]
}
```

## Доверенные устройства

Для `peer` должно быть выполнено два условия:

1. Устройство добавлено в `um_trust` на обоих контроллерах.
2. На целевом устройстве разрешены нужные права:
   - для `outN` / `ocN` — `outN` / `ocN`;
   - для `opentherm` — `opentherm`;
   - для условия с датчиком — право с именем capability (`onewire`, `ntc1`, `inp1` и т.д.).

Пример установки прав на `.178` для `.179`:

```bash
curl -s -X PUT http://192.168.88.178/api/trust/peer \
  -H "Authorization: Bearer TOKEN" \
  -H "Content-Type: application/json" \
  -d '{"id":"umni-8aa578","permissions":["onewire","ntc1","ntc2","inp1","inp2","out1","out2","out3","out4","rf433","buzzer","opentherm"]}'
```

Действия с `peer` выполняются через `um_trust`:

| capability | peer-вызов |
| --- | --- |
| `out1..8` | `POST /api/switch` (`mode=outputs`, `index`, `level`) |
| `oc1..2` | `POST /api/switch` (`mode=opencollectors`, `index`, `level`) |
| `opentherm` + `ch`/`dhw` | `POST /api/settings` (`setting=opentherm`, `values.ch_en`/`dhw_en`) |

## Поведение

- Неактивные правила (`"active": false`) не обновляют состояния условий,
  не участвуют в пересчёте и не передаются в peer/watchdog.
- Активация/деактивация через `POST /api/automations/{id}/active` применяется
  сразу, без перезагрузки и без перечитывания файла. Состояние правила при этом
  сбрасывается: первое действие произойдёт только после следующего события
  датчика (текущие значения не «проигрываются» сразу).
- `PUT /api/automations/{id}` без поля `active` сохраняет текущее значение флага.
- Действия `then`/`else` выполняются **только по изменению** результата условия.
  Повторные события с тем же результатом действий не вызывают.
- Каждое условие хранит своё значение и гистерезис. Гистерезис применяется
  отдельно к локальному и peer-источникам.
- Peer-датчики **не опрашиваются через REST**. `um_peer_events` отправляет
  подписанные UDP-события, слушатель публикует
  `UMNI_EVENT_PEER_SENSOR_CHANGED`, а `um_automations` обновляет условия
  сразу. Задержка реакции — десятки миллисекунд, а не до 10 с.
- Отправитель шлёт каждое изменение дважды и раз в 60 с рассылает heartbeat
  с последними известными значениями. Дубликаты отсекаются по nonce ring.
- Если от peer нет событий дольше 90 с, watchdog помечает его условия как
  невалидные (`false`), публикует `UMNI_EVENT_PEER_UNAVAILABLE` и пишет
  warning в лог. TODO под подключение push/syslog остаётся в силе.
- Peer-действия (`then`/`else` с `peer`) по-прежнему выполняются через REST
  и ждут `UMNI_EVENT_ETH_CONNECTED` / `UMNI_EVENT_WIFI_CONNECTED`.
- peer-значения не публикуются в `UMNI_EVENT_SENSOR_CHANGED`, чтобы избежать
  webhook-петель.

## Отключение при централизованном управлении

Если устройство добавлено в «Умный Сервер», локальные автоматизации отключаются
через NVS-флаг `autdis` (ключ в пространстве `um_nvs`):

- ключ отсутствует или равен `0` — автоматизации работают как обычно;
- ключ равен `1` — при старте правила загружаются только для REST/UI, подписки
  на события и задачи `auto_act` / `auto_wd` **не создаются**. Экономия — около
  7 КБ стеков задач и очереди действий.

Флаг выставляется локальным админом через `PUT /api/settings`:

```bash
curl -X PUT http://192.168.88.179/api/settings \
  -H "Authorization: Bearer <токен>" \
  -H "Content-Type: application/json" \
  -d '{"setting":"automations","values":{"en":false}}'
```

Ответ: `{"success":true,"data":{"reboot_required":true}}`. Для применения нужно
перезагрузить устройство (`POST /api/reboot`). Обратная операция — `"en":true`
и также reboot. Текущее состояние видно в `GET /api/systeminfo` как
`automations_enabled`.

Peer-устройства не могут менять этот флаг: `um_trust_enforce()` разрешает им
только секцию `opentherm` в `/api/settings`.

## Ограничения и память

| Константа | Значение |
| --- | --- |
| `UM_AUTOMATIONS_MAX_RULES` | 20 |
| `UM_AUTOMATIONS_MAX_ACTIONS` | 5 на `then` / `else` |
| `UM_AUTOMATIONS_MAX_TERMS` | 4 на `if` |
| `UM_AUTOMATIONS_MAX_PEERS` | 8 |

ID peer-ов хранятся в одной компактной таблице, а в правилах используется
`uint8_t peer_idx` (0 — локальное устройство). Это дешевле, чем хранить строку ID
в каждом действии. Состояния и кэш условий — статические массивы, без аллокаций
в рантайме.
