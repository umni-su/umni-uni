# um_consts

Именованные константы устройства: уставки, режимы, флаги. Хранятся в
`/spiffs/consts.json`, меняются пользователем через REST или расписанием
`um_cron` и используются в `um_automations`/`um_cron` как значения/пороги.
Константы локальные: в peer-устройства, syslog и webhooks не транслируются.

Компонент собирается всегда, отдельного `UM_FEATURE_*` нет. Количество
констант задаётся `CONFIG_UM_CFG_CONSTS_MAX` (по умолчанию 20, диапазон 4..64).

## Зачем

Вместо жёстко прописанного порога в правиле:

```json
{ "capability": "onewire", "subtype": "28FF...", "op": "<", "value": 24 }
```

можно подставить константу и менять уставку из UI/API без правки правил:

```json
{ "capability": "onewire", "subtype": "28FF...", "op": "<", "value": "UM_TEMP_COMFORT" }
```

Константы **локальные**: в peer-устройства, syslog и webhooks не транслируются.
Peer-ы получают `403` на `/api/consts` (default-deny в `um_trust`).

## Формат файла

```json
[
  {
    "name": "UM_TEMP_COMFORT",
    "type": "number",
    "value": 22.5,
    "default": 22.0,
    "min": 5,
    "max": 35,
    "step": 0.5,
    "unit": "°C",
    "description": "Комфортная температура"
  },
  {
    "name": "UM_PUMP_STATE",
    "type": "bool",
    "value": false,
    "default": false,
    "description": "Требование работы насоса"
  }
]
```

| Поле | Обязательно | Описание |
| --- | --- | --- |
| `name` | да | `[A-Za-z_][A-Za-z0-9_]*`, до 23 символов, уникально, неизменяемо |
| `type` | нет | `"number"` (по умолчанию) или `"bool"`; после создания не меняется |
| `value` | нет | Текущее значение; для `bool` — `true`/`false` или `0`/`1` |
| `default` | нет | Значение для сброса; по умолчанию равно `value` |
| `min`, `max`, `step` | нет | Только для `number`; слайдер в UI |
| `unit` | нет | До 7 символов |
| `description` | нет | До 47 символов |

Значение вне `min`/`max` отклоняется с `ESP_ERR_INVALID_ARG`. Переименование и
смена типа запрещены. Удаление константы, на которую ссылаются автоматизации
или cron, отклоняется.

## REST API

| Метод | URI | Описание |
| --- | --- | --- |
| GET | `/api/consts` | все константы (массив в `data`) |
| GET | `/api/consts/{name}` | одна константа |
| POST | `/api/consts` | создать |
| PUT | `/api/consts/{name}` | изменить `value` и/или метаданные |
| DELETE | `/api/consts/{name}` | удалить (если нет ссылок) |

Примеры:

```bash
# Создать уставку
curl -X POST http://192.168.88.179/api/consts \
  -H "Authorization: Bearer <токен>" -H "Content-Type: application/json" \
  -d '{"name":"UM_TEMP_COMFORT","type":"number","value":22.5,
       "default":22,"min":5,"max":35,"step":0.5,"unit":"°C",
       "description":"Комфортная температура"}'

# Изменить только значение (слайдер)
curl -X PUT http://192.168.88.179/api/consts/UM_TEMP_COMFORT \
  -H "Authorization: Bearer <токен>" -H "Content-Type: application/json" \
  -d '{"value":23.5}'

# Прочитать все
curl http://192.168.88.179/api/consts -H "Authorization: Bearer <токен>"
```

Ответ — обычный конверт webserver: `{"success":true,"data":...}`.

## Событие

При изменении, создании, удалении и сбросе публикуется
`UMNI_EVENT_CONST_CHANGED` с payload:

```c
typedef struct {
    char name[32];
    uint8_t type;   // 0 = number, 1 = bool
    bool valid;     // false — константа удалена
    double value;
} um_event_const_payload_t;
```

`um_automations` пересчитывает зависящие от константы правила сразу, не ожидая
следующего события датчика.

## Пакетная запись

`um_consts_set_values(um_const_set_t *items, size_t count)` проверяет весь
пакет, обновляет RAM, пишет `consts.json` один раз и публикует
`UMNI_EVENT_CONST_CHANGED` по каждой изменившейся константе. Используется
`um_cron`, чтобы одно правило меняло несколько констант без промежуточных
состояний в автоматизациях.

## Инициализация

```c
#include "um_consts.h"

void app_main(void)
{
    um_events_init();
    um_nvs_init();
    um_storage_init("/spiffs", NULL, 5, true);
    um_consts_init();          // до um_automations_init()
    um_automations_init();
    // ... инициализация выходов/OpenTherm ...
    um_automations_apply_initial(); // правила на константах
}
```

## Ограничения

- Константы — не замена настройкам NVS: это пользовательские уставки/флаги.
- Нет групповых операций (bulk PUT) и импорта/экспорта.
- Запись значения синхронная (перезапись файла), как у `automations.json` и
  `cron.json`.
- При повреждённом `consts.json` модуль стартует с пустым списком и пишет
  warning в лог.
