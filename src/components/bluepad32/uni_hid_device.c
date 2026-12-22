// SPDX-License-Identifier: Apache-2.0
// Copyright 2019 Ricardo Quesada
// http://retro.moe/unijoysticle2

#include "uni_hid_device.h"

#include <stdbool.h>

#include "sdkconfig.h"

#include "bt/uni_bt_allowlist.h"
#include "bt/uni_bt_bredr.h"
#include "bt/uni_bt_defines.h"
#include "bt/uni_bt_le.h"
#include "bt/uni_bt_sdp.h"
#include "bt/uni_bt_service.h"
#include "btstack_tlv.h"
#include "controller/uni_controller_type.h"
#include "parser/uni_hid_parser_8bitdo.h"
#include "parser/uni_hid_parser_android.h"
#include "parser/uni_hid_parser_atari.h"
#include "parser/uni_hid_parser_ds3.h"
#include "parser/uni_hid_parser_ds4.h"
#include "parser/uni_hid_parser_ds5.h"
#include "parser/uni_hid_parser_generic.h"
#include "parser/uni_hid_parser_icade.h"
#include "parser/uni_hid_parser_keyboard.h"
#include "parser/uni_hid_parser_mouse.h"
#include "parser/uni_hid_parser_nimbus.h"
#include "parser/uni_hid_parser_ouya.h"
#include "parser/uni_hid_parser_psmove.h"
#include "parser/uni_hid_parser_sinput.h"
#include "parser/uni_hid_parser_smarttvremote.h"
#include "parser/uni_hid_parser_stadia.h"
#include "parser/uni_hid_parser_steam.h"
#include "parser/uni_hid_parser_steam_triton.h"
#include "parser/uni_hid_parser_switch.h"
#include "parser/uni_hid_parser_switch2.h"
#include "parser/uni_hid_parser_wii.h"
#include "parser/uni_hid_parser_xboxone.h"
#include "platform/uni_platform.h"
#include "uni_common.h"
#include "uni_config.h"
#include "uni_log.h"
#include "uni_property.h"
#include "uni_virtual_device.h"

enum {
    // TODO: Why do they start at bit 8 and not bit 0 (???).
    FLAGS_HAS_COD = BIT(8),
    FLAGS_HAS_NAME = BIT(9),
    FLAGS_HAS_HID_DESCRIPTOR = BIT(10),
    FLAGS_HAS_VENDOR_ID = BIT(11),
    FLAGS_HAS_PRODUCT_ID = BIT(12),
    FLAGS_HAS_CONTROLLER_TYPE = BIT(13),
};

#define MISC_BUTTON_DELAY_MS 200
#define HID_MAX_OUTGOING_REPORT_LEN 128

static uni_hid_device_t g_devices[CONFIG_BLUEPAD32_MAX_DEVICES];
static const bd_addr_t zero_addr = {0, 0, 0, 0, 0, 0};

// Default to UNI_HID_DEVICE_TYPE_ALL (0x07) so callers that run before
// uni_hid_device_setup() see the default mask.
// On Pico W, BTstack Flash TLV initializes after uni_hid_device_setup().
// While allowed_device_types_explicitly_set is false, uni_hid_device_get_allowed_types()
// reads the property store on demand. Setting the mask explicitly latches
// allowed_device_types_explicitly_set to true and prevents property reads from
// overwriting the in-memory value.
static uint8_t allowed_device_types = UNI_HID_DEVICE_TYPE_ALL;
static bool allowed_device_types_explicitly_set = false;

// RSSI threshold for accepting connections.
// The higher the RSSI number, the better, being 255 the closest possible.
#define UNI_BT_RSSI_THRESHOLD (255 - 100)

typedef bool (*uni_name_matcher_fn_t)(struct uni_hid_device_s* d, const char* name);

typedef struct {
    uni_controller_type_t type;
    const char* name;
    uni_report_parser_t parser;
} uni_parser_entry_t;

// Pre-SDP name matchers. Do not include Xbox here, since BR/EDR Xbox Wireless Controllers
// have 3 different HID descriptor revisions and must attempt SDP first before falling back
// to uni_hid_parser_xboxone_does_name_match() in uni_hid_device_guess_controller_type_from_pid_vid().
static const uni_name_matcher_fn_t k_pre_sdp_name_matchers[] = {
    uni_hid_parser_ds3_does_name_match,
    uni_hid_parser_switch_does_name_match,
};

