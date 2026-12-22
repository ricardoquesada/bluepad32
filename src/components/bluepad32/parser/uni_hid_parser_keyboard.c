// SPDX-License-Identifier: Apache-2.0
// Copyright 2023 Ricardo Quesada
// http://retro.moe/unijoysticle2

#include "parser/uni_hid_parser_keyboard.h"

#include <stdint.h>

#include "controller/uni_controller.h"
#include "hid_usage.h"
#include "uni_common.h"
#include "uni_hid_device.h"
#include "uni_log.h"

// JX_05 Keyboard: https://www.aliexpress.us/item/3256805596713243.html
#define JX_05_VID 0x05ac
#define JX_05_PID 0x022c

// Valid for JX-05 "keyboard"
typedef struct {
    int32_t x;
    int32_t y;
    bool ready_to_process;
    bool last_report;
    bool is_down_or_button;
} keyboard_jx_05_t;

typedef struct {
    int pressed_key_index;
    // Double-buffered LED bitmask storage for BLE hids_host_send_write_report(), which keeps a raw pointer
    // until the asynchronous GATT write completes.
    uint8_t led_bitmask[2];
    uint8_t led_bitmask_idx;

    // TODO: JX_05 parser should be moved to its own parser... when the Keyboard parser becomes unmaintainable.
    bool using_jx_05;
    keyboard_jx_05_t jx_05;
} keyboard_instance_t;

_Static_assert(sizeof(keyboard_instance_t) < HID_DEVICE_MAX_PARSER_DATA, "Keyboard instance too big");

static keyboard_instance_t* get_keyboard_instance(uni_hid_device_t* d) {
    return (keyboard_instance_t*)&d->parser_data[0];
}

static void jx_05_parse_usage(uni_hid_device_t* d,
                              const hid_globals_t* globals,
                              uint16_t usage_page,
                              uint16_t usage,
                              int32_t value) {
    keyboard_instance_t* ins = get_keyboard_instance(d);
    int idx = ins->pressed_key_index;

    switch (usage_page) {
        case HID_USAGE_PAGE_GENERIC_DESKTOP:
            switch (usage) {
                case HID_USAGE_AXIS_X:
                    ins->jx_05.x = uni_hid_parser_process_axis(globals, value);
                    break;
                case HID_USAGE_AXIS_Y:
                    ins->jx_05.y = uni_hid_parser_process_axis(globals, value);
                    break;
                default:
                    // Only report unsupported values if they are not 0
                    if (value)
                        logi("Keyboard: Unsupported page: 0x%04x, usage: 0x%04x, value=0x%x\n", usage_page, usage,
                             value);
                    break;
            }
            break;
        case HID_USAGE_PAGE_DIGITIZER:
            switch (usage) {
                case HID_USAGE_IN_RANGE:
                    // Used by JX05, ignore it
                    break;
                case HID_USAGE_TIP_SWITCH:
                    // The last usage of the last report sets the "tip switch" as false.
                    // To avoid processing the last report, we add the extra variable "last_report"
                    if (value && ins->jx_05.last_report)
                        ins->jx_05.ready_to_process = true;

                    // Must be checked after previous condition
                    ins->jx_05.last_report = !value;
                    break;
                case HID_USAGE_CONTACT_IDENTIFIER:
                    // Used by JX05, ignore it
                    break;
                case HID_USAGE_CONTACT_COUNT: {
                    int32_t x = ins->jx_05.x;
                    int32_t y = ins->jx_05.y;

                    if (ins->jx_05.is_down_or_button) {
                        // The previous report was "down" or "button". This report should determine which one is one.
                        ins->jx_05.is_down_or_button = false;

                        // Button repeats the first and last (second) report coordinates.
                        // Guard against overflowing `pressed_keys[UNI_KEYBOARD_PRESSED_KEYS_MAX]`
                        // and persist `pressed_key_index` immediately so subsequent usages in the
                        // same report observe the updated index even when `ready_to_process` is false.
                        if (idx < UNI_KEYBOARD_PRESSED_KEYS_MAX) {
                            if (x == -260 && y == 145)
                                d->controller.keyboard.pressed_keys[idx++] = HID_USAGE_KB_SPACEBAR;
                            else
                                d->controller.keyboard.pressed_keys[idx++] = HID_USAGE_KB_DOWN_ARROW;
                        }
                        ins->pressed_key_index = idx;
                    }
                    if (ins->jx_05.ready_to_process) {
                        // This is the last usage in the JX05 report.
                        // JX05 simulates mouse movements by injecting different reports for a single movement.
                        // We only care about the first report of each "movement".
                        //  x=-260, y=-222 / ... / x=-260, y=488, and tip_switch=false, "scroll up"
                        //  x=-260, y=145  / ... / x=-260, y=-454, and tip_switch=false, "scroll down"
                        //  x=-387, y=251  / ... / x= 225, y=251, and tip_switch=false, "scroll left"
                        //  x=-48,  y=251  / ... / x=-467, y=251, and tip_switch=false, "scroll right"
                        //  x=-260, y=145  / x=-260, y=145, and tip_switch=false, "button"
                        if (x == -260 && y == -222 && idx < UNI_KEYBOARD_PRESSED_KEYS_MAX)
                            d->controller.keyboard.pressed_keys[idx++] = HID_USAGE_KB_UP_ARROW;
                        else if (x == -260 && y == 145)
                            // Could either be "down" or "press". The next packet decides.
                            ins->jx_05.is_down_or_button = true;
                        else if (x == -387 && y == 251 && idx < UNI_KEYBOARD_PRESSED_KEYS_MAX)
                            d->controller.keyboard.pressed_keys[idx++] = HID_USAGE_KB_LEFT_ARROW;
                        else if (x == -48 && y == 251 && idx < UNI_KEYBOARD_PRESSED_KEYS_MAX)
                            d->controller.keyboard.pressed_keys[idx++] = HID_USAGE_KB_RIGHT_ARROW;
                        else
                            break;
                        ins->pressed_key_index = idx;
                        ins->jx_05.ready_to_process = false;
                    }
                    break;
                }
                default:
                    break;
            }
            break;
        default:
            break;
    }
}

