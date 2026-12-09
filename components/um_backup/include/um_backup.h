// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

/**
 * @file um_backup.h
 * @brief Резервное копирование файлов /spiffs по REST
 *
 * Компонент собирается всегда, отдельного `UM_FEATURE_*` нет.
 * Если веб-сервер выключен (`UM_FEATURE_WEBSERVER=n`), `um_backup_init()`
 * ничего не делает и возвращает ESP_OK.
 */

#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C"
{
#endif

    /**
     * @brief Зарегистрировать REST endpoint'ы бэкапа в веб-сервере.
     *
     * Вызывать после `um_webserver_start()`, при каждом (пере)запуске
     * веб-сервера. Повторные вызовы при уже зарегистрированных хендлерах
     * безопасны: ошибки логируются, но не приводят к падению.
     *
     * Endpoint'ы:
     *  - GET  /api/storage/list
     *  - GET  /api/storage/file?name=<file>
     *  - PUT  /api/storage/file?name=<file>
     *  - POST /api/storage/format?confirm=FORMAT
     *
     * @return ESP_OK или первый код ошибки регистрации
     */
    esp_err_t um_backup_init(void);

#ifdef __cplusplus
}
#endif
