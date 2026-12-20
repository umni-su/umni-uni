# um_dashboard

Пользовательский дашборд: до 4 страниц с карточками-виджетами поверх
именованных констант (`um_consts`) и OpenTherm (`um_opentherm`).

Компонент хранит **только layout** — страницы, карточки, размеры, иконки — в
`/spiffs/dashboard.json`. Значения виджетов не хранятся: они резолвятся на лету
и отдаются отдельным эндпоинтом. Это исключает вторую копию истины и лишние
записи во flash при каждом изменении уставки.

```
REST /api/dashboard  ──►  dashboard.json (layout)
REST /api/dashboard/state  ──►  um_consts + um_ot_get_status_json() (значения)
REST /api/dashboard/set    ──►  um_consts_set_value / um_ot_set_*
```

## Возможности

- до `CONFIG_UM_CFG_DASHBOARD_PAGES_MAX` (по умолчанию 4) страниц;
- до `CONFIG_UM_CFG_DASHBOARD_CARDS_MAX` (по умолчанию 12) карточек на странице;
- источники карточек:
  - `const:<NAME>` — именованная константа (число или bool);
  - `ot:<field>` — поле статуса OpenTherm (`ch_sp`, `ch_en`, `flame_on`, …);
  - `ot:panel` — композитная карточка котла: уставки CH/DHW, температура
    носителя, включение/выключение и сброс ошибки;
- ширина карточки: `full` (12/12), `two-thirds` (12/8), `three-quarters`
  (12/9), `half` (12/6), `third` (12/4), `quarter` (12/3), `half-xs` (6/6) в
  терминах `cols`/`md` Vuetify;
- виджет: `auto`, `slider`, `input`, `switch`, `stat`, `panel`. `auto`
  разворачивается на клиенте по метаданным (`bool` → переключатель, число с
  `min`/`max` → слайдер, число без границ → поле ввода). `panel` используется
  только с `ot:panel`.

## Kconfig

```
CONFIG_UM_FEATURE_DASHBOARD=y
CONFIG_UM_CFG_DASHBOARD_PAGES_MAX=4
CONFIG_UM_CFG_DASHBOARD_CARDS_MAX=12
```

Включено в профилях `umni-c1`, `umni-c1-v2`, `umni-c1-mini`. При выключенной
фиче REST-маршруты не регистрируются (404), а `dashboard` не попадает в
`/api/systeminfo` → `capabilities`.

## REST API

Все маршруты доступны **только локальному администратору** (Bearer-токен или
Admin-HMAC). `um_trust_enforce()` по умолчанию запрещает peer-устройствам
неизвестные маршруты, поэтому отдельная запись в правах не требуется.

| Метод | URI | Назначение |
| --- | --- | --- |
| GET | `/api/dashboard` | layout всех страниц |
| POST | `/api/dashboard/pages` | создать страницу, вернуть её `id` |
| PUT | `/api/dashboard/pages/{id}` | заменить страницу целиком |
| DELETE | `/api/dashboard/pages/{id}` | удалить страницу |
| PUT | `/api/dashboard/order` | порядок страниц: `{"ids":[2,1,3]}` |
| GET | `/api/dashboard/state` | значения всех `src` из layout |
| POST | `/api/dashboard/set` | установить значения (до 8 элементов) |
| POST | `/api/dashboard/reset` | удалить все страницы |

Тело POST/PUT ограничено 2048 байтами в `um_webserver`, поэтому страница
сохраняется отдельно: 12 карточек занимают ~800 байт.

### Layout

```json
{
  "version": 1,
  "pages": [
    {
      "id": 1,
      "title": "Котельная",
      "icon": "thermostat",
      "cards": [
        {"src": "const:CH_SETPOINT", "layout": "half", "widget": "auto", "icon": "water-thermometer"},
        {"src": "const:NIGHT_MODE", "layout": "quarter", "widget": "switch", "icon": "weather-night"}
      ]
    }
  ]
}
```

Ограничения:

- `title` — до 47 байт UTF-8 (обрезка по границе символа);
- `icon` — `[a-z0-9-]`, до 23 байт, без префикса `mdi-`; неизвестная иконка
  на клиенте заменяется на иконку по умолчанию;
- `src` проверяется синтаксически. **Существование константы не проверяется**,
  чтобы карточка переживала удаление константы и оживала, если её создадут
  снова. Отсутствующий источник отдаётся в `state` как `ok:false`;
- порядок карточек = порядок массива, отдельного `order` нет;
- `id` страницы назначает устройство (1..255).

### Состояние

