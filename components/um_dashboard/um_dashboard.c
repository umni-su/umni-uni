// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "base_config.h"
#include "um_dashboard.h"
#include "um_consts.h"
#include "um_storage.h"

#if UM_FEATURE_ENABLED(OPENTHERM)
#include "um_opentherm.h"
#endif

static const char *TAG = "um_dashboard";

#define DASHBOARD_FILE "/spiffs/dashboard.json"
#define DASHBOARD_LOCK_MS 1000

typedef enum
{
    UM_DASH_LAYOUT_FULL = 0,   // cols=12 md=12
    UM_DASH_LAYOUT_HALF,       // cols=12 md=6
    UM_DASH_LAYOUT_THIRD,      // cols=12 md=4
    UM_DASH_LAYOUT_QUARTER,    // cols=12 md=3
    UM_DASH_LAYOUT_HALF_XS,    // cols=6  md=6
    UM_DASH_LAYOUT_TWO_THIRDS, // cols=12 md=8
    UM_DASH_LAYOUT_THREE_QUARTERS, // cols=12 md=9
} um_dash_layout_t;

typedef enum
{
    UM_DASH_WIDGET_AUTO = 0,
    UM_DASH_WIDGET_SLIDER,
    UM_DASH_WIDGET_INPUT,
    UM_DASH_WIDGET_SWITCH,
    UM_DASH_WIDGET_STAT,
    UM_DASH_WIDGET_PANEL,
} um_dash_widget_t;

typedef struct
{
    char src[UM_DASHBOARD_SRC_MAX];
    char icon[UM_DASHBOARD_ICON_MAX];
    uint8_t layout;
    uint8_t widget;
} um_dash_card_t;

typedef struct
{
    uint8_t id; // 1..255, 0 = не назначен
    char title[UM_DASHBOARD_TITLE_MAX];
    char icon[UM_DASHBOARD_ICON_MAX];
    uint8_t count;
    um_dash_card_t cards[UM_DASHBOARD_CARDS_MAX];
} um_dash_page_t;

/* ---- состояние модуля ---- */
static um_dash_page_t s_pages[UM_DASHBOARD_PAGES_MAX];
static uint8_t s_count = 0;
static SemaphoreHandle_t s_lock = NULL;

/* ------------------------------------------------------------------ */
/* Утилиты                                                             */
/* ------------------------------------------------------------------ */

static const char *layout_to_str(uint8_t layout)
{
    switch (layout)
    {
    case UM_DASH_LAYOUT_HALF:
        return "half";
    case UM_DASH_LAYOUT_THIRD:
        return "third";
    case UM_DASH_LAYOUT_QUARTER:
        return "quarter";
    case UM_DASH_LAYOUT_HALF_XS:
        return "half-xs";
    case UM_DASH_LAYOUT_TWO_THIRDS:
        return "two-thirds";
    case UM_DASH_LAYOUT_THREE_QUARTERS:
        return "three-quarters";
    case UM_DASH_LAYOUT_FULL:
    default:
        return "full";
    }
}

static bool layout_from_str(const char *s, uint8_t *out)
{
    if (!s || !out)
        return false;
    if (strcmp(s, "full") == 0)
        *out = UM_DASH_LAYOUT_FULL;
    else if (strcmp(s, "half") == 0)
        *out = UM_DASH_LAYOUT_HALF;
    else if (strcmp(s, "third") == 0)
        *out = UM_DASH_LAYOUT_THIRD;
    else if (strcmp(s, "quarter") == 0)
        *out = UM_DASH_LAYOUT_QUARTER;
    else if (strcmp(s, "half-xs") == 0)
        *out = UM_DASH_LAYOUT_HALF_XS;
    else if (strcmp(s, "two-thirds") == 0)
        *out = UM_DASH_LAYOUT_TWO_THIRDS;
    else if (strcmp(s, "three-quarters") == 0)
        *out = UM_DASH_LAYOUT_THREE_QUARTERS;
    else
        return false;
    return true;
}

static const char *widget_to_str(uint8_t widget)
{
    switch (widget)
    {
    case UM_DASH_WIDGET_SLIDER:
        return "slider";
    case UM_DASH_WIDGET_INPUT:
        return "input";
    case UM_DASH_WIDGET_SWITCH:
        return "switch";
    case UM_DASH_WIDGET_STAT:
        return "stat";
    case UM_DASH_WIDGET_PANEL:
        return "panel";
    case UM_DASH_WIDGET_AUTO:
    default:
        return "auto";
    }
}

static bool widget_from_str(const char *s, uint8_t *out)
{
    if (!s || !out)
        return false;
    if (strcmp(s, "auto") == 0)
        *out = UM_DASH_WIDGET_AUTO;
    else if (strcmp(s, "slider") == 0)
        *out = UM_DASH_WIDGET_SLIDER;
    else if (strcmp(s, "input") == 0)
        *out = UM_DASH_WIDGET_INPUT;
    else if (strcmp(s, "switch") == 0)
        *out = UM_DASH_WIDGET_SWITCH;
    else if (strcmp(s, "stat") == 0)
        *out = UM_DASH_WIDGET_STAT;
    else if (strcmp(s, "panel") == 0)
        *out = UM_DASH_WIDGET_PANEL;
    else
        return false;
    return true;
}

