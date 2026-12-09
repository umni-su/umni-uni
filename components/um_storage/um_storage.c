// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

/**
 * @file um_storage.c
 * @brief SPIFFS storage with crash-safe replace protocol
 *
 * Запись конфигов идёт через трёхступенчатый протокол:
 *   path.tmp -> (fsync) -> path.new -> path.bak/path
 *
 * - `.tmp` — незавершённая запись, при старте удаляется;
 * - `.new` — полностью записанный и синхронизированный файл (маркер
 *   завершённости появляется только после fsync и rename);
 * - `.bak` — предыдущая версия основного файла, хранится постоянно.
 *
 * При старте `um_storage_recover_files()` доводит прерванные операции:
 * удаляет `.tmp`, поднимает `.new`/`.bak` вместо отсутствующего или пустого
 * основного файла. Это не даёт атомарности уровня ФС (SPIFFS её не даёт),
 * но ограничивает потерю одной последней записью на файл.
 */

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp_err.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_spiffs.h"
#include "esp_system.h"
#include "cJSON.h"

#include "um_storage.h"

static const char *TAG_STORAGE = "storage";

#define UM_STORAGE_PATH_MAX 64
#define UM_STORAGE_NAME_MAX 32
#define UM_STORAGE_RECOVER_MAX 32

static char s_base_path[32] = "/spiffs"; // same as in partitions.csv
static char s_partition_label[17] = {0};
static int s_max_files = 8;
static SemaphoreHandle_t s_lock = NULL;
static bool s_mounted = false;
static volatile bool s_shutting_down = false;

static const char *storage_partition_label(void)
{
    return s_partition_label[0] ? s_partition_label : NULL;
}

static esp_err_t make_side_path(const char *path, const char *suffix,
                                char *out, size_t out_size)
{
    int n = snprintf(out, out_size, "%s%s", path, suffix);
    if (n <= 0 || (size_t)n >= out_size)
    {
        return ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
}

static bool ends_with(const char *str, const char *suffix)
{
    size_t len = strlen(str);
    size_t suf = strlen(suffix);
    return (len > suf) && (strcmp(str + len - suf, suffix) == 0);
}

static bool json_is_valid(const char *json)
{
    if (json == NULL || json[0] == '\0')
    {
        return false;
    }
    cJSON *root = cJSON_Parse(json);
    if (root == NULL)
    {
        return false;
    }
    cJSON_Delete(root);
    return true;
}

static char *read_file_alloc(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size <= 0)
    {
        return NULL;
    }

    char *buffer = malloc((size_t)st.st_size + 1);
    if (buffer == NULL)
    {
        return NULL;
    }

    FILE *f = fopen(path, "r");
    if (f == NULL)
    {
        free(buffer);
        return NULL;
    }

    size_t rd = fread(buffer, 1, (size_t)st.st_size, f);
    fclose(f);
    buffer[rd] = '\0';
    return buffer;
}

static void log_storage_state(const char *context)
{
    size_t total = 0;
    size_t used = 0;
    esp_err_t info = esp_spiffs_info(storage_partition_label(), &total, &used);
    if (info == ESP_OK)
    {
        ESP_LOGI(TAG_STORAGE, "%s: used=%u total=%u, heap=%u",
                 context,
                 (unsigned)used,
                 (unsigned)total,
                 (unsigned)esp_get_free_heap_size());
    }
    else
    {
        ESP_LOGW(TAG_STORAGE, "%s: info failed (%s), heap=%u",
                 context,
                 esp_err_to_name(info),
                 (unsigned)esp_get_free_heap_size());
    }
}

/* Пустой раздел (всё 0xFF) — штатный первый запуск, его можно форматировать. */
static bool partition_is_blank(void)
{
    const esp_partition_t *part = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA,
        ESP_PARTITION_SUBTYPE_DATA_SPIFFS,
        storage_partition_label());
    if (part == NULL)
    {
        return false;
    }

    uint8_t head[64];
    if (esp_partition_read(part, 0, head, sizeof(head)) != ESP_OK)
    {
        return false;
    }

    for (size_t i = 0; i < sizeof(head); i++)
    {
        if (head[i] != 0xFF)
        {
            return false;
        }
    }
    return true;
}