void uni_hid_parser_keyboard_setup(uni_hid_device_t* d) {
    keyboard_instance_t* ins = get_keyboard_instance(d);
    memset(ins, 0, sizeof(*ins));
    ins->using_jx_05 = (d->vendor_id == JX_05_VID && d->product_id == JX_05_PID);
    if (ins->using_jx_05) {
        ins->jx_05.ready_to_process = true;
    }

    uni_hid_device_set_ready_complete(d);
}

void uni_hid_parser_keyboard_parse_input_report(struct uni_hid_device_s* d, const uint8_t* report, uint16_t len) {
    ARG_UNUSED(d);
    ARG_UNUSED(report);
    ARG_UNUSED(len);
    // printf_hexdump(report, len);
}

void uni_hid_parser_keyboard_init_report(uni_hid_device_t* d) {
    // Reset pressed key index
    keyboard_instance_t* ins = get_keyboard_instance(d);
    ins->pressed_key_index = 0;

    // Reset old state. Each report contains a full-state.
    uni_controller_t* ctl = &d->controller;
    memset(ctl, 0, sizeof(*ctl));
    ctl->klass = UNI_CONTROLLER_CLASS_KEYBOARD;
}

void uni_hid_parser_keyboard_parse_usage(uni_hid_device_t* d,
                                         const hid_globals_t* globals,
                                         uint16_t usage_page,
                                         uint16_t usage,
                                         int32_t value) {
    keyboard_instance_t* ins = get_keyboard_instance(d);
    if (ins->using_jx_05) {
        jx_05_parse_usage(d, globals, usage_page, usage, value);
        // Fall through; don't return.
    }

    logd("usage page=%#x, usage=%#x, value=%d\n", usage_page, usage, value);

    int idx = ins->pressed_key_index;
    switch (usage_page) {
        case HID_USAGE_PAGE_KEYBOARD_KEYPAD:
            if (value) {
                if (usage == HID_USAGE_KB_NONE) {
                    // Empty array slot (0x00 = No Event); do not append into pressed_keys[].
                    break;
                }
                if (usage < HID_USAGE_KB_LEFT_CONTROL) {
                    if (idx >= UNI_KEYBOARD_PRESSED_KEYS_MAX) {
                        loge("Keyboard: Reached max keyboard keys, skipping page: %d, usage: %d, value: %d\n",
                             usage_page, usage, value);
                        return;
                    }
                    // "usage" represents the pressed key.
                    // See: USB HID Usage Tables, Section 10 (page 53).
                    d->controller.keyboard.pressed_keys[idx++] = usage;
                    ins->pressed_key_index = idx;
                } else if (usage <= HID_USAGE_KB_RIGHT_GUI) {
                    // Value is between 0xe0 and 0xe7: the modifiers
                    // Modifier is between 0 - 7
                    uint8_t modifier = usage - HID_USAGE_KB_LEFT_CONTROL;
                    d->controller.keyboard.modifiers |= BIT(modifier);
                } else {
                    // Usage >= 0xe8, unsupported value.
                    logi("Keyboard: unsupported page:%d, usage:%d, value:%d\n", usage_page, usage, value);
                }
            }
            break;

        case HID_USAGE_PAGE_CONSUMER:
            if (!value)
                break;
            // Ensure consumer-page keys also respect the `UNI_KEYBOARD_PRESSED_KEYS_MAX` (10)
            // capacity when combined with standard keyboard/keypad usages in the same report.
            if (idx >= UNI_KEYBOARD_PRESSED_KEYS_MAX) {
                loge("Keyboard: reached max pressed keys (%d) on consumer page\n", UNI_KEYBOARD_PRESSED_KEYS_MAX);
                break;
            }
            // To support TikTok Ring Controller and "5-button keyboard". See:
            // https://github.com/ricardoquesada/bluepad32/issues/68
            // https://github.com/ricardoquesada/bluepad32/issues/104
            switch (usage) {
                case 0:
                    // Undefined, used by 8BitDo Retro Keyboard
                    break;
                // Used by "TikTok Ring Controller"
                case HID_USAGE_POWER:
                    d->controller.keyboard.pressed_keys[idx++] = HID_USAGE_KB_POWER;
                    ins->pressed_key_index = idx;
                    break;
                case HID_USAGE_VOLUME_UP:
                    d->controller.keyboard.pressed_keys[idx++] = HID_USAGE_KB_VOLUME_UP;
                    ins->pressed_key_index = idx;
                    break;
                case HID_USAGE_VOLUME_DOWN:
                    d->controller.keyboard.pressed_keys[idx++] = HID_USAGE_KB_VOLUME_DOWN;
                    ins->pressed_key_index = idx;
                    break;
                case HID_USAGE_AC_HOME:
                    d->controller.keyboard.pressed_keys[idx++] = HID_USAGE_KB_HOME;
                    ins->pressed_key_index = idx;
                    break;
                case HID_USAGE_AC_SCROLL_UP:
                    d->controller.keyboard.pressed_keys[idx++] = HID_USAGE_KB_PAGE_UP;
                    ins->pressed_key_index = idx;
                    break;
                case HID_USAGE_AC_SCROLL_DOWN:
                    d->controller.keyboard.pressed_keys[idx++] = HID_USAGE_KB_PAGE_DOWN;
                    ins->pressed_key_index = idx;
                    break;
                // Used by "5-button keyboard"
                case HID_USAGE_SCAN_NEXT_TRACK:
                    d->controller.keyboard.pressed_keys[idx++] = HID_USAGE_KB_RIGHT_ARROW;
                    ins->pressed_key_index = idx;
                    break;
                case HID_USAGE_SCAN_PREVIOUS_TRACK:
                    d->controller.keyboard.pressed_keys[idx++] = HID_USAGE_KB_LEFT_ARROW;
                    ins->pressed_key_index = idx;
                    break;
                case HID_USAGE_PLAY_PAUSE:
                    d->controller.keyboard.pressed_keys[idx++] = HID_USAGE_KB_PAUSE;
                    ins->pressed_key_index = idx;
                    break;
                default:
                    logi("Keyboard: Unsupported page: 0x%04x, usage: 0x%04x, value=0x%x\n", usage_page, usage, value);
                    break;
            }
            break;

            // unknown usage page
        default:
            logd("Keyboard: Unsupported page: 0x%04x, usage: 0x%04x, value=0x%x\n", usage_page, usage, value);
            break;
    }
}

