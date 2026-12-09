// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

/**
 * @file um_log.c
 * @brief Ограниченный журнал событий UMNI: RAM-кольцо + опциональный syslog
 *
 * Журнал больше не пишется в SPIFFS. Это убирает основной поток записи на
 * флеш (ротация, fsync, GC) и вместе с ним класс проблем с порчей SPIFFS.
 * История между перезагрузками сохраняется только внешним syslog-приёмником
 * (если включён CONFIG_UM_CFG_LOG_SYSLOG).
 *
 * Поток записи:
 *   ESP_LOGx -> um_log_vprintf() -> RAM ring (seq) -> /api/log
 *                                                  -> syslog task (опция)
 *
 * В sink и в syslog-задаче запрещено вызывать ESP_LOGx напрямую: вокруг
 * отправки выставляется s_in_sink, иначе получим рекурсию «лог о логе».
 */

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "cJSON.h"

#include "um_sockets.h"
#include "um_log.h"

#if UM_FEATURE_ENABLED(LOG)

#define UM_LOG_DEDUP_WINDOW_US ((uint64_t)CONFIG_UM_CFG_LOG_DEDUP_MS * 1000ULL)
#define UM_LOG_TAG_LEVELS_MAX 8
#define UM_LOG_TAG_NAME_MAX 24

typedef struct
{
    uint32_t seq;
    uint16_t len;
    char line[UM_LOG_LINE_MAX];
} um_log_rec_t;

typedef struct
{
    char level;
    uint8_t level_num;
    uint64_t ts_ms;
    const char *tag;
    size_t tag_len;
    const char *msg;
} um_log_parsed_t;

typedef struct
{
    char tag[UM_LOG_TAG_NAME_MAX];
    uint8_t level;
    bool prefix;
} um_log_tag_level_t;

static um_log_rec_t s_ring[UM_LOG_SLOTS];
static portMUX_TYPE s_ring_lock = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE s_asm_lock = portMUX_INITIALIZER_UNLOCKED;

static uint32_t s_seq = 0;         /* номер последней принятой записи */
static uint32_t s_dropped = 0;
static uint32_t s_syslog_seq = 0;  /* последняя запись, отправленная в syslog */

/* Состояние дедупликации (защищено s_ring_lock) */
static char s_last_level = 0;
static char s_last_tag[24] = {0};
static char s_last_msg[UM_LOG_LINE_MAX] = {0};
static uint32_t s_dup_count = 0;
static uint64_t s_last_msg_us = 0;

/* Сборщик строк: ESP-IDF v1 присылает всю строку сразу, v2 — по частям. */
static char s_asm[UM_LOG_LINE_MAX];
static size_t s_asm_len = 0;
static bool s_skip_ansi = false;
static bool s_truncated = false;

static vprintf_like_t s_prev_vprintf = NULL;
static volatile bool s_initialized = false;
static volatile bool s_in_sink = false;
static volatile bool s_syslog_busy = false;

/* Разобранные оверрайды уровней по тегам (только чтение после init) */
static um_log_tag_level_t s_tag_levels[UM_LOG_TAG_LEVELS_MAX];
static size_t s_tag_level_count = 0;

/* ---------- разбор готовой строки вида "I (1234) tag: message" ---------- */

static bool um_log_parse(const char *line, um_log_parsed_t *out)
{
    if (line == NULL || line[0] == '\0' || out == NULL)
    {
        return false;
    }

    /* Обработка служебных маркеров журнала: "! (repeated ...)" или "! N messages dropped" */
    if (line[0] == '!')
    {
        out->level = 'W';
        out->level_num = ESP_LOG_WARN;
        out->ts_ms = 0;
        out->tag = "log";
        out->tag_len = 3;

        const char *p = line + 1;
        while (*p == ' ')
        {
            p++;
        }
        out->msg = p;
        return true;
    }

    switch (line[0])
    {
    case 'E':
        out->level_num = ESP_LOG_ERROR;
        break;
    case 'W':
        out->level_num = ESP_LOG_WARN;
        break;
    case 'I':
        out->level_num = ESP_LOG_INFO;
        break;
    case 'D':
        out->level_num = ESP_LOG_DEBUG;
        break;
    case 'V':
        out->level_num = ESP_LOG_VERBOSE;
        break;
    default:
        return false; /* прочий не-лог в журнал не идёт */
    }
    out->level = line[0];

    const char *lb = strchr(line, '(');
    const char *rb = lb != NULL ? strchr(lb, ')') : NULL;
    out->ts_ms = 0;
    if (lb != NULL && rb != NULL && rb > lb + 1)
    {
        out->ts_ms = strtoull(lb + 1, NULL, 10);
    }

    const char *p = rb != NULL ? rb + 1 : line + 1;
    while (*p == ' ')
    {
        p++;
    }

    const char *colon = strstr(p, ": ");
    if (colon != NULL)
    {
        out->tag = p;
        out->tag_len = (size_t)(colon - p);
        out->msg = colon + 2;
    }
    else
    {
        out->tag = p;
        out->tag_len = 0;
        out->msg = p;
    }

    return true;
}

