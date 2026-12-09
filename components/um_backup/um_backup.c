// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

/**
 * @file um_backup.c
 * @brief Резервное копирование и восстановление файлов /spiffs по REST
 *
 * Все операции доступны только локальному администратору: raw-обёртка
 * в `um_webserver` проверяет Bearer-токен и не пропускает peer-HMAC.
 * Содержимое файлов не логируется — только имя, размер и результат.
 */

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp_err.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "cJSON.h"

#include "base_config.h"
#include "um_storage.h"
#include "um_webserver.h"
#include "um_backup.h"

#if UM_FEATURE_ENABLED(WEBSERVER)

static const char *TAG = "um_backup";

#define UM_BACKUP_NAME_MAX 31         /* SPIFFS_OBJ_NAME_LEN - 1 */
#define UM_BACKUP_PATH_MAX 64         /* "/spiffs/" + name + ".tmp" */
#define UM_BACKUP_UPLOAD_MAX (32 * 1024)
#define UM_BACKUP_CHUNK 512
#define UM_BACKUP_RECV_RETRIES 5
#define UM_BACKUP_LOCK_TIMEOUT_MS 5000

static SemaphoreHandle_t s_lock = NULL;

/* ------------------------------------------------------------------ */
/* Утилиты                                                             */
/* ------------------------------------------------------------------ */

static bool name_is_valid(const char *name)
{
    if (name == NULL || name[0] == '\0')
        return false;

    size_t len = strlen(name);
    if (len > UM_BACKUP_NAME_MAX)
        return false;

    /* Скрытые и временные имена не трогаем: "." / ".." / ".foo" / "x.tmp" */
    if (name[0] == '.')
        return false;
    if (len > 4 && strcmp(name + len - 4, ".tmp") == 0)
        return false;

    for (size_t i = 0; i < len; i++)
    {
        char c = name[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'))
            return false;
    }
    return true;
}

static bool name_has_suffix(const char *name, const char *suffix)
{
    size_t len = strlen(name);
    size_t suf = strlen(suffix);
    return (len > suf) && (strcmp(name + len - suf, suffix) == 0);
}

static bool query_flag(httpd_req_t *req, const char *key)
{
    size_t query_len = httpd_req_get_url_query_len(req);
    if (query_len == 0)
        return false;

    char *query = malloc(query_len + 1);
    if (query == NULL)
        return false;

    bool found = false;
    if (httpd_req_get_url_query_str(req, query, query_len + 1) == ESP_OK)
    {
        char value[8] = {0};
        if (httpd_query_key_value(query, key, value, sizeof(value)) == ESP_OK)
        {
            found = (strcmp(value, "1") == 0 || strcasecmp(value, "true") == 0);
        }
    }

    free(query);
    return found;
}

static esp_err_t build_path(const char *name, char *out, size_t out_size)
{
    int n = snprintf(out, out_size, "%s/%s", um_storage_get_base_path(), name);
    if (n <= 0 || (size_t)n >= out_size)
        return ESP_ERR_INVALID_SIZE;
    return ESP_OK;
}

static esp_err_t read_query_name(httpd_req_t *req, char *name, size_t name_size)
{
    size_t query_len = httpd_req_get_url_query_len(req);
    if (query_len == 0)
        return ESP_ERR_INVALID_ARG;

    char *query = malloc(query_len + 1);
    if (query == NULL)
        return ESP_ERR_NO_MEM;

    esp_err_t err = httpd_req_get_url_query_str(req, query, query_len + 1);
    if (err == ESP_OK &&
        httpd_query_key_value(query, "name", name, name_size) != ESP_OK)
    {
        err = ESP_ERR_INVALID_ARG;
    }

    free(query);
    return err;
}

static const char *status_text(int code)
{
    switch (code)
    {
    case 400:
        return "400 Bad Request";
    case 404:
        return "404 Not Found";
    case 409:
        return "409 Conflict";
    case 413:
        return "413 Payload Too Large";
    case 503:
        return "503 Service Unavailable";
    default:
        return "500 Internal Server Error";
    }
}

static esp_err_t send_error(httpd_req_t *req, int code, const char *message)
{
    httpd_resp_set_status(req, status_text(code));
    httpd_resp_set_type(req, "application/json");

    cJSON *root = cJSON_CreateObject();
    if (root == NULL)
    {
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Internal error\"}");
        return ESP_FAIL;
    }

    cJSON_AddBoolToObject(root, "success", false);
    cJSON_AddStringToObject(root, "error", message ? message : "Internal error");

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (out == NULL)
    {
        httpd_resp_sendstr(req, "{\"success\":false,\"error\":\"Internal error\"}");
        return ESP_FAIL;
    }

    httpd_resp_sendstr(req, out);
    free(out);
    return ESP_FAIL;
}

