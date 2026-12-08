// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

/**
 * @file um_switch_guard.h
 * @brief Простая программная защита от слишком частых переключений
 *
 * Хедер подключается напрямую (без отдельного компонента): папка configs/
 * уже добавлена в глобальные include-пути в корневом CMakeLists.txt.
 * Время считается в тиках FreeRTOS, чтобы не требовать зависимость esp_timer.
 *
 * Использование: по одному экземпляру um_switch_guard_t на канал/устройство.
 * Проверка делается в task-контексте до изменения состояния и публикации
 * события. Вызовы из разных задач защищаются внешним portMUX на стороне
 * компонента (секция portENTER_CRITICAL вокруг um_switch_guard_allow()).
 */

#ifndef UM_SWITCH_GUARD_H
#define UM_SWITCH_GUARD_H

#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/** Период публикации предупреждения об отклонённой команде, мс */
#define UM_SWITCH_GUARD_WARN_PERIOD_MS 1000

typedef struct
{
    bool valid;              // Было ли уже принято переключение
    TickType_t last_tick;    // Время последнего принятого переключения
    TickType_t last_warn_tick; // Время последнего предупреждения в логе
} um_switch_guard_t;

/** Сбросить состояние защиты (например, при переинициализации) */
static inline void um_switch_guard_reset(um_switch_guard_t *guard)
{
    guard->valid = false;
    guard->last_tick = 0;
    guard->last_warn_tick = 0;
}

/**
 * Разрешить ли переключение.
 *
 * @param guard  состояние защиты конкретного канала
 * @param gap_ms минимальная пауза между принятыми переключениями; 0 — защита выключена
 * @return true — переключение разрешено и его время запомнено; false — слишком рано
 */
static inline bool um_switch_guard_allow(um_switch_guard_t *guard, int gap_ms)
{
    if (gap_ms <= 0)
    {
        return true;
    }

    TickType_t now = xTaskGetTickCount();
    TickType_t gap_ticks = pdMS_TO_TICKS(gap_ms);
    if (guard->valid && (now - guard->last_tick) < gap_ticks)
    {
        return false;
    }

    guard->valid = true;
    guard->last_tick = now;
    return true;
}

/**
 * Нужно ли логировать отказ: не чаще одного раза в UM_SWITCH_GUARD_WARN_PERIOD_MS.
 * Защищает сам лог от DDoS-записей при пачке отклонённых команд.
 */
static inline bool um_switch_guard_log_tick(um_switch_guard_t *guard)
{
    TickType_t now = xTaskGetTickCount();
    if (guard->last_warn_tick != 0 &&
        (now - guard->last_warn_tick) < pdMS_TO_TICKS(UM_SWITCH_GUARD_WARN_PERIOD_MS))
    {
        return false;
    }
    guard->last_warn_tick = now;
    return true;
}

#endif /* UM_SWITCH_GUARD_H */