static bool um_log_tag_ignored(const char *tag, size_t tag_len)
{
    const char *list = CONFIG_UM_CFG_LOG_IGNORE_TAGS;
    if (tag_len == 0 || list == NULL || list[0] == '\0')
    {
        return false;
    }

    const char *p = list;
    while (*p != '\0')
    {
        while (*p == ' ')
        {
            p++;
        }
        const char *start = p;
        while (*p != '\0' && *p != ' ')
        {
            p++;
        }
        size_t len = (size_t)(p - start);
        if (len == tag_len && strncmp(start, tag, len) == 0)
        {
            return true;
        }
    }
    return false;
}

/* Разбирает CONFIG_UM_CFG_LOG_TAG_LEVELS в s_tag_levels. */
static void um_log_parse_tag_levels(void)
{
    s_tag_level_count = 0;

    const char *p = CONFIG_UM_CFG_LOG_TAG_LEVELS;
    if (p == NULL)
    {
        return;
    }

    while (*p != '\0' && s_tag_level_count < UM_LOG_TAG_LEVELS_MAX)
    {
        while (*p == ' ')
        {
            p++;
        }
        if (*p == '\0')
        {
            break;
        }

        const char *start = p;
        while (*p != '\0' && *p != ' ' && *p != ':')
        {
            p++;
        }
        size_t len = (size_t)(p - start);

        if (*p != ':')
        {
            while (*p != '\0' && *p != ' ')
            {
                p++;
            }
            continue;
        }
        p++; /* ':' */

        int level = -1;
        while (*p >= '0' && *p <= '9')
        {
            if (level < 0)
            {
                level = 0;
            }
            level = level * 10 + (*p - '0');
            p++;
        }

        bool prefix = false;
        if (len > 0 && start[len - 1] == '*')
        {
            prefix = true;
            len--;
        }

        if (level >= 0 && level <= 4 && len > 0 && len < UM_LOG_TAG_NAME_MAX)
        {
            um_log_tag_level_t *entry = &s_tag_levels[s_tag_level_count++];
            memcpy(entry->tag, start, len);
            entry->tag[len] = '\0';
            entry->level = (uint8_t)level;
            entry->prefix = prefix;
        }

        while (*p != '\0' && *p != ' ')
        {
            p++;
        }
    }
}

/* Максимальный уровень, который ещё пишется в RAM-кольцо для данного тега. */
static uint8_t um_log_tag_max_level(const char *tag, size_t tag_len)
{
    uint8_t level = (uint8_t)CONFIG_UM_CFG_LOG_MIN_LEVEL;

    for (size_t i = 0; i < s_tag_level_count; i++)
    {
        const um_log_tag_level_t *entry = &s_tag_levels[i];
        size_t entry_len = strlen(entry->tag);

        if (entry->prefix)
        {
            if (tag_len >= entry_len && strncmp(tag, entry->tag, entry_len) == 0)
            {
                level = entry->level;
            }
        }
        else if (tag_len == entry_len && strncmp(tag, entry->tag, entry_len) == 0)
        {
            level = entry->level;
        }
    }

    return level;
}

/* ---------- работа с кольцом в ОЗУ ---------- */

/* Добавляет готовую строку в кольцо (вызывать строго под s_ring_lock) */
static void um_log_ring_append_locked(const char *str, size_t len)
{
    if (len > UM_LOG_LINE_MAX - 1)
    {
        len = UM_LOG_LINE_MAX - 1;
    }
    uint32_t seq = ++s_seq;
    uint32_t idx = seq % UM_LOG_SLOTS;
    s_ring[idx].seq = seq;
    s_ring[idx].len = (uint16_t)len;
    memcpy(s_ring[idx].line, str, len);
    s_ring[idx].line[len] = '\0';
}