static const uni_parser_entry_t k_parser_entries[] = {
    {
        .type = CONTROLLER_TYPE_iCadeController,
        .name = "iCade",
        .parser =
            {
                .setup = uni_hid_parser_icade_setup,
                .parse_usage = uni_hid_parser_icade_parse_usage,
            },
    },
    {
        .type = CONTROLLER_TYPE_OUYAController,
        .name = "OUYA",
        .parser =
            {
                .init_report = uni_hid_parser_ouya_init_report,
                .parse_usage = uni_hid_parser_ouya_parse_usage,
                .set_player_leds = uni_hid_parser_ouya_set_player_leds,
            },
    },
    {
        .type = CONTROLLER_TYPE_XBoxOneController,
        .name = "Xbox Wireless",
        .parser =
            {
                .setup = uni_hid_parser_xboxone_setup,
                .init_report = uni_hid_parser_xboxone_init_report,
                .parse_usage = uni_hid_parser_xboxone_parse_usage,
                .play_dual_rumble = uni_hid_parser_xboxone_play_dual_rumble,
                .device_extra_info = uni_hid_parser_xboxone_device_extra_info,
            },
    },
    {
        .type = CONTROLLER_TYPE_AndroidController,
        .name = "Android",
        .parser =
            {
                .init_report = uni_hid_parser_android_init_report,
                .parse_usage = uni_hid_parser_android_parse_usage,
                .set_player_leds = uni_hid_parser_android_set_player_leds,
            },
    },
    {
        .type = CONTROLLER_TYPE_NimbusController,
        .name = "Nimbus",
        .parser =
            {
                .init_report = uni_hid_parser_nimbus_init_report,
                .parse_usage = uni_hid_parser_nimbus_parse_usage,
                .set_player_leds = uni_hid_parser_nimbus_set_player_leds,
            },
    },
    {
        .type = CONTROLLER_TYPE_SmartTVRemoteController,
        .name = "Smart TV remote",
        .parser =
            {
                .init_report = uni_hid_parser_smarttvremote_init_report,
                .parse_usage = uni_hid_parser_smarttvremote_parse_usage,
            },
    },
    {
        .type = CONTROLLER_TYPE_PSMoveController,
        .name = "PS Move",
        .parser =
            {
                .setup = uni_hid_parser_psmove_setup,
                .init_report = uni_hid_parser_psmove_init_report,
                .parse_input_report = uni_hid_parser_psmove_parse_input_report,
                .set_lightbar_color = uni_hid_parser_psmove_set_lightbar_color,
                .play_dual_rumble = uni_hid_parser_psmove_play_dual_rumble,
            },
    },
    {
        .type = CONTROLLER_TYPE_PS3Controller,
        .name = "DualShock 3",
        .parser =
            {
                .setup = uni_hid_parser_ds3_setup,
                .init_report = uni_hid_parser_ds3_init_report,
                .parse_input_report = uni_hid_parser_ds3_parse_input_report,
                .set_player_leds = uni_hid_parser_ds3_set_player_leds,
                .play_dual_rumble = uni_hid_parser_ds3_play_dual_rumble,
            },
    },
    {
        .type = CONTROLLER_TYPE_PS4Controller,
        .name = "DualShock 4",
        .parser =
            {
                .setup = uni_hid_parser_ds4_setup,
                .init_report = uni_hid_parser_ds4_init_report,
                .parse_input_report = uni_hid_parser_ds4_parse_input_report,
                .parse_feature_report = uni_hid_parser_ds4_parse_feature_report,
                .set_lightbar_color = uni_hid_parser_ds4_set_lightbar_color,
                .play_dual_rumble = uni_hid_parser_ds4_play_dual_rumble,
                .device_extra_info = uni_hid_parser_ds4_device_extra_info,
            },
    },
    {
        .type = CONTROLLER_TYPE_PS5Controller,
        .name = "DualSense",
        .parser =
            {
                .init_report = uni_hid_parser_ds5_init_report,
                .setup = uni_hid_parser_ds5_setup,
                .parse_input_report = uni_hid_parser_ds5_parse_input_report,
                .parse_feature_report = uni_hid_parser_ds5_parse_feature_report,
                .set_player_leds = uni_hid_parser_ds5_set_player_leds,
                .set_lightbar_color = uni_hid_parser_ds5_set_lightbar_color,
                .play_dual_rumble = uni_hid_parser_ds5_play_dual_rumble,
                .device_extra_info = uni_hid_parser_ds5_device_extra_info,
            },
    },
    {
        .type = CONTROLLER_TYPE_8BitdoController,
        .name = "8BitDo",
        .parser =
            {
                .init_report = uni_hid_parser_8bitdo_init_report,
                .parse_usage = uni_hid_parser_8bitdo_parse_usage,
            },
    },
    {
        .type = CONTROLLER_TYPE_GenericController,
        .name = "generic",
        .parser =
            {
                .init_report = uni_hid_parser_generic_init_report,
                .parse_usage = uni_hid_parser_generic_parse_usage,
            },
    },
    {
        .type = CONTROLLER_TYPE_WiiController,
        .name = "Wii controller",
        .parser =
            {
                .setup = uni_hid_parser_wii_setup,
                .init_report = uni_hid_parser_wii_init_report,
                .parse_input_report = uni_hid_parser_wii_parse_input_report,
                .set_player_leds = uni_hid_parser_wii_set_player_leds,
                .play_dual_rumble = uni_hid_parser_wii_play_dual_rumble,
                .device_extra_info = uni_hid_parser_wii_device_extra_info,
            },
    },
    {
        .type = CONTROLLER_TYPE_SwitchProController,
        .name = "Nintendo Switch Pro controller",
        .parser =
            {
                .setup = uni_hid_parser_switch_setup,
                .deinit = uni_hid_parser_switch_deinit,
                .init_report = uni_hid_parser_switch_init_report,
                .parse_input_report = uni_hid_parser_switch_parse_input_report,
                .set_player_leds = uni_hid_parser_switch_set_player_leds,
                .set_led_brightness = uni_hid_parser_switch_set_led_brightness,
                .play_dual_rumble = uni_hid_parser_switch_play_dual_rumble,
                .device_extra_info = uni_hid_parser_switch_device_extra_info,
            },
    },
    {
        .type = CONTROLLER_TYPE_SwitchJoyConRight,
        .name = "Nintendo Switch Joy-Con (R)",
        .parser =
            {
                .setup = uni_hid_parser_switch_setup,
                .deinit = uni_hid_parser_switch_deinit,
                .init_report = uni_hid_parser_switch_init_report,
                .parse_input_report = uni_hid_parser_switch_parse_input_report,
                .set_player_leds = uni_hid_parser_switch_set_player_leds,
                .set_led_brightness = uni_hid_parser_switch_set_led_brightness,
                .play_dual_rumble = uni_hid_parser_switch_play_dual_rumble,
                .device_extra_info = uni_hid_parser_switch_device_extra_info,
            },
    },
    {
        .type = CONTROLLER_TYPE_SwitchJoyConLeft,
        .name = "Nintendo Switch Joy-Con (L)",
        .parser =
            {
                .setup = uni_hid_parser_switch_setup,
                .deinit = uni_hid_parser_switch_deinit,
                .init_report = uni_hid_parser_switch_init_report,
                .parse_input_report = uni_hid_parser_switch_parse_input_report,
                .set_player_leds = uni_hid_parser_switch_set_player_leds,
                // Joy-Con Left has a Capture button and lacks a physical Home button LED ring.
                .play_dual_rumble = uni_hid_parser_switch_play_dual_rumble,
                .device_extra_info = uni_hid_parser_switch_device_extra_info,
            },
    },
    {
        .type = CONTROLLER_TYPE_Switch2ProController,
        .name = "Nintendo Switch 2 Pro controller",
        .parser =
            {
                .setup = uni_hid_parser_switch2_setup,
                .deinit = uni_hid_parser_switch2_deinit,
                .init_report = uni_hid_parser_switch2_init_report,
                .parse_input_report = uni_hid_parser_switch2_parse_input_report,
                .set_player_leds = uni_hid_parser_switch2_set_player_leds,
                .play_dual_rumble = uni_hid_parser_switch2_play_dual_rumble,
                .device_extra_info = uni_hid_parser_switch2_device_extra_info,
            },
    },
    {
        .type = CONTROLLER_TYPE_Switch2JoyConRight,
        .name = "Nintendo Switch 2 Joy-Con (R)",
        .parser =
            {
                .setup = uni_hid_parser_switch2_setup,
                .deinit = uni_hid_parser_switch2_deinit,
                .init_report = uni_hid_parser_switch2_init_report,
                .parse_input_report = uni_hid_parser_switch2_parse_input_report,
                .set_player_leds = uni_hid_parser_switch2_set_player_leds,
                .play_dual_rumble = uni_hid_parser_switch2_play_dual_rumble,
                .device_extra_info = uni_hid_parser_switch2_device_extra_info,
            },
    },
    {
        .type = CONTROLLER_TYPE_Switch2JoyConLeft,
        .name = "Nintendo Switch 2 Joy-Con (L)",
        .parser =
            {
                .setup = uni_hid_parser_switch2_setup,
                .deinit = uni_hid_parser_switch2_deinit,
                .init_report = uni_hid_parser_switch2_init_report,
                .parse_input_report = uni_hid_parser_switch2_parse_input_report,
                .set_player_leds = uni_hid_parser_switch2_set_player_leds,
                .play_dual_rumble = uni_hid_parser_switch2_play_dual_rumble,
                .device_extra_info = uni_hid_parser_switch2_device_extra_info,
            },
    },
    {
        .type = CONTROLLER_TYPE_SteamController,
        .name = "Steam",
        .parser =
            {
                .setup = uni_hid_parser_steam_setup,
                .init_report = uni_hid_parser_steam_init_report,
                .parse_input_report = uni_hid_parser_steam_parse_input_report,
                .play_dual_rumble = uni_hid_parser_steam_play_dual_rumble,
            },
    },
    {
        .type = CONTROLLER_TYPE_SteamControllerTriton,
        .name = "Steam Controller 2026 (Triton)",
        .parser =
            {
                .setup = uni_hid_parser_steam_triton_setup,
                .deinit = uni_hid_parser_steam_triton_deinit,
                .init_report = uni_hid_parser_steam_triton_init_report,
                .parse_input_report = uni_hid_parser_steam_triton_parse_input_report,
                .play_dual_rumble = uni_hid_parser_steam_triton_play_dual_rumble,
                .device_extra_info = uni_hid_parser_steam_triton_device_extra_info,
            },
    },
    {
        .type = CONTROLLER_TYPE_AtariJoystick,
        .name = "Atari Joystick/Controller",
        .parser =
            {
                .setup = uni_hid_parser_atari_setup,
                .init_report = uni_hid_parser_atari_init_report,
                .parse_input_report = uni_hid_parser_atari_parse_input_report,
            },
    },
    {
        .type = CONTROLLER_TYPE_SInputController,
        .name = "SInput",
        .parser =
            {
                .setup = uni_hid_parser_sinput_setup,
                .deinit = uni_hid_parser_sinput_deinit,
                .init_report = uni_hid_parser_sinput_init_report,
                .parse_input_report = uni_hid_parser_sinput_parse_input_report,
                .set_player_leds = uni_hid_parser_sinput_set_player_leds,
                .set_lightbar_color = uni_hid_parser_sinput_set_lightbar_color,
                .play_dual_rumble = uni_hid_parser_sinput_play_dual_rumble,
                .device_extra_info = uni_hid_parser_sinput_device_extra_info,
            },
    },
    {
        .type = CONTROLLER_TYPE_GenericMouse,
        .name = "Mouse",
        .parser =
            {
                .setup = uni_hid_parser_mouse_setup,
                .parse_input_report = uni_hid_parser_mouse_parse_input_report,
                .init_report = uni_hid_parser_mouse_init_report,
                .parse_usage = uni_hid_parser_mouse_parse_usage,
                .device_extra_info = uni_hid_parser_mouse_device_extra_info,
            },
    },
    {
        .type = CONTROLLER_TYPE_GenericKeyboard,
        .name = "Keyboard",
        .parser =
            {
                .setup = uni_hid_parser_keyboard_setup,
                .parse_input_report = uni_hid_parser_keyboard_parse_input_report,
                .init_report = uni_hid_parser_keyboard_init_report,
                .parse_usage = uni_hid_parser_keyboard_parse_usage,
                .device_extra_info = uni_hid_parser_keyboard_device_extra_info,
            },
    },
};