```json
{
  "version": 1,
  "ts": 123456789,
  "items": {
    "const:CH_SETPOINT": {"ok": true, "kind": "number", "value": 55,
                          "min": 35, "max": 75, "step": 0.5, "unit": "°C",
                          "ro": false},
    "const:NIGHT_MODE": {"ok": true, "kind": "bool", "value": true, "ro": false},
    "const:REMOVED": {"ok": false, "error": "not_found"},
    "ot:ch_sp": {"ok": true, "kind": "number", "value": 55, "min": 20, "max": 80,
                 "step": 1, "ro": false},
    "ot:boiler_temperature": {"ok": true, "kind": "number", "value": 47.5, "ro": true},
    "ot:panel": {
      "ok": true, "kind": "group", "ro": false,
      "fields": {
        "ch_sp": {"value": 55, "min": 20, "max": 80, "step": 1, "ro": false},
        "dhw_sp": {"value": 50, "min": 35, "max": 60, "step": 1, "ro": false},
        "ch_en": {"value": true, "ro": false},
        "dhw_en": {"value": false, "ro": false},
        "boiler_temperature": {"value": 47.5, "unit": "°C", "ro": true},
        "flame_on": {"value": true, "ro": true},
        "dhw_present": {"value": true, "ro": true},
        "is_fault": {"value": false, "ro": true},
        "diagnostic": {"value": false, "ro": true},
        "fault_code": {"value": 0, "ro": true},
        "reset_available": {"value": true, "ro": true},
        "reset_pending": {"value": false, "ro": true},
        "reset_result": {"value": "none", "ro": true}
      }
    }
  }
}
```

`ro: true` — значение только для чтения (клиент не даёт его менять).
Одинаковые `src` на разных страницах дедуплицируются. Статус OpenTherm
разбирается один раз и только если в layout есть `ot:`-карточки.

Карточка `ot:panel` — одна плитка с четырьмя элементами: уставка CH, уставка
DHW (скрывается при `dhw_present: false`), текущая температура носителя и
переключатели CH/DHW. При `is_fault: true` показывается блок ошибки: код
ошибки, OEM diagnostic code и активные ASF-флаги из объекта `faults`
(поле `faults` дублируется в `fields` только при активной ошибке), а также
кнопка сброса с учётом `reset_available`/`reset_pending` и `reset_result`.

### Установка значений

```json
POST /api/dashboard/set
{"items": [
  {"src": "const:CH_SETPOINT", "value": 55},
  {"src": "ot:ch_en", "value": true}
]}
```

Ответ содержит состояние по каждому `src`:

```json
{"items": {
  "const:CH_SETPOINT": {"ok": true, "kind": "number", "value": 55,
                        "min": 35, "max": 75, "step": 0.5, "unit": "°C",
                        "ro": false},
  "ot:ch_en": {"ok": false, "error": "not_ready"}
}}
```

При успехе возвращается полный элемент состояния (как в `GET /state`), поэтому
клиенту не нужно ждать следующего поллинга. При ошибке — `ok:false` с причиной,
а прежнее значение карточки сохраняется.

Сброс ошибки котла — существующий `POST /api/opentherm/reset` (только локальный
администратор). Панель вызывает его отдельно и затем перечитывает состояние.

Валидация диапазонов/типов выполняется модулями-владельцами
(`um_consts_set_value`, `um_ot_set_*`), дашборд её не дублирует.

Записываемые поля OpenTherm: `en`, `ch_en`, `ch2_en`, `dhw_en`, `otc_en`,
`ch_sp`, `dhw_sp`, `mod`, `hcr`. Остальные поля доступны только на чтение
(`ro: true`).

## Инициализация

```c
um_consts_init();
#if UM_FEATURE_ENABLED(DASHBOARD)
um_dashboard_init();
#endif
```

Вызывать после `um_storage_init()` и `um_consts_init()`, до старта веб-сервера.
При отсутствии файла дашборд стартует пустым.

## Ограничения

- layout хранится в SPIFFS (~1–3 КБ на 4 страницы), запись атомарная
  (`um_storage_write_json`: `.tmp → .new → rename` c `.bak`);
- RAM: статический `s_pages` — около 3 КБ bss при 4 страницах по 12 карточек;
  на время записи layout выделяется временная копия в heap и освобождается;
- значения не кэшируются и не пишутся в файл;
- syslog не используется для состояния: это UDP-журнал, пакеты могут
  теряться, а при низком heap `um_sockets_send_syslog()` их пропускает;
- фоновых задач нет: `/api/dashboard/state` вычисляется по запросу.

## Пример: создать страницу и карточку

```bash
TOKEN="<bearer из NVS>"
BASE="http://192.168.1.50/api/dashboard"

curl -s -X POST "$BASE/pages" \
  -H "Authorization: Bearer $TOKEN" -H 'Content-Type: application/json' \
  -d '{"title":"Котельная","icon":"thermostat","cards":[]}'
# -> {"success":true,"data":{"id":1,...}}

curl -s -X PUT "$BASE/pages/1" \
  -H "Authorization: Bearer $TOKEN" -H 'Content-Type: application/json' \
  -d '{"title":"Котельная","icon":"thermostat","cards":[
        {"src":"const:CH_SETPOINT","layout":"half","widget":"auto","icon":"water-thermometer"}]}'

curl -s "$BASE/state" -H "Authorization: Bearer $TOKEN"
curl -s -X POST "$BASE/set" -H "Authorization: Bearer $TOKEN" \
  -H 'Content-Type: application/json' \
  -d '{"items":[{"src":"const:CH_SETPOINT","value":60}]}'
```
