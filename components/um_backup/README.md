# um_backup

Резервное копирование и восстановление файлов раздела `/spiffs` по REST.
Компонент закрывает практическую задачу: выгрузить JSON-конфиги перед
перепрошивкой/форматированием и залить их обратно, не трогая NVS.

Компонент собирается **всегда**, отдельного `UM_FEATURE_*` нет. Если
`UM_FEATURE_WEBSERVER=n`, `um_backup_init()` ничего не делает.

## Зависимости

- `um_webserver` — raw-регистрация endpoint'ов и авторизация;
- `um_storage` — точка монтирования и информация о разделе.

## Инициализация

```c
#include "um_backup.h"

/* после старта веб-сервера; при каждом (пере)запуске сервера */
um_webserver_start();
um_backup_init();
```

`um_webserver_stop()` освобождает контексты хендлеров, поэтому после
повторного `um_webserver_start()` нужно снова вызвать `um_backup_init()`.

## REST API

| Метод | URI | Назначение |
| --- | --- | --- |
| `GET` | `/api/storage/list` | список файлов в корне `/spiffs` + занятое место |
| `GET` | `/api/storage/file?name=<file>` | скачать файл (сырые байты) |
| `PUT` | `/api/storage/file?name=<file>` | загрузить/заменить файл |
| `POST` | `/api/storage/format?confirm=FORMAT` | отформатировать раздел |

### Авторизация

Только локальный администратор:

- `Authorization: Bearer <token>`;
- либо `?token=<token>` (как у остальных `/api/*`);
- либо режим конфигурации (перемычка в `um_dio`), если он включён в прошивке.

Peer-устройства (`X-UMNI-Device` + HMAC) к `/api/storage/*` **не допускаются**:
используется raw-обёртка `um_webserver`, которая проверяет только
`check_auth()`. Содержимое файлов в лог не пишется.

> Если web-токен в NVS не задан, `check_auth()` в `um_webserver` разрешает
> доступ без токена — это общее поведение прошивки, не особенность
> `um_backup`. Для устройств в сети токен должен быть задан.

### `GET /api/storage/list`

```json
{
  "success": true,
  "data": {
    "mount": "/spiffs",
    "count": 3,
    "files": [
      { "name": "consts.json", "size": 412 },
      { "name": "automations.json", "size": 954 },
      { "name": "trust.json", "size": 371 }
    ],
    "upload_max": 32768,
    "total": 165911,
    "used": 16315
  }
}
```

В список попадают только обычные файлы с допустимыми именами
(`[A-Za-z0-9._-]`, до 31 символа). Скрытые имена, `*.tmp` и невалидные имена
пропускаются.

### `GET /api/storage/file?name=<file>`

Отдаёт содержимое файла как `application/octet-stream` с
`Content-Disposition: attachment`. Передача идёт чанками по 512 байт
(буфер в 512 байт на стеке, без чтения файла целиком в RAM).

```bash
curl -s -H "Authorization: Bearer $TOKEN" \
     -OJ "http://192.168.88.179/api/storage/file?name=consts.json"
```

Ошибки: `400` — неверное имя, `404` — файла нет, `503` — занято.

### `PUT /api/storage/file?name=<file>`

Тело запроса — сырые байты файла. Ограничения:

- максимум `32768` байт на файл (конфиги занимают единицы килобайт);
- запись идёт во временный `<name>.tmp`, затем `fsync` и переименование;
- на LittleFS переименование атомарно; на SPIFFS target сначала удаляется
  (`rename` поверх существующего файла SPIFFS не поддерживает).

```bash
curl -s -X PUT -H "Authorization: Bearer $TOKEN" \
     --data-binary @consts.json \
     "http://192.168.88.179/api/storage/file?name=consts.json"
```

Ответ:

```json
{
  "success": true,
  "data": { "name": "consts.json", "size": 412, "need_reboot": true }
}
```

**После восстановления конфигов нужна перезагрузка:** запущенные компоненты
(`um_consts`, `um_trust`, `um_cron`, `um_automations`, `um_dio`, `um_ntc`,
`um_adc`, `um_onewire`, `um_rf433`, `um_opencollectors`) держат состояние в
RAM и читают файлы только при инициализации (`trust.json` — при `um_trust_init`,
`consts.json` — при `um_consts_init` и т.д.). Перезагрузить можно
`GET /api/reboot` (с токеном) или кнопкой/питанием.

