# um_storage

Тонкая обёртка над SPIFFS: монтирование раздела `storage`, запись/чтение
JSON-конфигов, информация о разделе и восстановление после сбоев.

Компонент собирается всегда, отдельного `UM_FEATURE_*` нет.

## Инициализация

```c
esp_err_t err = um_storage_init("/spiffs", NULL, 8, false);
if (err != ESP_OK) {
    /* degraded mode: конфиги недоступны, устройство работает на дефолтах */
}
```

- `format_if_mount_failed = false` — **не форматировать повреждённый раздел
  молча**. Пустой раздел (всё `0xFF`) форматируется автоматически как первый
  запуск. Политику автоформата после N неудачных монтирований реализует
  `main.c` (`CONFIG_UM_CFG_FS_AUTO_FORMAT_AFTER`).
- После монтирования один раз выполняется `esp_spiffs_check()` (boot check).
  Внутренние сообщения SPIFFS на это время подавляются. В рабочем режиме
  `check` больше не вызывается — это было источником каскада `DELETE PAGE`
  и блокировок HTTP-задач.

## Протокол записи

`um_storage_write_file()` / `um_storage_write_json()` пишут через три шага:

```
path.tmp  -> fsync -> path.new -> path.bak (старая версия) -> path
```

- `.tmp` — черновик; при старте удаляется;
- `.new` — маркер завершённой записи (появляется только после `fsync`);
- `.bak` — предыдущая версия, хранится постоянно.

При старте `um_storage_recover_files()`:

| Состояние | Действие |
| --- | --- |
| есть `.tmp` | удалить (запись не завершена) |
| `.new` есть, основной файл отсутствует/пуст | переименовать `.new` → основной |
| `.new` есть, основной файл валиден | удалить `.new` как устаревший |
| `.bak` есть, основной файл отсутствует/пуст | восстановить из `.bak` |
| `.bak` есть, основной файл валиден | оставить как предыдущую версию |

`um_storage_read_json_string()` сначала читает основной файл, затем `.bak`,
и возвращает первый **валидный JSON**. Это даёт прозрачный fallback для всех
компонентов без изменения их кода.

Ограничения: SPIFFS не даёт атомарности уровня ФС, поэтому потеря ограничена
одной последней записью на файл (а не всем файлом). При полной потере
монтируемости раздела нужен внешний бэкап (`um_backup`).

## Мьютекс

- Все записи/переименования сериализуются внутренним мьютексом.
- `um_storage_lock()` / `um_storage_unlock()` — для внешних писателей
  (например, `um_log`), которые пишут файлы напрямую. Не оборачивайте ими
  `um_storage_write_*` — будет deadlock.

## API

```c
um_storage_init("/spiffs", NULL, 8, false);
um_storage_is_mounted();

um_storage_write_json("/spiffs/consts.json", json);
char *json = um_storage_read_json_string("/spiffs/consts.json");

um_storage_file_exists("/spiffs/trust.json");
size_t total, used;
um_storage_get_info(NULL, &total, &used);
um_storage_list_files("/spiffs");

um_storage_format(NULL);      /* явный формат, в т.ч. в degraded mode */
um_storage_deinit(NULL);
um_storage_shutdown();        /* перед esp_restart(): запрет записей + unmount */
```

## Поведение при ошибках

- `um_storage_write_*` при несмонтированной ФС возвращает
  `ESP_ERR_INVALID_STATE`; вызывающие компоненты логируют ошибку и работают
  с состоянием в RAM.
- Ошибка записи не запускает `check`/GC на живой ФС. Восстановление —
  при следующей загрузке (boot check + `.new`/`.bak`).
- `um_storage_get_info()` при несмонтированной ФС возвращает
  `ESP_ERR_INVALID_STATE`; `/api/systeminfo` показывает `storage.mounted=false`.

## Диагностика

- `storage: mounted: used=... total=...` — состояние после монтирования.
- `storage: boot check completed` — проверка прошла.
- `storage: recovery: tmp removed=N, restored=N, stale cleaned=N` — были
  прерванные записи.
- `storage: <path> is invalid, using .bak` — основной JSON битый, подхвачена
  предыдущая версия.