/* data переходит во владение функции (удаляется вместе с конвертом). */
static esp_err_t send_data(httpd_req_t *req, cJSON *data)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL)
    {
        cJSON_Delete(data);
        return send_error(req, 500, "Out of memory");
    }

    cJSON_AddBoolToObject(root, "success", true);
    if (data != NULL)
        cJSON_AddItemToObject(root, "data", data);
    else
        cJSON_AddNullToObject(root, "data");

    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (out == NULL)
        return send_error(req, 500, "JSON error");

    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_sendstr(req, out);
    free(out);
    return err;
}

/* ------------------------------------------------------------------ */
/* GET /api/storage/list                                               */
/* ------------------------------------------------------------------ */

static esp_err_t um_backup_list_handler(httpd_req_t *req)
{
    ESP_LOGI(TAG, "GET list");

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(UM_BACKUP_LOCK_TIMEOUT_MS)) != pdTRUE)
        return send_error(req, 503, "Storage is busy");

    const char *base = um_storage_get_base_path();
    DIR *dir = opendir(base);
    if (dir == NULL)
    {
        ESP_LOGE(TAG, "list: opendir(%s) failed (errno=%d)", base, errno);
        xSemaphoreGive(s_lock);
        return send_error(req, 500, "Failed to open storage");
    }

    cJSON *files = cJSON_CreateArray();
    if (files == NULL)
    {
        closedir(dir);
        xSemaphoreGive(s_lock);
        return send_error(req, 500, "Out of memory");
    }

    size_t count = 0;
    bool include_side = query_flag(req, "all");
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL)
    {
        if (!name_is_valid(entry->d_name))
            continue;

        /* .bak/.new — служебные копии storage; по умолчанию не показываем. */
        if (!include_side &&
            (name_has_suffix(entry->d_name, ".bak") ||
             name_has_suffix(entry->d_name, ".new")))
            continue;

        char path[UM_BACKUP_PATH_MAX];
        if (build_path(entry->d_name, path, sizeof(path)) != ESP_OK)
            continue;

        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
            continue;

        cJSON *item = cJSON_CreateObject();
        if (item == NULL)
            continue;
        cJSON_AddStringToObject(item, "name", entry->d_name);
        cJSON_AddNumberToObject(item, "size", (double)st.st_size);
        cJSON_AddItemToArray(files, item);
        count++;
    }
    closedir(dir);

    size_t total = 0;
    size_t used = 0;
    bool has_info = (um_storage_get_info(NULL, &total, &used) == ESP_OK);

    xSemaphoreGive(s_lock);

    cJSON *data = cJSON_CreateObject();
    if (data == NULL)
    {
        cJSON_Delete(files);
        return send_error(req, 500, "Out of memory");
    }

    cJSON_AddStringToObject(data, "mount", base);
    cJSON_AddNumberToObject(data, "count", (double)count);
    cJSON_AddItemToObject(data, "files", files);
    cJSON_AddNumberToObject(data, "upload_max", (double)UM_BACKUP_UPLOAD_MAX);
    if (has_info)
    {
        cJSON_AddNumberToObject(data, "total", (double)total);
        cJSON_AddNumberToObject(data, "used", (double)used);
    }

    ESP_LOGI(TAG, "list: %u files, used=%u total=%u",
             (unsigned)count, (unsigned)used, (unsigned)total);

    return send_data(req, data);
}