/** Копирование UTF-8 с обрезкой по границе символа (не рвём последовательность). */
static void copy_utf8(char *dst, size_t dst_size, const char *src)
{
    if (!dst || dst_size == 0)
        return;
    if (!src)
    {
        dst[0] = '\0';
        return;
    }

    size_t n = strlen(src);
    if (n >= dst_size)
    {
        n = dst_size - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80)
            n--;
        if (n > 0 && (unsigned char)src[n] >= 0xC0)
            n--;
    }

    memcpy(dst, src, n);
    dst[n] = '\0';
}

static bool icon_is_valid(const char *icon)
{
    size_t len = strlen(icon);
    if (len >= UM_DASHBOARD_ICON_MAX)
        return false;
    for (size_t i = 0; i < len; i++)
    {
        char c = icon[i];
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'))
            return false;
    }
    return true;
}

static bool is_name_char(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '_';
}

static bool is_field_char(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
}

/**
 * Синтаксис src проверяется здесь; существование константы — нет.
 * Так карточка переживает удаление константы и оживает, если её создадут снова.
 */
static bool src_is_valid(const char *src)
{
    if (!src || !src[0])
        return false;
    size_t len = strlen(src);
    if (len >= UM_DASHBOARD_SRC_MAX)
        return false;

    if (strncmp(src, "const:", 6) == 0)
    {
        const char *name = src + 6;
        size_t nl = strlen(name);
        if (nl == 0 || nl >= UM_CONSTS_NAME_MAX)
            return false;
        char c = name[0];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_'))
            return false;
        for (size_t i = 1; i < nl; i++)
        {
            if (!is_name_char(name[i]))
                return false;
        }
        return true;
    }

    if (strncmp(src, "ot:", 3) == 0)
    {
        const char *field = src + 3;
        size_t fl = strlen(field);
        if (fl == 0 || fl > 30)
            return false;
        for (size_t i = 0; i < fl; i++)
        {
            if (!is_field_char(field[i]))
                return false;
        }
        return true;
    }

    return false;
}

/* ------------------------------------------------------------------ */
/* Разбор JSON                                                         */
/* ------------------------------------------------------------------ */

static esp_err_t parse_card(cJSON *obj, um_dash_card_t *out)
{
    if (!cJSON_IsObject(obj) || !out)
        return ESP_ERR_INVALID_ARG;

    memset(out, 0, sizeof(*out));
    out->layout = UM_DASH_LAYOUT_FULL;
    out->widget = UM_DASH_WIDGET_AUTO;

    cJSON *jsrc = cJSON_GetObjectItem(obj, "src");
    if (!cJSON_IsString(jsrc) || !src_is_valid(jsrc->valuestring))
    {
        ESP_LOGW(TAG, "Invalid card src");
        return ESP_ERR_INVALID_ARG;
    }
    strlcpy(out->src, jsrc->valuestring, sizeof(out->src));

    cJSON *jlayout = cJSON_GetObjectItem(obj, "layout");
    if (jlayout)
    {
        if (!cJSON_IsString(jlayout) || !layout_from_str(jlayout->valuestring, &out->layout))
        {
            ESP_LOGW(TAG, "Invalid card layout for %s", out->src);
            return ESP_ERR_INVALID_ARG;
        }
    }

    cJSON *jwidget = cJSON_GetObjectItem(obj, "widget");
    if (jwidget)
    {
        if (!cJSON_IsString(jwidget) || !widget_from_str(jwidget->valuestring, &out->widget))
        {
            ESP_LOGW(TAG, "Invalid card widget for %s", out->src);
            return ESP_ERR_INVALID_ARG;
        }
    }

    cJSON *jicon = cJSON_GetObjectItem(obj, "icon");
    if (jicon)
    {
        if (!cJSON_IsString(jicon) || !icon_is_valid(jicon->valuestring))
        {
            ESP_LOGW(TAG, "Invalid card icon for %s", out->src);
            return ESP_ERR_INVALID_ARG;
        }
        strlcpy(out->icon, jicon->valuestring, sizeof(out->icon));
    }

    return ESP_OK;
}

