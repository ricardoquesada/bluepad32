// SPDX-License-Identifier: Apache-2.0
// Copyright 2019 Ricardo Quesada
// http://retro.moe/unijoysticle2

#include "parser/uni_hid_parser.h"

#include <stdint.h>

#include "hid_usage.h"
#include "uni_btstack_version_compat.h"
#include "uni_hid_device.h"
#include "uni_log.h"

// HID Usage Tables:
// https://www.usb.org/sites/default/files/documents/hut1_12v2.pdf

// Minimum version is 1.6.1
#if BTSTACK_VERSION_MAJOR > 1 || BTSTACK_VERSION_MINOR > 6 || BTSTACK_VERSION_PATCH > 1
#define USE_NEW_PARSER_API 1
#else
#define USE_NEW_PARSER_API 0
#endif

void uni_hid_parse_input_report(struct uni_hid_device_s* d, const uint8_t* report, uint16_t report_len) {
    btstack_hid_parser_t parser;

    uni_report_parser_t* rp = &d->report_parser;

    //    printf_hexdump(report, report_len);

    // Certain devices like iCade might not set "init_report".
    if (rp->init_report)
        rp->init_report(d);

    // Certain devices like Nintendo Wii U Pro doesn't support HID descriptor.
    // For those kinds of devices, send the raw report.
    if (rp->parse_input_report) {
        rp->parse_input_report(d, report, report_len);
    }

    // Devices that support regular HID reports.
    if (rp->parse_usage) {
        btstack_hid_parser_init(&parser, d->hid_descriptor, d->hid_descriptor_len, HID_REPORT_TYPE_INPUT, report,
                                report_len);
        while (btstack_hid_parser_has_more(&parser)) {
            uint16_t usage_page;
            uint16_t usage;
            int32_t value;
            hid_globals_t globals;

            // Save globals, since they are destroyed by btstack_hid_parser_get_field()
            // see: https://github.com/bluekitchen/btstack/issues/187
#if USE_NEW_PARSER_API
            globals.logical_minimum = parser.usage_iterator.global_logical_minimum;
            globals.logical_maximum = parser.usage_iterator.global_logical_maximum;
            globals.report_count = parser.usage_iterator.global_report_count;
            globals.report_id = parser.usage_iterator.global_report_id;
            globals.report_size = parser.usage_iterator.global_report_size;
            globals.usage_page = parser.usage_iterator.global_usage_page;
#else
            globals.logical_minimum = parser.global_logical_minimum;
            globals.logical_maximum = parser.global_logical_maximum;
            globals.report_count = parser.global_report_count;
            globals.report_id = parser.global_report_id;
            globals.report_size = parser.global_report_size;
            globals.usage_page = parser.global_usage_page;
#endif

            btstack_hid_parser_get_field(&parser, &usage_page, &usage, &value);

            logd("usage_page = 0x%04x, usage = 0x%04x, value = 0x%x\n", usage_page, usage, value);
            rp->parse_usage(d, &globals, usage_page, usage, value);
        }
    }
}

// Converts a possible value between (0, x) to (-x/2, x/2), and normalizes it
// between -512 and 511.
int32_t uni_hid_parser_process_axis(const hid_globals_t* globals, uint32_t value) {
    int64_t max = globals->logical_maximum;
    int64_t min = globals->logical_minimum;

    // Amazon Fire 1st Gen reports max value as unsigned (0xff == 255) but the
    // spec says they are signed. So the parser correctly treats it as -1 (0xff).
    if (max == -1) {
        if (globals->report_size == 0 || globals->report_size > 32) {
            loge("uni_hid_parser_process_axis: invalid report_size=%u\n", (unsigned int)globals->report_size);
            return 0;
        }
        max = ((int64_t)1 << globals->report_size) - 1;
    }

    // Get the range: how big can be the number.
    // Guard against malformed HID descriptors where logical_minimum > logical_maximum
    // (range <= 0) to prevent division-by-zero traps.
    int64_t range = (max - min) + 1;
    if (range <= 0) {
        loge("uni_hid_parser_process_axis: invalid range for min=%d, max=%d\n", (int)globals->logical_minimum,
             (int)globals->logical_maximum);
        return 0;
    }

    // Interpret `value` as signed when logical_minimum < 0, and unsigned otherwise so
    // unsigned 32-bit ranges (e.g. 0..0xffffffff) are not mis-sign-extended.
    int64_t val = (min < 0) ? (int64_t)(int32_t)value : (int64_t)value;

    // First, we "center" the value, meaning that 0 is when the axis is not used.
    int64_t centered = val - (range / 2) - min;

    // Then we normalize between -512 and 511 in 64-bit arithmetic to avoid signed overflow.
    int64_t normalized = (centered * AXIS_NORMALIZE_RANGE) / range;
    if (normalized < INT32_MIN)
        normalized = INT32_MIN;
    else if (normalized > INT32_MAX)
        normalized = INT32_MAX;

    logd("original = %u, centered = %d, normalized = %d (min=%d, max=%d)\n", (unsigned int)value, (int)centered,
         (int)normalized, (int)globals->logical_minimum, (int)globals->logical_maximum);

    return (int32_t)normalized;
}

