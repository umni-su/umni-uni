# um_opentherm

Высокоуровневый компонент управления котлом по протоколу **OpenTherm/Plus**.
ESP32 выступает **мастером** (контроллером), котёл — **слейвом**.

Компонент:

- инициализирует OpenTherm-адаптер на двух GPIO;
- читает состояние котла (температуры, модуляцию, давление, расход, ошибки);
- передаёт уставки CH/DHW и разрешения на нагрев;
- определяет, какие Data-ID поддерживает конкретный котёл;
- публикует события для автоматизаций, cron и peer-устройств;
- отдаёт состояние через `um_webserver` (`POST /api/state`, capability `opentherm`).

Документ описывает текущую реализацию и базовые требования протокола.
За основу протокольной части взята **OpenTherm Protocol Specification v2.2**
(разделы 3.5, 4.3.1, 5.2, 5.3.1, 5.3.2, 5.3.4–5.3.5).

---

## 1. Состав компонента

| Файл | Назначение |
| --- | --- |
| `um_opentherm.c` | Основная логика: задача управления, чтение датчиков, уставки, JSON состояния |
| `um_ot.c` | Альтернативная низкоуровневая реализация (`um_otrm_*`). Компилируется, но в текущей логике не используется |
| `include/um_opentherm.h` | Публичный API и модель данных `um_ot_data_t` |
| `include/um_ot.h` | Низкоуровневый API `um_otrm_*` (legacy/резерв) |

