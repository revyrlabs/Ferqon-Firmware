/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: Copyright (c) 2026 Revyr Labs */
/**
 * board_config.h
 * --------------
 * Board-specific configuration for Ferqon firmware.
 *
 * This header wraps the generated platform_caps.h so driver code continues
 * to use the board config macro names (FERQON_PIN_MAX, FERQON_ADC_PIN, etc.).
 * All board constants are sourced from the board YAML via platform_caps.h.
 */

#ifndef FERQON_BOARD_CONFIG_H
#define FERQON_BOARD_CONFIG_H

#include "platform_caps.h"

/* Map generated platform capability names to the board config names. */
#define FERQON_PIN_MAX          FERQON_MAX_GPIO
#define FERQON_ADC_CHANNEL_MAX  (FERQON_ADC_PIN_COUNT - 1)
#define FERQON_ADC_PIN(channel) (FERQON_ADC_PINS[channel])

/* Shared ADC conversion used by one-shot reads and streamed capture. */
static inline uint16_t ferqon_adc_raw_to_mv(int raw) {
    return (uint16_t)((raw * FERQON_ADC_VREF_MV) /
                      ((1 << FERQON_ADC_RESOLUTION) - 1));
}

/* Compile-time assertions to catch configuration errors. */
#if FERQON_PIN_MAX < 0 || FERQON_PIN_MAX > 255
    #error "FERQON_PIN_MAX must be between 0 and 255"
#endif

#endif /* FERQON_BOARD_CONFIG_H */
