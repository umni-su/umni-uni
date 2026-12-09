// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

/**
 * @file um_storage.c
 * @brief Simple SPIFFS storage component implementation
 * @version 1.0.0
 */

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <sys/unistd.h>
#include <sys/stat.h>
#include <dirent.h>
#include "esp_err.h"
#include "esp_log.h"
#include "esp_spiffs.h"
#include "esp_system.h"
#include "um_storage.h"

static const char *TAG_STORAGE = "storage";

static char s_base_path[32] = "/spiffs"; // same as in partitions.csv
static char s_partition_label[17] = {0};

static const char *storage_partition_label(void)
{
    return s_partition_label[0] ? s_partition_label : NULL;
}

static void log_storage_state(const char *context)
{
    size_t total = 0;
    size_t used = 0;
    esp_err_t info = esp_spiffs_info(storage_partition_label(), &total, &used);
    if (info == ESP_OK)
    {
        ESP_LOGE(TAG_STORAGE, "%s: SPIFFS used=%u total=%u, heap=%u",
                 context,
                 (unsigned)used,
                 (unsigned)total,
                 (unsigned)esp_get_free_heap_size());
    }
    else
    {
        ESP_LOGE(TAG_STORAGE, "%s: SPIFFS info failed (%s), heap=%u",
                 context,
                 esp_err_to_name(info),
                 (unsigned)esp_get_free_heap_size());
    }
}

/**
 * @brief Попытаться восстановить внутреннее состояние SPIFFS.
 *
 * EIO от fopen/записи в SPIFFS — это, как правило, не «убитый» флеш,
 * а неконсистентное состояние файловой системы в RAM (GC, unfinished
 * запись, нехватка file descriptors). esp_spiffs_check() чинит такие
 * состояния без перезагрузки.
 */
static esp_err_t recover_spiffs(const char *context)
{
    log_storage_state(context);

    ESP_LOGW(TAG_STORAGE, "%s: running SPIFFS_check", context);
    esp_err_t err = esp_spiffs_check(storage_partition_label());
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG_STORAGE, "%s: SPIFFS_check failed: %s",
                 context, esp_err_to_name(err));
        return err;
    }

    err = esp_spiffs_gc(storage_partition_label(), 8192);
    if (err != ESP_OK && err != ESP_ERR_NOT_FINISHED)
    {
        ESP_LOGW(TAG_STORAGE, "%s: SPIFFS_gc failed: %s",
                 context, esp_err_to_name(err));
    }

    ESP_LOGW(TAG_STORAGE, "%s: SPIFFS recovery completed", context);
    return ESP_OK;
}

esp_err_t um_storage_init(
    const char* base_path, 
    const char* partition_label,
    int max_files, 
    bool format_if_mount_failed)
{
    ESP_LOGI(TAG_STORAGE, "Initializing SPIFFS");
    
    if (base_path != NULL) {
        strncpy(s_base_path, base_path, sizeof(s_base_path) - 1);
        s_base_path[sizeof(s_base_path) - 1] = '\0';
    }

    if (partition_label != NULL) {
        strncpy(s_partition_label, partition_label, sizeof(s_partition_label) - 1);
        s_partition_label[sizeof(s_partition_label) - 1] = '\0';
    } else {
        s_partition_label[0] = '\0';
    }
    
    esp_vfs_spiffs_conf_t conf = {
        .base_path = s_base_path,
        .partition_label = partition_label,
        .max_files = max_files,
        .format_if_mount_failed = format_if_mount_failed
    };
    
    esp_err_t ret = esp_vfs_spiffs_register(&conf);
    
    if (ret != ESP_OK) {
        if (ret == ESP_FAIL) {
            ESP_LOGE(TAG_STORAGE, "Failed to mount or format filesystem");
        } else if (ret == ESP_ERR_NOT_FOUND) {
            ESP_LOGE(TAG_STORAGE, "Failed to find SPIFFS partition at %s, label %s", s_base_path,partition_label);
        } else {
            ESP_LOGE(TAG_STORAGE, "Failed to initialize SPIFFS (%s)", esp_err_to_name(ret));
        }
        return ret;
    }
    
    // Get storage info
    size_t total = 0, used = 0;
    ret = esp_spiffs_info(conf.partition_label, &total, &used);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG_STORAGE, "Failed to get SPIFFS partition information");
    } else {
        ESP_LOGI(TAG_STORAGE, "Partition size: total: %d, used: %d", total, used);
    }
    
    return ESP_OK;
}

esp_err_t um_storage_deinit(const char* partition_label)
{
    ESP_LOGI(TAG_STORAGE, "Unmounting SPIFFS");
    esp_err_t ret = esp_vfs_spiffs_unregister(partition_label);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG_STORAGE, "Failed to unmount SPIFFS (%s)", esp_err_to_name(ret));
    }
    return ret;
}

bool um_storage_file_exists(const char* file_path)
{
    struct stat st;
    return (stat(file_path, &st) == 0);
}

esp_err_t um_storage_read_file(const char* file_path, char* buffer, size_t buffer_size)
{
    if (buffer == NULL || buffer_size == 0) {
        ESP_LOGE(TAG_STORAGE, "Invalid buffer");
        return ESP_FAIL;
    }
    
    FILE* f = fopen(file_path, "r");
    if (f == NULL) {
        ESP_LOGE(TAG_STORAGE, "Failed to open file for reading: %s", file_path);
        return ESP_FAIL;
    }
    
    size_t bytes_read = fread(buffer, 1, buffer_size - 1, f);
    buffer[bytes_read] = '\0'; // Null-terminate
    
    fclose(f);
    
    ESP_LOGD(TAG_STORAGE, "Read %d bytes from %s", bytes_read, file_path);
    return ESP_OK;
}