/* ------------------------------------------------------------------ */
/* GET /api/storage/file?name=<file>                                   */
/* ------------------------------------------------------------------ */

static esp_err_t um_backup_file_get_handler(httpd_req_t *req)
{
    char name[UM_BACKUP_NAME_MAX + 1] = {0};
    if (read_query_name(req, name, sizeof(name)) != ESP_OK || !name_is_valid(name))
        return send_error(req, 400, "Invalid file name");

    char path[UM_BACKUP_PATH_MAX];
    if (build_path(name, path, sizeof(path)) != ESP_OK)
        return send_error(req, 400, "Invalid file name");

    ESP_LOGI(TAG, "GET file %s", name);

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(UM_BACKUP_LOCK_TIMEOUT_MS)) != pdTRUE)
        return send_error(req, 503, "Storage is busy");

    struct stat st;
    if (stat(path, &st) != 0)
    {
        xSemaphoreGive(s_lock);
        return send_error(req, 404, "File not found");
    }
    if (!S_ISREG(st.st_mode))
    {
        xSemaphoreGive(s_lock);
        return send_error(req, 404, "File not found");
    }

    FILE *f = fopen(path, "rb");
    if (f == NULL)
    {
        ESP_LOGE(TAG, "get %s: fopen failed (errno=%d)", name, errno);
        xSemaphoreGive(s_lock);
        return send_error(req, 500, "Failed to open file");
    }

    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");

    char disposition[UM_BACKUP_NAME_MAX + 32];
    snprintf(disposition, sizeof(disposition),
             "attachment; filename=\"%s\"", name);
    httpd_resp_set_hdr(req, "Content-Disposition", disposition);

    char buf[UM_BACKUP_CHUNK];
    size_t sent = 0;
    bool failed = false;

    while (true)
    {
        size_t rd = fread(buf, 1, sizeof(buf), f);
        if (rd == 0)
        {
            if (ferror(f))
                failed = true;
            break;
        }
        if (httpd_resp_send_chunk(req, buf, rd) != ESP_OK)
        {
            failed = true;
            break;
        }
        sent += rd;
    }

    fclose(f);
    xSemaphoreGive(s_lock);

    if (failed)
    {
        ESP_LOGE(TAG, "get %s: transfer failed after %u bytes",
                 name, (unsigned)sent);
        return ESP_FAIL;
    }

    httpd_resp_send_chunk(req, NULL, 0);
    ESP_LOGI(TAG, "get %s: %u bytes", name, (unsigned)sent);
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* PUT /api/storage/file?name=<file>                                   */
/* ------------------------------------------------------------------ */