/* Сбрасывает накопленный счетчик дублей в кольцо (вызывать под s_ring_lock) */
static void um_log_flush_dup_locked(void)
{
    if (s_dup_count > 0)
    {
        char rep[48];
        int rlen = snprintf(rep, sizeof(rep), "! (repeated %" PRIu32 " times)", s_dup_count);
        if (rlen > 0)
        {
            um_log_ring_append_locked(rep, (size_t)rlen);
        }
        s_dup_count = 0;
    }
}

/* Сбрасывает состояние дедупликации (вызывать под s_ring_lock) */
static void um_log_reset_dedup_locked(void)
{
    s_dup_count = 0;
    s_last_level = 0;
    s_last_tag[0] = '\0';
    s_last_msg[0] = '\0';
    s_last_msg_us = 0;
}

/* ---------- приём строки в кольцо ---------- */

static void um_log_push_line(const char *line, size_t len, bool notify)
{
    um_log_parsed_t parsed;
    if (!um_log_parse(line, &parsed))
    {
        return;
    }
    if (parsed.level_num > (uint8_t)CONFIG_UM_CFG_LOG_MIN_LEVEL)
    {
        return;
    }
    if (um_log_tag_ignored(parsed.tag, parsed.tag_len))
    {
        return;
    }
    if (parsed.level_num > um_log_tag_max_level(parsed.tag, parsed.tag_len))
    {
        return;
    }

    uint64_t now_us = (uint64_t)esp_timer_get_time();
    size_t tag_len = parsed.tag_len < sizeof(s_last_tag) - 1 ? parsed.tag_len : sizeof(s_last_tag) - 1;

    portENTER_CRITICAL(&s_ring_lock);

    /* Проверяем, совпадает ли сообщение с предыдущим (только при живом приёме) */
    bool is_same = notify &&
                   (s_last_level == parsed.level) &&
                   (strncmp(s_last_tag, parsed.tag, tag_len) == 0 && s_last_tag[tag_len] == '\0') &&
                   (strcmp(s_last_msg, parsed.msg) == 0);

    if (is_same && (now_us - s_last_msg_us) < UM_LOG_DEDUP_WINDOW_US)
    {
        s_dup_count++;
        portEXIT_CRITICAL(&s_ring_lock);
        return; /* Отбрасываем дубль, сохраняя счетчик */
    }

    /* Если до этого были накоплены дубликаты — сбрасываем итоговую строку */
    um_log_flush_dup_locked();

    /* Запоминаем текущее сообщение как эталон для проверки следующих */
    if (notify)
    {
        s_last_level = parsed.level;
        memcpy(s_last_tag, parsed.tag, tag_len);
        s_last_tag[tag_len] = '\0';
        strlcpy(s_last_msg, parsed.msg, sizeof(s_last_msg));
        s_last_msg_us = now_us;
    }

    um_log_ring_append_locked(line, len);

    portEXIT_CRITICAL(&s_ring_lock);
}

/**
 * Принимает фрагмент от esp_log_set_vprintf(). В ESP-IDF v1 это сразу
 * целая строка с '\n', в v2 — префикс, тело и '\n' отдельными вызовами под
 * flockfile(stdout). Собираем до '\n', ANSI-коды выкидываем.
 */
static void um_log_ingest(const char *part, size_t len)
{
    if (part == NULL || len == 0)
    {
        return;
    }

    char line[UM_LOG_LINE_MAX];
    bool finalize = false;
    size_t line_len = 0;

    portENTER_CRITICAL(&s_asm_lock);
    for (size_t i = 0; i < len; i++)
    {
        char c = part[i];

        if (c == '\x1b')
        {
            s_skip_ansi = true;
            continue;
        }
        if (s_skip_ansi)
        {
            if (c == 'm')
            {
                s_skip_ansi = false;
            }
            continue;
        }

        if (c == '\n')
        {
            if (s_asm_len > 0)
            {
                s_asm[s_asm_len] = '\0';
                strlcpy(line, s_asm, sizeof(line));
                line_len = strlen(line);
                finalize = true;
            }
            s_asm_len = 0;
            s_truncated = false;
            break;
        }

        if (s_asm_len < sizeof(s_asm) - 1)
        {
            s_asm[s_asm_len++] = c;
        }
        else if (c == '\r')
        {
            /* игнорируем */
        }
        else
        {
            s_truncated = true;
        }
    }
    portEXIT_CRITICAL(&s_asm_lock);

    if (finalize)
    {
        s_in_sink = true;
        um_log_push_line(line, line_len, true);
        s_in_sink = false;
    }
}