/**
 * Проверка целостности после монтирования.
 *
 * Вызывается один раз при старте, до инициализации компонентов. На время
 * проверки внутренние сообщения SPIFFS (`DELETE PAGE` и т.п.) подавляются:
 * они полезны в консоли, но не в журнале и не в REST.
 */
static void run_boot_check(void)
{
    esp_log_level_t prev = esp_log_level_get("SPIFFS");
    esp_log_level_set("SPIFFS", ESP_LOG_NONE);

    esp_err_t err = esp_spiffs_check(storage_partition_label());

    esp_log_level_set("SPIFFS", prev);

    if (err != ESP_OK)
    {
        ESP_LOGW(TAG_STORAGE, "boot check failed: %s", esp_err_to_name(err));
    }
    else
    {
        ESP_LOGI(TAG_STORAGE, "boot check completed");
    }
}

/**
 * Доводит прерванные записи до консистентного состояния.
 *
 * Правила:
 *   .tmp — удалить (данные не дописаны);
 *   .new — если основной файл отсутствует/пуст, переименовать в основной,
 *          иначе удалить как устаревший;
 *   .bak — если основной файл отсутствует/пуст, восстановить из него.
 *
 * Имена сначала собираются в массив, потому что менять каталог во время
 * readdir() на SPIFFS небезопасно.
 */
static void recover_side_files(void)
{
    DIR *dir = opendir(s_base_path);
    if (dir == NULL)
    {
        return;
    }

    char names[UM_STORAGE_RECOVER_MAX][UM_STORAGE_NAME_MAX];
    size_t count = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL && count < UM_STORAGE_RECOVER_MAX)
    {
        if (ends_with(entry->d_name, ".tmp") ||
            ends_with(entry->d_name, ".new") ||
            ends_with(entry->d_name, ".bak"))
        {
            strlcpy(names[count], entry->d_name, UM_STORAGE_NAME_MAX);
            count++;
        }
    }
    closedir(dir);

    unsigned removed_tmp = 0;
    unsigned restored = 0;
    unsigned cleaned = 0;

    /* 1. Незавершённые .tmp — всегда мусор. */
    for (size_t i = 0; i < count; i++)
    {
        if (!ends_with(names[i], ".tmp"))
            continue;
        char side[UM_STORAGE_PATH_MAX];
        snprintf(side, sizeof(side), "%s/%s", s_base_path, names[i]);
        if (unlink(side) == 0)
            removed_tmp++;
    }

    /* 2. Завершённые .new: поднять, если основной файл пропал/пуст. */
    for (size_t i = 0; i < count; i++)
    {
        if (!ends_with(names[i], ".new"))
            continue;

        size_t base_len = strlen(names[i]) - 4;
        if (base_len == 0)
            continue;

        char base[UM_STORAGE_NAME_MAX];
        memcpy(base, names[i], base_len);
        base[base_len] = '\0';

        char main_path[UM_STORAGE_PATH_MAX];
        char side_path[UM_STORAGE_PATH_MAX];
        snprintf(main_path, sizeof(main_path), "%s/%s", s_base_path, base);
        snprintf(side_path, sizeof(side_path), "%s/%s", s_base_path, names[i]);

        struct stat st;
        bool main_ok = (stat(main_path, &st) == 0 && st.st_size > 0);
        if (main_ok)
        {
            if (unlink(side_path) == 0)
                cleaned++;
            continue;
        }

        if (rename(side_path, main_path) == 0)
            restored++;
        else
            ESP_LOGW(TAG_STORAGE, "recovery: rename %s failed (errno=%d)",
                     names[i], errno);
    }

    /* 3. .bak: восстановить, если основного файла нет/он пуст. */
    for (size_t i = 0; i < count; i++)
    {
        if (!ends_with(names[i], ".bak"))
            continue;

        size_t base_len = strlen(names[i]) - 4;
        if (base_len == 0)
            continue;

        char base[UM_STORAGE_NAME_MAX];
        memcpy(base, names[i], base_len);
        base[base_len] = '\0';

        char main_path[UM_STORAGE_PATH_MAX];
        char side_path[UM_STORAGE_PATH_MAX];
        snprintf(main_path, sizeof(main_path), "%s/%s", s_base_path, base);
        snprintf(side_path, sizeof(side_path), "%s/%s", s_base_path, names[i]);

        struct stat st;
        bool main_ok = (stat(main_path, &st) == 0 && st.st_size > 0);
        if (main_ok)
            continue; /* .bak остаётся как предыдущая версия */

        if (rename(side_path, main_path) == 0)
            restored++;
        else
            ESP_LOGW(TAG_STORAGE, "recovery: restore %s failed (errno=%d)",
                     names[i], errno);
    }

    if (removed_tmp || restored || cleaned)
    {
        ESP_LOGI(TAG_STORAGE,
                 "recovery: tmp removed=%u, restored=%u, stale cleaned=%u",
                 removed_tmp, restored, cleaned);
    }
}