static esp_err_t parse_page(cJSON *page, uint8_t id, um_dash_page_t *out)
{
    if (!cJSON_IsObject(page) || !out)
        return ESP_ERR_INVALID_ARG;

    memset(out, 0, sizeof(*out));
    out->id = id;

    cJSON *jtitle = cJSON_GetObjectItem(page, "title");
    if (jtitle)
    {
        if (!cJSON_IsString(jtitle))
            return ESP_ERR_INVALID_ARG;
        copy_utf8(out->title, sizeof(out->title), jtitle->valuestring);
    }

    cJSON *jicon = cJSON_GetObjectItem(page, "icon");
    if (jicon)
    {
        if (!cJSON_IsString(jicon) || !icon_is_valid(jicon->valuestring))
            return ESP_ERR_INVALID_ARG;
        strlcpy(out->icon, jicon->valuestring, sizeof(out->icon));
    }

    cJSON *cards = cJSON_GetObjectItem(page, "cards");
    if (!cJSON_IsArray(cards))
        return ESP_ERR_INVALID_ARG;

    int count = cJSON_GetArraySize(cards);
    if (count > UM_DASHBOARD_CARDS_MAX)
    {
        ESP_LOGW(TAG, "Too many cards on page %u: %d (max %d)",
                 (unsigned)id, count, UM_DASHBOARD_CARDS_MAX);
        return ESP_ERR_INVALID_ARG;
    }

    for (int i = 0; i < count; i++)
    {
        if (parse_card(cJSON_GetArrayItem(cards, i), &out->cards[i]) != ESP_OK)
            return ESP_ERR_INVALID_ARG;
    }
    out->count = (uint8_t)count;
    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* Сериализация                                                        */
/* ------------------------------------------------------------------ */

static cJSON *card_to_json(const um_dash_card_t *card)
{
    cJSON *obj = cJSON_CreateObject();
    if (!obj)
        return NULL;

    cJSON_AddStringToObject(obj, "src", card->src);
    cJSON_AddStringToObject(obj, "layout", layout_to_str(card->layout));
    cJSON_AddStringToObject(obj, "widget", widget_to_str(card->widget));
    cJSON_AddStringToObject(obj, "icon", card->icon);
    return obj;
}

static cJSON *page_to_json(const um_dash_page_t *page)
{
    cJSON *obj = cJSON_CreateObject();
    if (!obj)
        return NULL;

    cJSON_AddNumberToObject(obj, "id", page->id);
    cJSON_AddStringToObject(obj, "title", page->title);
    cJSON_AddStringToObject(obj, "icon", page->icon);

    cJSON *cards = cJSON_AddArrayToObject(obj, "cards");
    if (!cards)
    {
        cJSON_Delete(obj);
        return NULL;
    }

    for (uint8_t i = 0; i < page->count; i++)
    {
        cJSON *card = card_to_json(&page->cards[i]);
        if (!card)
        {
            cJSON_Delete(obj);
            return NULL;
        }
        cJSON_AddItemToArray(cards, card);
    }

    return obj;
}

/* ------------------------------------------------------------------ */
/* Файл                                                                */
/* ------------------------------------------------------------------ */

static esp_err_t write_locked(const um_dash_page_t *arr, uint8_t count)
{
    cJSON *root = cJSON_CreateObject();
    if (!root)
        return ESP_ERR_NO_MEM;

    cJSON_AddNumberToObject(root, "version", UM_DASHBOARD_VERSION);
    cJSON *pages = cJSON_AddArrayToObject(root, "pages");
    if (!pages)
    {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }

    for (uint8_t i = 0; i < count; i++)
    {
        cJSON *page = page_to_json(&arr[i]);
        if (!page)
        {
            cJSON_Delete(root);
            return ESP_ERR_NO_MEM;
        }
        cJSON_AddItemToArray(pages, page);
    }

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json)
        return ESP_ERR_NO_MEM;

    esp_err_t err = um_storage_write_json(DASHBOARD_FILE, json);
    free(json);
    if (err != ESP_OK)
        ESP_LOGE(TAG, "Failed to write dashboard file: %s", esp_err_to_name(err));
    return err;
}

static int find_page_locked(uint8_t id)
{
    for (uint8_t i = 0; i < s_count; i++)
    {
        if (s_pages[i].id == id)
            return (int)i;
    }
    return -1;
}

static uint8_t next_free_id_locked(void)
{
    for (int id = 1; id <= 255; id++)
    {
        bool used = false;
        for (uint8_t i = 0; i < s_count; i++)
        {
            if (s_pages[i].id == (uint8_t)id)
            {
                used = true;
                break;
            }
        }
        if (!used)
            return (uint8_t)id;
    }
    return 0;
}

static void load_locked(void)
{
    s_count = 0;

    char *json = um_storage_read_json_string(DASHBOARD_FILE);
    if (!json)
    {
        ESP_LOGI(TAG, "No dashboard file, starting empty");
        return;
    }

    cJSON *root = cJSON_Parse(json);
    free(json);
    if (!cJSON_IsObject(root))
    {
        ESP_LOGW(TAG, "Invalid dashboard file, ignoring");
        cJSON_Delete(root);
        return;
    }

    cJSON *jversion = cJSON_GetObjectItem(root, "version");
    if (cJSON_IsNumber(jversion) && jversion->valueint > UM_DASHBOARD_VERSION)
    {
        ESP_LOGW(TAG, "Dashboard file version %d is newer than %d, best-effort load",
                 jversion->valueint, UM_DASHBOARD_VERSION);
    }

    cJSON *pages = cJSON_GetObjectItem(root, "pages");
    if (!cJSON_IsArray(pages))
    {
        ESP_LOGW(TAG, "Dashboard file has no pages array, ignoring");
        cJSON_Delete(root);
        return;
    }

    int count = cJSON_GetArraySize(pages);
    if (count > UM_DASHBOARD_PAGES_MAX)
    {
        ESP_LOGW(TAG, "Too many dashboard pages (%d), truncating to %d",
                 count, UM_DASHBOARD_PAGES_MAX);
        count = UM_DASHBOARD_PAGES_MAX;
    }

    for (int i = 0; i < count; i++)
    {
        cJSON *item = cJSON_GetArrayItem(pages, i);
        uint8_t id = 0;

        cJSON *jid = cJSON_GetObjectItem(item, "id");
        if (cJSON_IsNumber(jid) && jid->valueint > 0 && jid->valueint < 256)
            id = (uint8_t)jid->valueint;
        if (id == 0 || find_page_locked(id) >= 0)
            id = next_free_id_locked();

        um_dash_page_t page;
        if (parse_page(item, id, &page) != ESP_OK)
        {
            ESP_LOGW(TAG, "Skipping invalid dashboard page #%d", i);
            continue;
        }
        s_pages[s_count++] = page;
    }

    cJSON_Delete(root);
    ESP_LOGI(TAG, "Loaded %u dashboard page(s)", (unsigned)s_count);
}

