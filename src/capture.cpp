/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: Copyright (c) 2026 Revyr Labs */
/* Software capture driver v1: timestamped ADC samples and GPIO edge events.
 *
 * The driver favors correctness and bounded memory over cycle accuracy. It
 * samples ADC channels on a software schedule and polls selected GPIO pins in
 * the main loop. Samples enter a ring buffer and are drained as batched
 * SAMPLES EVENT frames; capture_stop and duration expiry stop collection while
 * already queued samples finish draining.
 */
#include "capture.h"
#include "board_config.h"
#include "dispatcher.h"
#include "ferqon_hal.h"
#include "ferqon_helpers.h"

#include <string.h>

#define FERQON_CAPTURE_PARAM_BYTES 17
#define FERQON_CAPTURE_MAX_RATE_HZ 10000UL
/* Keep the capture ring within small-memory boards while leaving room for
 * bursty host draining on RP2040/ESP32-class targets. */
#if defined(FERQON_BOARD_MEGA2560)
#define FERQON_CAPTURE_RING_CAPACITY 128U
#else
#define FERQON_CAPTURE_RING_CAPACITY 1024U
#endif
#define FERQON_CAPTURE_RING_USABLE (FERQON_CAPTURE_RING_CAPACITY - 1U)
#define FERQON_CAPTURE_BATCH_MAX_ENTRIES 20U
#define FERQON_CAPTURE_HEADER_BYTES 10U
#define FERQON_CAPTURE_ADC_ENTRY_BYTES 7U
#define FERQON_CAPTURE_GPIO_ENTRY_BYTES 6U
#define FERQON_CAPTURE_UNKNOWN_LEVEL 0xFFU

#define FERQON_CAPTURE_GPIO_LOW 0U
#define FERQON_CAPTURE_GPIO_HIGH 1U
#define FERQON_CAPTURE_GPIO_RISING 2U
#define FERQON_CAPTURE_GPIO_FALLING 3U

typedef enum {
    FERQON_CAPTURE_ENTRY_ADC = 1,
    FERQON_CAPTURE_ENTRY_GPIO = 2
} ferqon_capture_entry_kind_t;

typedef struct {
    uint32_t timestamp_us;
    uint16_t value;
    uint8_t id;
    uint8_t kind;
} ferqon_capture_entry_t;

static ferqon_capture_entry_t s_ring[FERQON_CAPTURE_RING_CAPACITY];
static uint16_t s_head;
static uint16_t s_tail;
static uint16_t s_capacity;
static uint32_t s_dropped;

static bool s_active;
static bool s_collecting;
static bool s_triggered;
static uint32_t s_sequence;
static uint32_t s_gpio_pin_mask;
static uint8_t s_adc_channel_mask;
static uint8_t s_trigger_mode;
static uint8_t s_trigger_pin;
static uint32_t s_interval_us;
static uint32_t s_duration_us;
static uint32_t s_start_us;
static uint32_t s_next_sample_us;
static uint8_t s_gpio_last[32];

static bool time_reached(uint32_t now, uint32_t target) {
    return (int32_t)(now - target) >= 0;
}

static uint16_t ring_count(void) {
    return (uint16_t)((s_head - s_tail) % FERQON_CAPTURE_RING_CAPACITY);
}

static bool ring_push(uint8_t kind, uint8_t id, uint32_t timestamp_us, uint16_t value) {
    if (ring_count() >= s_capacity) {
        s_dropped++;
        return false;
    }
    ferqon_capture_entry_t *entry = &s_ring[s_head];
    entry->kind = kind;
    entry->id = id;
    entry->timestamp_us = timestamp_us;
    entry->value = value;
    s_head = (uint16_t)((s_head + 1) % FERQON_CAPTURE_RING_CAPACITY);
    return true;
}

static bool ring_pop(ferqon_capture_entry_t *entry) {
    if (s_tail == s_head) return false;
    *entry = s_ring[s_tail];
    s_tail = (uint16_t)((s_tail + 1) % FERQON_CAPTURE_RING_CAPACITY);
    return true;
}