//
// Internal helpers
//

// Deletes a device slot if its connection handshake does not complete before the timeout.
static void device_connection_timeout(btstack_timer_source_t* ts) {
    uni_hid_device_t* d = btstack_run_loop_get_timer_context(ts);

    if (d->conn.state == UNI_BT_CONN_STATE_DEVICE_READY) {
        // Nothing to do; device is ready.
        return;
    }
    logi("Device cannot connect in time, deleting:\n");
    uni_hid_device_dump_device(d);

    uni_hid_device_disconnect(d);
    uni_hid_device_delete(d);
    /* 'd' is destroyed after this call, don't use it */
}

static void start_connection_timeout(uni_hid_device_t* d) {
    btstack_run_loop_set_timer_context(&d->connection_timer, d);
    btstack_run_loop_set_timer_handler(&d->connection_timer, &device_connection_timeout);
    btstack_run_loop_set_timer(&d->connection_timer, HID_DEVICE_CONNECTION_TIMEOUT_MS);
    btstack_run_loop_add_timer(&d->connection_timer);
}

static int32_t get_free_device_idx(void) {
    for (int32_t i = 0; i < CONFIG_BLUEPAD32_MAX_DEVICES; i++)
        if (bd_addr_cmp(g_devices[i].conn.btaddr, zero_addr) == 0)
            return i;
    return -1;
}

static void setup_report_parser(uni_hid_device_t* d) {
    uni_hid_parser_rumble_init(d, NULL, NULL);
    uni_controller_type_t type = d->controller_type;

    for (size_t i = 0; i < ARRAY_SIZE(k_parser_entries); i++) {
        if (k_parser_entries[i].type != type) {
            continue;
        }
        d->report_parser = k_parser_entries[i].parser;
        if (type == CONTROLLER_TYPE_AndroidController && d->vendor_id == UNI_HID_PARSER_STADIA_VID &&
            d->product_id == UNI_HID_PARSER_STADIA_PID) {
            d->report_parser.setup = uni_hid_parser_stadia_setup;
            d->report_parser.play_dual_rumble = uni_hid_parser_stadia_play_dual_rumble;
            logi("Device detected as Stadia: 0x%02x\n", type);
        } else {
            logi("Device detected as %s: 0x%02x\n", k_parser_entries[i].name, type);
        }
        return;
    }

    d->report_parser = (uni_report_parser_t){
        .init_report = uni_hid_parser_generic_init_report,
        .parse_usage = uni_hid_parser_generic_parse_usage,
    };
    logi("Device not detected (0x%02x). Using generic driver.\n", type);
}

static void misc_button_enable_callback(btstack_timer_source_t* ts) {
    uni_hid_device_t* d = btstack_run_loop_get_timer_context(ts);
    d->misc_button_wait_delay &= ~MISC_BUTTON_SYSTEM;
}

// Debounces and dispatches the system (Home/Capture) misc button OOB event.
static void process_misc_button_system(uni_hid_device_t* d) {
    if ((d->controller.gamepad.misc_buttons & MISC_BUTTON_SYSTEM) == 0) {
        // System button released?
        d->misc_button_wait_release &= ~MISC_BUTTON_SYSTEM;
        return;
    }

    if (d->misc_button_wait_release & MISC_BUTTON_SYSTEM)
        return;

    // Needed for both Nintendo Switch 1 and Switch 2 families of controllers.
    // Pressing the Home/Capture ("system") button on Switch controllers can emit
    // rapid back-to-back press/release transitions; apply a debounce window via
    // misc_button_delay_timer so the platform receives a single clean event.
    bool requires_delay = (d->controller_type == CONTROLLER_TYPE_SwitchProController ||
                           d->controller_type == CONTROLLER_TYPE_SwitchJoyConLeft ||
                           d->controller_type == CONTROLLER_TYPE_SwitchJoyConRight ||
                           d->controller_type == CONTROLLER_TYPE_Switch2ProController ||
                           d->controller_type == CONTROLLER_TYPE_Switch2JoyConLeft ||
                           d->controller_type == CONTROLLER_TYPE_Switch2JoyConRight);

    if (requires_delay && (d->misc_button_wait_delay & MISC_BUTTON_SYSTEM))
        return;

    d->misc_button_wait_release |= MISC_BUTTON_SYSTEM;

    uni_get_platform()->on_oob_event(UNI_PLATFORM_OOB_GAMEPAD_SYSTEM_BUTTON, d);

    if (requires_delay) {
        d->misc_button_wait_delay |= MISC_BUTTON_SYSTEM;
        btstack_run_loop_set_timer_context(&d->misc_button_delay_timer, d);
        btstack_run_loop_set_timer_handler(&d->misc_button_delay_timer, &misc_button_enable_callback);
        btstack_run_loop_set_timer(&d->misc_button_delay_timer, MISC_BUTTON_DELAY_MS);
        btstack_run_loop_add_timer(&d->misc_button_delay_timer);
    }
}