/* ------------------------------------------------------------------ */
/* Инициализация                                                       */
/* ------------------------------------------------------------------ */

esp_err_t um_dashboard_init(void)
{
    if (s_lock)
        return ESP_OK;

    s_lock = xSemaphoreCreateMutex();
    if (!s_lock)
    {
        ESP_LOGE(TAG, "Failed to allocate mutex");
        return ESP_ERR_NO_MEM;
    }

    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    load_locked();
    xSemaphoreGive(s_lock);

    return ESP_OK;
}

/* ------------------------------------------------------------------ */
/* Чтение layout                                                       */
/* ------------------------------------------------------------------ */

char *um_dashboard_get_json(void)
{
    if (!s_lock)
        return NULL;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(DASHBOARD_LOCK_MS)) != pdTRUE)
        return NULL;

    cJSON *root = cJSON_CreateObject();
    cJSON *pages = root ? cJSON_AddArrayToObject(root, "pages") : NULL;
    if (!root || !pages)
    {
        xSemaphoreGive(s_lock);
        cJSON_Delete(root);
        return NULL;
    }

    cJSON_AddNumberToObject(root, "version", UM_DASHBOARD_VERSION);

    bool ok = true;
    for (uint8_t i = 0; i < s_count; i++)
    {
        cJSON *page = page_to_json(&s_pages[i]);
        if (!page)
        {
            ok = false;
            break;
        }
        cJSON_AddItemToArray(pages, page);
    }

    xSemaphoreGive(s_lock);

    if (!ok)
    {
        cJSON_Delete(root);
        return NULL;
    }

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json;
}

/* ------------------------------------------------------------------ */
/* Значения виджетов                                                   */
/* ------------------------------------------------------------------ */

static void add_state_item(cJSON *items, const char *src, cJSON *item)
{
    if (!item)
        return;
    cJSON_AddItemToObject(items, src, item);
}

static cJSON *error_item(const char *error)
{
    cJSON *item = cJSON_CreateObject();
    if (!item)
        return NULL;
    cJSON_AddBoolToObject(item, "ok", false);
    if (error)
        cJSON_AddStringToObject(item, "error", error);
    return item;
}

static cJSON *const_state_item(const char *src)
{
    const char *name = src + 6;
    um_const_t c;
    if (um_consts_get(name, &c) != ESP_OK)
        return error_item("not_found");

    cJSON *item = cJSON_CreateObject();
    if (!item)
        return NULL;

    cJSON_AddBoolToObject(item, "ok", true);
    cJSON_AddBoolToObject(item, "ro", false);
    if (c.type == UM_CONST_TYPE_BOOL)
    {
        cJSON_AddStringToObject(item, "kind", "bool");
        cJSON_AddBoolToObject(item, "value", c.value != 0.0);
        return item;
    }

    cJSON_AddStringToObject(item, "kind", "number");
    cJSON_AddNumberToObject(item, "value", c.value);
    if (c.has_min)
        cJSON_AddNumberToObject(item, "min", c.min);
    if (c.has_max)
        cJSON_AddNumberToObject(item, "max", c.max);
    if (c.has_step)
        cJSON_AddNumberToObject(item, "step", c.step);
    if (c.unit[0])
        cJSON_AddStringToObject(item, "unit", c.unit);
    return item;
}

#if UM_FEATURE_ENABLED(OPENTHERM)
/* Поля, которые можно менять через POST /api/dashboard/set. */
static bool ot_field_writable(const char *field)
{
    static const char *const writable[] = {
        "en", "ch_en", "ch2_en", "dhw_en", "otc_en",
        "ch_sp", "dhw_sp", "mod", "hcr",
    };
    for (size_t i = 0; i < sizeof(writable) / sizeof(writable[0]); i++)
    {
        if (strcmp(writable[i], field) == 0)
            return true;
    }
    return false;
}

static void add_ot_bounds(cJSON *item, cJSON *ot, const char *field)
{
    const char *bounds_name = NULL;
    if (strcmp(field, "ch_sp") == 0)
        bounds_name = "ch";
    else if (strcmp(field, "dhw_sp") == 0)
        bounds_name = "dhw";
    else if (strcmp(field, "hcr") == 0)
        bounds_name = "hcr";
    else if (strcmp(field, "mod") == 0)
    {
        cJSON_AddNumberToObject(item, "min", 0);
        cJSON_AddNumberToObject(item, "max", 100);
        cJSON_AddNumberToObject(item, "step", 1);
        return;
    }

    if (!bounds_name || !ot)
        return;

    cJSON *bounds = cJSON_GetObjectItemCaseSensitive(ot, "bounds");
    cJSON *range = bounds ? cJSON_GetObjectItemCaseSensitive(bounds, bounds_name) : NULL;
    cJSON *min = range ? cJSON_GetObjectItemCaseSensitive(range, "min") : NULL;
    cJSON *max = range ? cJSON_GetObjectItemCaseSensitive(range, "max") : NULL;
    if (cJSON_IsNumber(min))
        cJSON_AddNumberToObject(item, "min", min->valuedouble);
    if (cJSON_IsNumber(max))
        cJSON_AddNumberToObject(item, "max", max->valuedouble);
    if (cJSON_IsNumber(min) && cJSON_IsNumber(max))
        cJSON_AddNumberToObject(item, "step", 1);
}
#endif