/* ------------------------------------------------------------------ */
/* Запись                                                              */
/* ------------------------------------------------------------------ */

/**
 * Записать данные по протоколу tmp -> new -> bak/main.
 * Вызывать под s_lock.
 */
static esp_err_t write_file_locked(const char *file_path, const char *data)
{
    const size_t data_len = strlen(data);

    char tmp_path[UM_STORAGE_PATH_MAX];
    char new_path[UM_STORAGE_PATH_MAX];
    char bak_path[UM_STORAGE_PATH_MAX];
    if (make_side_path(file_path, ".tmp", tmp_path, sizeof(tmp_path)) != ESP_OK ||
        make_side_path(file_path, ".new", new_path, sizeof(new_path)) != ESP_OK ||
        make_side_path(file_path, ".bak", bak_path, sizeof(bak_path)) != ESP_OK)
    {
        return ESP_ERR_INVALID_SIZE;
    }

    /* 1. Черновик + fsync. */
    errno = 0;
    FILE *f = fopen(tmp_path, "wb");
    if (f == NULL)
    {
        ESP_LOGE(TAG_STORAGE, "open for write: %s (errno=%d: %s)",
                 tmp_path, errno, strerror(errno));
        return ESP_FAIL;
    }

    size_t written = fwrite(data, 1, data_len, f);
    bool ok = (written == data_len);
    if (fflush(f) != 0)
        ok = false;
    if (fsync(fileno(f)) != 0)
        ok = false;
    if (fclose(f) != 0)
        ok = false;

    if (!ok)
    {
        ESP_LOGE(TAG_STORAGE, "write %s failed: written=%u/%u errno=%d (%s)",
                 tmp_path, (unsigned)written, (unsigned)data_len,
                 errno, strerror(errno));
        unlink(tmp_path);
        return ESP_FAIL;
    }

    /* 2. Маркер завершённости: .new появляется только после fsync. */
    unlink(new_path);
    if (rename(tmp_path, new_path) != 0)
    {
        ESP_LOGE(TAG_STORAGE, "rename %s -> %s failed (errno=%d)",
                 tmp_path, new_path, errno);
        unlink(tmp_path);
        return ESP_FAIL;
    }

    /* 3. Предыдущую версию — в .bak, затем .new -> основной файл. */
    struct stat st;
    bool main_exists = (stat(file_path, &st) == 0);
    if (main_exists)
    {
        unlink(bak_path);
        if (rename(file_path, bak_path) != 0)
        {
            ESP_LOGE(TAG_STORAGE, "rename %s -> %s failed (errno=%d)",
                     file_path, bak_path, errno);
            unlink(new_path);
            return ESP_FAIL;
        }
    }

    if (rename(new_path, file_path) != 0)
    {
        ESP_LOGE(TAG_STORAGE, "rename %s -> %s failed (errno=%d)",
                 new_path, file_path, errno);
        if (main_exists)
        {
            /* Вернуть предыдущую версию на место. */
            rename(bak_path, file_path);
        }
        unlink(new_path);
        return ESP_FAIL;
    }

    ESP_LOGD(TAG_STORAGE, "wrote %s (%u bytes)", file_path, (unsigned)data_len);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* Публичный API                                                       */
/* ------------------------------------------------------------------ */

esp_err_t um_storage_init(
    const char *base_path,
    const char *partition_label,
    int max_files,
    bool format_if_mount_failed)
{
    ESP_LOGI(TAG_STORAGE, "Initializing SPIFFS");
    s_shutting_down = false;

    if (s_lock == NULL)
    {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL)
        {
            ESP_LOGE(TAG_STORAGE, "failed to create mutex");
            return ESP_ERR_NO_MEM;
        }
    }

    if (base_path != NULL)
    {
        strncpy(s_base_path, base_path, sizeof(s_base_path) - 1);
        s_base_path[sizeof(s_base_path) - 1] = '\0';
    }

    if (partition_label != NULL)
    {
        strncpy(s_partition_label, partition_label, sizeof(s_partition_label) - 1);
        s_partition_label[sizeof(s_partition_label) - 1] = '\0';
    }
    else
    {
        s_partition_label[0] = '\0';
    }
    if (max_files > 0)
    {
        s_max_files = max_files;
    }

    esp_vfs_spiffs_conf_t conf = {
        .base_path = s_base_path,
        .partition_label = partition_label,
        .max_files = max_files,
        .format_if_mount_failed = format_if_mount_failed,
    };

    esp_err_t ret = esp_vfs_spiffs_register(&conf);

    /* Пустой раздел — штатный первый запуск. Повреждённый не форматируем
     * здесь: решение принимает main по счётчику неудачных монтирований. */
    if (ret != ESP_OK && !format_if_mount_failed && partition_is_blank())
    {
        ESP_LOGW(TAG_STORAGE, "blank partition, formatting");
        if (esp_spiffs_format(partition_label) == ESP_OK)
        {
            ret = esp_vfs_spiffs_register(&conf);
        }
    }

    if (ret != ESP_OK)
    {
        s_mounted = false;
        if (ret == ESP_FAIL)
        {
            ESP_LOGE(TAG_STORAGE, "Failed to mount or format filesystem");
        }
        else if (ret == ESP_ERR_NOT_FOUND)
        {
            ESP_LOGE(TAG_STORAGE, "Failed to find SPIFFS partition at %s, label %s",
                     s_base_path, partition_label);
        }
        else
        {
            ESP_LOGE(TAG_STORAGE, "Failed to initialize SPIFFS (%s)",
                     esp_err_to_name(ret));
        }
        return ret;
    }

    s_mounted = true;
    run_boot_check();
    recover_side_files();
    log_storage_state("mounted");

    return ESP_OK;
}