// Tracks press/release state for the Start misc button.
static void process_misc_button_home(uni_hid_device_t* d) {
    if ((d->controller.gamepad.misc_buttons & MISC_BUTTON_START) == 0) {
        // Home button released? Clear "wait" flag.
        d->misc_button_wait_release &= ~MISC_BUTTON_START;
        return;
    }

    // "Wait" flag present? Return.
    if (d->misc_button_wait_release & MISC_BUTTON_START)
        return;

    // Update "wait" flag.
    d->misc_button_wait_release |= MISC_BUTTON_START;
}

//
// Public API
//

void uni_hid_device_setup(void) {
    // Reset the override flag and load the saved mask from the property store.
    allowed_device_types_explicitly_set = false;
    uni_property_value_t val = uni_property_get(UNI_PROPERTY_IDX_HID_ALLOW_TYPES);
    allowed_device_types = val.u8 & UNI_HID_DEVICE_TYPE_ALL;

    for (int32_t i = 0; i < CONFIG_BLUEPAD32_MAX_DEVICES; i++) {
        // Unlink any active device, rumble, or parser-owned timers before zeroing the device slot
        // so repeated calls to uni_hid_device_setup() cannot corrupt BTstack's timer list.
        btstack_run_loop_remove_timer(&g_devices[i].connection_timer);
        btstack_run_loop_remove_timer(&g_devices[i].inquiry_remote_name_timer);
        btstack_run_loop_remove_timer(&g_devices[i].misc_button_delay_timer);
        uni_hid_parser_rumble_stop_timers(&g_devices[i]);
        if (g_devices[i].report_parser.deinit)
            g_devices[i].report_parser.deinit(&g_devices[i]);
        uni_hid_device_init(&g_devices[i]);
    }
}

uni_hid_device_t* uni_hid_device_create(bd_addr_t address) {
    int32_t i = get_free_device_idx();
    if (i == -1)
        return NULL;

    logi("Creating device: %s (idx=%d)\n", bd_addr_to_str(address), (int)i);

    uni_hid_device_init(&g_devices[i]);
    bd_addr_copy(g_devices[i].conn.btaddr, address);

    // Delete device if it doesn't have a connection
    start_connection_timeout(&g_devices[i]);
    return &g_devices[i];
}

uni_hid_device_t* uni_hid_device_create_virtual(uni_hid_device_t* parent) {
    if (!parent || !uni_virtual_device_is_enabled())
        return NULL;
    if (parent->child || uni_hid_device_is_virtual_device(parent))
        return NULL;

    int32_t i = get_free_device_idx();
    if (i == -1)
        return NULL;

    logi("Creating virtual device (idx=%d)\n", (int)i);

    // Initialize the device slot to establish non-zero sentinels (such as
    // hids_cid = 0xffff) and reset internal circular buffers and connection state.
    uni_hid_device_init(&g_devices[i]);

    // Both parent and child share the same address.
    // Seems safe to copy the address. "get_instance_by_address" skips
    // virtual devices.
    bd_addr_copy(g_devices[i].conn.btaddr, parent->conn.btaddr);

    // Link parent and virtual child bidirectionally so lifecycle events
    // (disconnection, deletion) cleanly propagate in either direction.
    g_devices[i].parent = parent;
    parent->child = &g_devices[i];

    g_devices[i].product_id = parent->product_id;
    g_devices[i].vendor_id = parent->vendor_id;
    g_devices[i].cod = parent->cod;
    g_devices[i].controller_type = parent->controller_type;
    g_devices[i].controller_subtype = parent->controller_subtype;

    // All virtual devices have a "controller type", which is known by the parent.
    g_devices[i].flags |= FLAGS_HAS_CONTROLLER_TYPE;

    snprintf(g_devices[i].name, sizeof(g_devices[i].name), "virtual-%d", (int)i);

    return &g_devices[i];
}

void uni_hid_device_init(uni_hid_device_t* d) {
    if (d == NULL) {
        loge("Invalid device\n");
        return;
    }
    memset(d, 0, sizeof(*d));
    d->hids_cid = 0xffff;

    uni_bt_conn_init(&d->conn);
}

uni_hid_device_t* uni_hid_device_get_instance_for_address(bd_addr_t addr) {
    for (int i = 0; i < CONFIG_BLUEPAD32_MAX_DEVICES; i++) {
        // Ignore virtual devices since they share the same address with their parents
        if (!uni_hid_device_is_virtual_device(&g_devices[i]) && bd_addr_cmp(addr, g_devices[i].conn.btaddr) == 0) {
            return &g_devices[i];
        }
    }
    return NULL;
}

uni_hid_device_t* uni_hid_device_get_instance_for_cid(uint16_t cid) {
    if (cid == 0)
        return NULL;
    for (int i = 0; i < CONFIG_BLUEPAD32_MAX_DEVICES; i++) {
        if (g_devices[i].conn.interrupt_cid == cid || g_devices[i].conn.control_cid == cid)
            return &g_devices[i];
    }
    return NULL;
}

uni_hid_device_t* uni_hid_device_get_instance_for_hids_cid(uint16_t cid) {
    if (cid == 0 || cid == 0xffff)
        return NULL;
    for (int i = 0; i < CONFIG_BLUEPAD32_MAX_DEVICES; i++) {
        if (g_devices[i].hids_cid == cid)
            return &g_devices[i];
    }
    return NULL;
}

uni_hid_device_t* uni_hid_device_get_instance_for_connection_handle(hci_con_handle_t handle) {
    if (handle == UNI_BT_CONN_HANDLE_INVALID)
        return NULL;
    for (int i = 0; i < CONFIG_BLUEPAD32_MAX_DEVICES; i++) {
        if (g_devices[i].conn.handle == handle) {
            return &g_devices[i];
        }
    }
    return NULL;
}

uni_hid_device_t* uni_hid_device_get_instance_with_predicate(uni_hid_device_predicate_t predicate, void* data) {
    for (int i = 0; i < CONFIG_BLUEPAD32_MAX_DEVICES; i++) {
        // Only "ready" devices are propagated
        if (uni_bt_conn_get_state(&g_devices[i].conn) != UNI_BT_CONN_STATE_DEVICE_READY)
            continue;
        if (predicate(&g_devices[i], data))
            return &g_devices[i];
    }
    return NULL;
}

uni_hid_device_t* uni_hid_device_get_instance_for_idx(int32_t idx) {
    if (idx < 0 || idx >= CONFIG_BLUEPAD32_MAX_DEVICES)
        return NULL;
    return &g_devices[idx];
}

int32_t uni_hid_device_get_idx_for_instance(const uni_hid_device_t* d) {
    for (int32_t i = 0; i < CONFIG_BLUEPAD32_MAX_DEVICES; i++) {
        if (d == &g_devices[i])
            return i;
    }
    return -1;
}