#if UM_FEATURE_ENABLED(OPENTHERM)
/**
 * @brief Поле группы ot:panel: значение из статуса + ro + границы.
 */
static void panel_field(cJSON *fields, const char *name, cJSON *ot,
                        bool ro, const char *unit, const char *bounds_name)
{
    if (!fields || !ot || !name)
        return;

    cJSON *value = cJSON_GetObjectItemCaseSensitive(ot, name);
    if (!value)
        return;

    cJSON *copy = cJSON_Duplicate(value, true);
    if (!copy)
        return;

    cJSON *field = cJSON_CreateObject();
    if (!field)
    {
        cJSON_Delete(copy);
        return;
    }

    cJSON_AddItemToObject(field, "value", copy);
    cJSON_AddBoolToObject(field, "ro", ro);
    if (unit)
        cJSON_AddStringToObject(field, "unit", unit);

    if (bounds_name)
    {
        cJSON *bounds = cJSON_GetObjectItemCaseSensitive(ot, "bounds");
        cJSON *range = bounds ? cJSON_GetObjectItemCaseSensitive(bounds, bounds_name) : NULL;
        cJSON *min = range ? cJSON_GetObjectItemCaseSensitive(range, "min") : NULL;
        cJSON *max = range ? cJSON_GetObjectItemCaseSensitive(range, "max") : NULL;
        if (cJSON_IsNumber(min))
            cJSON_AddNumberToObject(field, "min", min->valuedouble);
        if (cJSON_IsNumber(max))
            cJSON_AddNumberToObject(field, "max", max->valuedouble);
        if (cJSON_IsNumber(min) && cJSON_IsNumber(max))
            cJSON_AddNumberToObject(field, "step", 1);
    }

    cJSON_AddItemToObject(fields, name, field);
}

/**
 * @brief Композитная карточка котла: уставки CH/DHW, температура, статус.
 */
static cJSON *ot_panel_state_item(cJSON *ot)
{
    if (!ot)
        return error_item("unavailable");

    cJSON *item = cJSON_CreateObject();
    cJSON *fields = item ? cJSON_AddObjectToObject(item, "fields") : NULL;
    if (!item || !fields)
    {
        cJSON_Delete(item);
        return NULL;
    }

    cJSON_AddBoolToObject(item, "ok", true);
    cJSON_AddStringToObject(item, "kind", "group");
    cJSON_AddBoolToObject(item, "ro", false);

    panel_field(fields, "ch_sp", ot, false, NULL, "ch");
    panel_field(fields, "dhw_sp", ot, false, NULL, "dhw");
    panel_field(fields, "ch_en", ot, false, NULL, NULL);
    panel_field(fields, "dhw_en", ot, false, NULL, NULL);
    panel_field(fields, "boiler_temperature", ot, true, "°C", NULL);
    panel_field(fields, "flame_on", ot, true, NULL, NULL);
    panel_field(fields, "is_fault", ot, true, NULL, NULL);
    panel_field(fields, "diagnostic", ot, true, NULL, NULL);
    panel_field(fields, "fault_code", ot, true, NULL, NULL);
    panel_field(fields, "faults", ot, true, NULL, NULL);
    panel_field(fields, "reset_available", ot, true, NULL, NULL);
    panel_field(fields, "reset_pending", ot, true, NULL, NULL);
    panel_field(fields, "reset_result", ot, true, NULL, NULL);

    /* Наличие ГВС живёт в supported_features, а не в корне статуса. */
    cJSON *supported = cJSON_GetObjectItemCaseSensitive(ot, "supported_features");
    cJSON *dhw_present = supported
                             ? cJSON_GetObjectItemCaseSensitive(supported, "dhw_present")
                             : NULL;
    if (cJSON_IsBool(dhw_present))
    {
        cJSON *field = cJSON_CreateObject();
        if (field)
        {
            cJSON_AddBoolToObject(field, "value", cJSON_IsTrue(dhw_present));
            cJSON_AddBoolToObject(field, "ro", true);
            cJSON_AddItemToObject(fields, "dhw_present", field);
        }
    }

    return item;
}

#endif // UM_FEATURE_ENABLED(OPENTHERM)

static cJSON *ot_state_item(const char *src, cJSON *ot)
{
#if !UM_FEATURE_ENABLED(OPENTHERM)
    (void)ot;
    (void)src;
    return error_item("unsupported");
#else
    const char *field = src + 3;
    if (strcmp(field, "panel") == 0)
        return ot_panel_state_item(ot);

    if (!ot)
        return error_item("unavailable");

    cJSON *value = cJSON_GetObjectItemCaseSensitive(ot, field);
    if (!value)
        return error_item("not_found");

    cJSON *item = cJSON_CreateObject();
    if (!item)
        return NULL;

    cJSON *copy = cJSON_Duplicate(value, true);
    if (!copy)
    {
        cJSON_Delete(item);
        return NULL;
    }

    cJSON_AddBoolToObject(item, "ok", true);
    cJSON_AddStringToObject(item, "kind", cJSON_IsBool(value) ? "bool" : "number");
    cJSON_AddItemToObject(item, "value", copy);
    cJSON_AddBoolToObject(item, "ro", !ot_field_writable(field));
    add_ot_bounds(item, ot, field);
    return item;
#endif
}

