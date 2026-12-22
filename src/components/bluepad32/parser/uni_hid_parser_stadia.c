// SPDX-License-Identifier: Apache-2.0
// Copyright 2024 Ricardo Quesada
// http://retro.moe/unijoysticle2

// FF structure based on:
// https://git.kernel.org/pub/scm/linux/kernel/git/hid/hid.git/commit/?h=for-next&id=24175157b8520de2ed6219676bddb08c846f2d0d

#include "parser/uni_hid_parser_stadia.h"

#include <stdint.h>
#include <string.h>

#include "controller/uni_controller.h"
#include "parser/uni_hid_parser_rumble.h"
#include "uni_common.h"
#include "uni_hid_device.h"
#include "uni_log.h"

#define STADIA_RUMBLE_REPORT_ID 0x05

struct stadia_ff_report {
    uint16_t strong_magnitude;  // Left: 2100 RPM
    uint16_t weak_magnitude;    // Right: 3350 RPM
} __attribute__((packed));

// stadia_instance_t represents data used by the Stadia driver instance.
typedef struct stadia_instance_s {
    // Double-buffered FF report storage for BLE hids_host_send_write_report(), which keeps a raw pointer
    // until the asynchronous GATT write completes.
    struct stadia_ff_report rumble_report[2];
    uint8_t rumble_report_idx;
} stadia_instance_t;

_Static_assert(sizeof(stadia_instance_t) < HID_DEVICE_MAX_PARSER_DATA, "Stadia instance too big");

static stadia_instance_t* get_stadia_instance(uni_hid_device_t* d) {
    return (stadia_instance_t*)&d->parser_data[0];
}

static uni_rumble_result_t stadia_stop_rumble_now(struct uni_hid_device_s* d) {
    stadia_instance_t* ins = get_stadia_instance(d);
    uint8_t next_idx = (ins->rumble_report_idx ^ 1) & 1;
    struct stadia_ff_report* ff = &ins->rumble_report[next_idx];

    *ff = (struct stadia_ff_report){
        .strong_magnitude = 0,
        .weak_magnitude = 0,
    };

    uint8_t status = hids_host_send_write_report(d->hids_cid, STADIA_RUMBLE_REPORT_ID, HID_REPORT_TYPE_OUTPUT,
                                                 (const uint8_t*)ff, sizeof(*ff));
    if (status == ERROR_CODE_COMMAND_DISALLOWED) {
        logd("Stadia: Failed to turn off rumble, error=%#x, retrying...\n", status);
        return UNI_RUMBLE_RETRY_BLE;
    }
    if (status != ERROR_CODE_SUCCESS) {
        // Do nothing, just log the error.
        logi("Stadia: Failed to turn off rumble, error=%#x\n", status);
        return UNI_RUMBLE_ERR;
    }
    ins->rumble_report_idx = next_idx;
    return UNI_RUMBLE_OK;
}

static uni_rumble_result_t stadia_start_rumble_now(struct uni_hid_device_s* d,
                                                   uint8_t weak_magnitude,
                                                   uint8_t strong_magnitude,
                                                   uint8_t trigger_left,
                                                   uint8_t trigger_right) {
    ARG_UNUSED(trigger_left);
    ARG_UNUSED(trigger_right);

    stadia_instance_t* ins = get_stadia_instance(d);
    uint8_t next_idx = (ins->rumble_report_idx ^ 1) & 1;
    struct stadia_ff_report* ff = &ins->rumble_report[next_idx];

    *ff = (struct stadia_ff_report){
        .strong_magnitude = strong_magnitude << 8,
        .weak_magnitude = weak_magnitude << 8,
    };

    uint8_t status = hids_host_send_write_report(d->hids_cid, STADIA_RUMBLE_REPORT_ID, HID_REPORT_TYPE_OUTPUT,
                                                 (const uint8_t*)ff, sizeof(*ff));
    if (status == ERROR_CODE_COMMAND_DISALLOWED) {
        logd("Stadia: Failed to send rumble report, error=%#x, retrying...\n", status);
        return UNI_RUMBLE_RETRY_BLE;
    }
    if (status != ERROR_CODE_SUCCESS) {
        // Don't retry, just log the error and return.
        logi("Stadia: Failed to send rumble report, error=%#x\n", status);
        return UNI_RUMBLE_ERR;
    }

    ins->rumble_report_idx = next_idx;
    return UNI_RUMBLE_OK;
}

void uni_hid_parser_stadia_setup(uni_hid_device_t* d) {
    if (d == NULL) {
        loge("Stadia: Invalid device\n");
        return;
    }

    stadia_instance_t* ins = get_stadia_instance(d);
    memset(ins, 0, sizeof(*ins));

    uni_hid_parser_rumble_init(d, stadia_start_rumble_now, stadia_stop_rumble_now);

    uni_hid_device_set_ready_complete(d);
}

void uni_hid_parser_stadia_play_dual_rumble(struct uni_hid_device_s* d,
                                            uint16_t start_delay_ms,
                                            uint16_t duration_ms,
                                            uint8_t weak_magnitude,
                                            uint8_t strong_magnitude) {
    if (d == NULL) {
        loge("Stadia: Invalid device\n");
        return;
    }

    uni_hid_parser_rumble_play_dual(d, start_delay_ms, duration_ms, weak_magnitude, strong_magnitude,
                                    stadia_start_rumble_now, stadia_stop_rumble_now);
}