uni_hid_device_t* uni_hid_device_get_first_device_with_state(uni_bt_conn_state_t state) {
    for (int i = 0; i < CONFIG_BLUEPAD32_MAX_DEVICES; i++) {
        if ((bd_addr_cmp(g_devices[i].conn.btaddr, zero_addr) != 0) &&
            uni_bt_conn_get_state(&g_devices[i].conn) == state)
            return &g_devices[i];
    }
    return NULL;
}

void uni_hid_device_set_ready(uni_hid_device_t* d) {
    if (d == NULL) {
        loge("ERROR: Invalid NULL device\n");
        return;
    }

    if (uni_bt_conn_get_state(&d->conn) == UNI_BT_CONN_STATE_DEVICE_PENDING_READY) {
        loge("uni_hid_device_set_ready(): Error, device already in 'ready-pending' state, skipping\n");
        return;
    }

    uni_bt_conn_set_state(&d->conn, UNI_BT_CONN_STATE_DEVICE_PENDING_READY);

    // Each "parser" is responsible to call uni_hid_device_set_ready() once the
    // "parser" is ready.
    if (d->report_parser.setup)
        d->report_parser.setup(d);
    else {
        // If parser.setup() is not present, it is safe to assume that the setup is complete.
        uni_hid_device_set_ready_complete(d);
    }
}

bool uni_hid_device_set_ready_complete(uni_hid_device_t* d) {
    // Called once the "parser" is ready.
    if (d == NULL) {
        loge("ERROR: Invalid NULL device\n");
        return false;
    }

    if (uni_bt_conn_get_state(&d->conn) == UNI_BT_CONN_STATE_DEVICE_READY) {
        loge("uni_hid_device_set_ready_complete(): Error, device already in 'ready-complete' state, skipping\n");
        return false;
    }

    logi("Device setup (%s) is complete\n", bd_addr_to_str(d->conn.btaddr));

    // Remove the timer once the connection was established.
    btstack_run_loop_remove_timer(&d->connection_timer);

    // Platform can reject the connection.
    if (uni_get_platform()->on_device_ready(d) != UNI_ERROR_SUCCESS) {
        loge("Platform declined controller, deleting it\n");
        uni_hid_device_disconnect(d);
        uni_hid_device_delete(d);
        /* 'd' is destroyed after this call, don't use it */
        return false;
    }

    // Transition the connection state to DEVICE_READY before notifying the BLE GATT
    // service so `uni_bt_service_on_device_ready(d)` snapshots `state = 14` (`DEVICE_READY`)
    // along with the resolved `vendor_id`, `product_id`, and `controller_type` rather
    // than broadcasting a stale intermediate `PENDING_READY` state.
    uni_bt_conn_set_state(&d->conn, UNI_BT_CONN_STATE_DEVICE_READY);

    uni_bt_service_on_device_ready(d);
    return true;
}

void uni_hid_device_request_inquire(void) {
    for (int i = 0; i < CONFIG_BLUEPAD32_MAX_DEVICES; i++) {
        // retry remote name request
        if (uni_bt_conn_get_state(&g_devices[i].conn) == UNI_BT_CONN_STATE_REMOTE_NAME_INQUIRED)
            uni_bt_conn_set_state(&g_devices[i].conn, UNI_BT_CONN_STATE_REMOTE_NAME_REQUEST);
    }
}

void uni_hid_device_on_connected(uni_hid_device_t* d, bool connected) {
    if (d == NULL) {
        loge("ERROR: Invalid device\n");
        return;
    }

    if (connected) {
        // connected
        uni_get_platform()->on_device_connected(d);
        uni_bt_service_on_device_connected(d);
    } else {
        // disconnected
        uni_get_platform()->on_device_disconnected(d);
        uni_bt_service_on_device_disconnected(d);
    }
}

void uni_hid_device_set_cod(uni_hid_device_t* d, uint32_t cod) {
    if (d == NULL) {
        loge("ERROR: Invalid device\n");
        return;
    }

    d->cod = cod;
    if (cod == 0)
        d->flags &= ~FLAGS_HAS_COD;
    else
        d->flags |= FLAGS_HAS_COD;
}

void uni_hid_device_set_allowed_types(uint8_t types) {
    uni_property_value_t val;

    // Clear reserved upper bits (bits 3..7) and mark the mask as explicitly set.
    allowed_device_types = types & UNI_HID_DEVICE_TYPE_ALL;
    allowed_device_types_explicitly_set = true;

    val.u8 = allowed_device_types;
    uni_property_set(UNI_PROPERTY_IDX_HID_ALLOW_TYPES, val);
}

uint8_t uni_hid_device_get_allowed_types(void) {
    // Read the property store on demand until an explicit setter call overrides the mask.
    // This lets Pico W load its saved mask after BTstack Flash TLV initializes.
    if (!allowed_device_types_explicitly_set) {
        uni_property_value_t val = uni_property_get(UNI_PROPERTY_IDX_HID_ALLOW_TYPES);
        allowed_device_types = val.u8 & UNI_HID_DEVICE_TYPE_ALL;
    }
    return allowed_device_types;
}

bool uni_hid_device_is_cod_supported(uint32_t cod) {
    const uint32_t major_cod = cod & UNI_BT_COD_MAJOR_MASK;
    const uint32_t minor_cod = cod & UNI_BT_COD_MINOR_MASK;
    const uint8_t types = uni_hid_device_get_allowed_types();

    // Bits 7..6 of minor_cod are independent bitflags (Keyboard / Pointing), while bits 5..2
    // are an enumerated Peripheral subclass (Joystick=0x04, Gamepad=0x08, Remote=0x0C, Digitizer=0x14, ...).
    // Composite devices (such as Keyboard+Mouse 0x00C0) pass if any of their types is enabled.
    if (major_cod == UNI_BT_COD_MAJOR_PERIPHERAL) {
        const uint32_t sub_minor = minor_cod & ~UNI_BT_COD_MINOR_KEYBOARD_AND_MICE;
        if ((types & UNI_HID_DEVICE_TYPE_GAMEPAD) &&
            (sub_minor == UNI_BT_COD_MINOR_GAMEPAD || sub_minor == UNI_BT_COD_MINOR_JOYSTICK ||
             sub_minor == UNI_BT_COD_MINOR_REMOTE_CONTROL)) {
            return true;
        }
        if ((types & UNI_HID_DEVICE_TYPE_MOUSE) && (minor_cod & UNI_BT_COD_MINOR_MICE))
            return true;
        if ((types & UNI_HID_DEVICE_TYPE_KEYBOARD) && (minor_cod & UNI_BT_COD_MINOR_KEYBOARD))
            return true;

        return false;
    }

    // Amazon Fire TV remote control uses CoD 0x00400408 (Audio/Video).
    // Treat it as a gamepad.
    if (major_cod == UNI_BT_COD_MAJOR_AUDIO_VIDEO) {
        if (!(types & UNI_HID_DEVICE_TYPE_GAMEPAD))
            return false;
        return cod == 0x400408;
    }
    return false;
}