char *um_dashboard_state_json(void)
{
    if (!s_lock)
        return NULL;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(DASHBOARD_LOCK_MS)) != pdTRUE)
        return NULL;

    cJSON *items = cJSON_CreateObject();
    bool ok = items != NULL;

#if UM_FEATURE_ENABLED(OPENTHERM)
    /* Разбираем статус OT один раз и только если в layout есть ot:-карточки. */
    cJSON *ot = NULL;
    bool has_ot = false;
    for (uint8_t p = 0; ok && p < s_count && !has_ot; p++)
    {
        for (uint8_t c = 0; c < s_pages[p].count; c++)
        {
            if (strncmp(s_pages[p].cards[c].src, "ot:", 3) == 0)
            {
                has_ot = true;
                break;
            }
        }
    }
    if (has_ot)
    {
        char *json = um_ot_get_status_json();
        if (json)
        {
            ot = cJSON_Parse(json);
            free(json);
        }
    }
#else
    cJSON *ot = NULL;
#endif

    for (uint8_t p = 0; ok && p < s_count; p++)
    {
        for (uint8_t c = 0; ok && c < s_pages[p].count; c++)
        {
            const char *src = s_pages[p].cards[c].src;
            if (cJSON_GetObjectItemCaseSensitive(items, src))
                continue; // одинаковые src встречаются на разных страницах

            cJSON *item;
            if (strncmp(src, "const:", 6) == 0)
                item = const_state_item(src);
            else
                item = ot_state_item(src, ot);

            if (!item)
                ok = false;
            else
                add_state_item(items, src, item);
        }
    }

    xSemaphoreGive(s_lock);

#if UM_FEATURE_ENABLED(OPENTHERM)
    cJSON_Delete(ot);
#endif

    if (!ok)
    {
        cJSON_Delete(items);
        return NULL;
    }

    cJSON *root = cJSON_CreateObject();
    if (!root)
    {
        cJSON_Delete(items);
        return NULL;
    }

    cJSON_AddNumberToObject(root, "version", UM_DASHBOARD_VERSION);
    cJSON_AddNumberToObject(root, "ts", (double)(esp_timer_get_time() / 1000));
    cJSON_AddItemToObject(root, "items", items);

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json;
}

/* ------------------------------------------------------------------ */
/* Изменение layout                                                    */
/* ------------------------------------------------------------------ */

esp_err_t um_dashboard_page_add(cJSON *page, uint8_t *out_id)
{
    if (!page || !out_id)
        return ESP_ERR_INVALID_ARG;

    /* Разбор до захвата лока: ошибка не должна менять состояние. */
    um_dash_page_t parsed;
    esp_err_t err = parse_page(page, 0, &parsed);
    if (err != ESP_OK)
        return err;

    if (!s_lock)
        return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(DASHBOARD_LOCK_MS)) != pdTRUE)
        return ESP_ERR_TIMEOUT;

    if (s_count >= UM_DASHBOARD_PAGES_MAX)
    {
        xSemaphoreGive(s_lock);
        ESP_LOGW(TAG, "Max dashboard pages reached (%d)", UM_DASHBOARD_PAGES_MAX);
        return ESP_ERR_NO_MEM;
    }

    uint8_t id = next_free_id_locked();
    if (id == 0)
    {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }
    parsed.id = id;

    um_dash_page_t *tx = malloc(sizeof(s_pages));
    if (!tx)
    {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }
    memcpy(tx, s_pages, sizeof(s_pages));
    tx[s_count] = parsed;
    err = write_locked(tx, (uint8_t)(s_count + 1));
    if (err == ESP_OK)
    {
        memcpy(s_pages, tx, sizeof(s_pages));
        s_count++;
        *out_id = id;
    }

    free(tx);
    xSemaphoreGive(s_lock);
    if (err == ESP_OK)
        ESP_LOGI(TAG, "Page %u added (cards %u)", (unsigned)id, (unsigned)parsed.count);
    return err;
}

esp_err_t um_dashboard_page_put(uint8_t id, cJSON *page)
{
    if (id == 0 || !page)
        return ESP_ERR_INVALID_ARG;

    um_dash_page_t parsed;
    esp_err_t err = parse_page(page, id, &parsed);
    if (err != ESP_OK)
        return err;

    if (!s_lock)
        return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(DASHBOARD_LOCK_MS)) != pdTRUE)
        return ESP_ERR_TIMEOUT;

    int idx = find_page_locked(id);
    if (idx < 0)
    {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_FOUND;
    }

    um_dash_page_t *tx = malloc(sizeof(s_pages));
    if (!tx)
    {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }
    memcpy(tx, s_pages, sizeof(s_pages));
    tx[idx] = parsed;
    err = write_locked(tx, s_count);
    if (err == ESP_OK)
        memcpy(s_pages, tx, sizeof(s_pages));

    free(tx);
    xSemaphoreGive(s_lock);
    if (err == ESP_OK)
        ESP_LOGI(TAG, "Page %u updated (cards %u)", (unsigned)id, (unsigned)parsed.count);
    return err;
}