static esp_err_t um_backup_file_put_handler(httpd_req_t *req)
{
    char name[UM_BACKUP_NAME_MAX + 1] = {0};
    if (read_query_name(req, name, sizeof(name)) != ESP_OK || !name_is_valid(name))
        return send_error(req, 400, "Invalid file name");

    if (req->content_len == 0)
        return send_error(req, 400, "Empty body");
    if (req->content_len > UM_BACKUP_UPLOAD_MAX)
        return send_error(req, 413, "File is too large");

    char path[UM_BACKUP_PATH_MAX];
    if (build_path(name, path, sizeof(path)) != ESP_OK)
        return send_error(req, 400, "Invalid file name");

    char tmp_path[UM_BACKUP_PATH_MAX];
    char new_path[UM_BACKUP_PATH_MAX];
    char bak_path[UM_BACKUP_PATH_MAX];
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    if (n <= 0 || (size_t)n >= sizeof(tmp_path))
        return send_error(req, 400, "Invalid file name");
    n = snprintf(new_path, sizeof(new_path), "%s.new", path);
    if (n <= 0 || (size_t)n >= sizeof(new_path))
        return send_error(req, 400, "Invalid file name");
    n = snprintf(bak_path, sizeof(bak_path), "%s.bak", path);
    if (n <= 0 || (size_t)n >= sizeof(bak_path))
        return send_error(req, 400, "Invalid file name");

    ESP_LOGI(TAG, "PUT file %s (%u bytes)", name, (unsigned)req->content_len);

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(UM_BACKUP_LOCK_TIMEOUT_MS)) != pdTRUE)
        return send_error(req, 503, "Storage is busy");

    FILE *f = fopen(tmp_path, "wb");
    if (f == NULL)
    {
        ESP_LOGE(TAG, "put %s: fopen(%s) failed (errno=%d)", name, tmp_path, errno);
        xSemaphoreGive(s_lock);
        return send_error(req, 500, "Failed to open file for writing");
    }

    char buf[UM_BACKUP_CHUNK];
    int remaining = req->content_len;
    size_t written = 0;
    int retries = 0;
    bool failed = false;

    while (remaining > 0)
    {
        int want = remaining < (int)sizeof(buf) ? remaining : (int)sizeof(buf);
        int rd = httpd_req_recv(req, buf, want);
        if (rd == HTTPD_SOCK_ERR_TIMEOUT)
        {
            if (++retries > UM_BACKUP_RECV_RETRIES)
            {
                failed = true;
                break;
            }
            continue;
        }
        if (rd <= 0)
        {
            failed = true;
            break;
        }
        if (fwrite(buf, 1, (size_t)rd, f) != (size_t)rd)
        {
            failed = true;
            break;
        }
        remaining -= rd;
        written += (size_t)rd;
    }

    bool io_ok = (fflush(f) == 0) && (fsync(fileno(f)) == 0);
    if (fclose(f) != 0)
        io_ok = false;

    if (failed || !io_ok || written != (size_t)req->content_len)
    {
        ESP_LOGE(TAG, "put %s: write failed (written=%u/%u, io_ok=%d)",
                 name, (unsigned)written, (unsigned)req->content_len, io_ok);
        unlink(tmp_path);
        xSemaphoreGive(s_lock);
        return send_error(req, 500, "Failed to write file");
    }

    /* Тот же протокол, что у um_storage: .tmp -> .new (fsync-маркер) ->
     * .bak/основной. um_storage_lock() не даёт пересечься с записью конфигов. */
    um_storage_lock();

    unlink(new_path);
    if (rename(tmp_path, new_path) != 0)
    {
        um_storage_unlock();
        ESP_LOGE(TAG, "put %s: rename %s -> %s failed (errno=%d)",
                 name, tmp_path, new_path, errno);
        unlink(tmp_path);
        xSemaphoreGive(s_lock);
        return send_error(req, 500, "Failed to replace file");
    }

    struct stat st;
    bool main_exists = (stat(path, &st) == 0);
    if (main_exists)
    {
        unlink(bak_path);
        if (rename(path, bak_path) != 0)
        {
            um_storage_unlock();
            ESP_LOGE(TAG, "put %s: rename %s -> %s failed (errno=%d)",
                     name, path, bak_path, errno);
            unlink(new_path);
            xSemaphoreGive(s_lock);
            return send_error(req, 500, "Failed to replace file");
        }
    }

    if (rename(new_path, path) != 0)
    {
        if (main_exists)
            rename(bak_path, path);
        um_storage_unlock();
        ESP_LOGE(TAG, "put %s: rename %s -> %s failed (errno=%d)",
                 name, new_path, path, errno);
        unlink(new_path);
        xSemaphoreGive(s_lock);
        return send_error(req, 500, "Failed to replace file");
    }

    um_storage_unlock();
    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "put %s: %u bytes", name, (unsigned)written);

    cJSON *data = cJSON_CreateObject();
    if (data == NULL)
        return send_error(req, 500, "Out of memory");
    cJSON_AddStringToObject(data, "name", name);
    cJSON_AddNumberToObject(data, "size", (double)written);
    cJSON_AddBoolToObject(data, "need_reboot", true);

    return send_data(req, data);
}

/* ------------------------------------------------------------------ */
/* POST /api/storage/format?confirm=FORMAT                             */
/* ------------------------------------------------------------------ */