uni_error_t uni_hid_device_on_device_discovered(bd_addr_t addr, const char* name, uint32_t cod, uint8_t rssi) {
    if (!uni_bt_allowlist_is_allowed_addr(addr)) {
        loge("Ignoring device, not in allow-list: %s\n", bd_addr_to_str(addr));
        return UNI_ERROR_IGNORE_DEVICE;
    }

    // As returned by BTStack, the bigger the RSSI number, the better, being 255 the closest possible (?).
    if (rssi < UNI_BT_RSSI_THRESHOLD) {
        logi("Device %s too far away, try moving it closer to Bluepad32 device\n", bd_addr_to_str(addr));
        return UNI_ERROR_IGNORE_DEVICE;
    }

    // Reject unsupported or disabled HID device types before calling the platform callback.
    if (!uni_hid_device_is_cod_supported(cod)) {
        logd("Unsupported Class of Device: %#x\n", (unsigned int)cod);
        return UNI_ERROR_IGNORE_DEVICE;
    }

    // Finally, give the platform the choice to connect to it
    if (uni_get_platform()->on_device_discovered)
        return uni_get_platform()->on_device_discovered(addr, name, cod, rssi);

    return UNI_ERROR_SUCCESS;
}

void uni_hid_device_set_incoming(uni_hid_device_t* d, bool incoming) {
    if (d == NULL) {
        loge("ERROR: Invalid device\n");
        return;
    }

    d->conn.incoming = incoming;
}

bool uni_hid_device_is_incoming(const uni_hid_device_t* d) {
    return d->conn.incoming;
}

void uni_hid_device_set_name(uni_hid_device_t* d, const char* name) {
    if (d == NULL) {
        loge("ERROR: Invalid device\n");
        return;
    }
    if (name == NULL) {
        loge("Invalid name");
        return;
    }

    strncpy(d->name, name, sizeof(d->name) - 1);
    d->name[sizeof(d->name) - 1] = 0;

    d->flags |= FLAGS_HAS_NAME;
}

bool uni_hid_device_has_name(const uni_hid_device_t* d) {
    if (d == NULL) {
        loge("ERROR: Invalid device\n");
        return false;
    }

    return (d->flags & FLAGS_HAS_NAME) != 0;
}

void uni_hid_device_set_hid_descriptor(uni_hid_device_t* d, const uint8_t* descriptor, uint16_t len) {
    if (d == NULL) {
        loge("ERROR: Invalid device\n");
        return;
    }
    // Reject NULL descriptor pointers when a positive length is specified to avoid
    // undefined behavior in memcpy.
    if (!descriptor && len > 0) {
        loge("ERROR: Invalid HID descriptor\n");
        return;
    }

    int min = btstack_min(HID_MAX_DESCRIPTOR_LEN, len);
    if (min > 0) {
        memcpy(d->hid_descriptor, descriptor, (size_t)min);
    }
    d->hid_descriptor_len = min;
    d->flags |= FLAGS_HAS_HID_DESCRIPTOR;

    //    printf_hexdump(descriptor, len);
}

bool uni_hid_device_has_hid_descriptor(const uni_hid_device_t* d) {
    if (d == NULL) {
        loge("ERROR: Invalid device\n");
        return false;
    }

    return (d->flags & FLAGS_HAS_HID_DESCRIPTOR) != 0;
}

void uni_hid_device_set_product_id(uni_hid_device_t* d, uint16_t product_id) {
    d->product_id = product_id;
    d->flags |= FLAGS_HAS_PRODUCT_ID;
}

uint16_t uni_hid_device_get_product_id(const uni_hid_device_t* d) {
    return d->product_id;
}

void uni_hid_device_set_vendor_id(uni_hid_device_t* d, uint16_t vendor_id) {
    if (vendor_id == 0) {
        loge("Invalid vendor_id = 0%04x\n", vendor_id);
        return;
    }
    d->vendor_id = vendor_id;
    d->flags |= FLAGS_HAS_VENDOR_ID;
}

uint16_t uni_hid_device_get_vendor_id(const uni_hid_device_t* d) {
    return d->vendor_id;
}

void uni_hid_device_connect(uni_hid_device_t* d) {
    if (d == NULL) {
        loge("uni_hid_device_connect: invalid hid device: NULL\n");
        return;
    }

    logi("Device %s is connected\n", bd_addr_to_str(d->conn.btaddr));

    // Update connection state
    uni_bt_conn_set_connected(&d->conn, true);
    // Tell platforms connection is ready
    uni_hid_device_on_connected(d, true);
}

void uni_hid_device_disconnect(uni_hid_device_t* d) {
    gap_connection_type_t type;

    if (d == NULL) {
        loge("uni_hid_device_disconnect: invalid hid device: NULL\n");
        return;
    }

    // Disconnect child first
    if (d->child)
        uni_hid_device_disconnect(d->child);

    // Might be called from different states... perhaps the device was already connected.
    // Or perhaps it got disconnected in the middle of a connection.
    bool connected = false;

    if (uni_hid_device_is_virtual_device(d))
        logi("Disconnecting virtual device: %s\n", bd_addr_to_str(d->conn.btaddr));
    else
        logi("Disconnecting device: %s\n", bd_addr_to_str(d->conn.btaddr));

    connected = d->conn.connected;

    // Cleanup
    if (!uni_hid_device_is_virtual_device(d)) {
        type = gap_get_connection_type(d->conn.handle);
        if (IS_ENABLED(UNI_ENABLE_BLE) && type == GAP_CONNECTION_LE) {
            uni_bt_le_disconnect(d);
        }
#if UNI_ENABLE_BREDR
        else if (IS_ENABLED(UNI_ENABLE_BREDR) && type == GAP_CONNECTION_ACL) {
            uni_bt_bredr_disconnect(d);
        }
#endif
        else {
            loge("uni_hid_device_disconnect: Unknown GAP connection type: %d\n", type);
        }
    }

    // Close possible open connections
    uni_bt_conn_set_connected(&d->conn, false);

    // Disconnected, so no longer needs the timers
    btstack_run_loop_remove_timer(&d->connection_timer);
    btstack_run_loop_remove_timer(&d->inquiry_remote_name_timer);
    btstack_run_loop_remove_timer(&d->misc_button_delay_timer);
    uni_hid_parser_rumble_stop_timers(d);
    // Allow custom BLE GATT parsers (e.g., Switch 2 and Steam Triton) to unregister
    // GATT notification listeners and stop parser-owned timers stored in parser_data[]
    // before the slot is recycled or reconnected.
    if (d->report_parser.deinit) {
        d->report_parser.deinit(d);
    }

    // If it was already connected, tell platforms
    if (connected)
        uni_hid_device_on_connected(d, false);
}