esp_err_t um_dashboard_page_delete(uint8_t id)
{
    if (id == 0)
        return ESP_ERR_INVALID_ARG;

    if (!s_lock)
        return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(DASHBOARD_LOCK_MS)) != pdTRUE)
        return ESP_ERR_TIMEOUT;

    int idx = find_page_locked(id);
    if (idx < 0)
    {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NOT_FOUND;
    }

    um_dash_page_t *tx = malloc(sizeof(s_pages));
    if (!tx)
    {
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }
    memcpy(tx, s_pages, sizeof(s_pages));
    for (uint8_t i = (uint8_t)idx; i + 1 < s_count; i++)
        tx[i] = tx[i + 1];
    memset(&tx[s_count - 1], 0, sizeof(tx[0]));

    esp_err_t err = write_locked(tx, (uint8_t)(s_count - 1));
    if (err == ESP_OK)
    {
        memcpy(s_pages, tx, sizeof(s_pages));
        s_count--;
    }

    free(tx);
    xSemaphoreGive(s_lock);
    if (err == ESP_OK)
        ESP_LOGI(TAG, "Page %u deleted", (unsigned)id);
    return err;
}

esp_err_t um_dashboard_set_order(cJSON *ids)
{
    if (!cJSON_IsArray(ids))
        return ESP_ERR_INVALID_ARG;

    if (!s_lock)
        return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(DASHBOARD_LOCK_MS)) != pdTRUE)
        return ESP_ERR_TIMEOUT;

    int n = cJSON_GetArraySize(ids);
    if (n != s_count || n > UM_DASHBOARD_PAGES_MAX)
    {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_ARG;
    }

    bool used[256] = {false};
    uint8_t order[UM_DASHBOARD_PAGES_MAX];
    esp_err_t err = ESP_OK;

    for (int i = 0; i < n; i++)
    {
        cJSON *el = cJSON_GetArrayItem(ids, i);
        if (!cJSON_IsNumber(el))
        {
            err = ESP_ERR_INVALID_ARG;
            break;
        }
        int v = el->valueint;
        if (v < 1 || v > 255 || used[v] || find_page_locked((uint8_t)v) < 0)
        {
            err = ESP_ERR_INVALID_ARG;
            break;
        }
        used[v] = true;
        order[i] = (uint8_t)v;
    }

    if (err == ESP_OK)
    {
        um_dash_page_t *tx = malloc(sizeof(s_pages));
        if (!tx)
        {
            xSemaphoreGive(s_lock);
            return ESP_ERR_NO_MEM;
        }
        for (int i = 0; i < n; i++)
            tx[i] = s_pages[find_page_locked(order[i])];
        err = write_locked(tx, (uint8_t)n);
        if (err == ESP_OK)
            memcpy(s_pages, tx, sizeof(s_pages));
        free(tx);
    }

    xSemaphoreGive(s_lock);
    if (err == ESP_OK)
        ESP_LOGI(TAG, "Page order updated (%d pages)", n);
    return err;
}

esp_err_t um_dashboard_reset(void)
{
    if (!s_lock)
        return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(DASHBOARD_LOCK_MS)) != pdTRUE)
        return ESP_ERR_TIMEOUT;

    esp_err_t err = write_locked(s_pages, 0);
    if (err == ESP_OK)
    {
        memset(s_pages, 0, sizeof(s_pages));
        s_count = 0;
    }

    xSemaphoreGive(s_lock);
    if (err == ESP_OK)
        ESP_LOGI(TAG, "Dashboard reset");
    return err;
}

/* ------------------------------------------------------------------ */
/* Изменение значений                                                  */
/* ------------------------------------------------------------------ */

#if UM_FEATURE_ENABLED(OPENTHERM)
static bool json_to_bool(cJSON *value, bool *out)
{
    if (cJSON_IsBool(value))
    {
        *out = cJSON_IsTrue(value);
        return true;
    }
    if (cJSON_IsNumber(value) && (value->valuedouble == 0.0 || value->valuedouble == 1.0))
    {
        *out = value->valuedouble != 0.0;
        return true;
    }
    return false;
}

static esp_err_t apply_ot_value(const char *field, cJSON *value)
{
    if (!um_ot_is_initialized())
        return ESP_ERR_INVALID_STATE;

    if (strcmp(field, "en") == 0)
    {
        bool v;
        if (!json_to_bool(value, &v))
            return ESP_ERR_INVALID_ARG;
        um_ot_set_active(v);
        return ESP_OK;
    }
    if (strcmp(field, "ch_en") == 0)
    {
        bool v;
        if (!json_to_bool(value, &v))
            return ESP_ERR_INVALID_ARG;
        return um_ot_set_ch_en(v);
    }
    if (strcmp(field, "ch2_en") == 0)
    {
        bool v;
        if (!json_to_bool(value, &v))
            return ESP_ERR_INVALID_ARG;
        um_ot_set_ch2(v);
        return ESP_OK;
    }
    if (strcmp(field, "dhw_en") == 0)
    {
        bool v;
        if (!json_to_bool(value, &v))
            return ESP_ERR_INVALID_ARG;
        return um_ot_set_dhw_en(v);
    }
    if (strcmp(field, "otc_en") == 0)
    {
        bool v;
        if (!json_to_bool(value, &v))
            return ESP_ERR_INVALID_ARG;
        um_ot_set_otc_en(v);
        return ESP_OK;
    }

    if (!cJSON_IsNumber(value))
        return ESP_ERR_INVALID_ARG;

    double v = value->valuedouble;
    if (strcmp(field, "ch_sp") == 0)
        um_ot_set_ch_setpoint((uint8_t)v);
    else if (strcmp(field, "dhw_sp") == 0)
        um_ot_set_dhw_setpoint((uint8_t)v);
    else if (strcmp(field, "mod") == 0)
        um_ot_set_modulation_level((int)v);
    else if (strcmp(field, "hcr") == 0)
        um_ot_set_heat_curve_ratio((int)v);
    else
        return ESP_ERR_NOT_SUPPORTED;

    return ESP_OK;
}
#endif

