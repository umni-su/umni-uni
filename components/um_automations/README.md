# um_automations

Правила автоматизацийESP32. Хранятся в `/spiffs/automations.json`, управляются через REST:

- `GET /api/automations`
- `POST /api/automations`
- `PUT /api/automations/{id}`
- `DELETE /api/automations/{id}`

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

Условие `if` должно содержать **ровно одно** поле: `any` или `all`.

- `any` — ИЛИ: rule срабатывает, если выполнено хотя бы одно условие;
- `all` — И: rule срабатывает, когда выполнены все условия.

`peer` опционален и есть как в условиях, так и в действиях. Если `peer` отсутствует,
используется локальное устройство.

```json
{
  "id": 1,
  "if": {
    "any": [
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

### Поля условия (элемент `any` / `all`)

| Поле | Обязательно | Описание |
| --- | --- | --- |
| `capability` | да | Сенсор: `onewire`, `ntc1`, `ntc2`, `ai1`, `ai2`, `inp1..inp6`, `out1..out8`, `oc1`, `oc2`, `opentherm` |
| `op` | нет | `>`, `<`, `>=`, `<=`, `==` (по умолчанию `==`) |
| `value` | да | Пороговое значение |
| `hysteresis` | нет | Гистерезис, по умолчанию 0 |
| `subtype` | нет | serial 1-Wire, `ch`/`dhw` для OpenTherm |
| `peer` | нет | ID доверенного устройства; без него — локальный датчик |

### Поля действия (`then` / `else`)

| Поле | Обязательно | Описание |
| --- | --- | --- |
| `capability` | да | `out1..out8`, `oc1`, `oc2`, `opentherm` |
| `action` | да | `0` — выключить, `1` — включить |
| `subtype` | нет | `ch`/`dhw` для OpenTherm |
| `peer` | нет | ID доверенного устройства; без него — локальное действие |

Поддержка `rf433` как действия будет добавлена отдельно.

## Старый формат

Формат с `if: {"capability": ..., "op": ..., "value": ...}` **не поддерживается**.
Такие правила при загрузке пропускаются с предупреждением в лог; загрузка остальных
правил и работа прошивки не нарушаются. Перед прошивкой старые файлы
`/spiffs/automations.json` нужно привести к новому формату, например:

```json
{
  "if": {
    "any": [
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

- Действия `then`/`else` выполняются **только по изменению** результата условия.
  Повторные события с тем же результатом действий не вызывают.
- Каждое условие хранит своё значение и гистерезис. Гистерезис применяется
  отдельно к локальному и peer-источникам.
- Peer-датчики опрашиваются фоновой задачей раз в 10 с. Уникальные пары
  `(peer, capability, subtype)` опрашиваются один раз, даже если используются
  в нескольких правилах.
- Если peer недоступен или значение старше 30 с, условие считается `false`.
  Публикуется `UMNI_EVENT_PEER_UNAVAILABLE` и пишется warning в лог.
  В `um_automations.c` есть `TODO` под подключение push/syslog/SSE.
- Peer-запросы не выполняются до появления `UMNI_EVENT_ETH_CONNECTED`
  или `UMNI_EVENT_WIFI_CONNECTED`.
- `UMNI_EVENT_PEER_SENSOR_CHANGED` публикуется для внешних подписчиков;
  в `UMNI_EVENT_SENSOR_CHANGED` peer-значения не публикуются, чтобы избежать
  webhook-петель.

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