void uni_hid_device_delete(uni_hid_device_t* d) {
    if (d == NULL) {
        loge("uni_hid_device_delete: invalid hid device: NULL\n");
        return;
    }

    // If this device is a virtual child being deleted directly, unlink it from
    // its parent so subsequent parent teardown does not dereference a stale child pointer.
    if (d->parent && d->parent->child == d) {
        d->parent->child = NULL;
    }

    // Delete child first and clear the child pointer to prevent double-deletion.
    if (d->child) {
        uni_hid_device_delete(d->child);
        d->child = NULL;
    }

    if (uni_hid_device_is_virtual_device(d))
        logi("Deleting virtual device: %s\n", bd_addr_to_str(d->conn.btaddr));
    else
        logi("Deleting device: %s\n", bd_addr_to_str(d->conn.btaddr));

    // Remove all embedded btstack_timer_source_t nodes from the BTstack run loop
    // BEFORE uni_hid_device_init() zeroes the struct with memset. Zeroing an active
    // intrusive linked-list node in-place would corrupt BTstack's global timer list.
    btstack_run_loop_remove_timer(&d->connection_timer);
    btstack_run_loop_remove_timer(&d->inquiry_remote_name_timer);
    btstack_run_loop_remove_timer(&d->misc_button_delay_timer);
    uni_hid_parser_rumble_stop_timers(d);
    if (d->report_parser.deinit) {
        d->report_parser.deinit(d);
    }

#if UNI_ENABLE_BREDR
    if (IS_ENABLED(UNI_ENABLE_BREDR)) {
        uni_bt_sdp_query_abort(d);
    }
#endif

    uni_hid_device_init(d);
}

void uni_hid_device_dump_device(uni_hid_device_t* d) {
    const char* conn_type;
    gap_connection_type_t type;

    if (uni_hid_device_is_virtual_device(d)) {
        conn_type = "virtual";
    } else {
        type = gap_get_connection_type(d->conn.handle);
        switch (type) {
            case GAP_CONNECTION_ACL:
                conn_type = "ACL";
                break;
            case GAP_CONNECTION_SCO:
                conn_type = "SCO";
                break;
            case GAP_CONNECTION_LE:
                conn_type = "BLE";
                break;
            default:
                conn_type = "Invalid";
                break;
        }
    }

    logi("\tbtaddr: %s\n", bd_addr_to_str(d->conn.btaddr));
    logi(
        "\tbt: handle=%d (%s), hids_cid=%d, ctrl_cid=0x%04x, intr_cid=0x%04x, cod=0x%08x, flags=0x%08x, "
        "incoming=%d\n",
        d->conn.handle, conn_type, d->hids_cid, d->conn.control_cid, d->conn.interrupt_cid, d->cod, d->flags,
        d->conn.incoming);
    logi("\tmodel: vid=0x%04x, pid=0x%04x, model='%s', name='%s'\n", d->vendor_id, d->product_id,
         uni_gamepad_get_model_name(d->controller_type), d->name);
    logi("\tbattery: %d / 255, type=%s\n", d->controller.battery,
         (d->controller.klass == UNI_CONTROLLER_CLASS_GAMEPAD)         ? "gamepad"
         : (d->controller.klass == UNI_CONTROLLER_CLASS_MOUSE)         ? "mouse"
         : (d->controller.klass == UNI_CONTROLLER_CLASS_BALANCE_BOARD) ? "balance board"
         : (d->controller.klass == UNI_CONTROLLER_CLASS_KEYBOARD)      ? "keyboard"
                                                                       : "unknown");
    if (uni_get_platform()->device_dump)
        uni_get_platform()->device_dump(d);
    if (d->report_parser.device_extra_info) {
        // Format parser-specific hardware/firmware diagnostics into a stack buffer and log
        // only when non-empty (> 0) so parsers with no extra info (e.g. Keyboard, or SInput
        // before feature response) do not emit blank indented lines.
        char extra[128];
        if (d->report_parser.device_extra_info(d, extra, sizeof(extra)) > 0) {
            logi("\t%s\n", extra);
        }
    }
}

void uni_hid_device_dump_all(void) {
    logi("Connected devices:\n");
    for (int i = 0; i < CONFIG_BLUEPAD32_MAX_DEVICES; i++) {
        if (bd_addr_cmp(g_devices[i].conn.btaddr, zero_addr) == 0)
            continue;
        logi("idx=%d:\n", i);
        uni_hid_device_dump_device(&g_devices[i]);
        logi("\n");
    }
}

bool uni_hid_device_guess_controller_type_from_name(uni_hid_device_t* d, const char* name) {
    if (!name)
        return false;

    // Try with the different pre-SDP matchers.
    // Don't include Xbox here yet, since we should try to get the HID descriptor first.
    // This is because the Xbox Wireless has 3 different types of HID descriptors.
    for (size_t i = 0; i < ARRAY_SIZE(k_pre_sdp_name_matchers); i++) {
        if (k_pre_sdp_name_matchers[i](d, name)) {
            uni_hid_device_guess_controller_type_from_pid_vid(d);
            return true;
        }
    }
    return false;
}

void uni_hid_device_guess_controller_type_from_pid_vid(uni_hid_device_t* d) {
    if (uni_hid_device_has_controller_type(d)) {
        logi("device already has a controller type");
        return;
    }
    // Try to guess it from Vendor/Product id.
    uni_controller_type_t type = uni_guess_controller_type(d->vendor_id, d->product_id);

    // If it fails, try to guess it from COD
    if (type == CONTROLLER_TYPE_Unknown || type == CONTROLLER_TYPE_UnknownNonSteamController ||
        type == CONTROLLER_TYPE_UnknownSteamController) {
        logi("Device (vendor_id=0x%04x, product_id=0x%04x) not found in DB.\n", d->vendor_id, d->product_id);
        if (uni_hid_device_is_mouse(d)) {
            type = CONTROLLER_TYPE_GenericMouse;
        } else if (uni_hid_device_is_keyboard(d)) {
            type = CONTROLLER_TYPE_GenericKeyboard;
        } else if (uni_hid_parser_xboxone_does_name_match(d, d->name)) {
            // Needed for some Xbox Controllers clones, like the GameSir T3s, that returns empty
            // answers for SDP queries.
            type = CONTROLLER_TYPE_XBoxOneController;
        } else {
            loge("Failed to find gamepad profile for device. Fallback: using Android profile.\n");
            type = CONTROLLER_TYPE_AndroidController;
        }
    }

    // Subtype is still unknown, it will be set by the relevant parse_input_report() func
    d->controller_subtype = CONTROLLER_SUBTYPE_NONE;

    d->controller_type = type;
    d->flags |= FLAGS_HAS_CONTROLLER_TYPE;

    setup_report_parser(d);
}

bool uni_hid_device_has_controller_type(const uni_hid_device_t* d) {
    if (d == NULL) {
        loge("ERROR: Invalid device\n");
        return false;
    }

    return (d->flags & FLAGS_HAS_CONTROLLER_TYPE) != 0;
}

void uni_hid_device_set_connection_handle(uni_hid_device_t* d, hci_con_handle_t handle) {
    d->conn.handle = handle;
}

void uni_hid_device_process_controller(uni_hid_device_t* d) {
    uni_gamepad_t gp;
    if (uni_bt_conn_get_state(&d->conn) != UNI_BT_CONN_STATE_DEVICE_READY) {
        return;
    }

    if (d->controller.klass == UNI_CONTROLLER_CLASS_GAMEPAD) {
        gp = uni_gamepad_remap(&d->controller.gamepad);
        d->controller.gamepad = gp;
    }

    if (uni_get_platform()->on_controller_data != NULL)
        uni_get_platform()->on_controller_data(d, &d->controller);
    else if (uni_get_platform()->on_gamepad_data != NULL)
        // Deprecated: should implement only on_controller_data.
        uni_get_platform()->on_gamepad_data(d, &d->controller.gamepad);

    // FIXME: each backend should decide what to do with misc buttons
    process_misc_button_system(d);
    process_misc_button_home(d);
}