esp_err_t um_storage_deinit(const char *partition_label)
{
    ESP_LOGI(TAG_STORAGE, "Unmounting SPIFFS");

    /* Сначала запрещаем новые записи, затем ждём завершения текущей
     * (мьютекс), и только потом снимаем ФС. Без этого esp_restart()
     * может оборвать запись в момент переименования/fsync. */
    s_shutting_down = true;

    if (s_lock != NULL)
    {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    esp_err_t ret = esp_vfs_spiffs_unregister(partition_label);
    s_mounted = false;
    if (s_lock != NULL)
    {
        xSemaphoreGive(s_lock);
    }

    if (ret != ESP_OK)
    {
        ESP_LOGE(TAG_STORAGE, "Failed to unmount SPIFFS (%s)", esp_err_to_name(ret));
    }
    return ret;
}

bool um_storage_is_mounted(void)
{
    return s_mounted;
}

esp_err_t um_storage_shutdown(uint32_t timeout_ms)
{
    ESP_LOGI(TAG_STORAGE, "Shutdown: unmount SPIFFS (timeout %u ms)",
             (unsigned)timeout_ms);

    /* Новые записи запрещаем сразу, затем ждём текущую. */
    s_shutting_down = true;

    if (s_lock == NULL)
    {
        return ESP_OK;
    }

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(timeout_ms)) != pdTRUE)
    {
        ESP_LOGW(TAG_STORAGE,
                 "shutdown: storage busy, unmount skipped (boot check will recover)");
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t ret = esp_vfs_spiffs_unregister(storage_partition_label());
    s_mounted = false;
    xSemaphoreGive(s_lock);

    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE)
    {
        ESP_LOGW(TAG_STORAGE, "shutdown: unmount failed (%s)",
                 esp_err_to_name(ret));
    }
    return ret;
}