// Converts a possible value between (min, max) to (0, 1023)
int32_t uni_hid_parser_process_pedal(const hid_globals_t* globals, uint32_t value) {
    int64_t max = globals->logical_maximum;
    int64_t min = globals->logical_minimum;

    // Amazon Fire 1st Gen reports max value as unsigned (0xff == 255), but the
    // spec says they are signed. So the parser correctly treats it as -1 (0xff).
    if (max == -1) {
        if (globals->report_size == 0 || globals->report_size > 32) {
            loge("uni_hid_parser_process_pedal: invalid report_size=%u\n", (unsigned int)globals->report_size);
            return 0;
        }
        max = ((int64_t)1 << globals->report_size) - 1;
    }

    // Get the range: how big can be the number.
    // Guard against range <= 0 to avoid division-by-zero on broken descriptors.
    int64_t range = (max - min) + 1;
    if (range <= 0) {
        loge("uni_hid_parser_process_pedal: invalid range for min=%d, max=%d\n", (int)globals->logical_minimum,
             (int)globals->logical_maximum);
        return 0;
    }

    // Subtract `min` in 64-bit signed arithmetic so pedals reporting signed ranges
    // (such as [-128, 127]) or wide 32-bit ranges normalize cleanly into [0, 1023] without overflow.
    int64_t val = (min < 0) ? (int64_t)(int32_t)value : (int64_t)value;
    int64_t normalized = ((val - min) * AXIS_NORMALIZE_RANGE) / range;
    if (normalized < INT32_MIN)
        normalized = INT32_MIN;
    else if (normalized > INT32_MAX)
        normalized = INT32_MAX;

    logd("original = %u, normalized = %d (min=%d, max=%d)\n", (unsigned int)value, (int)normalized,
         (int)globals->logical_minimum, (int)globals->logical_maximum);

    return (int32_t)normalized;
}

uint8_t uni_hid_parser_process_hat(const hid_globals_t* globals, uint32_t value) {
    int64_t min = globals->logical_minimum;
    int64_t max = globals->logical_maximum;
    int64_t v = (min < 0) ? (int64_t)(int32_t)value : (int64_t)value;
    // Assumes if value is outside valid range, then it is a "null value"
    if (v < min || v > max)
        return 0xff;
    // 0 should be the first value for hat, meaning that 0 is the "up" position.
    int64_t diff = v - min;
    if (diff > 0xff)
        return 0xff;
    return (uint8_t)diff;
}

void uni_hid_parser_process_dpad(uint16_t usage, uint32_t value, uint8_t* dpad) {
    switch (usage) {
        case HID_USAGE_DPAD_UP:
            if (value)
                *dpad |= DPAD_UP;
            else
                *dpad &= ~DPAD_UP;
            break;
        case HID_USAGE_DPAD_DOWN:
            if (value)
                *dpad |= DPAD_DOWN;
            else
                *dpad &= ~DPAD_DOWN;
            break;
        case HID_USAGE_DPAD_RIGHT:
            if (value)
                *dpad |= DPAD_RIGHT;
            else
                *dpad &= ~DPAD_RIGHT;
            break;
        case HID_USAGE_DPAD_LEFT:
            if (value)
                *dpad |= DPAD_LEFT;
            else
                *dpad &= ~DPAD_LEFT;
            break;
        default:
            logi("Unsupported D-pad usage: 0x%02x", usage);
            break;
    }
}

uint8_t uni_hid_parser_hat_to_dpad(uint8_t hat) {
    uint8_t dpad = 0;
    switch (hat) {
        case 0xff:
        case 0x08:
            // joy.up = joy.down = joy.left = joy.right = 0;
            break;
        case 0:
            dpad = DPAD_UP;
            break;
        case 1:
            dpad = DPAD_UP | DPAD_RIGHT;
            break;
        case 2:
            dpad = DPAD_RIGHT;
            break;
        case 3:
            dpad = DPAD_RIGHT | DPAD_DOWN;
            break;
        case 4:
            dpad = DPAD_DOWN;
            break;
        case 5:
            dpad = DPAD_DOWN | DPAD_LEFT;
            break;
        case 6:
            dpad = DPAD_LEFT;
            break;
        case 7:
            dpad = DPAD_LEFT | DPAD_UP;
            break;
        default:
            loge("Error parsing hat value: 0x%02x\n", hat);
            break;
    }
    return dpad;
}