esp_err_t um_storage_write_file(const char* file_path, const char* data)
{
    if (data == NULL) {
        ESP_LOGE(TAG_STORAGE, "Invalid data");
        return ESP_FAIL;
    }

    const size_t data_len = strlen(data);

    /* Две попытки: вторая — после попытки вылечить внутреннее состояние SPIFFS. */
    for (int attempt = 0; attempt < 2; attempt++) {
        errno = 0;
        FILE* f = fopen(file_path, "w");
        if (f == NULL) {
            ESP_LOGE(TAG_STORAGE, "Failed to open file for writing: %s (errno=%d: %s)",
                     file_path, errno, strerror(errno));
            if (attempt == 0 && recover_spiffs("open for write") == ESP_OK) {
                continue;
            }
            return ESP_FAIL;
        }

        size_t written = fwrite(data, 1, data_len, f);
        int flush_err = 0;
        int sync_err = 0;
        int close_err = 0;
        bool ok = (written == data_len);

        flush_err = fflush(f);
        if (flush_err != 0) {
            ok = false;
        }

        sync_err = fsync(fileno(f));
        if (sync_err != 0) {
            ok = false;
        }

        close_err = fclose(f);
        if (close_err != 0) {
            ok = false;
        }

        if (ok) {
            ESP_LOGD(TAG_STORAGE, "Wrote %u bytes to %s", (unsigned)written, file_path);
            return ESP_OK;
        }

        ESP_LOGE(TAG_STORAGE,
                 "Failed to write %s: written=%u/%u fflush=%d fsync=%d fclose=%d errno=%d (%s)",
                 file_path, (unsigned)written, (unsigned)data_len,
                 flush_err, sync_err, close_err, errno, strerror(errno));

        if (attempt == 0 && recover_spiffs("write") == ESP_OK) {
            continue;
        }
        return ESP_FAIL;
    }

    return ESP_FAIL;
}

esp_err_t um_storage_append_file(const char* file_path, const char* data)
{
    if (data == NULL) {
        ESP_LOGE(TAG_STORAGE, "Invalid data");
        return ESP_FAIL;
    }
    
    FILE* f = fopen(file_path, "a");
    if (f == NULL) {
        ESP_LOGE(TAG_STORAGE, "Failed to open file for appending: %s", file_path);
        return ESP_FAIL;
    }
    
    size_t bytes_written = fprintf(f, "%s", data);
    fclose(f);
    
    ESP_LOGD(TAG_STORAGE, "Appended %d bytes to %s", bytes_written, file_path);
    return ESP_OK;
}

esp_err_t um_storage_delete_file(const char* file_path)
{
    if (unlink(file_path) != 0) {
        ESP_LOGE(TAG_STORAGE, "Failed to delete file: %s", file_path);
        return ESP_FAIL;
    }
    
    ESP_LOGD(TAG_STORAGE, "Deleted file: %s", file_path);
    return ESP_OK;
}

size_t um_storage_get_file_size(const char* file_path)
{
    struct stat st;
    if (stat(file_path, &st) == 0) {
        return st.st_size;
    }
    return 0;
}

esp_err_t um_storage_get_info(const char* partition_label, size_t* total, size_t* used)
{
    if (total == NULL || used == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    
    esp_err_t ret = esp_spiffs_info(partition_label, total, used);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG_STORAGE, "Failed to get storage info");
    }
    
    return ret;
}

const char* um_storage_get_base_path(void)
{
    return s_base_path;
}

esp_err_t um_storage_list_files(const char* path)
{
    DIR* dir = opendir(path);
    if (dir == NULL) {
        ESP_LOGE(TAG_STORAGE, "Failed to open directory: %s", path);
        return ESP_FAIL;
    }
    
    struct dirent* entry;
    ESP_LOGI(TAG_STORAGE, "Files in %s:", path);
    
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_type == DT_REG) {
            ESP_LOGI(TAG_STORAGE, "  FILE: %s", entry->d_name);
        } else if (entry->d_type == DT_DIR) {
            ESP_LOGI(TAG_STORAGE, "  DIR: %s", entry->d_name);
        }
    }
    
    closedir(dir);
    return ESP_OK;
}

char* um_storage_read_json_string(const char* file_path)
{
    size_t file_size = um_storage_get_file_size(file_path);
    if (file_size == 0) return NULL;
    
    char* buffer = malloc(file_size + 1);
    if (!buffer) return NULL;
    
    FILE* f = fopen(file_path, "r");
    if (!f) {
        free(buffer);
        return NULL;
    }
    
    size_t read = fread(buffer, 1, file_size, f);
    fclose(f);
    
    buffer[read] = '\0';
    return buffer;
}

esp_err_t um_storage_write_json(const char* file_path, const char* json_data)
{
    return um_storage_write_file(file_path, json_data);
}

esp_err_t um_storage_format(const char* partition_label)
{
    ESP_LOGW(TAG_STORAGE, "Formatting SPIFFS partition");
    esp_err_t ret = esp_spiffs_format(partition_label);
    
    if (ret != ESP_OK) {
        ESP_LOGE(TAG_STORAGE, "Failed to format SPIFFS (%s)", esp_err_to_name(ret));
    } else {
        ESP_LOGI(TAG_STORAGE, "SPIFFS formatted successfully");
    }
    
    return ret;
}