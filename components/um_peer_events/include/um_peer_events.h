// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

#ifndef UM_PEER_EVENTS_H
#define UM_PEER_EVENTS_H

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C"
{
#endif

/** UDP-порт для событий доверенных устройств (не совпадает с syslog). */
#define UM_PEER_EVENT_PORT 5140

/** Период heartbeat: рассылка последних известных значений по UDP. */
#define UM_PEER_EVENT_HEARTBEAT_MS 60000

    /**
     * @brief Запустить publisher и listener peer-событий.
     *
     * Вызывать после um_network_init(): UDP-сокеты требуют готового TCP/IP стека.
     * Подписка automations на UMNI_EVENT_PEER_SENSOR_CHANGED уже создана к этому
     * моменту (um_automations_init() вызывается раньше).
     * Publisher фильтрует датчики по правам доверенного устройства
     * (`um_trust_peer_has()`), listener проверяет HMAC из `um_trust`.
     */
    esp_err_t um_peer_events_init(void);

#ifdef __cplusplus
}
#endif

#endif // UM_PEER_EVENTS_H