static void ring_clear(void) {
    s_head = 0;
    s_tail = 0;
    s_dropped = 0;
}

static bool selected_gpio_pin_valid(uint8_t pin) {
    return pin <= FERQON_PIN_MAX && ferqon_cap_pin_is_valid(pin) &&
           !ferqon_cap_pin_is_reserved(pin);
}

static bool validate_masks(uint8_t seq, uint8_t cmd_id, uint8_t adc_mask,
                           uint32_t gpio_mask, bool *already_responded) {
    for (uint8_t channel = 0; channel < 8; channel++) {
        if ((adc_mask & (uint8_t)(1U << channel)) == 0) continue;
        if (channel > FERQON_ADC_CHANNEL_MAX) {
            REPLY_ERROR(seq, cmd_id, FERQON_ERR_UNSUPPORTED_PIN, FERQON_ECAT_COMMAND,
                        false, channel, NULL, 0);
        }
    }
    for (uint8_t pin = 0; pin < 32; pin++) {
        if ((gpio_mask & (1UL << pin)) == 0) continue;
        if (!selected_gpio_pin_valid(pin)) {
            REPLY_ERROR(seq, cmd_id, FERQON_ERR_UNSUPPORTED_PIN, FERQON_ECAT_COMMAND,
                        false, pin, NULL, 0);
        }
    }
    (void)already_responded;
    return false;
}

static void enqueue_initial_gpio_levels(uint32_t timestamp_us) {
    for (uint8_t pin = 0; pin < 32; pin++) {
        if ((s_gpio_pin_mask & (1UL << pin)) == 0) continue;
        uint8_t level = (uint8_t)(ferqon_hal_gpio_read(pin) ? 1 : 0);
        s_gpio_last[pin] = level;
        ring_push(FERQON_CAPTURE_ENTRY_GPIO, pin, timestamp_us, level);
    }
}

static void capture_arm(uint32_t timestamp_us) {
    s_triggered = true;
    s_collecting = true;
    s_start_us = timestamp_us;
    s_next_sample_us = timestamp_us;
    enqueue_initial_gpio_levels(timestamp_us);
}

static void capture_stop_collecting(void) {
    s_collecting = false;
}

static void capture_finish_if_drained(void) {
    if (!s_collecting && s_tail == s_head) {
        s_active = false;
        s_triggered = false;
    }
}

static void capture_poll_gpio(uint32_t timestamp_us) {
    for (uint8_t pin = 0; pin < 32; pin++) {
        if ((s_gpio_pin_mask & (1UL << pin)) == 0) continue;
        uint8_t level = (uint8_t)(ferqon_hal_gpio_read(pin) ? 1 : 0);
        uint8_t previous = s_gpio_last[pin];
        if (previous == FERQON_CAPTURE_UNKNOWN_LEVEL || previous == level) {
            s_gpio_last[pin] = level;
            continue;
        }
        s_gpio_last[pin] = level;
        uint8_t event = level ? FERQON_CAPTURE_GPIO_RISING : FERQON_CAPTURE_GPIO_FALLING;
        ring_push(FERQON_CAPTURE_ENTRY_GPIO, pin, timestamp_us, event);
    }
}

static void capture_sample_adc(uint32_t timestamp_us) {
    for (uint8_t channel = 0; channel <= FERQON_ADC_CHANNEL_MAX; channel++) {
        if ((s_adc_channel_mask & (uint8_t)(1U << channel)) == 0) continue;
        uint16_t mv = ferqon_adc_raw_to_mv(ferqon_hal_adc_read(FERQON_ADC_PIN(channel)));
        ring_push(FERQON_CAPTURE_ENTRY_ADC, channel, timestamp_us, mv);
    }
}

