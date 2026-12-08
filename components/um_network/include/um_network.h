// SPDX-FileCopyrightText: 2026 Mikhail Sazanov <m@sazanof.ru>
// SPDX-License-Identifier: AGPL-3.0-only

#ifndef UM_NETWORK_H
#define UM_NETWORK_H

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C"
{
#endif
    esp_err_t um_network_init(void);

    esp_err_t um_network_stop(void);

#ifdef __cplusplus
}
#endif

#endif