static int um_log_vprintf(const char *fmt, va_list args)
{
    vprintf_like_t prev = s_prev_vprintf != NULL ? s_prev_vprintf : vprintf;

    if (!s_in_sink && !s_syslog_busy && s_initialized && fmt != NULL)
    {
        char part[UM_LOG_LINE_MAX];
        va_list copy;
        va_copy(copy, args);
        int needed = vsnprintf(part, sizeof(part), fmt, copy);
        va_end(copy);
        if (needed > 0)
        {
            size_t copy_len = (size_t)needed < sizeof(part) - 1
                                  ? (size_t)needed
                                  : sizeof(part) - 1;
            um_log_ingest(part, copy_len);
            if (needed >= (int)sizeof(part) - 1)
            {
                /* Строка усечена — завершаем её принудительно. */
                um_log_ingest("\n", 1);
            }
        }
    }
    return prev(fmt, args);
}

/* ---------- syslog-мост (опция) ---------- */

#if CONFIG_UM_CFG_LOG_SYSLOG
static void um_log_syslog_task(void *arg)
{
    (void)arg;

    for (;;)
    {
        vTaskDelay(pdMS_TO_TICKS(CONFIG_UM_CFG_LOG_SYSLOG_FLUSH_MS));
        if (!s_initialized)
        {
            continue;
        }

        uint32_t target;
        portENTER_CRITICAL(&s_ring_lock);
        target = s_seq;
        portEXIT_CRITICAL(&s_ring_lock);

        if (target <= s_syslog_seq)
        {
            continue;
        }

        uint32_t batch = (uint32_t)CONFIG_UM_CFG_LOG_SYSLOG_BATCH;
        uint32_t start = s_syslog_seq + 1;

        /* Кольцо перезаписало непрочитанное — старые строки пропускаем. */
        if (target - s_syslog_seq > batch)
        {
            uint32_t skip = (target - s_syslog_seq) - batch;
            portENTER_CRITICAL(&s_ring_lock);
            s_dropped += skip;
            portEXIT_CRITICAL(&s_ring_lock);
            s_syslog_seq = target - batch;
            start = s_syslog_seq + 1;
        }

        cJSON *root = cJSON_CreateObject();
        cJSON *lines = root ? cJSON_AddArrayToObject(root, "lines") : NULL;
        size_t count = 0;

        if (lines != NULL)
        {
            for (uint32_t n = start; n <= target; n++)
            {
                char line[UM_LOG_LINE_MAX];
                size_t len = 0;

                portENTER_CRITICAL(&s_ring_lock);
                um_log_rec_t *rec = &s_ring[n % UM_LOG_SLOTS];
                if (rec->seq == n && rec->len > 0)
                {
                    len = rec->len;
                    memcpy(line, rec->line, len);
                    line[len] = '\0';
                }
                portEXIT_CRITICAL(&s_ring_lock);

                if (len == 0)
                    continue;

                um_log_parsed_t p;
                if (!um_log_parse(line, &p))
                    continue;
                if (p.level_num > (uint8_t)CONFIG_UM_CFG_LOG_SYSLOG_MIN_LEVEL)
                    continue;

                cJSON_AddItemToArray(lines, cJSON_CreateString(line));
                count++;
            }
        }

        s_syslog_seq = target;

        if (root != NULL && count > 0)
        {
            char *json = cJSON_PrintUnformatted(root);
            if (json != NULL)
            {
                /* Подавляем ESP_LOGx внутри syslog-транспорта, иначе рекурсия. */
                s_syslog_busy = true;
                um_sockets_send_syslog("log", json);
                s_syslog_busy = false;
                free(json);
            }
        }

        if (root != NULL)
        {
            cJSON_Delete(root);
        }
    }
}
#endif /* CONFIG_UM_CFG_LOG_SYSLOG */

#endif /* UM_FEATURE_ENABLED(LOG) */

/* ---------- публичный API (работает и при выключенной фиче) ---------- */