// Try to send the report now. If it can't, queue it and send it in the next
// event loop.
void uni_hid_device_send_report(uni_hid_device_t* d, uint16_t cid, const uint8_t* report, uint16_t len) {
    if (d == NULL) {
        loge("Send report: Invalid device\n");
        return;
    }
    if (cid == 0) {
        loge("Send report: Invalid cid: %d\n", cid);
        return;
    }

    if (!report || len == 0) {
        loge("Send report: Invalid report\n");
        return;
    }

    // Preserve strict FIFO ordering: if earlier packets are already queued, append this packet
    // behind them instead of letting it bypass queued packets via an immediate l2cap_send().
    if (!uni_circular_buffer_is_empty(&d->outgoing_buffer)) {
        if (len > HID_MAX_OUTGOING_REPORT_LEN) {
            loge("ERROR: outgoing buffer: report is too big %d\n", len);
            return;
        }
        if (uni_circular_buffer_put(&d->outgoing_buffer, (int16_t)cid, report, len) != UNI_CIRCULAR_BUFFER_ERROR_OK) {
            loge("ERROR: circular buffer full. Cannot queue report\n");
        }
        l2cap_request_can_send_now_event(cid);
        return;
    }

    int err = l2cap_send(cid, (uint8_t*)report, len);
    if (err != 0) {
        logd("Could not send report (error=0x%04x). Adding it to queue\n", err);
        if (len > HID_MAX_OUTGOING_REPORT_LEN) {
            loge("ERROR: outgoing buffer: report is too big %d\n", len);
            return;
        }
        if (uni_circular_buffer_put(&d->outgoing_buffer, (int16_t)cid, report, len) != UNI_CIRCULAR_BUFFER_ERROR_OK) {
            loge("ERROR: circular buffer full. Cannot queue report\n");
        }
        l2cap_request_can_send_now_event(cid);
    }
}

// Sends an interrupt-report. If it can't, it will queue it and try again later.
void uni_hid_device_send_intr_report(uni_hid_device_t* d, const uint8_t* report, uint16_t len) {
    if (d == NULL) {
        loge("Invalid device\n");
        return;
    }
    uni_hid_device_send_report(d, d->conn.interrupt_cid, report, len);
}

// Queue a control-report and send it the report in the next event loop.
// It uses the "control" channel.
void uni_hid_device_send_ctrl_report(uni_hid_device_t* d, const uint8_t* report, uint16_t len) {
    if (d == NULL) {
        loge("Invalid device\n");
        return;
    }
    uni_hid_device_send_report(d, d->conn.control_cid, report, len);
}

// Send the reports that are already queued in strict FIFO order.
void uni_hid_device_send_queued_reports(uni_hid_device_t* d) {
    if (d == NULL) {
        loge("Invalid device\n");
        return;
    }

    if (uni_circular_buffer_is_empty(&d->outgoing_buffer)) {
        logd("circular buffer empty?\n");
        return;
    }

    int16_t saved_head = d->outgoing_buffer.head_idx;
    uint8_t data[HID_MAX_OUTGOING_REPORT_LEN];
    int data_len = 0;
    int16_t cid = 0;
    if (uni_circular_buffer_get(&d->outgoing_buffer, &cid, data, &data_len) != UNI_CIRCULAR_BUFFER_ERROR_OK) {
        loge("ERROR: could not get buffer from circular buffer.\n");
        return;
    }
    if (cid <= 0 || data_len <= 0 || data_len > HID_MAX_OUTGOING_REPORT_LEN) {
        loge("ERROR: invalid queued report (cid=%d, len=%d)\n", cid, data_len);
        return;
    }

    int err = l2cap_send((uint16_t)cid, data, (uint16_t)data_len);
    if (err != 0) {
        // Restore head_idx so the unsent packet remains at the front of the FIFO queue.
        logd("Could not send queued report (error=0x%04x). Keeping at head of queue\n", err);
        d->outgoing_buffer.head_idx = saved_head;
        l2cap_request_can_send_now_event((uint16_t)cid);
        return;
    }

    if (!uni_circular_buffer_is_empty(&d->outgoing_buffer)) {
        l2cap_request_can_send_now_event((uint16_t)cid);
    }
}

bool uni_hid_device_does_require_hid_descriptor(const uni_hid_device_t* d) {
    if (d == NULL) {
        loge("uni_hid_device_does_require_hid_descriptor: failed, device is NULL\n");
        return false;
    }

    // If the parser has a "parse_usage" functions, it is safe to assume that a HID descriptor
    // is needed. "Parse_usage" cannot work without a HID descriptor.
    return (d->report_parser.parse_usage != NULL);
}

bool uni_hid_device_is_mouse(const uni_hid_device_t* d) {
    if (d == NULL) {
        loge("uni_hid_device_is_mouse: failed, device is NULL\n");
        return false;
    }

    return ((d->cod & UNI_BT_COD_MAJOR_MASK) == UNI_BT_COD_MAJOR_PERIPHERAL) &&
           ((d->cod & UNI_BT_COD_MINOR_MASK & UNI_BT_COD_MINOR_MICE) != 0);
}

bool uni_hid_device_is_keyboard(const uni_hid_device_t* d) {
    if (d == NULL) {
        loge("uni_hid_device_is_keyboard: failed, device is NULL\n");
        return false;
    }

    return ((d->cod & UNI_BT_COD_MAJOR_MASK) == UNI_BT_COD_MAJOR_PERIPHERAL) &&
           ((d->cod & UNI_BT_COD_MINOR_MASK & UNI_BT_COD_MINOR_KEYBOARD) != 0);
}

bool uni_hid_device_is_gamepad(const uni_hid_device_t* d) {
    if (d == NULL) {
        loge("uni_hid_device_is_gamepad: failed, device is NULL\n");
        return false;
    }

    // Amazon Fire TV remote control uses CoD 0x00400408 (Audio/Video).
    if (d->cod == 0x400408)
        return true;

    // Bits 5..2 of the Peripheral minor class are an enumerated subclass, not bitflags.
    // Match Joystick (0x04), Gamepad (0x08), and Remote Control (0x0C), excluding Digitizer/Card Reader/Pen.
    const uint32_t sub_minor = d->cod & (UNI_BT_COD_MINOR_MASK & ~UNI_BT_COD_MINOR_KEYBOARD_AND_MICE);
    return ((d->cod & UNI_BT_COD_MAJOR_MASK) == UNI_BT_COD_MAJOR_PERIPHERAL) &&
           (sub_minor == UNI_BT_COD_MINOR_GAMEPAD || sub_minor == UNI_BT_COD_MINOR_JOYSTICK ||
            sub_minor == UNI_BT_COD_MINOR_REMOTE_CONTROL);
}

bool uni_hid_device_is_virtual_device(const uni_hid_device_t* d) {
    // Safe to assume that when parent is not NULL, it means it is a virtual device.
    return d->parent != NULL;
}