static void capture_drain(void) {
    if (s_tail == s_head) return;

    uint8_t body[FERQON_CAPTURE_HEADER_BYTES +
                 FERQON_CAPTURE_BATCH_MAX_ENTRIES * FERQON_CAPTURE_ADC_ENTRY_BYTES];
    ferqon_capture_entry_t first;
    if (!ring_pop(&first)) return;

    uint8_t adc_count = 0;
    uint8_t gpio_count = 0;
    uint8_t offset = FERQON_CAPTURE_HEADER_BYTES;
    wr_u32_le(&body[0], s_sequence);
    wr_u32_le(&body[4], first.timestamp_us);

    ferqon_capture_entry_t entries[FERQON_CAPTURE_BATCH_MAX_ENTRIES];
    uint8_t entry_count = 0;
    entries[entry_count++] = first;
    while (entry_count < FERQON_CAPTURE_BATCH_MAX_ENTRIES &&
           ring_pop(&entries[entry_count])) {
        entry_count++;
    }

    for (uint8_t index = 0; index < entry_count; index++) {
        const ferqon_capture_entry_t *entry = &entries[index];
        if (entry->kind != FERQON_CAPTURE_ENTRY_ADC) continue;
        uint32_t delta = entry->timestamp_us - first.timestamp_us;
        body[offset++] = entry->id;
        wr_u32_le(&body[offset], delta);
        offset += 4;
        wr_u16_le(&body[offset], entry->value);
        offset += 2;
        adc_count++;
    }
    for (uint8_t index = 0; index < entry_count; index++) {
        const ferqon_capture_entry_t *entry = &entries[index];
        if (entry->kind != FERQON_CAPTURE_ENTRY_GPIO) continue;
        uint32_t delta = entry->timestamp_us - first.timestamp_us;
        body[offset++] = entry->id;
        wr_u32_le(&body[offset], delta);
        offset += 4;
        body[offset++] = (uint8_t)entry->value;
        gpio_count++;
    }

    body[8] = adc_count;
    body[9] = gpio_count;
    ferqon_send_event(FERQON_CAPTURE_EVENT_SAMPLES, body, offset);
    s_sequence++;
}

void ferqon_capture_service(void) {
    if (!s_active) return;
    uint32_t now = (uint32_t)ferqon_hal_micros();

    if (!s_triggered) {
        uint8_t level = (uint8_t)(ferqon_hal_gpio_read(s_trigger_pin) ? 1 : 0);
        uint8_t previous = s_gpio_last[s_trigger_pin];
        s_gpio_last[s_trigger_pin] = level;
        if (previous != FERQON_CAPTURE_UNKNOWN_LEVEL && previous != level) {
            bool rising = level != 0;
            if ((s_trigger_mode == 1 && rising) || (s_trigger_mode == 2 && !rising)) {
                capture_arm(now);
                ring_push(FERQON_CAPTURE_ENTRY_GPIO, s_trigger_pin, now,
                          rising ? FERQON_CAPTURE_GPIO_RISING : FERQON_CAPTURE_GPIO_FALLING);
            }
        }
    }

    if (s_collecting && s_triggered) {
        capture_poll_gpio(now);
        if (time_reached(now, s_next_sample_us)) {
            s_next_sample_us += s_interval_us;
            capture_sample_adc(now);
        }
    }

    if (s_collecting && s_triggered && s_duration_us != 0 &&
        (uint32_t)(now - s_start_us) >= s_duration_us) {
        capture_stop_collecting();
    }

    capture_drain();
    capture_finish_if_drained();
}