static bool format_is_confirmed(httpd_req_t *req)
{
    char value[16] = {0};

    if (httpd_req_get_hdr_value_str(req, "X-UMNI-Confirm", value, sizeof(value)) == ESP_OK &&
        strcmp(value, "FORMAT") == 0)
    {
        return true;
    }

    value[0] = '\0';
    size_t query_len = httpd_req_get_url_query_len(req);
    if (query_len == 0)
        return false;

    char *query = malloc(query_len + 1);
    if (query == NULL)
        return false;

    bool ok = false;
    if (httpd_req_get_url_query_str(req, query, query_len + 1) == ESP_OK &&
        httpd_query_key_value(query, "confirm", value, sizeof(value)) == ESP_OK)
    {
        ok = (strcmp(value, "FORMAT") == 0);
    }
    free(query);
    return ok;
}

static esp_err_t um_backup_format_handler(httpd_req_t *req)
{
    ESP_LOGI(TAG, "POST format");

    if (!format_is_confirmed(req))
        return send_error(req, 400, "Confirmation required: confirm=FORMAT");

    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(UM_BACKUP_LOCK_TIMEOUT_MS)) != pdTRUE)
        return send_error(req, 503, "Storage is busy");

    ESP_LOGW(TAG, "format: explicit request, erase all files in %s",
             um_storage_get_base_path());
    esp_err_t err = um_storage_format(NULL);

    xSemaphoreGive(s_lock);

    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "format failed: %s", esp_err_to_name(err));
        return send_error(req, 500, "Failed to format storage");
    }

    cJSON *data = cJSON_CreateObject();
    if (data == NULL)
        return send_error(req, 500, "Out of memory");
    cJSON_AddBoolToObject(data, "need_reboot", true);
    cJSON_AddStringToObject(data, "mount", um_storage_get_base_path());

    return send_data(req, data);
}

#endif /* UM_FEATURE_ENABLED(WEBSERVER) */

/* ------------------------------------------------------------------ */
/* Публичный API                                                       */
/* ------------------------------------------------------------------ */

esp_err_t um_backup_init(void)
{
#if UM_FEATURE_ENABLED(WEBSERVER)
    if (s_lock == NULL)
    {
        s_lock = xSemaphoreCreateMutex();
        if (s_lock == NULL)
        {
            ESP_LOGE(TAG, "failed to create mutex");
            return ESP_ERR_NO_MEM;
        }
    }

    const struct
    {
        const char *uri;
        httpd_method_t method;
        esp_err_t (*handler)(httpd_req_t *);
    } routes[] = {
        {"/api/storage/list", HTTP_GET, um_backup_list_handler},
        {"/api/storage/file", HTTP_GET, um_backup_file_get_handler},
        {"/api/storage/file", HTTP_PUT, um_backup_file_put_handler},
        {"/api/storage/format", HTTP_POST, um_backup_format_handler},
    };

    esp_err_t first_err = ESP_OK;
    size_t registered = 0;
    size_t existing = 0;
    size_t failed = 0;

    for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++)
    {
        esp_err_t err = um_webserver_register_raw(routes[i].uri,
                                                  routes[i].method,
                                                  routes[i].handler);
        if (err == ESP_OK)
        {
            registered++;
        }
        else if (err == ESP_ERR_HTTPD_HANDLER_EXISTS)
        {
            /* Веб-сервер (пере)запускали без остановки — маршрут уже есть. */
            existing++;
        }
        else
        {
            ESP_LOGE(TAG, "register %s %s failed: %s",
                     routes[i].method == HTTP_GET ? "GET" : "PUT/POST",
                     routes[i].uri, esp_err_to_name(err));
            failed++;
            if (first_err == ESP_OK)
                first_err = err;
        }
    }

    ESP_LOGI(TAG, "REST ready: /api/storage/{list,file,format} "
                  "(new=%u, existing=%u, failed=%u)",
             (unsigned)registered, (unsigned)existing, (unsigned)failed);
    return first_err;
#else
    return ESP_OK;
#endif
}