void um_storage_lock(void)
{
    if (s_lock != NULL)
    {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
}

void um_storage_unlock(void)
{
    if (s_lock != NULL)
    {
        xSemaphoreGive(s_lock);
    }
}

bool um_storage_file_exists(const char *file_path)
{
    struct stat st;
    return (stat(file_path, &st) == 0);
}

esp_err_t um_storage_read_file(const char *file_path, char *buffer, size_t buffer_size)
{
    if (buffer == NULL || buffer_size == 0)
    {
        ESP_LOGE(TAG_STORAGE, "Invalid buffer");
        return ESP_FAIL;
    }

    FILE *f = fopen(file_path, "r");
    if (f == NULL)
    {
        ESP_LOGE(TAG_STORAGE, "Failed to open file for reading: %s", file_path);
        return ESP_FAIL;
    }

    size_t bytes_read = fread(buffer, 1, buffer_size - 1, f);
    buffer[bytes_read] = '\0'; // Null-terminate

    fclose(f);

    ESP_LOGD(TAG_STORAGE, "Read %u bytes from %s", (unsigned)bytes_read, file_path);
    return ESP_OK;
}

esp_err_t um_storage_write_file(const char *file_path, const char *data)
{
    if (data == NULL)
    {
        ESP_LOGE(TAG_STORAGE, "Invalid data");
        return ESP_FAIL;
    }
    if (!s_mounted || s_shutting_down)
    {
        ESP_LOGW(TAG_STORAGE, "write %s skipped: storage is not available", file_path);
        return ESP_ERR_INVALID_STATE;
    }

    if (s_lock != NULL)
    {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    if (!s_mounted || s_shutting_down)
    {
        if (s_lock != NULL)
        {
            xSemaphoreGive(s_lock);
        }
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = write_file_locked(file_path, data);
    if (s_lock != NULL)
    {
        xSemaphoreGive(s_lock);
    }
    return err;
}

esp_err_t um_storage_append_file(const char *file_path, const char *data)
{
    if (data == NULL)
    {
        ESP_LOGE(TAG_STORAGE, "Invalid data");
        return ESP_FAIL;
    }
    if (!s_mounted || s_shutting_down)
    {
        return ESP_ERR_INVALID_STATE;
    }

    if (s_lock != NULL)
    {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }

    FILE *f = fopen(file_path, "a");
    if (f == NULL)
    {
        ESP_LOGE(TAG_STORAGE, "Failed to open file for appending: %s", file_path);
        if (s_lock != NULL)
        {
            xSemaphoreGive(s_lock);
        }
        return ESP_FAIL;
    }

    int bytes_written = fprintf(f, "%s", data);
    fclose(f);

    if (s_lock != NULL)
    {
        xSemaphoreGive(s_lock);
    }

    ESP_LOGD(TAG_STORAGE, "Appended %d bytes to %s", bytes_written, file_path);
    return ESP_OK;
}

esp_err_t um_storage_delete_file(const char *file_path)
{
    if (!s_mounted || s_shutting_down)
    {
        return ESP_ERR_INVALID_STATE;
    }

    if (s_lock != NULL)
    {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }

    char side_path[UM_STORAGE_PATH_MAX];
    if (make_side_path(file_path, ".tmp", side_path, sizeof(side_path)) == ESP_OK)
        unlink(side_path);
    if (make_side_path(file_path, ".new", side_path, sizeof(side_path)) == ESP_OK)
        unlink(side_path);
    if (make_side_path(file_path, ".bak", side_path, sizeof(side_path)) == ESP_OK)
        unlink(side_path);

    int rc = unlink(file_path);
    if (s_lock != NULL)
    {
        xSemaphoreGive(s_lock);
    }

    if (rc != 0 && errno != ENOENT)
    {
        ESP_LOGE(TAG_STORAGE, "Failed to delete file: %s (errno=%d)",
                 file_path, errno);
        return ESP_FAIL;
    }

    ESP_LOGD(TAG_STORAGE, "Deleted file: %s", file_path);
    return ESP_OK;
}

size_t um_storage_get_file_size(const char *file_path)
{
    struct stat st;
    if (stat(file_path, &st) == 0)
    {
        return st.st_size;
    }
    return 0;
}

esp_err_t um_storage_get_info(const char *partition_label, size_t *total, size_t *used)
{
    if (total == NULL || used == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_mounted)
    {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t ret = esp_spiffs_info(partition_label, total, used);
    if (ret != ESP_OK)
    {
        ESP_LOGE(TAG_STORAGE, "Failed to get storage info");
    }

    return ret;
}

const char *um_storage_get_base_path(void)
{
    return s_base_path;
}

esp_err_t um_storage_list_files(const char *path)
{
    DIR *dir = opendir(path);
    if (dir == NULL)
    {
        ESP_LOGE(TAG_STORAGE, "Failed to open directory: %s", path);
        return ESP_FAIL;
    }

    struct dirent *entry;
    ESP_LOGI(TAG_STORAGE, "Files in %s:", path);

    while ((entry = readdir(dir)) != NULL)
    {
        if (entry->d_type == DT_REG)
        {
            ESP_LOGI(TAG_STORAGE, "  FILE: %s", entry->d_name);
        }
        else if (entry->d_type == DT_DIR)
        {
            ESP_LOGI(TAG_STORAGE, "  DIR: %s", entry->d_name);
        }
    }

    closedir(dir);
    return ESP_OK;
}

char *um_storage_read_json_string(const char *file_path)
{
    char *main_json = read_file_alloc(file_path);
    if (main_json != NULL && json_is_valid(main_json))
    {
        return main_json;
    }

    char bak_path[UM_STORAGE_PATH_MAX];
    char *bak_json = NULL;
    if (make_side_path(file_path, ".bak", bak_path, sizeof(bak_path)) == ESP_OK)
    {
        bak_json = read_file_alloc(bak_path);
    }

    if (bak_json != NULL && json_is_valid(bak_json))
    {
        if (main_json != NULL)
        {
            ESP_LOGW(TAG_STORAGE, "%s is invalid, using .bak", file_path);
            free(main_json);
        }
        return bak_json;
    }

    free(bak_json);

    /* Если валидного .bak нет, возвращаем основной файл как есть:
     * вызывающий компонент сам залогирует и проигнорирует его. */
    return main_json;
}

esp_err_t um_storage_write_json(const char *file_path, const char *json_data)
{
    return um_storage_write_file(file_path, json_data);
}

esp_err_t um_storage_format(const char *partition_label)
{
    ESP_LOGW(TAG_STORAGE, "Formatting SPIFFS partition");

    if (s_lock != NULL)
    {
        xSemaphoreTake(s_lock, portMAX_DELAY);
    }
    esp_err_t ret = esp_spiffs_format(partition_label);
    s_mounted = esp_spiffs_mounted(partition_label);

    /* В degraded mode раздел был не смонтирован: esp_spiffs_format()
     * освобождает временный mount, поэтому монтируем заново. */
    if (ret == ESP_OK && !s_mounted)
    {
        esp_vfs_spiffs_conf_t conf = {
            .base_path = s_base_path,
            .partition_label = storage_partition_label(),
            .max_files = s_max_files,
            .format_if_mount_failed = false,
        };
        if (esp_vfs_spiffs_register(&conf) == ESP_OK)
        {
            s_mounted = true;
        }
    }

    if (s_lock != NULL)
    {
        xSemaphoreGive(s_lock);
    }

    if (ret != ESP_OK)
    {
        ESP_LOGE(TAG_STORAGE, "Failed to format SPIFFS (%s)", esp_err_to_name(ret));
    }
    else
    {
        ESP_LOGI(TAG_STORAGE, "SPIFFS formatted successfully");
    }

    return ret;
}
