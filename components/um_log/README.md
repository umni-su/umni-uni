# um_log — журнал событий UMNI

Компонент сохраняет важные сообщения прошивки в ограниченный журнал на ESP32.
SD-карты нет, поэтому используется кольцевой буфер в ОЗУ и SPIFFS.

## Как работает

1. `um_log_init()` перехватывает вывод ESP-IDF через `esp_log_set_vprintf()`.
   Оригинальный `vprintf` вызывается дальше — UART-лог остаётся прежним.
2. Каждая строка `ESP_LOGx` попадает в кольцо в ОЗУ (`UM_CFG_LOG_RAM_SLOTS`,
   по умолчанию 64 записи по `UM_CFG_LOG_LINE_MAX` = 96 байт).
3. Задача writer (приоритет 1) раз в `UM_CFG_LOG_FLUSH_MS` дописывает новые
   записи в `/spiffs/umlog.0`. Ошибки и предупреждения инициируют запись сразу.
4. При достижении `UM_CFG_LOG_FILE_LIMIT` (по умолчанию 8 КБ) активный файл
   переименовывается в `/spiffs/umlog.1`, а старый `umlog.1` удаляется.
   Всего в SPIFFS лежит не более ~16 КБ журнала.

Формат строки в файле — тот же, что в UART:

```
I (123) boot: Event log ready: 64 slots, 8192 B/file, min level 3
E (1240) wifi: STA disconnected
```

Таймстамп в скобках — миллисекунды с момента загрузки (uptime), как его
печатает ESP-IDF при `CONFIG_LOG_TIMESTAMP_SOURCE_RTOS=y`.

## Что не попадает в журнал

- теги из `UM_CFG_LOG_IGNORE_TAGS` (по умолчанию `um_webserver`, `httpd`, `rest`
  и `STACK`) — spam вебсервера и мониторинга стека;
- уровни ниже `UM_CFG_LOG_MIN_LEVEL` (по умолчанию INFO, то есть D/V отсекаются);
- `ESP_ERROR_CHECK`, `assert()`, panic, TWDT — они пишут в UART через
  `esp_rom_printf`, мимо перехватчика. Для диагностики используйте boot-запись
  с `esp_reset_reason()` и раздел `coredump`.

## REST

```
GET    /api/log?lines=50&level=I
DELETE /api/log
```

`level` — `E`, `W` или `I`. Ответ:

```json
{
  "count": 2,
  "total": 137,
  "dropped": 0,
  "write_errors": 0,
  "lines": [
    {
      "level": "E",
      "ts_ms": 1240,
      "tag": "wifi",
      "msg": "STA disconnected",
      "raw": "E (1240) wifi: STA disconnected"
    }
  ]
}
```

Все `/api/*` защищены обычной авторизацией вебсервера.

## Надёжность

- Producer не делает file I/O, `malloc` и не вызывает `ESP_LOGx` — только
  `vsnprintf` в стековый буфер, короткий critical section и вызов оригинального `vprintf`.
- При переполнении кольца старые записи перезаписываются; writer видит seq
  и пишет маркер `! N messages dropped`.
- Ошибки SPIFFS не пробрасываются вызывающему коду — они попадают в счётчик
  `write_errors` и видны в `/api/log`.
- `esp_restart()` вызывает `um_log_flush_sync()` из shutdown-обработчика,
  поэтому накопленные записи не теряются при корректной перезагрузке.

## Инициализация

```c
um_storage_init("/spiffs", NULL, 5, true);
um_log_init();
ESP_LOGI("boot", "Firmware %s, reset=%d", CONFIG_UMNI_FW_VERSION, esp_reset_reason());
```
