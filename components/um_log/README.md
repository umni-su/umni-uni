# um_log — журнал событий UMNI

Компонент держит ограниченное кольцо последних сообщений ESP-IDF в ОЗУ и
отдаёт его через REST. **На SPIFFS журнал не пишется**: это убирает основной
поток записи на флеш и связанные с ним риски (ротация, GC, обрыв записи при
рестарте). Историю между перезагрузками может сохранить только внешний
syslog-приёмник.

## Как работает

1. `um_log_init()` перехватывает вывод ESP-IDF через `esp_log_set_vprintf()`.
   Оригинальный `vprintf` вызывается дальше — UART-лог остаётся прежним.
2. Отфильтрованная строка попадает в RAM-кольцо
   (`UM_CFG_LOG_RAM_SLOTS`, по умолчанию 64 записи по
   `UM_CFG_LOG_LINE_MAX` = 96 байт, ~6,5 КБ BSS). Старые записи
   перезаписываются.
3. `/api/log` отдаёт кольцо (с фильтром по уровню и лимитом строк).
4. При включённом `UM_CFG_LOG_SYSLOG` отдельная задача раз в
   `UM_CFG_LOG_SYSLOG_FLUSH_MS` (5 с) забирает новые строки уровня не ниже
   `UM_CFG_LOG_SYSLOG_MIN_LEVEL` (W) и отправляет их батчем (до
   `UM_CFG_LOG_SYSLOG_BATCH`, 8 строк) через `um_sockets_send_syslog("log", ...)`.
   Доставку и HMAC-подпись делает `um_sockets` (mDNS-дискавери, web-токен).

Формат строки — тот же, что в UART:

```
I (123) boot: Event log ready: 64 slots, syslog=0
E (1240) wifi: STA disconnected
```

Таймстамп в скобках — миллисекунды с момента загрузки (uptime).

## Что не попадает в журнал

- теги из `UM_CFG_LOG_IGNORE_TAGS` (по умолчанию `um_webserver`, `httpd`,
  `rest` и `STACK`);
- уровни ниже `UM_CFG_LOG_MIN_LEVEL` (по умолчанию INFO, D/V отсекаются);
- теги/уровни из `UM_CFG_LOG_TAG_LEVELS` — точечные оверрайды, например
  `"SPIFFS:1 httpd:1 esp_wifi:2"`; суффикс `*` матчит префикс тега.
  Уровень — максимум, который ещё пишется: 1=E, 2=W, 3=I, 4=D, 0=drop;
- `ESP_ERROR_CHECK`, `assert()`, panic, TWDT — они пишут в UART через
  `esp_rom_printf`, мимо перехватчика.

## Дедупликация

Одинаковые подряд идущие строки в окне `UM_CFG_LOG_DEDUP_MS` (30 с)
сворачиваются в одну запись `! (repeated N times)`. Это важно и для RAM:
кольцо не забивается одинаковым шумом.

## Syslog-мост

- Опция `UM_CFG_LOG_SYSLOG` (по умолчанию **n**), минимальный уровень
  `UM_CFG_LOG_SYSLOG_MIN_LEVEL` (W), период и размер батча.
- Отправка идёт из отдельной задачи, не из `vprintf`-хука, поэтому не
  блокирует вызывающие задачи.
- Вокруг отправки выставляется `s_in_sink`: сообщения самого транспорта
  (например, «low heap») не попадают в кольцо и не вызывают рекурсию.
- При низком heap `um_sockets_send_syslog()` сам пропускает пакет.
- Если сеть/syslog ещё не инициализированы, строки теряются (батч
  продвигается вперёд), чтобы не копить бесконечный backlog.
- Для проверки: `python components/um_sockets/tools/syslog_hmac_receiver.py`.

## REST

```
GET    /api/log?lines=50&level=I
DELETE /api/log
```

`level` — `E`, `W` или `I`. Поля `write_errors` и `flushes` оставлены для
совместимости и всегда 0.

```json
{
  "count": 2,
  "total": 137,
  "dropped": 0,
  "write_errors": 0,
  "flushes": 0,
  "lines": [
    {
      "level": "E",
      "ts_ms": 1240,
      "tag": "wifi",
      "msg": "STA disconnected"
    }
  ]
}
```

## Надёжность

- Producer не делает file I/O, `malloc` и не вызывает `ESP_LOGx` — только
  `vsnprintf` в стековый буфер и короткий critical section.
- Журнал не участвует в shutdown/restart: писать на диск нечего.
- При перезагрузке история теряется. Это осознанная плата за отсутствие
  записи в SPIFFS; для post-mortem используйте syslog-приёмник.

## Инициализация

```c
um_storage_init("/spiffs", NULL, 8, false); /* для конфигов, не для лога */
um_log_init();
ESP_LOGI("boot", "Firmware %s, reset=%d", CONFIG_UMNI_FW_VERSION, esp_reset_reason());
```