esp_err_t um_log_init(void)
{
#if UM_FEATURE_ENABLED(LOG)
    if (s_initialized)
    {
        return ESP_OK;
    }

    memset(s_ring, 0, sizeof(s_ring));
    memset(s_asm, 0, sizeof(s_asm));
    s_seq = 0;
    s_dropped = 0;
    s_syslog_seq = 0;
    s_asm_len = 0;
    s_skip_ansi = false;
    s_truncated = false;
    um_log_parse_tag_levels();
    um_log_reset_dedup_locked();

    s_initialized = true;
    s_prev_vprintf = esp_log_set_vprintf(um_log_vprintf);

#if CONFIG_UM_CFG_LOG_SYSLOG
    if (xTaskCreate(um_log_syslog_task, "um_log_syslog", 4096, NULL, 1, NULL) != pdPASS)
    {
        ESP_LOGW("log", "failed to start syslog mirror task");
    }
#endif

    ESP_LOGI("boot", "Event log ready: %d slots, syslog=%d",
             UM_LOG_SLOTS,
#if CONFIG_UM_CFG_LOG_SYSLOG
             1
#else
             0
#endif
    );
#endif
    return ESP_OK;
}

void um_log_stats(uint32_t *total, uint32_t *dropped, uint32_t *write_errors)
{
#if UM_FEATURE_ENABLED(LOG)
    portENTER_CRITICAL(&s_ring_lock);
    if (total != NULL)
    {
        *total = s_seq;
    }
    if (dropped != NULL)
    {
        *dropped = s_dropped;
    }
    portEXIT_CRITICAL(&s_ring_lock);
#else
    if (total != NULL)
    {
        *total = 0;
    }
    if (dropped != NULL)
    {
        *dropped = 0;
    }
#endif
    if (write_errors != NULL)
    {
        /* Файлового журнала больше нет: ошибок записи быть не может. */
        *write_errors = 0;
    }
}

uint32_t um_log_get_flushes(void)
{
    /* Совместимость API: сбросов на диск больше нет. */
    return 0;
}

esp_err_t um_log_clear(void)
{
#if UM_FEATURE_ENABLED(LOG)
    portENTER_CRITICAL(&s_ring_lock);
    memset(s_ring, 0, sizeof(s_ring));
    s_seq = 0;
    s_dropped = 0;
    s_syslog_seq = 0;
    um_log_reset_dedup_locked();
    portEXIT_CRITICAL(&s_ring_lock);
#endif
    return ESP_OK;
}

#if UM_FEATURE_ENABLED(LOG)
static cJSON *um_log_line_to_json(const char *line, const um_log_parsed_t *p)
{
    (void)line;
    char level[2] = {p->level, '\0'};
    char tag[24];
    size_t tag_len = p->tag_len < sizeof(tag) - 1 ? p->tag_len : sizeof(tag) - 1;
    memcpy(tag, p->tag, tag_len);
    tag[tag_len] = '\0';

    cJSON *item = cJSON_CreateObject();
    if (item == NULL)
    {
        return NULL;
    }

    cJSON *lvl = cJSON_AddStringToObject(item, "level", level);
    cJSON *ts = cJSON_AddNumberToObject(item, "ts_ms", (double)p->ts_ms);
    cJSON *tg = cJSON_AddStringToObject(item, "tag", tag);
    cJSON *ms = cJSON_AddStringToObject(item, "msg", p->msg);
    if (lvl == NULL || ts == NULL || tg == NULL || ms == NULL)
    {
        cJSON_Delete(item);
        return NULL;
    }

    return item;
}
#endif // UM_FEATURE_ENABLED(LOG)

cJSON *um_log_to_json(uint16_t limit, esp_log_level_t min_level)
{
#if UM_FEATURE_ENABLED(LOG)
    if (limit == 0 || limit > UM_LOG_SLOTS)
    {
        limit = UM_LOG_SLOTS;
    }
    if (min_level < ESP_LOG_ERROR)
    {
        min_level = ESP_LOG_ERROR;
    }
    if (min_level > ESP_LOG_INFO)
    {
        min_level = ESP_LOG_INFO;
    }
    cJSON *root = cJSON_CreateObject();
    cJSON *lines = cJSON_CreateArray();
    if (root == NULL || lines == NULL)
    {
        cJSON_Delete(root);
        cJSON_Delete(lines);
        return NULL;
    }
    uint32_t target;
    portENTER_CRITICAL(&s_ring_lock);
    target = s_seq;
    portEXIT_CRITICAL(&s_ring_lock);
    uint16_t shown = 0;
    for (uint32_t n = target; n > 0 && shown < limit; n--)
    {
        char line[UM_LOG_LINE_MAX];
        size_t len = 0;
        portENTER_CRITICAL(&s_ring_lock);
        um_log_rec_t *rec = &s_ring[n % UM_LOG_SLOTS];
        if (rec->seq == n && rec->len > 0)
        {
            len = rec->len;
            memcpy(line, rec->line, len);
            line[len] = '\0';
        }
        portEXIT_CRITICAL(&s_ring_lock);
        if (len == 0)
        {
            continue;
        }
        um_log_parsed_t p;
        if (!um_log_parse(line, &p) || p.level_num > (uint8_t)min_level)
        {
            continue;
        }
        cJSON *item = um_log_line_to_json(line, &p);
        if (item == NULL)
        {
            break;
        }
        cJSON_AddItemToArray(lines, item);
        shown++;
    }
    cJSON_AddItemToObject(root, "lines", lines);
    cJSON_AddNumberToObject(root, "count", shown);
    uint32_t total = 0, dropped = 0, errors = 0;
    um_log_stats(&total, &dropped, &errors);
    cJSON_AddNumberToObject(root, "total", total);
    cJSON_AddNumberToObject(root, "dropped", dropped);
    cJSON_AddNumberToObject(root, "write_errors", errors);
    cJSON_AddNumberToObject(root, "flushes", um_log_get_flushes());
    return root;
#else
    cJSON *root = cJSON_CreateObject();
    if (root != NULL)
    {
        cJSON_AddStringToObject(root, "error", "LOG feature disabled");
    }
    return root;
#endif
}