esp_err_t um_dashboard_set_items(cJSON *items, cJSON **result)
{
    if (!cJSON_IsArray(items) || !result)
        return ESP_ERR_INVALID_ARG;

    int count = cJSON_GetArraySize(items);
    if (count <= 0 || count > UM_DASHBOARD_ITEMS_MAX)
        return ESP_ERR_INVALID_ARG;

    cJSON *root = cJSON_CreateObject();
    cJSON *out = root ? cJSON_AddObjectToObject(root, "items") : NULL;
    if (!root || !out)
    {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }

#if UM_FEATURE_ENABLED(OPENTHERM)
    /* Статус OT нужен, чтобы вернуть полное состояние изменённых виджетов. */
    cJSON *ot = NULL;
    bool ot_parsed = false;
#else
    cJSON *ot = NULL;
#endif

    for (int i = 0; i < count; i++)
    {
        cJSON *el = cJSON_GetArrayItem(items, i);
        cJSON *jsrc = cJSON_IsObject(el) ? cJSON_GetObjectItem(el, "src") : NULL;
        cJSON *jvalue = cJSON_IsObject(el) ? cJSON_GetObjectItem(el, "value") : NULL;

        if (!cJSON_IsString(jsrc) || !src_is_valid(jsrc->valuestring) || !jvalue)
        {
            cJSON_AddItemToObject(out, cJSON_IsString(jsrc) ? jsrc->valuestring : "?",
                                  error_item("invalid"));
            continue;
        }

        const char *src = jsrc->valuestring;
        esp_err_t err = ESP_ERR_NOT_SUPPORTED;

        if (strncmp(src, "const:", 6) == 0)
        {
            double value = 0.0;
            if (cJSON_IsNumber(jvalue))
                value = jvalue->valuedouble;
            else if (cJSON_IsBool(jvalue))
                value = cJSON_IsTrue(jvalue) ? 1.0 : 0.0;
            else
            {
                cJSON_AddItemToObject(out, src, error_item("invalid"));
                continue;
            }
            err = um_consts_set_value(src + 6, value);
        }
        else if (strncmp(src, "ot:", 3) == 0)
        {
#if UM_FEATURE_ENABLED(OPENTHERM)
            err = apply_ot_value(src + 3, jvalue);
#else
            err = ESP_ERR_NOT_SUPPORTED;
#endif
        }

        cJSON *item = NULL;
        if (err == ESP_OK)
        {
            /* Ниже фронт обновляет состояние карточки; отдаём полный элемент
             * (value/kind/min/max/unit), иначе он потеряет метаданные и,
             * например, слайдер превратится в поле ввода. */
#if UM_FEATURE_ENABLED(OPENTHERM)
            if (strncmp(src, "ot:", 3) == 0 && !ot_parsed)
            {
                ot_parsed = true;
                char *json = um_ot_get_status_json();
                if (json)
                {
                    ot = cJSON_Parse(json);
                    free(json);
                }
            }
#endif
            if (strncmp(src, "const:", 6) == 0)
                item = const_state_item(src);
            else
                item = ot_state_item(src, ot);

            /* Неудачный резолв не должен превращать успешный set в ошибку. */
            if (item && !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(item, "ok")))
            {
                cJSON_Delete(item);
                item = NULL;
            }
        }

        if (!item)
        {
            item = cJSON_CreateObject();
            if (!item)
            {
                cJSON_Delete(root);
#if UM_FEATURE_ENABLED(OPENTHERM)
                cJSON_Delete(ot);
#endif
                return ESP_ERR_NO_MEM;
            }
            cJSON_AddBoolToObject(item, "ok", err == ESP_OK);
        }

        if (err != ESP_OK)
        {
            const char *reason = "failed";
            if (err == ESP_ERR_INVALID_ARG || err == ESP_ERR_INVALID_STATE)
                reason = (err == ESP_ERR_INVALID_STATE) ? "not_ready" : "invalid";
            else if (err == ESP_ERR_NOT_FOUND)
                reason = "not_found";
            else if (err == ESP_ERR_NOT_SUPPORTED)
                reason = "unsupported";
            cJSON_AddStringToObject(item, "error", reason);
            ESP_LOGW(TAG, "Set %s failed: %s", src, esp_err_to_name(err));
        }
        cJSON_AddItemToObject(out, src, item);
    }

#if UM_FEATURE_ENABLED(OPENTHERM)
    cJSON_Delete(ot);
#endif

    *result = root;
    return ESP_OK;
}