Основная реализация использует внешний компонент
[`sazanof/opentherm`](https://components.espressif.com/components/sazanof/opentherm)
и его функции `esp_ot_*`. Не путайте их с `um_otrm_*` из `um_ot.c`: это два
разных слоя, и в `um_opentherm.c` применяется только `esp_ot_*`.

### Зависимости

`idf_component.yml`:

- `sazanof/opentherm` — драйвер OpenTherm;
- `espressif/cjson` — JSON состояния;
- `um_nvs` — хранение настроек;
- `um_events` — события;
- `um_capabilities` — capability `opentherm`.

---

## 2. Включение и настройка

Функция включается в профиле устройства:

```text
CONFIG_UM_FEATURE_OPENTHERM=y
```

Kconfig-параметры (`main/Kconfig.projbuild`):

| Параметр | По умолчанию | Описание |
| --- | --- | --- |
| `CONFIG_UM_CFG_OT_IN_GPIO` | `26` | GPIO входа OpenTherm |
| `CONFIG_UM_CFG_OT_OUT_GPIO` | `25` | GPIO выхода OpenTherm |
| `CONFIG_UM_CFG_OT_MIN_GAP_MS` | `1000` | Минимальная пауза между командами CH/DHW, мс |

`CONFIG_UM_CFG_OT_MIN_GAP_MS = 0` отключает защиту от частого переключения.
Защита реализована в `um_ot_set_ch_en()` / `um_ot_set_dhw_en()` через
`um_switch_guard`.

При выключенном `CONFIG_UM_FEATURE_OPENTHERM` исходники `um_opentherm.c`
компилируются, но всё содержимое обёрнуто в
`#if UM_FEATURE_ENABLED(OPENTHERM)`. Публичные функции при этом не
определены — вызывающий код обязан сам использовать
`#if UM_FEATURE_ENABLED(OPENTHERM)`.

---

## 3. Инициализация

```c
#include "um_opentherm.h"

void app_main(void)
{
    // Обязательные зависимости
    um_capabilities_init();
    um_events_init();
    um_nvs_init();

    // Запуск OpenTherm
    um_ot_init();

    // Разрешить управление котлом (значение также сохраняется в NVS)
    um_ot_set_active(true);

    // Уставки
    um_ot_set_ch_setpoint(60);
    um_ot_set_dhw_setpoint(50);
}
```

`um_ot_init()`:

1. Подписывается на события `UMNI_EVENT_ANY` (обрабатывает `CH_ON` / `CH_OFF`).
2. Вызывает `esp_ot_init()` в режиме мастера (`is_slave = false`).
3. Читает начальные значения из NVS.
4. Заполняет `ot_data`.
5. Публикует стартовые состояния `ch` / `dhw`.
6. Создаёт задачу `um_opentherm_control_task_handler`
   (стек `configMINIMAL_STACK_SIZE * 6`, приоритет 3, ядро 0).

> В текущей реализации `esp_ot_init()` вызывается ещё раз внутри задачи
> управления. Это историческая особенность; при рефакторинге двойной вызов
> лучше убрать.

### Режим «OT выключен»

Если `otEnabled == false`, задача не управляет котлом: цикл уходит в
`vTaskDelay(4000)` и **не выходит на шину**. Это осознанное поведение:
при выключенном OT котёл не наш, и мастер не должен навязывать ему режим.

Важно: по спецификации OpenTherm (v2.2, §3.5) отсутствие валидных кадров
от мастера в течение **5…15 секунд** может быть воспринято котлом как
замыкание термостата и привести к запросу тепла. Поэтому выключать OT
следует осознанно — только если управление котлом действительно передаётся
ему самому или внешнему термостату.

---

## 4. Задача управления

Функция: `um_opentherm_control_task_handler()`.

Упрощённая схема текущего цикла:

```text
прочитать состояние из NVS
инициализировать esp_ot
цикл:
    если otEnabled == false:
        пауза 4 с
        continue

    отправить master status (ID 0)
    если котёл ответил:
        прочитать конфигурацию (bounds, capacity)
        если поддержка ещё не определена:
            не чаще раза в 30 с запустить detection
        отправить уставку CH (ID 1)
        отправить уставку DHW (ID 56)
        прочитать один сенсор (по кругу)
    пауза 1 с
```

Особенности текущей реализации:

- `um_ot_read_configuration()` вызывается каждый цикл, хотя для неё
  предусмотрена константа `OT_CONFIG_READ_INTERVAL_MS` (1 час).
- `OT_SENSOR_READ_INTERVAL_MS` (60 секунд) также пока не используется.
- Уставки CH/DHW отправляются каждый цикл, а не только при изменении.
- `ot_data.ready` фактически означает «OT включён» (`otEnabled`), а не
  «котёл готов». Для проверки связи используйте `ot_data.adapter_success`
  или `um_ot_response_ok()` (внутренняя функция).

---

## 5. Протокол OpenTherm: минимум для понимания

### 5.1. Роли и кадры

- Мастер — контроллер (ESP32). Слейв — котёл.
- Обмен идёт 32-битными кадрами: старт-бит, 32 бита данных, стоп-бит.
- В кадре: parity, 3 бита типа сообщения, 8 бит Data-ID, 16 бит Data-Value.
- Типы сообщений мастера: `READ-DATA`, `WRITE-DATA`, `INVALID-DATA`.
- Ответы слейва: `READ-ACK`, `WRITE-ACK`, `DATA-INVALID`, `UNKNOWN-DATAID`.

`UNKNOWN-DATAID` означает, что Data-ID не поддерживается.
`DATA-INVALID` — идентификатор известен, но значение сейчас недоступно
(например, нет датчика или он неисправен).

### 5.2. Тайминги

OpenTherm v2.2, §4.3.1:

- слейв отвечает через **20…800 мс** после кадра мастера;
- мастер ждёт **не менее 100 мс** между обменами;
- мастер обязан выходить на шину **не реже одного раза в 1 секунду**
  (допуск +15 %, то есть максимум ~1,15 с).

Поэтому `um_ot_send_master_status()` — не «просто keep-alive», а обязательный
регулярный обмен. Убирать его из цикла нельзя.

Одна транзакция занимает ~190–270 мс (34 бита × 1 мс + ответ 20–100 мс +
100 мс после ответа), а длинные чтения (паспорт котла — 3 обмена, конфигурация —
до 9, detection — до 10) раньше шли без ID 0 и давали разрывы 2–5 с: котёл
фиксировал потерю связи. Теперь между их запросами вызывается
`ot_keepalive()` — он отправляет ID 0, если с прошлого статуса прошло больше
`OT_KEEPALIVE_INTERVAL_MS` (500 мс); основной цикл — `OT_MAIN_LOOP_DELAY_MS`
(500 мс). Статус принимается только при `data-id == 0`.

### 5.3. ID 0 — статус мастера и слейва

Специальный обмен:

```text
READ-DATA (id=0, MasterStatus, 00)
READ-ACK  (id=0, MasterStatus, SlaveStatus)
```

`WRITE-DATA` для ID 0 использовать нельзя (§5.3.1).

`MasterStatus` (старший байт):

| Бит | Значение |
| --- | --- |
| 0 | CH enable |
| 1 | DHW enable |
| 2 | Cooling enable |
| 3 | OTC active |
| 4 | CH2 enable |
| 5…7 | reserved |

`SlaveStatus` (младший байт):

| Бит | Значение |
| --- | --- |
| 0 | Fault indication |
| 1 | CH active |
| 2 | DHW active |
| 3 | Flame on |
| 4 | Cooling active |
| 5 | CH2 active |
| 6 | Diagnostic indication |
| 7 | reserved |

Именно через ID 0 передаётся запрос на отопление/ГВС. Бит CH enable имеет
приоритет над уставкой CH: при `CH enable = 0` котёл не должен греть,
даже если Control Setpoint больше нуля.

### 5.4. Обязательные Data-ID (v2.2, §5.2)

| ID | Назначение | Обязательность |
| --- | --- | --- |
| 0 | Master/slave status | Обязателен |
| 1 | Control setpoint (CH) | Обязателен |
| 3 | Slave configuration | Обязателен (минимум при старте) |
| 14 | Max relative modulation setting | Не обязателен |
| 17 | Relative modulation level | Не обязателен |
| 25 | Boiler water temperature | Не обязателен |

Остальные ID слейв может отвергать через `UNKNOWN-DATAID`.

### 5.5. Data-ID, которые использует компонент

| ID | Назначение | Направление |
| --- | --- | --- |
| 0 | Статус мастера/слейва | R |
| 1 | Control setpoint CH | W |
| 3 | Конфигурация слейва | R |
| 4 | Remote request (сброс ошибки) | W |
| 5 | ASF fault flags + OEM fault code | R |
| 14 | Максимальная относительная модуляция | W (проверяется READ) |
| 17 | Текущая относительная модуляция | R |
| 18 | Давление в CH | R |
| 19 | Расход DHW | R |
| 25 | Температура подачи котла | R |
| 26 | Температура DHW | R |
| 27 | Уличная температура | R |
| 28 | Температура обратки | R |
| 31 | Температура подачи CH2 | R |
| 48 | Границы уставки DHW | R |
| 49 | Границы максимальной уставки CH | R |
| 50 | Границы OTC heat curve | R |
| 56 | Уставка DHW | R/W |
| 57 | Максимальная уставка CH | R/W |
| 58 | OTC heat curve ratio | R/W |
| 115 | OEM diagnostic/service code | R |
| 124/125 | Версия OpenTherm мастера/слейва | W/R |
| 127 | Версия продукта слейва | R |

> ID 50 и 58 в v2.2 ещё помечены как reserved; в v2.3+ это OTC heat curve
> bounds/ratio. Поэтому поддержка «кривой нагрева» зависит от версии
> протокола котла (в логах встречается Slave OT Version 3.0).

### 5.6. Detection поддерживаемых свойств

`um_ot_detect_supported_features()` отправляет READ-запросы и заполняет
`ot_data.supported`:

- `modulation` — ID 17;
- `modulation_write` — READ ID 14;
- `heat_curve` / `heat_curve_write` — ID 58 / bounds ID 50;
- `dhw_setpoint` — READ ID 56;
- `outside_temp` — ID 27;
- `return_temp` — ID 28;
- `pressure` — ID 18;
- `flow_rate` — ID 19.

Detection запускается только после успешного обмена с котлом (внутри
`um_ot_response_ok()`), а не до проверки `otEnabled`. Если котёл не ответил,
функция возвращает `ESP_ERR_TIMEOUT`, ранее найденные флаги не сбрасываются,
а попытка повторяется не чаще раза в 30 секунд.

Ограничение: READ-проверка write-only ID (например, 14) может дать
`UNKNOWN-DATAID` даже если котёл принимает запись.

---

## 6. Модель данных

### 6.1. `um_ot_supported_t`

Флаги поддержки, определённые при detection:

| Поле | Что означает |
| --- | --- |
| `modulation` | Котёл отдаёт текущую модуляцию |
| `modulation_write` | Можно задавать максимальную модуляцию |
| `heat_curve` | Котёл отдаёт кривую нагрева |
| `heat_curve_write` | Можно задавать кривую нагрева |
| `dhw_setpoint` | Поддерживается уставка DHW |
| `ch_setpoint` | Поддерживается уставка CH |
| `outside_temp` | Есть датчик уличной температуры |
| `return_temp` | Есть датчик обратки |
| `pressure` | Есть датчик давления |
| `flow_rate` | Есть расходомер DHW |

> `ch_setpoint` считается поддержанным при наличии связи с котлом
> (ID 1 обязателен), `dhw_setpoint` — при наличии контура ГВС и успешной
> READ-проверке ID 56.

### 6.2. `um_ot_data_t`

Основные группы полей:

| Группа | Поля |
| --- | --- |
| Состояние | `adapter_success`, `ready`, `status` |
| Управление (из NVS) | `ch_en`, `ch_sp`, `ch2_en`, `dhw_en`, `dhw_sp`, `otc_en`, `hcr`, `mod` |
| Обратная связь котла | `central_heating_active`, `hot_water_active`, `flame_on`, `is_fault`, `fault_code` |
| Температуры | `boiler_temperature`, `return_temperature`, `dhw_temperature`, `outside_temperature` |
| Прочее | `modulation`, `pressure`, `flow_rate`, `flow_rate_ch2`, `dhw_setpoint`, `heat_curve_ratio` |
| Конфигурация | `slave_product_version`, `slave_ot_version`, `slave_config` |
| Диапазоны | `dhw_min_max`, `ch_min_max`, `curve_bounds` |
| Ошибки | `asf_flags`, `diagnostic`, `fault_code`, `reset_pending`, `reset_result` |
| Поддержка | `supported` |

`um_ot_get_data()` возвращает структуру **по значению**. Учитывайте, что
задача OT может обновлять `ot_data` параллельно с чтением из другой задачи.

### 6.3. Конфигурация слейва

`esp_ot_slave_config_t` (ID 3):

| Поле | Значение |
| --- | --- |
| `dhw_present` | Есть контур ГВС |
| `control_type` | `0` — on/off, `1` — модуляция |
| `cooling_supported` | Поддерживается охлаждение |
| `dhw_config` | `0` — проточный/не указано, `1` — бойлер |
| `pump_control_allowed` | Разрешено управление насосом |
| `ch2_present` | Есть второй контур CH2 |

---

## 7. Публичный API

Заголовок: `include/um_opentherm.h`.

### 7.1. Инициализация и состояние

| Функция | Описание |
| --- | --- |
| `void um_ot_init(void)` | Запуск компонента и задачи управления |
| `bool um_ot_is_initialized(void)` | `true`, если NVS-состояние загружено и задача создана |
| `um_ot_data_t um_ot_get_data(void)` | Копия текущего `ot_data` |
| `void um_ot_set_active(bool state)` | Включить/выключить управление котлом, сохранить в NVS |
| `void um_ot_update_state_from_nvs(void)` | Перечитать уставки и флаги из NVS |

### 7.2. Управление котлом

| Функция | Описание |
| --- | --- |
| `esp_err_t um_ot_set_boiler_status(...)` | Задать все флаги master status сразу |
| `esp_err_t um_ot_set_ch_en(bool state)` | Разрешить/запретить CH (с защитой `OT_MIN_GAP_MS`) |
| `esp_err_t um_ot_set_dhw_en(bool state)` | Разрешить/запретить DHW (с защитой `OT_MIN_GAP_MS`) |
| `void um_ot_set_ch2(bool state)` | Включить/выключить CH2 (если `ch2_present`) |
| `void um_ot_set_otc_en(bool state)` | Включить/выключить OTC |
| `void um_ot_set_ch_setpoint(uint8_t temp)` | Уставка CH, °C (0…100) |
| `void um_ot_set_dhw_setpoint(uint8_t temp)` | Уставка DHW, °C (0…100) |
| `void um_ot_set_modulation_level(int level)` | Максимальная модуляция, % (0…100) |
| `void um_ot_set_heat_curve_ratio(int ratio)` | Коэффициент кривой нагрева (0…100) |
| `esp_err_t um_ot_reset_error(void)` | Поставить сброс ошибки котла в очередь |
| `void um_ot_update_state(bool ch, int dhw_sp, int ch_sp)` | Обновить уставки из внешнего события |

`um_ot_set_boiler_status()` только меняет глобальные флаги; фактическая
отправка ID 0 произойдёт в следующем цикле задачи.

`um_ot_set_ch_setpoint()` дополнительно сразу вызывает
`um_ot_send_master_status()`.

`um_ot_set_heat_curve_ratio()` при `supported.heat_curve_write == true`
сохраняет значение в NVS/`ot_data`, но **не отправляет запись в котёл** —
в используемой версии `esp_ot` нет setter для ID 58.

`um_ot_reset_error()` не обращается к шине из HTTP-задачи: функция только
ставит флаг, а команду `ot_reset()` (ID 4) отправляет задача OT после
очередного успешного обмена статусом. Так исключается параллельный доступ
к OpenTherm из двух задач. Повторный сброс — не чаще раза в 10 секунд
(`OT_RESET_COOLDOWN_MS`). Результат доступен в `um_ot_get_data().reset_result`
и в JSON (`reset_result`).

### 7.3. Диагностика

| Функция | Описание |
| --- | --- |
| `char *um_ot_get_status_json(void)` | JSON состояния; вызывающий обязан `free()` |
| `const char *um_ot_reset_result_str(int result)` | Строковое имя результата сброса |
| `esp_err_t um_ot_detect_supported_features(void)` | Определить поддерживаемые ID; `ESP_ERR_TIMEOUT`, если котёл не ответил |
| `void um_opentherm_control_task_handler(void *pv)` | Задача управления (создаётся автоматически) |

Детали ошибки (ID 5 и ID 115) читаются только при `is_fault == true` и не
чаще раза в 5 секунд (`OT_FAULT_READ_INTERVAL_MS`). Это отдельные обмены по
шине, поэтому они не выполняются каждый цикл.

Бит `is_fault` берётся из ID 0, а флаги — из ID 5, поэтому:

- ответ на ID 5 невалиден (котёл не реализовал ID или кадр битый) — состояние
  не меняется, в лог ничего не пишется (кроме `force` при сбросе ошибки);
- ответ валиден, но код и все флаги нулевые — ложное срабатывание: `is_fault`
  сбрасывается, пишется `W` «Fault false-positive (ASF flags are zero),
  ignored» не чаще раза в 5 минут (`OT_FAULT_LOG_INTERVAL_MS`);
- настоящая ошибка логируется один раз на переход (`E`, поля сокращены до
  `svc/rst/lwp/gas/air/ovt`, чтобы строка влезала в 96 символов RAM-журнала),
  при исчезновении — `I` «Fault cleared». `diag_code` (ID 115) читается только
  если в ID 5 есть хотя бы один флаг.

`slave_product_version` теперь содержит payload ID 127 (`u8 type / u8
version`), а не сырой кадр: раньше в JSON/логе было число вида `0xC07FA308`.

---

## 8. JSON состояния

`um_ot_get_status_json()` возвращает объект верхнего уровня:

```json
{
  "en": true,
  "ready": true,
  "adapter_success": true,
  "status_code": 0,

  "ch_en": true,
  "ch_sp": 60,
  "dhw_en": true,
  "dhw_sp": 50,
  "otc_en": false,
  "cool_en": false,
  "ch2_en": false,
  "mod": 99,
  "hcr": 0,

  "ch_active": true,
  "dhw_active": false,
  "flame_on": true,
  "is_fault": false,
  "diagnostic": false,

  "reset_available": false,
  "reset_pending": false,
  "reset_result": "none",

  "boiler_temperature": 51.0,
  "return_temperature": 42.0,
  "dhw_temperature": 48.0,
  "outside_temperature": 5.0,

  "modulation": 42.5,
  "pressure": 1.8,
  "flow_rate": 0.0,
  "flow_rate_ch2": 0.0,
  "fault_code": 0,

  "boiler_config": {
    "control_type": "MODULATING",
    "dhw_present": true,
    "dhw_config": "STORAGE_TANK",
    "ch2_present": false,
    "cooling_supported": false,
    "pump_control_allowed": true,
    "slave_ot_version": 3.0,
    "slave_product_version": 41736
  },

  "bounds": {
    "ch":  { "min": 35, "max": 80 },
    "dhw": { "min": 40, "max": 60 },
    "hcr": { "min": 0,  "max": 0 }
  },

  "faults": {
    "active": true,
    "diagnostic": false,
    "service_request": false,
    "can_reset": true,
    "low_water_pressure": false,
    "gas_flame_fault": false,
    "air_pressure_fault": false,
    "water_over_temp": false,
    "oem_fault_code": 0,
    "oem_diagnostic_code": 0
  },

  "supported_features": {
    "modulation_read": true,
    "modulation_write": true,
    "heat_curve_read": false,
    "heat_curve_write": false,
    "outside_temperature": true,
    "return_temperature": true,
    "pressure": true,
    "flow_rate": false,
    "dhw_present": true,
    "modulating": true,
    "ch_setpoint": true,
    "dhw_setpoint": true,
    "boiler_temperature": true,
    "dhw_temperature": true,
    "flame": true,
    "fault": true,
    "ch2_present": false,
    "cooling_supported": false,
    "pump_control_allowed": true
  },

  "properties": {
    "ch_en":  { "supported": true,  "read": true,  "write": true,  "value": true },
    "dhw_en": { "supported": true,  "read": true,  "write": true,  "value": true },
    "ch_sp":  { "supported": true,  "read": true,  "write": true,  "value": 60, "min": 35, "max": 80, "unit": "C" },
    "dhw_sp": { "supported": true,  "read": true,  "write": true,  "value": 50, "min": 40, "max": 60, "unit": "C" },
    "otc_en": { "supported": true,  "read": true,  "write": true,  "value": false },
    "ch2_en": { "supported": false, "read": true,  "write": true,  "value": null },
    "cool_en":{ "supported": false, "read": true,  "write": true,  "value": null },
    "mod":    { "supported": true,  "read": true,  "write": true,  "value": 99, "min": 0, "max": 100, "unit": "%" },
    "hcr":    { "supported": false, "read": true,  "write": true,  "value": null, "unit": "C" },

    "modulation":         { "supported": true,  "read": true, "write": false, "value": 42.5, "unit": "%" },
    "boiler_temperature": { "supported": true,  "read": true, "write": false, "value": 51.0, "unit": "C" },
    "dhw_temperature":    { "supported": true,  "read": true, "write": false, "value": 48.0, "unit": "C" },
    "return_temperature": { "supported": true,  "read": true, "write": false, "value": 42.0, "unit": "C" },
    "outside_temperature":{ "supported": true,  "read": true, "write": false, "value": 5.0,  "unit": "C" },
    "pressure":           { "supported": true,  "read": true, "write": false, "value": 1.8,  "unit": "bar" },
    "flow_rate":          { "supported": false, "read": true, "write": false, "value": null, "unit": "l/min" },
    "flow_rate_ch2":      { "supported": false, "read": true, "write": false, "value": null, "unit": "C" },

    "ch_active":  { "supported": true,  "read": true, "write": false, "value": true },
    "dhw_active": { "supported": true,  "read": true, "write": false, "value": false },
    "flame_on":   { "supported": true,  "read": true, "write": false, "value": true },
    "is_fault":   { "supported": true,  "read": true, "write": false, "value": false },
    "status_code":{ "supported": true,  "read": true, "write": false, "value": 0 }
  }
}
```

Объект `faults` присутствует только при `is_fault == true`. Его поля
приходят из ID 5 (категории и OEM fault code) и ID 115 (OEM diagnostic
code); чтение выполняется в задаче OT с интервалом 5 с.

`reset_available` — можно ли сейчас сбросить ошибку (`is_fault` + связь +
`can_reset`). `reset_pending` — команда принята, но ещё не выполнена.
`reset_result` — `none`, `ok`, `no_fault`, `remote_reset_disabled` или
`failed`.

`can_reset` в блоке `faults` — это бит ID 5 «remote reset enabled», то есть
разрешение котла на удалённый сброс, а не признак активной ошибки.

`supported_features` — плоская карта булевых флагов для обратной
совместимости. `properties` — расширенное представление для UI:

- `supported` — поддерживает ли котёл/режим это свойство;
- `read` / `write` — можно ли читать и записывать;
- `value` — значение или `null`, если свойство не поддержано;
- `min` / `max` — только для записываемых свойств с известным диапазоном;
- `unit` — единица измерения (`C`, `%`, `bar`, `l/min`).

Поля верхнего уровня (`ch_en`, `ch_sp`, `modulation`, …) сохранены без
изменений, чтобы не ломать существующий фронтенд.

### Интеграция с webserver

Через `um_webserver`:

```http
POST /api/state
Content-Type: application/json

{"capability":"opentherm"}
```

Ответ:

```json
{
  "success": true,
  "data": {
    "state": { "...": "объект из um_ot_get_status_json()" }
  }
}
```

История для OpenTherm в `um_store` пока не пишется — в ответе есть только
текущее состояние.

### Сброс ошибки котла

Только для локального клиента (Bearer-токен); peer-доступ запрещён.

```http
POST /api/opentherm/reset
Authorization: Bearer <token>
Content-Type: application/json

{}
```

Ответ:

```json
{
  "success": true,
  "data": {
    "reset_sent": true,
    "pending": false,
    "reason": "ok"
  }
}
```

`reason`: `ok`, `no_fault`, `remote_reset_disabled`, `failed`. Если ошибки
нет или сброс недоступен, HTTP-ответ всё равно `200`, а результат нужно
смотреть в `reset_sent`/`reason`. Причина `failed` означает, что котёл не
подтвердил запись или не ответил.

Если активной ошибки нет, не подключён котёл, сброс уже выполняется или не
прошёл cooldown, endpoint возвращает `success: false` с `error: "Invalid
state"`.

---

## 9. Интеграция с другими компонентами

### 9.1. Capabilities

- enum: `UM_CAP_OPENTHERM`;
- имя: `"opentherm"`;
- попадает в `/api/systeminfo.capabilities`, если включён
  `CONFIG_UM_FEATURE_OPENTHERM`;
- используется как право доступа в `um_trust`;
- используется как capability в `um_automations` и `um_cron`.

Права на OT — это одно право `opentherm`. Отдельных прав на модуляцию,
давление и т.п. нет.

### 9.2. События

Компонент публикует событие `UMNI_EVENT_SENSOR_CHANGED`:

- `category = "ot"` (`UM_CATEGORY_OPENTHERM`);
- `capability = UM_CAP_OPENTHERM`;
- `serial = "ch"` или `"dhw"`;
- `value = 1.0` (включено) или `0.0` (выключено).

Подписывается на `UMNI_EVENT_OPENTHERM_CH_ON` / `UMNI_EVENT_OPENTHERM_CH_OFF`
и обновляет уставки через `um_ot_update_state()`.

### 9.3. Веб-API настроек

`POST /api/settings` с секцией `opentherm`:

```json
{
  "setting": "opentherm",
  "values": {
    "en": true,
    "ch_en": true,
    "ch_sp": 60,
    "dhw_en": true,
    "dhw_sp": 50,
    "ch2_en": false,
    "cool_en": false,
    "mod": 80,
    "otc_en": false
  }
}
```

Поля обрабатываются в `um_webserver_save_settings_handler()`.
Для peer-устройств доступна только эта секция и только при наличии права
`opentherm`.

---

## 10. NVS

Ключи `um_nvs`:

| Ключ | Значение | По умолчанию |
| --- | --- | --- |
| `oten` | OT включён | `0` |
| `otch` | CH разрешён | `1` |
| `otch2` | CH2 разрешён | `0` |
| `ottbsp` | Уставка CH, °C | `45` |
| `otdhwsp` | Уставка DHW, °C | `60` |
| `otdhw` | DHW разрешён | `1` |
| `otcol` | Cooling разрешён | `0` |
| `otmod` | Максимальная модуляция, % | `99` |
| `ototc` | OTC включён | `0` |
| `othcr` | Кривая нагрева | `0` |

`um_ot_set_active()` и большинство setter-ов сразу пишут значение в NVS.

---

## 11. Текущие особенности и ограничения

- **Detection выполняется в рабочем цикле.** После первого успешного
  обмена с котлом; при ошибке повторяется не чаще раза в 30 с.
- **READ-проверка write-only ID.** ID 14 может вернуть `UNKNOWN-DATAID`,
  даже если запись поддерживается; надёжнее проверять фактическим WRITE
  или флагами ID 6.
- **ID 50/58 зависят от версии протокола.** В v2.2 это reserved, в v2.3+
  — OTC heat curve. На старых котлах `heat_curve_*` всегда `false`.
- **Нет записи heat curve в котёл.** `um_ot_set_heat_curve_ratio()` только
  сохраняет значение локально.
- **`um_ot_read_configuration()` вызывается каждый цикл**, хотя
  `OT_CONFIG_READ_INTERVAL_MS` предусматривает раз в час.
- **`OT_SENSOR_READ_INTERVAL_MS` не используется.**
- **Уставки отправляются каждый цикл**, а не по изменению.
- **`ot_data.ready` — это `otEnabled`**, а не готовность котла. Для связи
  используйте `adapter_success`.
- **Нет снимка `ot_data`.** `um_ot_get_status_json()` читает структуру,
  которую параллельно обновляет задача OT.
- **`status_code` всегда 0.** Поле `ot_data.status` нигде не обновляется.
- **Детали ошибки зависят от котла.** ID 5/115 не обязательны; если котёл
  их не поддерживает, категории и OEM-коды останутся нулевыми, а `is_fault`
  всё равно будет достоверным (ID 0).
- **Первые ~5 секунд после появления ошибки** блок `faults` может содержать
  нули, пока задача OT не прочитает ID 5/115.
- **Сброс ошибки — только локально.** Peer-доступ к `/api/opentherm/reset`
  запрещён; peer-управление CH/DHW через `/api/settings` не затронуто.
- **Двойной `esp_ot_init()`** — в `um_ot_init()` и в задаче управления.
- **Есть неиспользуемые функции:** `um_ot_read_sensors()`,
  `um_ot_read_one_sensor()`, `um_ot_send_ch_setpoint()`,
  `um_ot_send_dhw_setpoint()`.
- **`um_ot.c` / `um_otrm_*`** — legacy-слой, в текущей логике не
  используется; не добавляйте новый код на `um_otrm_*` без необходимости.

---

## 12. Сборка и проверка

```bash
idf.py -D UMNI_DEVICE=umni-c1 set-target esp32
idf.py build
idf.py size
```

На устройстве:

```bash
# Состояние OT
curl -s -X POST http://<IP>/api/state \
  -H "Authorization: Bearer <token>" \
  -H "Content-Type: application/json" \
  -d '{"capability":"opentherm"}'

# Уставки
curl -s -X POST http://<IP>/api/settings \
  -H "Authorization: Bearer <token>" \
  -H "Content-Type: application/json" \
  -d '{"setting":"opentherm","values":{"ch_sp":60,"dhw_sp":50}}'

# Сброс ошибки котла
curl -s -X POST http://<IP>/api/opentherm/reset \
  -H "Authorization: Bearer <token>" \
  -H "Content-Type: application/json" \
  -d '{}'
```

Проверьте в логе:

- `OpenTherm initialized`;
- `Communication with boiler established`;
- `=== Detecting boiler supported features ===`;
- отсутствие `Failed to send master status`.

Если котёл не отвечает:

- проверьте питание и полярность адаптера;
- проверьте `CONFIG_UM_CFG_OT_IN_GPIO` / `CONFIG_UM_CFG_OT_OUT_GPIO`;
- убедитесь, что `oten = 1` в NVS (`um_ot_set_active(true)`);
- помните, что при `otEnabled = false` обмен с котлом намеренно не ведётся.