esp_err_t um_log_stream_json(uint16_t limit, esp_log_level_t min_level,
                             um_log_emit_cb_t emit, void *ctx)
{
    if (emit == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }

#if UM_FEATURE_ENABLED(LOG)
    if (limit == 0 || limit > UM_LOG_SLOTS)
    {
        limit = UM_LOG_SLOTS;
    }
    if (min_level < ESP_LOG_ERROR)
    {
        min_level = ESP_LOG_ERROR;
    }
    if (min_level > ESP_LOG_INFO)
    {
        min_level = ESP_LOG_INFO;
    }

    static const char prefix[] = "{\"lines\":[";
    esp_err_t err = emit(ctx, prefix, sizeof(prefix) - 1);
    if (err != ESP_OK)
    {
        return err;
    }

    uint32_t target;
    portENTER_CRITICAL(&s_ring_lock);
    target = s_seq;
    portEXIT_CRITICAL(&s_ring_lock);

    uint16_t shown = 0;
    bool first = true;
    for (uint32_t n = target; n > 0 && shown < limit; n--)
    {
        char line[UM_LOG_LINE_MAX];
        size_t len = 0;
        portENTER_CRITICAL(&s_ring_lock);
        um_log_rec_t *rec = &s_ring[n % UM_LOG_SLOTS];
        if (rec->seq == n && rec->len > 0)
        {
            len = rec->len;
            memcpy(line, rec->line, len);
            line[len] = '\0';
        }
        portEXIT_CRITICAL(&s_ring_lock);
        if (len == 0)
        {
            continue;
        }

        um_log_parsed_t p;
        if (!um_log_parse(line, &p) || p.level_num > (uint8_t)min_level)
        {
            continue;
        }

        cJSON *item = um_log_line_to_json(line, &p);
        if (item == NULL)
        {
            continue;
        }
        char *json = cJSON_PrintUnformatted(item);
        cJSON_Delete(item);
        if (json == NULL)
        {
            continue;
        }

        if (!first)
        {
            err = emit(ctx, ",", 1);
            if (err != ESP_OK)
            {
                free(json);
                return err;
            }
        }

        err = emit(ctx, json, strlen(json));
        free(json);
        if (err != ESP_OK)
        {
            return err;
        }

        first = false;
        shown++;
    }

    uint32_t total = 0, dropped = 0, errors = 0;
    um_log_stats(&total, &dropped, &errors);
    char tail[160];
    int tail_len = snprintf(tail, sizeof(tail),
                            "],\"count\":%u,\"total\":%lu,\"dropped\":%lu,\"write_errors\":%lu,\"flushes\":%lu}",
                            (unsigned)shown,
                            (unsigned long)total,
                            (unsigned long)dropped,
                            (unsigned long)errors,
                            (unsigned long)um_log_get_flushes());
    if (tail_len < 0)
    {
        return ESP_FAIL;
    }
    size_t send_len = (size_t)tail_len < sizeof(tail) ? (size_t)tail_len : sizeof(tail) - 1;
    return emit(ctx, tail, send_len);
#else
    static const char empty[] =
        "{\"lines\":[],\"count\":0,\"total\":0,\"dropped\":0,\"write_errors\":0,\"flushes\":0}";
    return emit(ctx, empty, sizeof(empty) - 1);
#endif
}