static bool capture_start_handler(uint8_t seq, uint8_t cmd_id,
                                  const uint8_t *params, uint8_t param_len,
                                  uint8_t *response, uint8_t *response_len,
                                  bool *already_responded) {
    (void)response;
    *response_len = 0;
    if (param_len != FERQON_CAPTURE_PARAM_BYTES) {
        REPLY_INVALID_PARAMS_STR(seq, cmd_id, "invalid param length");
    }
    if (s_active) {
        REPLY_ERROR(seq, cmd_id, FERQON_ERR_BUSY, FERQON_ECAT_COMMAND,
                    true, 0, NULL, 0);
    }

    uint32_t sample_rate_hz = rd_u32_le(params);
    uint8_t adc_mask = params[4];
    uint32_t gpio_mask = rd_u32_le(params + 5);
    uint32_t duration_ms = rd_u32_le(params + 9);
    uint16_t buffer_size = rd_u16_le(params + 13);
    uint8_t trigger_mode = params[15];
    uint8_t trigger_pin = params[16];

    uint8_t gpio_count = 0;
    for (uint8_t pin = 0; pin < 32; pin++) {
        if ((gpio_mask & (1UL << pin)) != 0) gpio_count++;
    }
    uint8_t min_buffer_entries = (uint8_t)(gpio_count + (trigger_mode == 0 ? 0 : 1));
    if (sample_rate_hz == 0 || sample_rate_hz > FERQON_CAPTURE_MAX_RATE_HZ ||
        buffer_size == 0 || buffer_size > FERQON_CAPTURE_RING_USABLE ||
        buffer_size < min_buffer_entries ||
        (adc_mask == 0 && gpio_mask == 0) || trigger_mode > 2 || trigger_pin >= 32) {
        REPLY_INVALID_PARAMS(seq, cmd_id);
    }
    if (trigger_mode != 0 && (gpio_mask & (1UL << trigger_pin)) == 0) {
        REPLY_INVALID_PARAMS_STR(seq, cmd_id, "trigger pin not selected");
    }
    if (validate_masks(seq, cmd_id, adc_mask, gpio_mask, already_responded)) {
        return true;
    }

    /* Capture pins in their configured mode. Reconfiguring them as plain
     * inputs would disturb outputs and pull-up/pull-down bias owned by the
     * user's test setup. */
    for (uint8_t pin = 0; pin < 32; pin++) {
        s_gpio_last[pin] = FERQON_CAPTURE_UNKNOWN_LEVEL;
    }

    ring_clear();
    s_sequence = 0;
    s_adc_channel_mask = adc_mask;
    s_gpio_pin_mask = gpio_mask;
    s_trigger_mode = trigger_mode;
    s_trigger_pin = trigger_pin;
    s_interval_us = (uint32_t)(1000000UL / sample_rate_hz);
    if (s_interval_us == 0) s_interval_us = 1;
    s_duration_us = duration_ms * 1000UL;
    s_capacity = buffer_size;
    s_triggered = false;
    /* Stay open while waiting for an edge trigger; otherwise the drain
     * finalizer would see an empty ring and retire the capture immediately. */
    s_collecting = true;
    s_active = true;

    uint32_t now = (uint32_t)ferqon_hal_micros();
    if (trigger_mode == 0) {
        capture_arm(now);
    } else {
        s_gpio_last[trigger_pin] = (uint8_t)(ferqon_hal_gpio_read(trigger_pin) ? 1 : 0);
    }
    return true;
}

static bool capture_stop_handler(uint8_t seq, uint8_t cmd_id,
                                 const uint8_t *params, uint8_t param_len,
                                 uint8_t *response, uint8_t *response_len,
                                 bool *already_responded) {
    (void)seq; (void)cmd_id; (void)params; (void)response; (void)already_responded;
    *response_len = 0;
    if (param_len != 0) {
        REPLY_INVALID_PARAMS_STR(seq, cmd_id, "invalid param length");
    }
    capture_stop_collecting();
    return true;
}

static bool capture_handler(uint8_t seq, uint8_t cmd_id,
                            const uint8_t *params, uint8_t param_len,
                            uint8_t *response, uint8_t *response_len,
                            bool *already_responded) {
    switch (cmd_id) {
        case FERQON_CMD_CAPTURE_START:
            return capture_start_handler(seq, cmd_id, params, param_len, response, response_len, already_responded);
        case FERQON_CMD_CAPTURE_STOP:
            return capture_stop_handler(seq, cmd_id, params, param_len, response, response_len, already_responded);
        default:
            return false;
    }
}

FERQON_DEFINE_DRIVER(capture, FERQON_CMD_CAPTURE_START, FERQON_DRIVER_CMD_MASK_CAPTURE, capture_handler);