// Generic HID keyboards do not expose extra firmware/hardware diagnostics; writes an
// empty NUL-terminated string and returns `0` so callers suppress empty dump lines.
int uni_hid_parser_keyboard_device_extra_info(const struct uni_hid_device_s* d, char* buf, size_t len) {
    if (!d || !buf || len == 0)
        return -1;
    buf[0] = '\0';
    return 0;
}

void uni_hid_parser_keyboard_set_leds(struct uni_hid_device_s* d, uint8_t led_bitmask) {
    uint8_t status;
    gap_connection_type_t type;

    if (!d) {
        loge("Keyboard: Invalid device\n");
        return;
    }

    type = gap_get_connection_type(d->conn.handle);

    if (type == GAP_CONNECTION_LE) {
        keyboard_instance_t* ins = get_keyboard_instance(d);
        uint8_t next_idx = (ins->led_bitmask_idx ^ 1) & 1;
        ins->led_bitmask[next_idx] = led_bitmask;
        // TODO: Which is the report Id ? Is it always 1 ?
        status = hids_host_send_write_report(d->hids_cid, 1, HID_REPORT_TYPE_OUTPUT, &ins->led_bitmask[next_idx], 1);
        // TODO: If error, it should retry
        if (status == ERROR_CODE_SUCCESS)
            ins->led_bitmask_idx = next_idx;
        else
            logi("Keyboard: Failed to send LED report, error=%#x\n", status);
    } else {
        logi("Keyboard: Set LED report not implemented for BR/EDR yet\n");
    }
}