Не меняйте настройки с устройства во время выгрузки/загрузки: параллельная
запись компонента (например, `um_log` или сохранение констант) может попасть
между чтением и записью.

### `POST /api/storage/format?confirm=FORMAT`

Форматирование раздела с конфигами. Требует явного подтверждения — query
`confirm=FORMAT` или заголовок `X-UMNI-Confirm: FORMAT`. Без подтверждения
возвращает `400`.

```bash
curl -s -X POST -H "Authorization: Bearer $TOKEN" \
     "http://192.168.88.179/api/storage/format?confirm=FORMAT"
```

Ответ содержит `"need_reboot": true`. Форматирование удаляет **все** файлы
раздела (`consts.json`, `automations.json`, `cron.json`, `dio.json`,
`adc.json`, `ntc.json`, `onewire.json`, `rf433.json`, `opencollectors.json`,
`trust.json`, журнал `umlog.*`). NVS (Wi-Fi, логин/пароль администратора,
web-токен, настройки OpenTherm) не затрагивается.

Форматирование выполняется на живой ФС (как `esp_spiffs_format`): открытые в
этот момент файлы других компонентов станут невалидны. Делайте это осознанно
и перезагружайтесь сразу после.

## Сценарий бэкапа и восстановления

```bash
TOKEN=...   # web-токен устройства
HOST=http://192.168.88.179
OUT=backup-$(date +%Y%m%d)

mkdir -p "$OUT"
# 1. Список файлов
curl -s -H "Authorization: Bearer $TOKEN" "$HOST/api/storage/list" | tee "$OUT/list.json"

# 2. Выгрузка каждого файла из списка (пример для известных имён)
for f in consts.json automations.json cron.json dio.json adc.json ntc.json \
         onewire.json rf433.json opencollectors.json trust.json; do
  curl -s -H "Authorization: Bearer $TOKEN" \
       -o "$OUT/$f" "$HOST/api/storage/file?name=$f"
done

# 3. Восстановление после прошивки/формата
for f in "$OUT"/*.json; do
  name=$(basename "$f")
  [ "$name" = "list.json" ] && continue
  curl -s -X PUT -H "Authorization: Bearer $TOKEN" \
       --data-binary @"$f" "$HOST/api/storage/file?name=$name"
done

# 4. Перезагрузка
curl -s -H "Authorization: Bearer $TOKEN" "$HOST/api/reboot"
```

## Особенности и ограничения

- **Плоская структура.** SPIFFS (а также текущая схема LittleFS) хранит файлы
  в корне раздела; подкаталоги не поддерживаются. Имена с `/` отклоняются.
- **Только админ.** Endpoint'ы не участвуют в peer-правах `um_trust`; доступ
  извне — только с Bearer-токеном.
- **Не логируем содержимое.** В журнал попадают только имя файла, размер и
  результат операции.
- **`trust.json` содержит секреты.** Это единственная копия PSK локальных
  пар; скачивайте бэкап только по доверенному каналу (HTTPS на устройстве
  нет, поэтому используйте локальную сеть/VPN).
- **`umlog.0` / `umlog.1`** тоже доступны для скачивания/загрузки; для
  конфиг-бэкапа они не нужны.
- **NVS не выгружается.** Wi-Fi/пароли/web-токен восстанавливаются вручную
  через `/api/configuration`.
- **Полный бэкап «как есть»** (NVS + раздел + otadata) делается не по REST, а
  `esptool.py read_flash`; это единственный способ сохранить пароли и сырую ФС.

## Ограничения реализации

- Загруженный файл не проверяется на валидность JSON: это ответственность
  клиента. Битый JSON компонент проигнорирует при следующем старте
  (например, `um_consts` пишет `Invalid consts file, ignoring`).
- Параллельные выгрузка/загрузка/формат сериализуются мьютексом компонента;
  операции других компонентов (журнал, сохранение констант) не блокируются —
  см. предупреждение выше.
- Загрузка прерывается по таймауту сокета (`recv_wait_timeout` = 5 с), после
  чего временный `.tmp` удаляется.
