// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Ricardo Quesada
// http://retro.moe/unijoysticle2

/**
 * @file test_uni_bt_packet_handlers.c
 * @brief Layer 2 BTstack Event, GAP, L2CAP, SDP, and BLE Packet Handler Contract Test Suite.
 *
 * Exercises Bluepad32's Bluetooth state machines and protocol event handlers in-process:
 *  1. `TEST(bt_setup_state_machine_full_walk)`: Full walk of `uni_bt_setup()` through all 7
 *     setup steps (`SETUP_STATE_READY`), command-credit stall handling, re-invocation reset
 *     (`setup_fn_idx = 0`), and `on_init_complete == NULL` safety check.
 *  2. `TEST(bt_gap_inquiry_result_with_rssi_and_cod_filter)`: Synthesizes `GAP_EVENT_INQUIRY_RESULT`
 *     (valid Gamepad CoD + EIR VID/PID/Name vs unsupported Computer CoD vs weak RSSI) and
 *     `HCI_EVENT_PIN_CODE_REQUEST` (Gamepad reversed local BD_ADDR PIN vs Keyboard "0000" PIN).
 *  3. `TEST(bt_l2cap_channel_opened_psm_routing_and_error_cleanup)`: Synthesizes
 *     `L2CAP_EVENT_CHANNEL_OPENED` (`PSM_HID_CONTROL = 0x0011`, `PSM_HID_INTERRUPT = 0x0013`)
 *     and non-zero status error cleanup.
 *  4. `TEST(bt_l2cap_incoming_connection_accept_and_decline)`: Synthesizes
 *     `L2CAP_EVENT_INCOMING_CONNECTION` (accepting supported device and declining when
 *     allowlist or incoming-connection policy rejects).
 *  5. `TEST(bt_sdp_pid_and_hid_query_result_chunks_and_truncation)`: Uses
 *     `uni_bt_sdp_set_device_for_test()`, `uni_handle_sdp_pid_query_result()`, and
 *     `uni_handle_sdp_hid_query_result()` to feed multi-chunk DES (`0x0201` VID, `0x0202` PID,
 *     `0x0206` HID descriptor list) across TC-1 through TC-6, verifying bounded DES iteration
 *     (`sdp_des_iterator_init_safe()` and `sdp_des_iterator_get_element_len_safe()` across
 *     BTstack 1.6.2 and 1.8.2+), rejection of truncated/trailing/non-DES outer and inner
 *     elements without out-of-bounds reads, and `> 512`-byte oversized stream rejection.
 *  6. `TEST(bt_le_adv_report_64byte_name_overflow_regression)`: Synthesizes
 *     `GAP_EVENT_ADVERTISING_REPORT` with Appearance `0x03C4` (Gamepad), non-HID Appearance
 *     `0x0040` (Phone), and a 100-byte oversized `BLUETOOTH_DATA_TYPE_COMPLETE_LOCAL_NAME`
 *     verifying the 63-byte clamp (`strlen(name) == 63`, `name[63] == '\0'`).
 *  7. `TEST(bt_bredr_l2cap_data_packet_strips_header_and_routes)`: Synthesizes `L2CAP_DATA_PACKET`
 *     starting with `0xa1` (`HID_MESSAGE_TYPE_DATA | HID_REPORT_TYPE_INPUT`) on the HID Interrupt
 *     CID and verifies `&packet[1], size - 1` is routed to `uni_hid_parse_input_report()`.
 *  8. `TEST(bt_disconnect_cleans_up_device)`: Synthesizes `HCI_EVENT_DISCONNECTION_COMPLETE`
 *     and verifies device cleanup and `on_device_disconnected` callback invocation.
 */

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ble/att_db.h>
#include <ble/le_device_db_tlv.h>
#include <bluetooth_data_types.h>
#include <btstack.h>
#include <btstack_memory.h>
#include <btstack_run_loop.h>
#include <btstack_run_loop_base.h>
#include <btstack_run_loop_posix.h>
#include <btstack_tlv.h>
#include <classic/sdp_util.h>
#include <hci.h>
#include <hci_transport.h>
#include <l2cap.h>

#include "bt/uni_bt.h"
#include "bt/uni_bt_allowlist.h"
#include "bt/uni_bt_bredr.h"
#include "bt/uni_bt_conn.h"
#include "bt/uni_bt_defines.h"
#include "bt/uni_bt_le.h"
#include "bt/uni_bt_sdp.h"
#include "bt/uni_bt_service.gatt.h"
#include "bt/uni_bt_service.h"
#include "bt/uni_bt_setup.h"
#include "controller/uni_controller.h"
#include "controller/uni_controller_type.h"
#include "controller/uni_gamepad.h"
#include "parser/uni_hid_parser_steam_triton.h"
#include "parser/uni_hid_parser_switch2.h"
#include "platform/uni_platform.h"
#include "sdkconfig.h"
#include "test_check.h"
#include "uni_common.h"
#include "uni_config.h"
#include "uni_error.h"
#include "uni_hid_device.h"
#include "uni_log.h"
#include "uni_property.h"
#include "uni_virtual_device.h"

// Silence verbose protocol logs during unit tests unless debugging.
static bool g_silence_logs = true;

void uni_logv(const char* fmt, va_list args) {
    if (g_silence_logs) {
        return;
    }
    vfprintf(stdout, fmt, args);
}

// ============================================================================
// Mock HCI Transport & Mock Platform Vtable
// ============================================================================

static int g_transport_open_count = 0;
static int g_transport_send_count = 0;
static uint16_t g_last_hci_cmd_opcode = 0;
static uint16_t g_pending_crypto_opcode = 0;
static uint8_t g_last_hci_cmd_buf[260];
static int g_last_hci_cmd_size = 0;
static uint8_t g_last_acl_buf[260];
static int g_last_acl_size = 0;
static bool g_auto_replenish_credits = true;
static void (*g_transport_packet_handler)(uint8_t packet_type, uint8_t* packet, uint16_t size) = NULL;

static void dummy_transport_init(const void* transport_config) {
    ARG_UNUSED(transport_config);
}

static int dummy_transport_open(void) {
    g_transport_open_count++;
    return 0;
}

static int dummy_transport_close(void) {
    return 0;
}

static void dummy_transport_register_packet_handler(void (*handler)(uint8_t packet_type,
                                                                    uint8_t* packet,
                                                                    uint16_t size)) {
    g_transport_packet_handler = handler;
}

static int dummy_transport_can_send_packet_now(uint8_t packet_type) {
    ARG_UNUSED(packet_type);
    return 1;
}

static int dummy_transport_send_packet(uint8_t packet_type, uint8_t* packet, int size) {
    g_transport_send_count++;
    if (packet_type == HCI_COMMAND_DATA_PACKET && size >= 2) {
        g_last_hci_cmd_opcode = little_endian_read_16(packet, 0);
        if (g_last_hci_cmd_opcode == 0x2018 || g_last_hci_cmd_opcode == 0x2017) {
            g_pending_crypto_opcode = g_last_hci_cmd_opcode;
        }
        g_last_hci_cmd_size = (size < (int)sizeof(g_last_hci_cmd_buf)) ? size : (int)sizeof(g_last_hci_cmd_buf);
        memcpy(g_last_hci_cmd_buf, packet, (size_t)g_last_hci_cmd_size);
    } else if (packet_type == HCI_ACL_DATA_PACKET && size > 0) {
        g_last_acl_size = (size < (int)sizeof(g_last_acl_buf)) ? size : (int)sizeof(g_last_acl_buf);
        memcpy(g_last_acl_buf, packet, (size_t)g_last_acl_size);
    }
    // Release BTstack's outgoing packet buffer lock and replenish HCI command credits
    // so synchronous unit tests can issue consecutive HCI commands without spinning
    // the POSIX run loop.
    if (hci_get_stack()) {
        hci_get_stack()->hci_packet_buffer_reserved = false;
        if (g_auto_replenish_credits) {
            hci_get_stack()->num_cmd_packets = 255;
        }
    }
    return 0;
}

static const hci_transport_t g_dummy_transport = {
    .name = "dummy_bt_packet_test",
    .init = dummy_transport_init,
    .open = dummy_transport_open,
    .close = dummy_transport_close,
    .register_packet_handler = dummy_transport_register_packet_handler,
    .can_send_packet_now = dummy_transport_can_send_packet_now,
    .send_packet = dummy_transport_send_packet,
};

// Mock Platform Tracking Counters
static int g_init_complete_count = 0;
static int g_discovered_count = 0;
static int g_connected_count = 0;
static int g_disconnected_count = 0;
static int g_ready_count = 0;
static int g_controller_data_count = 0;
static int g_oob_event_count = 0;
static uni_error_t g_discover_return_value = UNI_ERROR_SUCCESS;
static uni_error_t g_ready_return_value = UNI_ERROR_SUCCESS;

static void mock_platform_init(int argc, const char** argv) {
    ARG_UNUSED(argc);
    ARG_UNUSED(argv);
}

static void mock_platform_on_init_complete(void) {
    g_init_complete_count++;
}

static uni_error_t mock_platform_on_device_discovered(bd_addr_t addr, const char* name, uint32_t cod, uint8_t rssi) {
    (void)addr;
    ARG_UNUSED(name);
    ARG_UNUSED(cod);
    ARG_UNUSED(rssi);
    g_discovered_count++;
    return g_discover_return_value;
}

static void mock_platform_on_device_connected(uni_hid_device_t* d) {
    ARG_UNUSED(d);
    g_connected_count++;
}

static void mock_platform_on_device_disconnected(uni_hid_device_t* d) {
    ARG_UNUSED(d);
    g_disconnected_count++;
}

static uni_error_t mock_platform_on_device_ready(uni_hid_device_t* d) {
    ARG_UNUSED(d);
    g_ready_count++;
    return g_ready_return_value;
}

static void mock_platform_on_controller_data(uni_hid_device_t* d, uni_controller_t* ctl) {
    ARG_UNUSED(d);
    ARG_UNUSED(ctl);
    g_controller_data_count++;
}

static void mock_platform_on_oob_event(uni_platform_oob_event_t event, void* data) {
    ARG_UNUSED(event);
    ARG_UNUSED(data);
    g_oob_event_count++;
}

static const uni_property_t* mock_platform_get_property(uni_property_idx_t idx) {
    ARG_UNUSED(idx);
    return NULL;
}

static struct uni_platform g_mock_platform = {
    .name = "test_bt_packet_handlers_mock",
    .init = mock_platform_init,
    .on_init_complete = mock_platform_on_init_complete,
    .on_device_discovered = mock_platform_on_device_discovered,
    .on_device_connected = mock_platform_on_device_connected,
    .on_device_disconnected = mock_platform_on_device_disconnected,
    .on_device_ready = mock_platform_on_device_ready,
    .on_controller_data = mock_platform_on_controller_data,
    .on_oob_event = mock_platform_on_oob_event,
    .get_property = mock_platform_get_property,
};

struct uni_platform* uni_get_platform(void) {
    return &g_mock_platform;
}

// ============================================================================
// Packet Construction & Reset Helpers
// ============================================================================

/**
 * @brief Replenish BTstack HCI command credits and release outgoing packet buffer reservation.
 */
static void replenish_hci_cmd_credits(void) {
    if (hci_get_stack()) {
        hci_get_stack()->hci_packet_buffer_reserved = false;
        hci_get_stack()->num_cmd_packets = 255;
    }
}

/**
 * @brief Store a `bd_addr_t` in little-endian (reversed) byte order as expected by BTstack event getters.
 */
static void put_bd_addr_reversed(uint8_t* dst, const bd_addr_t addr) {
    reverse_bd_addr(addr, dst);
}

/**
 * @brief Reset mock counters, allowlist, BLE service identity/auth, and HID device table between tests.
 */
static void reset_test_fixture(void) {
    btstack_run_loop_base_timers = NULL;
    uni_hid_device_set_allowed_types(UNI_HID_DEVICE_TYPE_ALL);
    uni_hid_device_setup();
    uni_bt_allowlist_remove_all();
    uni_bt_allowlist_set_enabled(false);
    uni_bt_allow_incoming_connections(true);
    uni_bt_sdp_set_device_for_test(NULL);
    uni_bt_service_set_name("Bluepad32");
    uni_bt_service_set_password(NULL);
    uni_gamepad_set_mappings(&GAMEPAD_DEFAULT_MAPPINGS);
    uni_gamepad_set_mappings_type(UNI_GAMEPAD_MAPPINGS_TYPE_XBOX);

    g_mock_platform.on_init_complete = mock_platform_on_init_complete;
    g_discover_return_value = UNI_ERROR_SUCCESS;
    g_ready_return_value = UNI_ERROR_SUCCESS;
    g_auto_replenish_credits = true;
    replenish_hci_cmd_credits();

    g_init_complete_count = 0;
    g_discovered_count = 0;
    g_connected_count = 0;
    g_disconnected_count = 0;
    g_ready_count = 0;
    g_controller_data_count = 0;
    g_oob_event_count = 0;
    g_last_hci_cmd_opcode = 0;
}

// ============================================================================
// 1. TEST(bt_setup_state_machine_full_walk)
// ============================================================================

TEST(bt_setup_state_machine_full_walk) {
    reset_test_fixture();

    // Ensure BLE and BR/EDR are enabled so uni_bt_setup() exercises both setup paths.
    uni_bt_bredr_set_enabled(true);
    uni_bt_le_set_enabled(true);

    int err = uni_bt_setup();
    ASSERT_EQ(UNI_ERROR_SUCCESS, err);
    EXPECT_FALSE(uni_bt_setup_is_ready());
    ASSERT_EQ(0, g_init_complete_count);

    // Verify BTstack hci_stack_t invariants configured by uni_bt_bredr_setup():
    // - SSP auto-accept enabled (BTstack v1.8.2+ regression guard)
    // - Minimum encryption key size set to 7 bytes (Errata 11838)
    // - Connectable enabled, inquiry mode set to RSSI + EIR
    ASSERT_NE(NULL, hci_get_stack());
    EXPECT_EQ(1, hci_get_stack()->ssp_auto_accept);
    EXPECT_EQ(7, hci_get_stack()->gap_required_encyrption_key_size);
    EXPECT_EQ(1, hci_get_stack()->connectable);
    EXPECT_EQ(0, hci_get_stack()->discoverable);
    EXPECT_EQ(INQUIRY_MODE_RSSI_AND_EIR, hci_get_stack()->inquiry_mode);

    // Non-HCI_EVENT_PACKET must be ignored while setup is not ready.
    uint8_t dummy_l2cap[] = {0xa1, 0x01, 0x00};
    uni_bt_packet_handler(L2CAP_DATA_PACKET, 0x0040, dummy_l2cap, sizeof(dummy_l2cap));
    EXPECT_FALSE(uni_bt_setup_is_ready());

    // BTSTACK_EVENT_POWERON_FAILED and HCI_STATE_INITIALIZING must not advance setup_state.
    uint8_t poweron_failed_pkt[] = {BTSTACK_EVENT_POWERON_FAILED, 0};
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, poweron_failed_pkt, sizeof(poweron_failed_pkt));
    EXPECT_FALSE(uni_bt_setup_is_ready());

    uint8_t state_init_pkt[] = {BTSTACK_EVENT_STATE, 1, HCI_STATE_INITIALIZING};
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, state_init_pkt, sizeof(state_init_pkt));
    EXPECT_FALSE(uni_bt_setup_is_ready());

    // Step 1: BTSTACK_EVENT_STATE (HCI_STATE_WORKING) transitions to SETUP_STATE_BLUEPAD32_IN_PROGRESS
    // and executes setup_fns[0] (setup_write_simple_pairing_mode, opcode 0x0c56).
    replenish_hci_cmd_credits();
    uint8_t state_working_pkt[] = {BTSTACK_EVENT_STATE, 1, HCI_STATE_WORKING};
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, state_working_pkt, sizeof(state_working_pkt));
    EXPECT_FALSE(uni_bt_setup_is_ready());
    EXPECT_EQ(0x0c56, g_last_hci_cmd_opcode);

    // Test command-credit stall branch: when num_cmd_packets == 0, HCI_EVENT_COMMAND_COMPLETE
    // must not advance setup_fn_idx or crash.
    g_auto_replenish_credits = false;
    hci_get_stack()->num_cmd_packets = 0;
    uint8_t cmd_complete_pkt[] = {HCI_EVENT_COMMAND_COMPLETE, 4, 1, 0x56, 0x0c, 0x00};
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, cmd_complete_pkt, sizeof(cmd_complete_pkt));
    EXPECT_FALSE(uni_bt_setup_is_ready());
    ASSERT_EQ(0, g_init_complete_count);

    // Restore command credits and walk through all 7 setup/command-complete steps:
    // Step 2 executes setup_fns[1] (setup_set_event_filter, opcode 0x0c05) and transitions
    // to SETUP_STATE_READY; subsequent steps verify post-ready HCI_EVENT_COMMAND_COMPLETE handling.
    g_auto_replenish_credits = true;
    replenish_hci_cmd_credits();
    for (int step = 0; step < 7; step++) {
        replenish_hci_cmd_credits();
        uni_bt_packet_handler(HCI_EVENT_PACKET, 0, cmd_complete_pkt, sizeof(cmd_complete_pkt));
    }
    EXPECT_TRUE(uni_bt_setup_is_ready());
    EXPECT_EQ(1, g_init_complete_count);

    // Re-invocation reset (setup_fn_idx = 0) & NULL on_init_complete safety check:
    g_mock_platform.on_init_complete = NULL;
    err = uni_bt_setup();
    ASSERT_EQ(UNI_ERROR_SUCCESS, err);
    EXPECT_FALSE(uni_bt_setup_is_ready());

    replenish_hci_cmd_credits();
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, state_working_pkt, sizeof(state_working_pkt));
    EXPECT_FALSE(uni_bt_setup_is_ready());

    replenish_hci_cmd_credits();
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, cmd_complete_pkt, sizeof(cmd_complete_pkt));
    EXPECT_TRUE(uni_bt_setup_is_ready());
    // Count remains 1 because on_init_complete was NULL during the second walk.
    EXPECT_EQ(1, g_init_complete_count);

    g_mock_platform.on_init_complete = mock_platform_on_init_complete;
}

// ============================================================================
// 2. TEST(bt_gap_inquiry_result_with_rssi_and_cod_filter)
// ============================================================================

/**
 * @brief Synthesize a BTstack `GAP_EVENT_INQUIRY_RESULT` (0xE1) HCI event packet.
 *
 * Encodes peer BD_ADDR, page scan repetition mode, 24-bit Class of Device (CoD), clock offset,
 * optional RSSI, optional Device ID (VID/PID), and optional EIR name in BTstack's exact getter layout.
 */
static uint16_t build_gap_inquiry_result_pkt(uint8_t* pkt,
                                             const bd_addr_t addr,
                                             uint8_t page_scan_rep_mode,
                                             uint32_t cod,
                                             uint16_t clock_offset,
                                             uint8_t rssi_avail,
                                             uint8_t rssi,
                                             uint8_t dev_id_avail,
                                             uint16_t vid,
                                             uint16_t pid,
                                             const char* name) {
    uint8_t name_len = name ? (uint8_t)strlen(name) : 0;
    pkt[0] = GAP_EVENT_INQUIRY_RESULT;
    pkt[1] = (uint8_t)(25 + name_len);
    put_bd_addr_reversed(&pkt[2], addr);
    pkt[8] = page_scan_rep_mode;
    little_endian_store_24(pkt, 9, cod);
    little_endian_store_16(pkt, 12, clock_offset);
    pkt[14] = rssi_avail;
    pkt[15] = rssi;
    pkt[16] = dev_id_avail;
    little_endian_store_16(pkt, 17, 0x0001);  // vendor_id_source (Bluetooth SIG)
    little_endian_store_16(pkt, 19, vid);
    little_endian_store_16(pkt, 21, pid);
    little_endian_store_16(pkt, 23, 0x0100);  // version
    pkt[25] = (name != NULL) ? 1 : 0;
    pkt[26] = name_len;
    if (name_len > 0) {
        memcpy(&pkt[27], name, name_len);
    }
    return (uint16_t)(27 + name_len);
}

TEST(bt_gap_inquiry_result_with_rssi_and_cod_filter) {
    reset_test_fixture();
    uint8_t pkt[128];

    // Case 1: Unsupported Class of Device (Computer Major CoD = 0x0100) -> Ignored.
    bd_addr_t addr_computer = {0x11, 0x22, 0x33, 0x44, 0x55, 0x01};
    uint16_t pkt_len =
        build_gap_inquiry_result_pkt(pkt, addr_computer, 0x01, 0x0100, 0x1234, 1, 210, 0, 0, 0, "MacBook Pro");
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, pkt, pkt_len);
    EXPECT_EQ(NULL, uni_hid_device_get_instance_for_address(addr_computer));
    EXPECT_EQ(0, g_discovered_count);

    // Case 2: Supported Gamepad CoD but RSSI (100) below UNI_BT_RSSI_THRESHOLD (155) -> Ignored.
    bd_addr_t addr_weak_rssi = {0x11, 0x22, 0x33, 0x44, 0x55, 0x02};
    uint32_t gamepad_cod = UNI_BT_COD_MAJOR_PERIPHERAL | UNI_BT_COD_MINOR_GAMEPAD;
    pkt_len = build_gap_inquiry_result_pkt(pkt, addr_weak_rssi, 0x01, gamepad_cod, 0x1234, 1, 100, 1, 0x054c, 0x0268,
                                           "PLAYSTATION(R)3 Controller");
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, pkt, pkt_len);
    EXPECT_EQ(NULL, uni_hid_device_get_instance_for_address(addr_weak_rssi));
    EXPECT_EQ(0, g_discovered_count);

    // Case 3: Supported Gamepad CoD (0x0508) with strong RSSI (215) + EIR VID/PID/Name -> Accepted & Created.
    bd_addr_t addr_gamepad = {0x11, 0x22, 0x33, 0x44, 0x55, 0x03};
    pkt_len = build_gap_inquiry_result_pkt(pkt, addr_gamepad, 0x01, gamepad_cod, 0x1234, 1, 215, 1, 0x054c, 0x0268,
                                           "PLAYSTATION(R)3 Controller");
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, pkt, pkt_len);

    uni_hid_device_t* d = uni_hid_device_get_instance_for_address(addr_gamepad);
    ASSERT_NE(NULL, d);
    EXPECT_EQ(1, g_discovered_count);
    EXPECT_EQ(gamepad_cod, d->cod);
    EXPECT_EQ(215, d->conn.rssi);
    EXPECT_EQ(0x01, d->conn.page_scan_repetition_mode);
    EXPECT_EQ(0x1234 | UNI_BT_CLOCK_OFFSET_VALID, d->conn.clock_offset);
    EXPECT_EQ(0, strcmp("PLAYSTATION(R)3 Controller", d->name));
    EXPECT_EQ(CONTROLLER_TYPE_PS3Controller, d->controller_type);
    EXPECT_EQ(SDP_QUERY_NOT_NEEDED, d->sdp_query_type);

    // Case 4: HCI_EVENT_PIN_CODE_REQUEST for Gamepad (6-byte reversed local BD_ADDR PIN)
    // vs Keyboard ("0000" 4-byte PIN).
    hci_get_stack()->gap_pairing_state = 0;
    uint8_t pin_pkt[8];
    pin_pkt[0] = HCI_EVENT_PIN_CODE_REQUEST;
    pin_pkt[1] = 6;
    put_bd_addr_reversed(&pin_pkt[2], addr_gamepad);
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, pin_pkt, sizeof(pin_pkt));
    EXPECT_EQ(6, hci_get_stack()->gap_pairing_pin_len);

    hci_get_stack()->gap_pairing_state = 0;
    bd_addr_t addr_kb = {0x11, 0x22, 0x33, 0x44, 0x55, 0x04};
    uni_hid_device_t* d_kb = uni_hid_device_create(addr_kb);
    ASSERT_NE(NULL, d_kb);
    uni_hid_device_set_cod(d_kb, UNI_BT_COD_MAJOR_PERIPHERAL | UNI_BT_COD_MINOR_KEYBOARD);
    put_bd_addr_reversed(&pin_pkt[2], addr_kb);
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, pin_pkt, sizeof(pin_pkt));
    EXPECT_EQ(4, hci_get_stack()->gap_pairing_pin_len);
    EXPECT_EQ(0, memcmp("0000", hci_get_stack()->gap_pairing_input.gap_pairing_pin, 4));
}

// ============================================================================
// 3. TEST(bt_l2cap_channel_opened_psm_routing_and_error_cleanup)
// ============================================================================

/**
 * @brief Synthesize a 26-byte BTstack `L2CAP_EVENT_CHANNEL_OPENED` (0x70) HCI event packet.
 */
static void build_l2cap_channel_opened_pkt(uint8_t pkt[26],
                                           uint8_t status,
                                           const bd_addr_t addr,
                                           hci_con_handle_t handle,
                                           uint16_t psm,
                                           uint16_t local_cid,
                                           uint16_t remote_cid,
                                           uint8_t incoming) {
    memset(pkt, 0, 26);
    pkt[0] = L2CAP_EVENT_CHANNEL_OPENED;
    pkt[1] = 24;
    pkt[2] = status;
    put_bd_addr_reversed(&pkt[3], addr);
    little_endian_store_16(pkt, 9, handle);
    little_endian_store_16(pkt, 11, psm);
    little_endian_store_16(pkt, 13, local_cid);
    little_endian_store_16(pkt, 15, remote_cid);
    little_endian_store_16(pkt, 17, 672);     // local_mtu
    little_endian_store_16(pkt, 19, 672);     // remote_mtu
    little_endian_store_16(pkt, 21, 0xffff);  // flush_timeout
    pkt[23] = incoming;
}

TEST(bt_l2cap_channel_opened_psm_routing_and_error_cleanup) {
    reset_test_fixture();
    uint8_t pkt[26];

    // Create a known gamepad device (DualShock 3, SDP_QUERY_NOT_NEEDED).
    bd_addr_t addr = {0x22, 0x33, 0x44, 0x55, 0x66, 0x01};
    uni_hid_device_t* d = uni_hid_device_create(addr);
    ASSERT_NE(NULL, d);
    uni_hid_device_set_name(d, "PLAYSTATION(R)3 Controller");
    EXPECT_TRUE(uni_hid_device_guess_controller_type_from_name(d, d->name));
    d->sdp_query_type = SDP_QUERY_NOT_NEEDED;

    // 1. Open PSM_HID_CONTROL (0x0011) -> routes to d->conn.control_cid = 0x0040.
    build_l2cap_channel_opened_pkt(pkt, 0x00, addr, 0x0031, PSM_HID_CONTROL, 0x0040, 0x0050, 0);
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0x0040, pkt, sizeof(pkt));
    EXPECT_EQ(0x0040, d->conn.control_cid);
    EXPECT_FALSE(d->conn.connected);
    EXPECT_EQ(0, g_connected_count);

    // 2. Open PSM_HID_INTERRUPT (0x0013) -> routes to d->conn.interrupt_cid = 0x0041,
    // marks device connected, and transitions FSM to UNI_BT_CONN_STATE_DEVICE_READY.
    build_l2cap_channel_opened_pkt(pkt, 0x00, addr, 0x0031, PSM_HID_INTERRUPT, 0x0041, 0x0051, 0);
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0x0041, pkt, sizeof(pkt));
    EXPECT_EQ(0x0041, d->conn.interrupt_cid);
    EXPECT_TRUE(d->conn.connected);
    EXPECT_EQ(1, g_connected_count);
    EXPECT_EQ(1, g_ready_count);
    EXPECT_EQ(UNI_BT_CONN_STATE_DEVICE_READY, uni_bt_conn_get_state(&d->conn));

    // 3. Non-zero status error on L2CAP_EVENT_CHANNEL_OPENED -> disconnects & deletes device.
    bd_addr_t addr_err = {0x22, 0x33, 0x44, 0x55, 0x66, 0x02};
    uni_hid_device_t* d_err = uni_hid_device_create(addr_err);
    ASSERT_NE(NULL, d_err);
    uni_hid_device_connect(d_err);
    int prev_disc = g_disconnected_count;

    build_l2cap_channel_opened_pkt(pkt, L2CAP_CONNECTION_RESPONSE_RESULT_REFUSED_SECURITY, addr_err, 0x0032,
                                   PSM_HID_CONTROL, 0x0042, 0x0052, 0);
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0x0042, pkt, sizeof(pkt));
    EXPECT_EQ(NULL, uni_hid_device_get_instance_for_address(addr_err));
    EXPECT_EQ(prev_disc + 1, g_disconnected_count);
}

// ============================================================================
// 4. TEST(bt_l2cap_incoming_connection_accept_and_decline)
// ============================================================================

/**
 * @brief Synthesize a 16-byte BTstack `L2CAP_EVENT_INCOMING_CONNECTION` (0x72) HCI event packet.
 */
static void build_l2cap_incoming_conn_pkt(uint8_t pkt[16],
                                          const bd_addr_t addr,
                                          hci_con_handle_t handle,
                                          uint16_t psm,
                                          uint16_t local_cid,
                                          uint16_t remote_cid) {
    memset(pkt, 0, 16);
    pkt[0] = L2CAP_EVENT_INCOMING_CONNECTION;
    pkt[1] = 14;
    put_bd_addr_reversed(&pkt[2], addr);
    little_endian_store_16(pkt, 8, handle);
    little_endian_store_16(pkt, 10, psm);
    little_endian_store_16(pkt, 12, local_cid);
    little_endian_store_16(pkt, 14, remote_cid);
}

TEST(bt_l2cap_incoming_connection_accept_and_decline) {
    reset_test_fixture();
    uint8_t pkt[16];

    bd_addr_t allowed_addr = {0x33, 0x44, 0x55, 0x66, 0x77, 0x01};
    bd_addr_t blocked_addr = {0x33, 0x44, 0x55, 0x66, 0x77, 0x99};

    // Enable allowlist with only `allowed_addr` registered.
    EXPECT_TRUE(uni_bt_allowlist_add_addr(allowed_addr));
    uni_bt_allowlist_set_enabled(true);

    // 1. Incoming connection from `blocked_addr` (not in allowlist) -> Declined, no device created.
    build_l2cap_incoming_conn_pkt(pkt, blocked_addr, 0x0050, PSM_HID_CONTROL, 0x0060, 0x0070);
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0x0060, pkt, sizeof(pkt));
    EXPECT_EQ(NULL, uni_hid_device_get_instance_for_address(blocked_addr));

    // 2. Incoming PSM_HID_CONTROL connection from `allowed_addr` -> Accepted, device created & marked incoming.
    build_l2cap_incoming_conn_pkt(pkt, allowed_addr, 0x0051, PSM_HID_CONTROL, 0x0061, 0x0071);
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0x0061, pkt, sizeof(pkt));
    uni_hid_device_t* d = uni_hid_device_get_instance_for_address(allowed_addr);
    ASSERT_NE(NULL, d);
    EXPECT_TRUE(uni_hid_device_is_incoming(d));
    EXPECT_EQ(0x0051, d->conn.handle);
    EXPECT_EQ(0x0061, d->conn.control_cid);

    // 3. Incoming PSM_HID_INTERRUPT connection from `allowed_addr` -> Accepted, interrupt_cid assigned.
    build_l2cap_incoming_conn_pkt(pkt, allowed_addr, 0x0051, PSM_HID_INTERRUPT, 0x0062, 0x0072);
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0x0062, pkt, sizeof(pkt));
    EXPECT_EQ(0x0062, d->conn.interrupt_cid);

    // 4. Incoming connections globally disabled (`uni_bt_allow_incoming_connections(false)`) -> Declined.
    uni_bt_allowlist_set_enabled(false);
    uni_bt_allow_incoming_connections(false);
    bd_addr_t addr_disabled = {0x33, 0x44, 0x55, 0x66, 0x77, 0x02};
    build_l2cap_incoming_conn_pkt(pkt, addr_disabled, 0x0052, PSM_HID_CONTROL, 0x0063, 0x0073);
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0x0063, pkt, sizeof(pkt));
    EXPECT_EQ(NULL, uni_hid_device_get_instance_for_address(addr_disabled));
    uni_bt_allow_incoming_connections(true);
}

// ============================================================================
// 5. TEST(bt_sdp_pid_and_hid_query_result_chunks_and_truncation)
// ============================================================================

/**
 * @brief Stream a multi-byte SDP Data Element byte-by-byte via `SDP_EVENT_QUERY_ATTRIBUTE_VALUE` (0x93).
 *
 * Faithfully reproduces BTstack's two-phase `sdp_parser_process_byte()` contract:
 *  - During `GET_ATTRIBUTE_VALUE_LENGTH` (`offset < header_len`), `attribute_length` in the emitted
 *    packet is `0` because `sdp_parser_emit_value_byte()` runs before `de_state_size()` computes
 *    `sdp_parser_attribute_value_size`.
 *  - During `GET_ATTRIBUTE_VALUE` (`offset >= header_len`), `attribute_length` equals `attribute_len`.
 */
static void stream_sdp_attribute_bytes(void (*handler)(uint8_t, uint16_t, uint8_t*, uint16_t),
                                       uint16_t record_id,
                                       uint16_t attribute_id,
                                       const uint8_t* data,
                                       uint16_t attribute_len) {
    uint32_t header_len = (attribute_len > 0) ? de_get_header_size(data) : 0;
    uint8_t pkt[11];
    pkt[0] = SDP_EVENT_QUERY_ATTRIBUTE_VALUE;
    pkt[1] = 9;
    little_endian_store_16(pkt, 2, record_id);
    little_endian_store_16(pkt, 4, attribute_id);
    for (uint16_t offset = 0; offset < attribute_len; offset++) {
        uint16_t reported_attr_len = (offset < header_len) ? 0 : attribute_len;
        little_endian_store_16(pkt, 6, reported_attr_len);
        little_endian_store_16(pkt, 8, offset);
        pkt[10] = data[offset];
        handler(HCI_EVENT_PACKET, 0, pkt, sizeof(pkt));
    }
}

/**
 * @brief Verify two-phase SDP attribute streaming and bounded DES iteration (TC-1 through TC-6).
 *
 * Exercises `uni_handle_sdp_pid_query_result()` and `uni_handle_sdp_hid_query_result()` across:
 *  - **TC-1:** Valid nested `DE_DES -> DE_DES -> DE_STRING` HID report descriptor extraction.
 *  - **TC-2a/2b/2c:** Outer `sdp_des_iterator_init_safe()` rejection on truncated outer `DE_DES`,
 *    trailing bytes after outer `DE_DES`, and non-`DE_DES` outer elements (`DE_NIL`, `DE_UINT16`).
 *  - **TC-3:** Outer loop `sdp_des_iterator_get_element_len_safe() == 0` `break` guard when a
 *    child `DE_DES` header exceeds the remaining outer sequence length (protecting BTstack 1.6.2's
 *    unbounded `des_iterator_get_type()` and `des_iterator_next()`).
 *  - **TC-4:** Inner loop `sdp_des_iterator_get_element_len_safe() == 0` `break` guard when a
 *    child `DE_STRING` header exceeds the remaining inner sequence length.
 *  - **TC-5:** Outer loop `des_iterator_get_type() != DE_DES` `continue` path skipping a leading
 *    `DE_UINT8` sibling before extracting a valid inner `DE_DES`.
 *  - **TC-6:** Rejection of `> 512`-byte oversized attribute streams and out-of-bounds `data_offset`.
 */
TEST(bt_sdp_pid_and_hid_query_result_chunks_and_truncation) {
    reset_test_fixture();

    bd_addr_t addr = {0x44, 0x55, 0x66, 0x77, 0x88, 0x01};
    uni_hid_device_t* d = uni_hid_device_create(addr);
    ASSERT_NE(NULL, d);
    // Mark as incoming so SDP completion does not attempt to open a live L2CAP channel.
    uni_hid_device_set_incoming(d, true);
    uni_bt_sdp_set_device_for_test(d);

    // 1. Stream BLUETOOTH_ATTRIBUTE_VENDOR_ID (0x0201) = 0x054c (Sony) and
    //    BLUETOOTH_ATTRIBUTE_PRODUCT_ID (0x0202) = 0x09cc (DualShock 4 v2) as 3-byte DE_UINT16 elements.
    const uint8_t de_vid_sony[] = {0x09, 0x05, 0x4c};
    const uint8_t de_pid_ds4[] = {0x09, 0x09, 0xcc};
    stream_sdp_attribute_bytes(uni_handle_sdp_pid_query_result, 1, BLUETOOTH_ATTRIBUTE_VENDOR_ID, de_vid_sony,
                               sizeof(de_vid_sony));
    stream_sdp_attribute_bytes(uni_handle_sdp_pid_query_result, 1, BLUETOOTH_ATTRIBUTE_PRODUCT_ID, de_pid_ds4,
                               sizeof(de_pid_ds4));
    EXPECT_EQ(0x054c, uni_hid_device_get_vendor_id(d));
    EXPECT_EQ(0x09cc, uni_hid_device_get_product_id(d));

    // Complete the PnP ID query; verify controller_type is resolved to PS4Controller.
    uint8_t sdp_complete_pkt[] = {SDP_EVENT_QUERY_COMPLETE, 1, 0x00};
    uni_handle_sdp_pid_query_result(HCI_EVENT_PACKET, 0, sdp_complete_pkt, sizeof(sdp_complete_pkt));
    EXPECT_EQ(CONTROLLER_TYPE_PS4Controller, d->controller_type);

    // 2. TC-1: Stream valid BLUETOOTH_ATTRIBUTE_HID_DESCRIPTOR_LIST (0x0206) as a nested
    //    DE_DES -> DE_DES -> DE_STRING (with leading DE_UINT8(0x22) report descriptor type).
    static const uint8_t sample_hid_desc[] = {
        0x05, 0x01,        // Usage Page (Generic Desktop)
        0x09, 0x05,        // Usage (Game Pad)
        0xa1, 0x01,        // Collection (Application)
        0x09, 0x30,        //   Usage (X)
        0x09, 0x31,        //   Usage (Y)
        0x15, 0x00,        //   Logical Minimum (0)
        0x26, 0xff, 0x00,  // Logical Maximum (255)
        0x75, 0x08,        //   Report Size (8)
        0x95, 0x02,        //   Report Count (2)
        0x81, 0x02,        //   Input (Data,Var,Abs)
        0xc0               // End Collection
    };
    uint8_t des_buf[64];
    de_create_sequence(des_buf);
    uint8_t* sub_seq = de_push_sequence(des_buf);
    de_add_number(sub_seq, DE_UINT, DE_SIZE_8, 0x22);  // Report Descriptor type
    de_add_data(sub_seq, DE_STRING, sizeof(sample_hid_desc), (uint8_t*)sample_hid_desc);
    de_pop_sequence(des_buf, sub_seq);
    uint16_t des_len = (uint16_t)de_get_len(des_buf);

    uni_bt_sdp_set_device_for_test(d);
    stream_sdp_attribute_bytes(uni_handle_sdp_hid_query_result, 1, BLUETOOTH_ATTRIBUTE_HID_DESCRIPTOR_LIST, des_buf,
                               des_len);
    EXPECT_EQ((int)sizeof(sample_hid_desc), d->hid_descriptor_len);
    EXPECT_EQ(0, memcmp(d->hid_descriptor, sample_hid_desc, sizeof(sample_hid_desc)));

    // 3. TC-2a: Outer DES length mismatch — truncated outer DES
    //    (de_get_len_safe(sdp_attribute_value, attr_len) == 0 != attr_len).
    //    Header 0x35, 0x10 claims 2 + 16 = 18 bytes, but attr_len is only 6.
    const uint8_t truncated_outer_des[] = {0x35, 0x10, 0x35, 0x02, 0x08, 0x22};
    stream_sdp_attribute_bytes(uni_handle_sdp_hid_query_result, 2, BLUETOOTH_ATTRIBUTE_HID_DESCRIPTOR_LIST,
                               truncated_outer_des, sizeof(truncated_outer_des));
    EXPECT_EQ((int)sizeof(sample_hid_desc), d->hid_descriptor_len);
    EXPECT_EQ(0, memcmp(d->hid_descriptor, sample_hid_desc, sizeof(sample_hid_desc)));

    // 4. TC-2b: Outer DES length mismatch — trailing bytes after outer DES
    //    (de_get_len_safe(sdp_attribute_value, attr_len) < attr_len).
    //    Header 0x35, 0x02 claims 2 + 2 = 4 bytes, but attr_len is 6.
    const uint8_t trailing_bytes_outer_des[] = {0x35, 0x02, 0x08, 0x22, 0x00, 0x00};
    stream_sdp_attribute_bytes(uni_handle_sdp_hid_query_result, 3, BLUETOOTH_ATTRIBUTE_HID_DESCRIPTOR_LIST,
                               trailing_bytes_outer_des, sizeof(trailing_bytes_outer_des));
    EXPECT_EQ((int)sizeof(sample_hid_desc), d->hid_descriptor_len);
    EXPECT_EQ(0, memcmp(d->hid_descriptor, sample_hid_desc, sizeof(sample_hid_desc)));

    // 5. TC-2c: Outer element is not a DE_DES (both DE_NIL length mismatch and valid DE_UINT16
    //    where de_get_len_safe(buf, 3) == 3 passes but des_iterator_init() returns false).
    const uint8_t malformed_non_des[] = {0x00, 0x00, 0x00, 0x00};
    stream_sdp_attribute_bytes(uni_handle_sdp_hid_query_result, 4, BLUETOOTH_ATTRIBUTE_HID_DESCRIPTOR_LIST,
                               malformed_non_des, sizeof(malformed_non_des));
    EXPECT_EQ((int)sizeof(sample_hid_desc), d->hid_descriptor_len);

    const uint8_t non_des_uint16[] = {0x09, 0x12, 0x34};
    stream_sdp_attribute_bytes(uni_handle_sdp_hid_query_result, 5, BLUETOOTH_ATTRIBUTE_HID_DESCRIPTOR_LIST,
                               non_des_uint16, sizeof(non_des_uint16));
    EXPECT_EQ((int)sizeof(sample_hid_desc), d->hid_descriptor_len);
    EXPECT_EQ(0, memcmp(d->hid_descriptor, sample_hid_desc, sizeof(sample_hid_desc)));

    // 6. TC-3: Outer DES with truncated child DE_DES element
    //    (sdp_des_iterator_get_element_len_safe(&attribute_list_it) == 0 -> break).
    //    Outer DE_DES (0x35, 0x04) has valid total length 6, but child DE_DES at offset 2
    //    (0x35, 0x10) claims 18 bytes when only 4 bytes remain in the outer sequence.
    const uint8_t outer_des_truncated_child[] = {0x35, 0x04, 0x35, 0x10, 0x08, 0x22};
    stream_sdp_attribute_bytes(uni_handle_sdp_hid_query_result, 6, BLUETOOTH_ATTRIBUTE_HID_DESCRIPTOR_LIST,
                               outer_des_truncated_child, sizeof(outer_des_truncated_child));
    EXPECT_EQ((int)sizeof(sample_hid_desc), d->hid_descriptor_len);
    EXPECT_EQ(0, memcmp(d->hid_descriptor, sample_hid_desc, sizeof(sample_hid_desc)));

    // 7. TC-4: Inner DES with truncated child DE_STRING element
    //    (sdp_des_iterator_get_element_len_safe(&additional_des_it) == 0 -> break).
    //    Outer DE_DES (0x35, 0x06) has valid length 8; inner DE_DES (0x35, 0x04) has valid length 6
    //    containing a valid DE_UINT8 (0x08, 0x22) followed by a truncated DE_STRING (0x25, 0x20)
    //    claiming 2 + 32 = 34 bytes when only 2 bytes remain in the inner sequence.
    const uint8_t inner_des_truncated_string[] = {0x35, 0x06, 0x35, 0x04, 0x08, 0x22, 0x25, 0x20};
    stream_sdp_attribute_bytes(uni_handle_sdp_hid_query_result, 7, BLUETOOTH_ATTRIBUTE_HID_DESCRIPTOR_LIST,
                               inner_des_truncated_string, sizeof(inner_des_truncated_string));
    EXPECT_EQ((int)sizeof(sample_hid_desc), d->hid_descriptor_len);
    EXPECT_EQ(0, memcmp(d->hid_descriptor, sample_hid_desc, sizeof(sample_hid_desc)));

    // 8. TC-5: Outer DES with a leading non-DE_DES sibling (DE_UINT8) followed by a valid inner DE_DES.
    //    Verifies outer loop `des_iterator_get_type(&attribute_list_it) != DE_DES` `continue` branch
    //    advances cleanly to the valid inner DE_DES and extracts `alt_hid_desc`.
    static const uint8_t alt_hid_desc[] = {0x05, 0x01, 0x09, 0x04, 0xa1, 0x01, 0xc0};
    uint8_t des_buf_sibling[64];
    de_create_sequence(des_buf_sibling);
    de_add_number(des_buf_sibling, DE_UINT, DE_SIZE_8, 0x01);  // Leading non-DE_DES outer sibling
    uint8_t* sub_seq_sibling = de_push_sequence(des_buf_sibling);
    de_add_number(sub_seq_sibling, DE_UINT, DE_SIZE_8, 0x22);
    de_add_data(sub_seq_sibling, DE_STRING, sizeof(alt_hid_desc), (uint8_t*)alt_hid_desc);
    de_pop_sequence(des_buf_sibling, sub_seq_sibling);
    uint16_t des_sibling_len = (uint16_t)de_get_len(des_buf_sibling);

    stream_sdp_attribute_bytes(uni_handle_sdp_hid_query_result, 8, BLUETOOTH_ATTRIBUTE_HID_DESCRIPTOR_LIST,
                               des_buf_sibling, des_sibling_len);
    EXPECT_EQ((int)sizeof(alt_hid_desc), d->hid_descriptor_len);
    EXPECT_EQ(0, memcmp(d->hid_descriptor, alt_hid_desc, sizeof(alt_hid_desc)));

    // Restore sample_hid_desc before TC-6 oversized stream checks.
    stream_sdp_attribute_bytes(uni_handle_sdp_hid_query_result, 9, BLUETOOTH_ATTRIBUTE_HID_DESCRIPTOR_LIST, des_buf,
                               des_len);
    EXPECT_EQ((int)sizeof(sample_hid_desc), d->hid_descriptor_len);
    EXPECT_EQ(0, memcmp(d->hid_descriptor, sample_hid_desc, sizeof(sample_hid_desc)));

    // 9. TC-6: Adversarial > 512-byte (600-byte) SDP attribute value stream & out-of-bounds data_offset guards:
    //    Verify uni_handle_sdp_hid_query_result and uni_handle_sdp_pid_query_result reject
    //    oversized attribute_length (> MAX_ATTRIBUTE_VALUE_SIZE == 512) without buffer overflow,
    //    and verify uni_hid_device_set_hid_descriptor truncates > 512-byte descriptors to 512 bytes.
    uint8_t* oversized_stream = (uint8_t*)malloc(600);
    ASSERT_NE(NULL, oversized_stream);
    memset(oversized_stream, 0xaa, 600);

    stream_sdp_attribute_bytes(uni_handle_sdp_hid_query_result, 10, BLUETOOTH_ATTRIBUTE_HID_DESCRIPTOR_LIST,
                               oversized_stream, 600);
    stream_sdp_attribute_bytes(uni_handle_sdp_pid_query_result, 10, BLUETOOTH_ATTRIBUTE_VENDOR_ID, oversized_stream,
                               600);
    // Previous valid HID descriptor and VID must remain intact.
    EXPECT_EQ((int)sizeof(sample_hid_desc), d->hid_descriptor_len);
    EXPECT_EQ(0, memcmp(d->hid_descriptor, sample_hid_desc, sizeof(sample_hid_desc)));
    EXPECT_EQ(0x054c, uni_hid_device_get_vendor_id(d));

    uint8_t oob_pkt[11] = {SDP_EVENT_QUERY_ATTRIBUTE_VALUE, 9, 0x0a, 0x00, 0x06, 0x02, 0x00, 0x00, 0x00, 0x02, 0xff};
    // Case A: attr_len == 0, data_offset == 512 (0x0200) -> rejected.
    uni_handle_sdp_hid_query_result(HCI_EVENT_PACKET, 0, oob_pkt, sizeof(oob_pkt));
    // Case B: attr_len == 4, data_offset == 4 -> rejected.
    little_endian_store_16(oob_pkt, 6, 4);
    little_endian_store_16(oob_pkt, 8, 4);
    uni_handle_sdp_hid_query_result(HCI_EVENT_PACKET, 0, oob_pkt, sizeof(oob_pkt));
    EXPECT_EQ((int)sizeof(sample_hid_desc), d->hid_descriptor_len);

    // Direct descriptor setter truncation check (> 512 bytes clamped to HID_MAX_DESCRIPTOR_LEN == 512).
    uni_hid_device_set_hid_descriptor(d, oversized_stream, 600);
    EXPECT_EQ(HID_MAX_DESCRIPTOR_LEN, d->hid_descriptor_len);
    free(oversized_stream);

    uni_handle_sdp_hid_query_result(HCI_EVENT_PACKET, 0, sdp_complete_pkt, sizeof(sdp_complete_pkt));
    EXPECT_EQ(UNI_BT_CONN_STATE_DEVICE_READY, uni_bt_conn_get_state(&d->conn));
}

// ============================================================================
// 6. TEST(bt_le_adv_report_64byte_name_overflow_regression)
// ============================================================================

/**
 * @brief Synthesize a BTstack `GAP_EVENT_ADVERTISING_REPORT` (0xE2) packet with Appearance and Complete Local Name AD
 * structures.
 */
static uint16_t build_le_adv_report_pkt(uint8_t* pkt,
                                        const bd_addr_t addr,
                                        uint8_t rssi,
                                        uint16_t appearance,
                                        const char* name_bytes,
                                        uint8_t name_len) {
    uint8_t ad_pos = 0;
    uint8_t* ad_data = &pkt[12];

    // AD Structure 1: Appearance (0x19)
    ad_data[ad_pos++] = 3;
    ad_data[ad_pos++] = BLUETOOTH_DATA_TYPE_APPEARANCE;
    little_endian_store_16(ad_data, ad_pos, appearance);
    ad_pos = (uint8_t)(ad_pos + 2);

    // AD Structure 2: Complete Local Name (0x09)
    if (name_len > 0 && name_bytes != NULL) {
        ad_data[ad_pos++] = (uint8_t)(1 + name_len);
        ad_data[ad_pos++] = BLUETOOTH_DATA_TYPE_COMPLETE_LOCAL_NAME;
        memcpy(&ad_data[ad_pos], name_bytes, name_len);
        ad_pos = (uint8_t)(ad_pos + name_len);
    }

    pkt[0] = GAP_EVENT_ADVERTISING_REPORT;
    pkt[1] = (uint8_t)(10 + ad_pos);
    pkt[2] = 0x00;  // advertising_event_type
    pkt[3] = BD_ADDR_TYPE_LE_PUBLIC;
    put_bd_addr_reversed(&pkt[4], addr);
    pkt[10] = rssi;
    pkt[11] = ad_pos;
    return (uint16_t)(12 + ad_pos);
}

TEST(bt_le_adv_report_64byte_name_overflow_regression) {
    reset_test_fixture();
    uint8_t pkt[256];

    char oversized_name[100];
    memset(oversized_name, 'X', sizeof(oversized_name));

    // 1. Non-HID Appearance 0x0040 (Phone) with 100-byte name -> Clamped safely, then ignored by filter.
    bd_addr_t addr_phone = {0x55, 0x66, 0x77, 0x88, 0x99, 0x01};
    uint16_t pkt_len = build_le_adv_report_pkt(pkt, addr_phone, 210, 0x0040, oversized_name, 100);
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, pkt, pkt_len);
    EXPECT_EQ(NULL, uni_hid_device_get_instance_for_address(addr_phone));

    // 2. Gamepad Appearance 0x03C4 (UNI_BT_HID_APPEARANCE_GAMEPAD) with 100-byte oversized name ->
    //    Verifies get_advertisement_data() clamps local name to 63 bytes + null terminator without
    //    overflowing `char name[64]` on the stack.
    bd_addr_t addr_ble_pad = {0x55, 0x66, 0x77, 0x88, 0x99, 0x02};
    pkt_len = build_le_adv_report_pkt(pkt, addr_ble_pad, 210, UNI_BT_HID_APPEARANCE_GAMEPAD, oversized_name, 100);
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, pkt, pkt_len);

    uni_hid_device_t* d = uni_hid_device_get_instance_for_address(addr_ble_pad);
    ASSERT_NE(NULL, d);
    EXPECT_EQ(63, (int)strlen(d->name));
    EXPECT_EQ('\0', d->name[63]);
    for (int i = 0; i < 63; i++) {
        EXPECT_EQ('X', d->name[i]);
    }
    EXPECT_EQ(UNI_BT_COD_MAJOR_PERIPHERAL | UNI_BT_COD_MINOR_GAMEPAD, d->cod);
    EXPECT_EQ(UNI_BT_CONN_PROTOCOL_BLE, d->conn.protocol);
}

// ============================================================================
// 7. TEST(bt_bredr_l2cap_data_packet_strips_header_and_routes)
// ============================================================================

TEST(bt_bredr_l2cap_data_packet_strips_header_and_routes) {
    reset_test_fixture();

    // Create a DualShock 3 device (0x054c:0x0268) with control_cid = 0x0040 and interrupt_cid = 0x0041.
    bd_addr_t addr = {0x66, 0x77, 0x88, 0x99, 0xaa, 0x01};
    uni_hid_device_t* d = uni_hid_device_create(addr);
    ASSERT_NE(NULL, d);
    d->conn.control_cid = 0x0040;
    d->conn.interrupt_cid = 0x0041;
    uni_hid_device_set_vendor_id(d, 0x054c);
    uni_hid_device_set_product_id(d, 0x0268);
    uni_hid_device_guess_controller_type_from_pid_vid(d);
    uni_hid_device_connect(d);
    EXPECT_TRUE(uni_hid_device_set_ready_complete(d));

    // 1. Short packet (< 2 bytes) and non-0xa1 header on interrupt_cid must be ignored.
    uint8_t short_pkt[] = {0xa1};
    uni_bt_packet_handler(L2CAP_DATA_PACKET, 0x0041, short_pkt, sizeof(short_pkt));
    EXPECT_EQ(0, g_controller_data_count);

    uint8_t bad_hdr_pkt[50];
    memset(bad_hdr_pkt, 0, sizeof(bad_hdr_pkt));
    bad_hdr_pkt[0] = 0xa2;  // Not 0xa1 (DATA | INPUT)
    bad_hdr_pkt[1] = 0x01;
    uni_bt_packet_handler(L2CAP_DATA_PACKET, 0x0041, bad_hdr_pkt, sizeof(bad_hdr_pkt));
    EXPECT_EQ(0, g_controller_data_count);

    // 2. Valid L2CAP_DATA_PACKET starting with 0xa1 followed by a 49-byte DualShock 3 report (0x01):
    //    pkt[0] = 0xa1 (stripped by uni_bt_bredr_on_l2cap_data_packet)
    //    report[0] (pkt[1]) = 0x01 (report_id)
    //    report[2] (pkt[3]) = 0x10 (D-pad Up)
    //    report[3] (pkt[4]) = 0x40 (Cross -> BUTTON_A)
    //    report[6] (pkt[7]) = 0xff (left stick X -> +511)
    //    report[7] (pkt[8]) = 0x80 (left stick Y -> 0)
    //    report[8] (pkt[9]) = 0x80 (right stick X -> 0)
    //    report[9] (pkt[10]) = 0x80 (right stick Y -> 0)
    //    report[19] (pkt[20]) = 0xff (R2 analog -> throttle 1023)
    //    report[30] (pkt[31]) = 0x05 (battery full)
    uint8_t l2cap_ds3_pkt[50];
    memset(l2cap_ds3_pkt, 0, sizeof(l2cap_ds3_pkt));
    l2cap_ds3_pkt[0] = 0xa1;
    l2cap_ds3_pkt[1] = 0x01;
    l2cap_ds3_pkt[3] = 0x10;
    l2cap_ds3_pkt[4] = 0x40;
    l2cap_ds3_pkt[7] = 0xff;
    l2cap_ds3_pkt[8] = 0x80;
    l2cap_ds3_pkt[9] = 0x80;
    l2cap_ds3_pkt[10] = 0x80;
    l2cap_ds3_pkt[20] = 0xff;
    l2cap_ds3_pkt[31] = 0x05;

    uni_bt_packet_handler(L2CAP_DATA_PACKET, 0x0041, l2cap_ds3_pkt, sizeof(l2cap_ds3_pkt));
    EXPECT_EQ(1, g_controller_data_count);
    EXPECT_EQ(DPAD_UP, d->controller.gamepad.dpad);
    EXPECT_TRUE((d->controller.gamepad.buttons & BUTTON_A) != 0);
    EXPECT_EQ(512, d->controller.gamepad.axis_x);
    EXPECT_EQ(1020, d->controller.gamepad.throttle);
}

// ============================================================================
// 8. TEST(bt_disconnect_cleans_up_device)
// ============================================================================

TEST(bt_disconnect_cleans_up_device) {
    reset_test_fixture();

    bd_addr_t addr = {0x77, 0x88, 0x99, 0xaa, 0xbb, 0x01};
    hci_con_handle_t handle = 0x0088;

    uni_hid_device_t* d = uni_hid_device_create(addr);
    ASSERT_NE(NULL, d);
    uni_hid_device_set_connection_handle(d, handle);
    uni_hid_device_connect(d);
    EXPECT_TRUE(uni_hid_device_set_ready_complete(d));

    ASSERT_EQ(d, uni_hid_device_get_instance_for_connection_handle(handle));
    ASSERT_EQ(d, uni_hid_device_get_instance_for_address(addr));
    EXPECT_EQ(1, g_connected_count);
    EXPECT_EQ(0, g_disconnected_count);

    // Synthesize HCI_EVENT_DISCONNECTION_COMPLETE (0x05) for `handle = 0x0088`.
    uint8_t disc_pkt[6];
    disc_pkt[0] = HCI_EVENT_DISCONNECTION_COMPLETE;
    disc_pkt[1] = 4;
    disc_pkt[2] = 0x00;  // status = ERROR_CODE_SUCCESS
    little_endian_store_16(disc_pkt, 3, handle);
    disc_pkt[5] = 0x13;  // reason = Remote User Terminated Connection

    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, disc_pkt, sizeof(disc_pkt));

    // Verify device slot was disconnected, notified to platform, and deleted.
    EXPECT_EQ(1, g_disconnected_count);
    EXPECT_EQ(NULL, uni_hid_device_get_instance_for_connection_handle(handle));
    EXPECT_EQ(NULL, uni_hid_device_get_instance_for_address(addr));
}

// ============================================================================
// 9. TEST(bt_sdp_query_abort_on_disconnect_and_failure_b5)
// ============================================================================

TEST(bt_sdp_query_abort_on_disconnect_and_failure_b5) {
    reset_test_fixture();
    sdp_client_deinit();
    l2cap_init();

    // Case 1: Mid-SDP device disconnect clears sdp_device and removes sdp_query_timer.
    bd_addr_t addr1 = {0x88, 0x99, 0xaa, 0xbb, 0xcc, 0x01};
    uni_hid_device_t* d1 = uni_hid_device_create(addr1);
    ASSERT_NE(NULL, d1);
    uni_hid_device_set_connection_handle(d1, 0x0091);

    uni_bt_sdp_query_start(d1);
    // sdp_query_timer is now armed in btstack_run_loop_base_timers and sdp_device == d1.
    EXPECT_NE(NULL, btstack_run_loop_base_timers);
    EXPECT_EQ(UNI_BT_CONN_STATE_SDP_VENDOR_REQUESTED, uni_bt_conn_get_state(&d1->conn));

    // Case 2: Concurrent second device rejection does NOT abort d1's active SDP query.
    bd_addr_t addr_concurrent = {0x88, 0x99, 0xaa, 0xbb, 0xcc, 0x02};
    uni_hid_device_t* d_concurrent = uni_hid_device_create(addr_concurrent);
    ASSERT_NE(NULL, d_concurrent);
    uni_bt_sdp_query_start(d_concurrent);
    // d_concurrent was rejected and deleted, but d1's SDP query and timer remain active!
    EXPECT_EQ(NULL, uni_hid_device_get_instance_for_address(addr_concurrent));
    EXPECT_EQ(d1, uni_hid_device_get_instance_for_address(addr1));
    EXPECT_NE(NULL, btstack_run_loop_base_timers);

    // Verify d1 is still the active sdp_device by streaming a VID attribute to it.
    const uint8_t de_vid_sony[] = {0x09, 0x05, 0x4c};
    stream_sdp_attribute_bytes(uni_handle_sdp_pid_query_result, 1, BLUETOOTH_ATTRIBUTE_VENDOR_ID, de_vid_sony,
                               sizeof(de_vid_sony));
    EXPECT_EQ(0x054c, uni_hid_device_get_vendor_id(d1));

    // Now disconnect d1 mid-SDP via HCI_EVENT_DISCONNECTION_COMPLETE:
    // uni_hid_device_delete(d1) must invoke uni_bt_sdp_query_abort(d1), disarming sdp_query_timer
    // and clearing sdp_device = NULL.
    uint8_t disc_pkt[6] = {HCI_EVENT_DISCONNECTION_COMPLETE, 4, 0x00, 0x91, 0x00, 0x13};
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, disc_pkt, sizeof(disc_pkt));
    EXPECT_EQ(NULL, uni_hid_device_get_instance_for_address(addr1));
    EXPECT_EQ(NULL, btstack_run_loop_base_timers);

    // Case 3: Early sdp_client_query_uuid16() failure (SDP_QUERY_BUSY != 0) in
    // uni_bt_sdp_query_start_vid_pid() and uni_bt_sdp_query_start_hid_descriptor().
    // Note: sdp_client is still in W4_CONNECT from d1's query above, so sdp_client_ready() is false!
    EXPECT_FALSE(sdp_client_ready());

    bd_addr_t addr_busy_vid = {0x88, 0x99, 0xaa, 0xbb, 0xcc, 0x03};
    uni_hid_device_t* d_busy_vid = uni_hid_device_create(addr_busy_vid);
    ASSERT_NE(NULL, d_busy_vid);
    // uni_bt_sdp_query_start() arms sdp_query_timer, sets sdp_device = d_busy_vid, and calls
    // uni_bt_sdp_query_start_vid_pid(), which gets SDP_QUERY_BUSY and must abort & delete d_busy_vid.
    uni_bt_sdp_query_start(d_busy_vid);
    EXPECT_EQ(NULL, uni_hid_device_get_instance_for_address(addr_busy_vid));
    EXPECT_EQ(NULL, btstack_run_loop_base_timers);

    // Also test uni_bt_sdp_query_start_hid_descriptor() when sdp_client_query_uuid16() returns SDP_QUERY_BUSY:
    bd_addr_t addr_busy_hid = {0x88, 0x99, 0xaa, 0xbb, 0xcc, 0x04};
    uni_hid_device_t* d_busy_hid = uni_hid_device_create(addr_busy_hid);
    ASSERT_NE(NULL, d_busy_hid);
    uni_hid_device_guess_controller_type_from_pid_vid(
        d_busy_hid);  // Populates generic parse_usage -> requires HID descriptor
    EXPECT_TRUE(uni_hid_device_does_require_hid_descriptor(d_busy_hid));
    uni_bt_sdp_set_device_for_test(d_busy_hid);
    uni_bt_sdp_query_start_hid_descriptor(d_busy_hid);
    EXPECT_EQ(NULL, uni_hid_device_get_instance_for_address(addr_busy_hid));
    EXPECT_EQ(NULL, btstack_run_loop_base_timers);

    // Reset BTstack SDP client state and verify a new device d2 can start an SDP query cleanly
    // without being blocked by a stale sdp_device pointer.
    sdp_client_deinit();
    l2cap_init();
    bd_addr_t addr2 = {0x88, 0x99, 0xaa, 0xbb, 0xcc, 0x05};
    uni_hid_device_t* d2 = uni_hid_device_create(addr2);
    ASSERT_NE(NULL, d2);
    uni_bt_sdp_query_start(d2);
    EXPECT_EQ(d2, uni_hid_device_get_instance_for_address(addr2));
    EXPECT_NE(NULL, btstack_run_loop_base_timers);

    uni_hid_device_delete(d2);
    EXPECT_EQ(NULL, btstack_run_loop_base_timers);
    sdp_client_deinit();
    l2cap_init();
}

// ============================================================================
// 10. TEST(bt_le_pnp_id_att_error_status_guard_b6)
// ============================================================================

TEST(bt_le_pnp_id_att_error_status_guard_b6) {
    reset_test_fixture();

    bd_addr_t addr = {0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0x01};
    hci_con_handle_t con_handle = 0x0045;
    uni_hid_device_t* d = uni_hid_device_create(addr);
    ASSERT_NE(NULL, d);
    uni_hid_device_set_connection_handle(d, con_handle);
    ASSERT_EQ(0, uni_hid_device_get_vendor_id(d));
    ASSERT_EQ(0, uni_hid_device_get_product_id(d));

    // Construct a 13-byte GATTSERVICE_SUBEVENT_DEVICE_INFORMATION_PNP_ID (0x08) packet:
    //   [0] = HCI_EVENT_GATTSERVICE_META (0xEA)
    //   [1] = 11 (payload length)
    //   [2] = GATTSERVICE_SUBEVENT_DEVICE_INFORMATION_PNP_ID (0x08)
    //   [3..4] = con_handle (little-endian)
    //   [5] = att_status
    //   [6] = vendor_source_id
    //   [7..8] = vendor_id (little-endian)
    //   [9..10] = product_id (little-endian)
    //   [11..12] = product_version (little-endian)
    uint8_t pnp_pkt[13];
    memset(pnp_pkt, 0, sizeof(pnp_pkt));
    pnp_pkt[0] = HCI_EVENT_GATTSERVICE_META;
    pnp_pkt[1] = sizeof(pnp_pkt) - 2;
    pnp_pkt[2] = GATTSERVICE_SUBEVENT_DEVICE_INFORMATION_PNP_ID;
    little_endian_store_16(pnp_pkt, 3, con_handle);
    pnp_pkt[5] = ATT_ERROR_ATTRIBUTE_NOT_FOUND;  // 0x0A != ATT_ERROR_SUCCESS
    pnp_pkt[6] = 0x02;                           // USB Implementers Forum
    little_endian_store_16(pnp_pkt, 7, 0xDEAD);  // Garbage vendor_id
    little_endian_store_16(pnp_pkt, 9, 0xBEEF);  // Garbage product_id
    little_endian_store_16(pnp_pkt, 11, 0x0100);

    // 1. Dispatch with non-zero ATT error status: vendor_id and product_id MUST remain 0.
    uni_bt_le_on_hci_event_gattservice_meta(pnp_pkt, sizeof(pnp_pkt));
    EXPECT_EQ(0, uni_hid_device_get_vendor_id(d));
    EXPECT_EQ(0, uni_hid_device_get_product_id(d));

    // 2. Dispatch with ATT_ERROR_SUCCESS (0x00) and valid VID=0x045e, PID=0x0b13:
    pnp_pkt[5] = ATT_ERROR_SUCCESS;
    little_endian_store_16(pnp_pkt, 7, 0x045e);
    little_endian_store_16(pnp_pkt, 9, 0x0b13);
    uni_bt_le_on_hci_event_gattservice_meta(pnp_pkt, sizeof(pnp_pkt));
    EXPECT_EQ(0x045e, uni_hid_device_get_vendor_id(d));
    EXPECT_EQ(0x0b13, uni_hid_device_get_product_id(d));
}

// ============================================================================
// 11. TEST(bt_le_setup_legacy_pairing_steam_controller_regression)
// ============================================================================

static void pump_btstack_crypto_and_sm(void) {
    // Pump any pending HCI_OPCODE_HCI_LE_RAND (0x2018) or HCI_OPCODE_HCI_LE_ENCRYPT (0x2017)
    // commands emitted by btstack_crypto / SM, and advance SM's state machine via its 0ms timer.
    for (int step = 0; step < 32; step++) {
        replenish_hci_cmd_credits();
        btstack_run_loop_base_process_timers(btstack_run_loop_get_time_ms() + 1);
        if (g_pending_crypto_opcode == 0x2018) {
            // HCI_OPCODE_HCI_LE_RAND -> Command Complete with 8 random bytes at offset 6
            g_pending_crypto_opcode = 0;
            uint8_t cc_rand[14] = {
                HCI_EVENT_COMMAND_COMPLETE,
                12,
                1,
                0x18,
                0x20,
                ERROR_CODE_SUCCESS,
                (uint8_t)(0x11 + step),
                0x22,
                0x33,
                0x44,
                0x55,
                0x66,
                0x77,
                0x88,
            };
            g_transport_packet_handler(HCI_EVENT_PACKET, cc_rand, sizeof(cc_rand));
        } else if (g_pending_crypto_opcode == 0x2017) {
            // HCI_OPCODE_HCI_LE_ENCRYPT -> Command Complete with 16 encrypted bytes at offset 6
            g_pending_crypto_opcode = 0;
            uint8_t cc_enc[22] = {
                HCI_EVENT_COMMAND_COMPLETE,
                20,
                1,
                0x17,
                0x20,
                ERROR_CODE_SUCCESS,
                0xaa,
                0xbb,
                0xcc,
                0xdd,
                0xee,
                0xff,
                0x00,
                0x11,
                0x22,
                0x33,
                0x44,
                0x55,
                0x66,
                0x77,
                0x88,
                0x99,
            };
            g_transport_packet_handler(HCI_EVENT_PACKET, cc_enc, sizeof(cc_enc));
        } else {
            btstack_run_loop_base_process_timers(btstack_run_loop_get_time_ms() + 1);
            if (g_pending_crypto_opcode == 0) {
                break;
            }
        }
    }
}

TEST(bt_le_setup_legacy_pairing_steam_controller_regression) {
    reset_test_fixture();
    ASSERT_NE(NULL, g_transport_packet_handler);

    // Configure LE Device DB TLV with the active Posix TLV instance so SM identity resolution can query it.
    const btstack_tlv_t* tlv_impl = NULL;
    void* tlv_context_ptr = NULL;
    btstack_tlv_get_instance(&tlv_impl, &tlv_context_ptr);
    ASSERT_NE(NULL, tlv_impl);
    le_device_db_tlv_configure(tlv_impl, tlv_context_ptr);

    // Run uni_bt_le_setup() to configure SM (`sm_set_secure_connections_only_mode(false)`,
    // `sm_set_encryption_key_size_range(7, 16)`, `sm_set_authentication_requirements(SM_AUTHREQ_BONDING)`).
    uni_bt_le_setup();

    // Reset both btstack_crypto and SM internal state by emitting HCI_STATE_HALTING,
    // then transition to HCI_STATE_WORKING and pump the initial ER/IR/DKG/ECC key generation.
    hci_stack_t* stack = hci_get_stack();
    ASSERT_NE(NULL, stack);
    stack->state = HCI_STATE_HALTING;
    hci_emit_state();

    stack->state = HCI_STATE_WORKING;
    stack->acl_packets_total_num = 16;
    stack->le_acl_packets_total_num = 16;
    stack->acl_data_packet_length = 1024;
    stack->le_data_packets_length = 251;
    replenish_hci_cmd_credits();
    g_last_hci_cmd_opcode = 0;
    g_pending_crypto_opcode = 0;
    hci_emit_state();
    pump_btstack_crypto_and_sm();

    // Create a BLE device representing the 2015 Steam Controller (random address C1:92:66:E9:B3:6A).
    bd_addr_t steam_addr = {0xC1, 0x92, 0x66, 0xE9, 0xB3, 0x6A};
    hci_con_handle_t con_handle = 0x004c;
    uni_hid_device_t* d = uni_hid_device_create(steam_addr);
    ASSERT_NE(NULL, d);
    uni_bt_conn_set_protocol(&d->conn, UNI_BT_CONN_PROTOCOL_BLE);

    // 1. Inject HCI_EVENT_LE_META / HCI_SUBEVENT_LE_CONNECTION_COMPLETE (21 bytes) into the HCI transport.
    //    hci.c creates the connection, emits GAP_SUBEVENT_LE_CONNECTION_COMPLETE to SM, and emits
    //    HCI_SUBEVENT_LE_CONNECTION_COMPLETE to uni_bt_le_on_hci_event_le_meta(), which calls
    //    sm_request_pairing(0x004c).
    memset(g_last_acl_buf, 0, sizeof(g_last_acl_buf));
    g_last_acl_size = 0;
    g_last_hci_cmd_opcode = 0;

    uint8_t le_conn_evt[21];
    memset(le_conn_evt, 0, sizeof(le_conn_evt));
    le_conn_evt[0] = HCI_EVENT_LE_META;
    le_conn_evt[1] = 19;
    le_conn_evt[2] = HCI_SUBEVENT_LE_CONNECTION_COMPLETE;
    le_conn_evt[3] = ERROR_CODE_SUCCESS;
    little_endian_store_16(le_conn_evt, 4, con_handle);
    le_conn_evt[6] = HCI_ROLE_MASTER;
    le_conn_evt[7] = BD_ADDR_TYPE_LE_RANDOM;
    put_bd_addr_reversed(&le_conn_evt[8], steam_addr);
    little_endian_store_16(le_conn_evt, 14, 0x0018);  // conn_interval
    little_endian_store_16(le_conn_evt, 16, 0x0000);  // conn_latency
    little_endian_store_16(le_conn_evt, 18, 0x0048);  // supervision_timeout
    le_conn_evt[20] = 0x05;                           // master_clock_accuracy

    g_transport_packet_handler(HCI_EVENT_PACKET, le_conn_evt, sizeof(le_conn_evt));
    EXPECT_EQ(con_handle, d->conn.handle);
    pump_btstack_crypto_and_sm();

    // Verify that SM sent an SMP Pairing Request (0x01) on L2CAP CID 0x0006 with
    // AuthReq == SM_AUTHREQ_BONDING (0x01), NOT forced to 0x29 by sm_sc_only_mode!
    ASSERT_EQ(15, g_last_acl_size);
    EXPECT_EQ(0x0006, little_endian_read_16(g_last_acl_buf, 6));  // L2CAP CID = SMP
    EXPECT_EQ(0x01, g_last_acl_buf[8]);                           // Opcode = Pairing Request (0x01)
    EXPECT_EQ(IO_CAPABILITY_NO_INPUT_NO_OUTPUT, g_last_acl_buf[9]);
    EXPECT_EQ(SM_AUTHREQ_BONDING, g_last_acl_buf[11]);  // AuthReq = Bonding (0x01), SC bit NOT forced
    EXPECT_EQ(16, g_last_acl_buf[12]);                  // Max Encryption Key Size = 16

    // Clear the ACL packet slot counter on the connection so SM can transmit the next PDU if needed.
    hci_connection_t* hci_con = hci_connection_for_handle(con_handle);
    ASSERT_NE(NULL, hci_con);
    hci_con->num_packets_sent = 0;
    memset(g_last_acl_buf, 0, sizeof(g_last_acl_buf));
    g_last_acl_size = 0;
    g_last_hci_cmd_opcode = 0;

    // 2. Inject the exact Steam Controller (2015) SMP Pairing Response (Frame 1370 from hci_dump.pklg):
    //    Opcode = 0x02 (Pairing Response), IO = 0x03 (NoInputNoOutput), OOB = 0x00,
    //    AuthReq = 0x01 (Bonding only, Secure Connections = 0 -> LE Legacy Pairing),
    //    MaxKeySize = 16 (0x10), InitiatorKeyDist = 0x02 (IRK), ResponderKeyDist = 0x03 (LTK | IRK).
    uint8_t steam_pairing_rsp_acl[15] = {
        0x4c, 0x20,  // Handle 0x004c | PB=10
        0x0b, 0x00,  // ACL length = 11
        0x07, 0x00,  // L2CAP length = 7
        0x06, 0x00,  // L2CAP CID = 0x0006 (SMP)
        0x02,        // SMP Opcode: Pairing Response (0x02)
        0x03,        // IO Capability: No Input, No Output (0x03)
        0x00,        // OOB Data Flag: Not Present (0x00)
        0x01,        // AuthReq: Bonding (0x01) - LE Legacy Pairing (SC = 0)
        0x10,        // Max Encryption Key Size: 16
        0x02,        // Initiator Key Distribution: IRK (0x02)
        0x03,        // Responder Key Distribution: LTK | IRK (0x03)
    };
    g_transport_packet_handler(HCI_ACL_DATA_PACKET, steam_pairing_rsp_acl, sizeof(steam_pairing_rsp_acl));
    pump_btstack_crypto_and_sm();

    // Verify that SM did NOT reject the Steam Controller with SMP Pairing Failed (0x05) /
    // SM_REASON_AUTHENTHICATION_REQUIREMENTS (0x03), and instead proceeded to Phase 2 Legacy Pairing
    // by sending SMP Pairing Confirm (0x03, 17-byte SMP PDU = 25-byte ACL frame)!
    ASSERT_EQ(25, g_last_acl_size);
    EXPECT_EQ(0x0006, little_endian_read_16(g_last_acl_buf, 6));  // L2CAP CID = SMP
    EXPECT_EQ(0x03, g_last_acl_buf[8]);                           // Opcode = Pairing Confirm (0x03)

    // 3. Exercise the Steam Controller GATT setup state machine (`uni_hid_parser_steam_setup` ->
    //    `uni_steam_handle_gatt_client_event`) on non-zero `con_handle = 0x004c`.
    //    Regression test for `uni_steam_handle_gatt_client_event()` previously using `channel`
    //    (which `gatt_client.c:emit_event_new()` always passes as `0`) instead of extracting
    //    `con_handle` from the GATT event payload (`gatt_event_*_get_handle(packet)`).
    hci_con->num_packets_sent = 0;
    memset(g_last_acl_buf, 0, sizeof(g_last_acl_buf));
    g_last_acl_size = 0;

    uni_hid_device_set_vendor_id(d, 0x28de);
    uni_hid_device_set_product_id(d, 0x1106);
    uni_hid_device_guess_controller_type_from_pid_vid(d);
    EXPECT_EQ(CONTROLLER_TYPE_SteamController, d->controller_type);
    uni_hid_device_connect(d);
    uni_hid_device_set_ready(d);
    EXPECT_EQ(UNI_BT_CONN_STATE_DEVICE_PENDING_READY, uni_bt_conn_get_state(&d->conn));

    // Step 3a: On the first GATT query, `gatt_client` sends ATT_EXCHANGE_MTU_REQUEST (0x02, 11 bytes);
    // reply with ATT_EXCHANGE_MTU_RESPONSE (0x03, MTU = 23) so `gatt_client` proceeds to send
    // ATT_FIND_BY_TYPE_VALUE_REQUEST (0x06, 31 bytes) for the 128-bit Steam service UUID.
    ASSERT_EQ(11, g_last_acl_size);
    EXPECT_EQ(0x0004, little_endian_read_16(g_last_acl_buf, 6));  // L2CAP CID = ATT
    EXPECT_EQ(0x02, g_last_acl_buf[8]);                           // ATT_EXCHANGE_MTU_REQUEST

    hci_con->num_packets_sent = 0;
    memset(g_last_acl_buf, 0, sizeof(g_last_acl_buf));
    g_last_acl_size = 0;
    uint8_t att_mtu_rsp[11] = {
        0x4c, 0x20,  // Handle 0x004c | PB=10
        0x07, 0x00,  // ACL length = 7
        0x03, 0x00,  // L2CAP length = 3
        0x04, 0x00,  // L2CAP CID = 0x0004 (ATT)
        0x03,        // ATT_EXCHANGE_MTU_RESPONSE (0x03)
        0x17, 0x00,  // Server Rx MTU = 23
    };
    g_transport_packet_handler(HCI_ACL_DATA_PACKET, att_mtu_rsp, sizeof(att_mtu_rsp));

    ASSERT_EQ(31, g_last_acl_size);
    EXPECT_EQ(0x0004, little_endian_read_16(g_last_acl_buf, 6));  // L2CAP CID = ATT
    EXPECT_EQ(0x06, g_last_acl_buf[8]);                           // ATT_FIND_BY_TYPE_VALUE_REQUEST

    // Inject Frame 630 from hci_dump.pklg: ATT_FIND_BY_TYPE_VALUE_RESPONSE (0x07) with
    // service handle range 0x0027..0xffff on con_handle = 0x004c.
    hci_con->num_packets_sent = 0;
    memset(g_last_acl_buf, 0, sizeof(g_last_acl_buf));
    g_last_acl_size = 0;
    uint8_t att_find_by_type_rsp[13] = {
        0x4c, 0x20,  // Handle 0x004c | PB=10
        0x09, 0x00,  // ACL length = 9
        0x05, 0x00,  // L2CAP length = 5
        0x04, 0x00,  // L2CAP CID = 0x0004 (ATT)
        0x07,        // ATT_FIND_BY_TYPE_VALUE_RESPONSE (0x07)
        0x27, 0x00,  // Found Attribute Handle = 0x0027
        0xff, 0xff,  // Group End Handle = 0xffff
    };
    g_transport_packet_handler(HCI_ACL_DATA_PACKET, att_find_by_type_rsp, sizeof(att_find_by_type_rsp));

    // Step 3b: Verify `uni_steam_handle_gatt_client_event()` resolved `con_handle = 0x004c`
    // (NOT `channel = 0`) and issued ATT_READ_BY_TYPE_REQUEST (0x08) for characteristic discovery
    // in range 0x0027..0xffff.
    ASSERT_EQ(15, g_last_acl_size);
    EXPECT_EQ(0x0004, little_endian_read_16(g_last_acl_buf, 6));  // L2CAP CID = ATT
    EXPECT_EQ(0x08, g_last_acl_buf[8]);                           // ATT_READ_BY_TYPE_REQUEST
    EXPECT_EQ(0x0027, little_endian_read_16(g_last_acl_buf, 9));
    EXPECT_EQ(0xffff, little_endian_read_16(g_last_acl_buf, 11));

    // Inject ATT_READ_BY_TYPE_RESPONSE (0x09) reporting the Steam report characteristic
    // (100F6C34-1735-4313-B402-38567131E5F3) at declaration handle 0x002a, properties 0x0a,
    // value handle 0x002b.
    hci_con->num_packets_sent = 0;
    memset(g_last_acl_buf, 0, sizeof(g_last_acl_buf));
    g_last_acl_size = 0;
    uint8_t att_read_by_type_rsp[31] = {
        0x4c,
        0x20,  // Handle 0x004c | PB=10
        0x1b,
        0x00,  // ACL length = 27
        0x17,
        0x00,  // L2CAP length = 23
        0x04,
        0x00,  // L2CAP CID = 0x0004 (ATT)
        0x09,  // ATT_READ_BY_TYPE_RESPONSE (0x09)
        21,    // Length of each attribute handle-value pair (2 + 1 + 2 + 16 = 21)
        0x2a,
        0x00,  // Characteristic declaration handle = 0x002a
        0x0a,  // Properties = Read | Write
        0x2b,
        0x00,  // Characteristic value handle = 0x002b
        // 128-bit UUID 100F6C34-1735-4313-B402-38567131E5F3 in little-endian ATT wire order:
        0xf3,
        0xe5,
        0x31,
        0x71,
        0x56,
        0x38,
        0x02,
        0xb4,
        0x13,
        0x43,
        0x35,
        0x17,
        0x34,
        0x6c,
        0x0f,
        0x10,
    };
    g_transport_packet_handler(HCI_ACL_DATA_PACKET, att_read_by_type_rsp, sizeof(att_read_by_type_rsp));

    // gatt_client sends another ATT_READ_BY_TYPE_REQUEST starting at 0x002c; complete it with
    // ATT_ERROR_RESPONSE (ATT_ERROR_ATTRIBUTE_NOT_FOUND = 0x0a).
    EXPECT_EQ(0x08, g_last_acl_buf[8]);
    hci_con->num_packets_sent = 0;
    memset(g_last_acl_buf, 0, sizeof(g_last_acl_buf));
    g_last_acl_size = 0;
    uint8_t att_err_not_found[13] = {
        0x4c, 0x20,  // Handle 0x004c | PB=10
        0x09, 0x00,  // ACL length = 9
        0x05, 0x00,  // L2CAP length = 5
        0x04, 0x00,  // L2CAP CID = 0x0004 (ATT)
        0x01,        // ATT_ERROR_RESPONSE (0x01)
        0x08,        // Request Opcode In Error = ATT_READ_BY_TYPE_REQUEST (0x08)
        0x2c, 0x00,  // Handle In Error = 0x002c
        0x0a,        // Error Code = ATT_ERROR_ATTRIBUTE_NOT_FOUND (0x0a)
    };
    g_transport_packet_handler(HCI_ACL_DATA_PACKET, att_err_not_found, sizeof(att_err_not_found));

    // Step 3c: Verify `uni_steam_handle_gatt_client_event()` wrote `cmd_clear_mappings` (0xc0, 0x81, 0x01)
    // via ATT_WRITE_REQUEST (0x12) to characteristic value handle 0x002b on `con_handle = 0x004c`.
    ASSERT_EQ(14, g_last_acl_size);
    EXPECT_EQ(0x0004, little_endian_read_16(g_last_acl_buf, 6));  // L2CAP CID = ATT
    EXPECT_EQ(0x12, g_last_acl_buf[8]);                           // ATT_WRITE_REQUEST
    EXPECT_EQ(0x002b, little_endian_read_16(g_last_acl_buf, 9));  // Value Handle = 0x002b
    EXPECT_EQ(0xc0, g_last_acl_buf[11]);
    EXPECT_EQ(0x81, g_last_acl_buf[12]);  // STEAM_CMD_CLEAR_MAPPINGS
    EXPECT_EQ(0x01, g_last_acl_buf[13]);

    // Inject ATT_WRITE_RESPONSE (0x13) to complete `STATE_QUERY_CLEAR_MAPPINGS`.
    hci_con->num_packets_sent = 0;
    memset(g_last_acl_buf, 0, sizeof(g_last_acl_buf));
    g_last_acl_size = 0;
    uint8_t att_write_rsp[9] = {
        0x4c, 0x20,  // Handle 0x004c | PB=10
        0x05, 0x00,  // ACL length = 5
        0x01, 0x00,  // L2CAP length = 1
        0x04, 0x00,  // L2CAP CID = 0x0004 (ATT)
        0x13,        // ATT_WRITE_RESPONSE (0x13)
    };
    g_transport_packet_handler(HCI_ACL_DATA_PACKET, att_write_rsp, sizeof(att_write_rsp));

    // Step 3d: Verify `uni_steam_handle_gatt_client_event()` wrote `cmd_disable_lizard` (18 bytes)
    // via ATT_WRITE_REQUEST (0x12) to characteristic value handle 0x002b on `con_handle = 0x004c`.
    ASSERT_EQ(29, g_last_acl_size);
    EXPECT_EQ(0x0004, little_endian_read_16(g_last_acl_buf, 6));  // L2CAP CID = ATT
    EXPECT_EQ(0x12, g_last_acl_buf[8]);                           // ATT_WRITE_REQUEST
    EXPECT_EQ(0x002b, little_endian_read_16(g_last_acl_buf, 9));  // Value Handle = 0x002b
    EXPECT_EQ(0xc0, g_last_acl_buf[11]);
    EXPECT_EQ(0x87, g_last_acl_buf[12]);  // STEAM_CMD_WRITE_REGISTER
    EXPECT_EQ(0x0f, g_last_acl_buf[13]);
    EXPECT_EQ(0x30, g_last_acl_buf[14]);  // STEAM_REG_GYRO_MODE
    EXPECT_EQ(0x18, g_last_acl_buf[15]);  // STEAM_GYRO_MODE_RAW_IMU low byte (0x0018)
    EXPECT_EQ(0x00, g_last_acl_buf[16]);  // STEAM_GYRO_MODE_RAW_IMU high byte

    // Inject second ATT_WRITE_RESPONSE (0x13) to complete `STATE_QUERY_DISABLE_LIZARD` and verify
    // `uni_hid_device_set_ready_complete(d)` transitions the Steam Controller to `DEVICE_READY`.
    hci_con->num_packets_sent = 0;
    g_transport_packet_handler(HCI_ACL_DATA_PACKET, att_write_rsp, sizeof(att_write_rsp));
    EXPECT_EQ(UNI_BT_CONN_STATE_DEVICE_READY, uni_bt_conn_get_state(&d->conn));
    EXPECT_EQ(1, g_ready_count);

    // Step 4: Exercise `uni_hid_parser_steam_play_dual_rumble()` over the live ATT/GATT channel
    // (`con_handle = 0x004c`, `value_handle = 0x002b`).
    // Request `duration_ms = 250`, `weak_magnitude = 128` (Right LRA), `strong_magnitude = 255` (Left LRA).
    ASSERT_NE(NULL, d->report_parser.play_dual_rumble);
    hci_con->num_packets_sent = 0;
    memset(g_last_acl_buf, 0, sizeof(g_last_acl_buf));
    g_last_acl_size = 0;

    d->report_parser.play_dual_rumble(d, 0, 250, 128, 255);
    EXPECT_EQ(UNI_RUMBLE_STATE_IN_PROGRESS, d->rumble.state);

    // Step 4a: First ATT_WRITE_REQUEST (0x12, 22-byte ACL frame) drives Left LRA (`actuator = 0x01`):
    // - period_us = 10000 -> half_period_us = 5000 -> on_us = 5000 (0x1388), off_us = 5000 (0x1388)
    // - count = (250 * 1000) / 10000 = 25 (0x0019), gain = 0x00
    ASSERT_EQ(22, g_last_acl_size);
    EXPECT_EQ(0x0004, little_endian_read_16(g_last_acl_buf, 6));  // L2CAP CID = ATT
    EXPECT_EQ(0x12, g_last_acl_buf[8]);                           // ATT_WRITE_REQUEST
    EXPECT_EQ(0x002b, little_endian_read_16(g_last_acl_buf, 9));  // Value Handle = 0x002b
    EXPECT_EQ(0xc0, g_last_acl_buf[11]);                          // BLE segment header
    EXPECT_EQ(0x8f, g_last_acl_buf[12]);                          // STEAM_CMD_FORCEFEEDBAK
    EXPECT_EQ(0x08, g_last_acl_buf[13]);                          // Payload length = 8
    EXPECT_EQ(0x01, g_last_acl_buf[14]);                          // Left actuator (0x01 on wire)
    EXPECT_EQ(5000, little_endian_read_16(g_last_acl_buf, 15));   // on_us = 5000
    EXPECT_EQ(5000, little_endian_read_16(g_last_acl_buf, 17));   // off_us = 5000
    EXPECT_EQ(25, little_endian_read_16(g_last_acl_buf, 19));     // count = 25
    EXPECT_EQ(0x00, g_last_acl_buf[21]);                          // gain = 0 dB

    // Step 4b: Inject ATT_WRITE_RESPONSE (0x13) and verify `STATE_QUERY_END` chains the second
    // ATT_WRITE_REQUEST (0x12) for Right LRA (`actuator = 0x00`):
    // - period_us = 6250 -> half_period_us = 3125 -> on_us = (128 * 3125) / 255 = 1568, off_us = 4682
    // - count = (250 * 1000) / 6250 = 40, gain = 0x00
    hci_con->num_packets_sent = 0;
    memset(g_last_acl_buf, 0, sizeof(g_last_acl_buf));
    g_last_acl_size = 0;
    g_transport_packet_handler(HCI_ACL_DATA_PACKET, att_write_rsp, sizeof(att_write_rsp));

    ASSERT_EQ(22, g_last_acl_size);
    EXPECT_EQ(0x12, g_last_acl_buf[8]);                           // ATT_WRITE_REQUEST
    EXPECT_EQ(0x002b, little_endian_read_16(g_last_acl_buf, 9));  // Value Handle = 0x002b
    EXPECT_EQ(0xc0, g_last_acl_buf[11]);
    EXPECT_EQ(0x8f, g_last_acl_buf[12]);                         // STEAM_CMD_FORCEFEEDBAK
    EXPECT_EQ(0x08, g_last_acl_buf[13]);                         // Payload length = 8
    EXPECT_EQ(0x00, g_last_acl_buf[14]);                         // Right actuator (0x00 on wire)
    EXPECT_EQ(1568, little_endian_read_16(g_last_acl_buf, 15));  // on_us = 1568
    EXPECT_EQ(4682, little_endian_read_16(g_last_acl_buf, 17));  // off_us = 4682
    EXPECT_EQ(40, little_endian_read_16(g_last_acl_buf, 19));    // count = 40
    EXPECT_EQ(0x00, g_last_acl_buf[21]);                         // gain = 0 dB

    // Complete Right LRA write with ATT_WRITE_RESPONSE (0x13).
    hci_con->num_packets_sent = 0;
    memset(g_last_acl_buf, 0, sizeof(g_last_acl_buf));
    g_last_acl_size = 0;
    g_transport_packet_handler(HCI_ACL_DATA_PACKET, att_write_rsp, sizeof(att_write_rsp));
    EXPECT_EQ(0, g_last_acl_size);

    // Step 4c: Stop rumble (`duration_ms = 0, weak = 0, strong = 0`) and verify Left & Right stop packets
    // (`on_us = 0, off_us = 0, count = 0`) are sent back-to-back across ATT_WRITE_RESPONSE.
    d->report_parser.play_dual_rumble(d, 0, 0, 0, 0);
    EXPECT_EQ(UNI_RUMBLE_STATE_DISABLED, d->rumble.state);
    ASSERT_EQ(22, g_last_acl_size);
    EXPECT_EQ(0x12, g_last_acl_buf[8]);
    EXPECT_EQ(0x8f, g_last_acl_buf[12]);
    EXPECT_EQ(0x01, g_last_acl_buf[14]);  // Left actuator stop
    EXPECT_EQ(0, little_endian_read_16(g_last_acl_buf, 15));
    EXPECT_EQ(0, little_endian_read_16(g_last_acl_buf, 17));
    EXPECT_EQ(0, little_endian_read_16(g_last_acl_buf, 19));

    hci_con->num_packets_sent = 0;
    memset(g_last_acl_buf, 0, sizeof(g_last_acl_buf));
    g_last_acl_size = 0;
    g_transport_packet_handler(HCI_ACL_DATA_PACKET, att_write_rsp, sizeof(att_write_rsp));
    ASSERT_EQ(22, g_last_acl_size);
    EXPECT_EQ(0x12, g_last_acl_buf[8]);
    EXPECT_EQ(0x8f, g_last_acl_buf[12]);
    EXPECT_EQ(0x00, g_last_acl_buf[14]);  // Right actuator stop
    EXPECT_EQ(0, little_endian_read_16(g_last_acl_buf, 15));
    EXPECT_EQ(0, little_endian_read_16(g_last_acl_buf, 17));
    EXPECT_EQ(0, little_endian_read_16(g_last_acl_buf, 19));

    hci_con->num_packets_sent = 0;
    g_transport_packet_handler(HCI_ACL_DATA_PACKET, att_write_rsp, sizeof(att_write_rsp));

    // Clean up connection via HCI_EVENT_DISCONNECTION_COMPLETE.
    uint8_t disc_evt[6] = {HCI_EVENT_DISCONNECTION_COMPLETE, 4, 0x00, 0x4c, 0x00, 0x08};
    g_transport_packet_handler(HCI_EVENT_PACKET, disc_evt, sizeof(disc_evt));
    EXPECT_EQ(NULL, uni_hid_device_get_instance_for_address(steam_addr));
}

// ============================================================================
// 12. TEST(bredr_l2cap_data_packet_bounds_and_orphan_channel)
// ============================================================================

static int g_mock_input_report_count = 0;
static int g_mock_feature_report_count = 0;
static uint8_t g_mock_last_report_id = 0;
static uint16_t g_mock_last_report_len = 0;

static void mock_parse_input_report(struct uni_hid_device_s* d, const uint8_t* report, uint16_t len) {
    ARG_UNUSED(d);
    g_mock_input_report_count++;
    if (report && len > 0) {
        g_mock_last_report_id = report[0];
    }
    g_mock_last_report_len = len;
}

static void mock_parse_feature_report(struct uni_hid_device_s* d, const uint8_t* report, uint16_t len) {
    ARG_UNUSED(d);
    g_mock_feature_report_count++;
    if (report && len > 0) {
        g_mock_last_report_id = report[0];
    }
    g_mock_last_report_len = len;
}

TEST(bredr_l2cap_data_packet_bounds_and_orphan_channel) {
    reset_test_fixture();
    g_mock_input_report_count = 0;
    g_mock_feature_report_count = 0;
    g_mock_last_report_id = 0;
    g_mock_last_report_len = 0;

    bd_addr_t addr = {0xA1, 0xB2, 0xC3, 0xD4, 0xE5, 0x01};
    uni_hid_device_t* d = uni_hid_device_create(addr);
    ASSERT_NE(NULL, d);
    d->conn.control_cid = 0x0040;
    d->conn.interrupt_cid = 0x0041;
    d->report_parser.parse_input_report = mock_parse_input_report;
    d->report_parser.parse_feature_report = mock_parse_feature_report;
    uni_hid_device_connect(d);
    EXPECT_TRUE(uni_hid_device_set_ready_complete(d));

    // 1. Orphan channel (no matching uni_hid_device_t for CID 0x9999) must be ignored safely.
    uint8_t valid_pkt[3] = {0xa1, 0x01, 0x55};
    uni_bt_bredr_on_l2cap_data_packet(0x9999, valid_pkt, sizeof(valid_pkt));
    EXPECT_EQ(0, g_mock_input_report_count);
    EXPECT_EQ(0, g_mock_feature_report_count);

    // 2. 0-byte and exact 1-byte heap-allocated packets (size < 2) on interrupt_cid and control_cid
    //    must be rejected before reading packet[1] under ASan.
    uint8_t* one_byte_pkt = (uint8_t*)malloc(1);
    ASSERT_NE(NULL, one_byte_pkt);
    one_byte_pkt[0] = 0xa1;
    uni_bt_bredr_on_l2cap_data_packet(0x0041, one_byte_pkt, 0);
    uni_bt_bredr_on_l2cap_data_packet(0x0041, one_byte_pkt, 1);
    one_byte_pkt[0] = 0xa3;
    uni_bt_bredr_on_l2cap_data_packet(0x0040, one_byte_pkt, 0);
    uni_bt_bredr_on_l2cap_data_packet(0x0040, one_byte_pkt, 1);
    free(one_byte_pkt);
    EXPECT_EQ(0, g_mock_input_report_count);
    EXPECT_EQ(0, g_mock_feature_report_count);

    // 3. Valid 3-byte HID INPUT report {0xa1, 0x01, 0x55} on interrupt_cid strips 0xa1 and routes 2 bytes.
    uni_bt_bredr_on_l2cap_data_packet(0x0041, valid_pkt, sizeof(valid_pkt));
    EXPECT_EQ(1, g_mock_input_report_count);
    EXPECT_EQ(0x01, g_mock_last_report_id);
    EXPECT_EQ(2, g_mock_last_report_len);

    // 4. Valid 3-byte HID FEATURE report {0xa3, 0x02, 0x77} on control_cid strips 0xa3 and routes 2 bytes.
    uint8_t valid_feat_pkt[3] = {0xa3, 0x02, 0x77};
    uni_bt_bredr_on_l2cap_data_packet(0x0040, valid_feat_pkt, sizeof(valid_feat_pkt));
    EXPECT_EQ(1, g_mock_feature_report_count);
    EXPECT_EQ(0x02, g_mock_last_report_id);
    EXPECT_EQ(2, g_mock_last_report_len);
}

// ============================================================================
// 13. TEST(le_hogp_truncated_packet_and_discovery_bounds)
// ============================================================================

TEST(le_hogp_truncated_packet_and_discovery_bounds) {
    reset_test_fixture();
    g_mock_input_report_count = 0;

    // 1. GAP_EVENT_ADVERTISING_REPORT with size = 11 (< 12 minimum header size):
    //    Allocate exact 11-byte buffer so ASan traps any OOB read of packet[11] (data_length).
    uint8_t* short_adv = (uint8_t*)malloc(11);
    ASSERT_NE(NULL, short_adv);
    memset(short_adv, 0, 11);
    short_adv[0] = GAP_EVENT_ADVERTISING_REPORT;
    short_adv[1] = 9;
    uni_bt_le_on_gap_event_advertising_report(short_adv, 11);
    free(short_adv);
    EXPECT_EQ(0, g_discovered_count);

    // 2. GAP_EVENT_ADVERTISING_REPORT with mismatched data_length (packet[11] = 40, but packet size = 15):
    //    Allocate exact 15-byte buffer so ASan traps any read past size - 12 (3 bytes of AD payload).
    uint8_t* mismatch_adv = (uint8_t*)malloc(15);
    ASSERT_NE(NULL, mismatch_adv);
    memset(mismatch_adv, 0, 15);
    mismatch_adv[0] = GAP_EVENT_ADVERTISING_REPORT;
    mismatch_adv[1] = 13;
    mismatch_adv[11] = 40;  // Claims 40 bytes of AD data, but only 3 bytes follow
    mismatch_adv[12] = 2;
    mismatch_adv[13] = BLUETOOTH_DATA_TYPE_FLAGS;
    mismatch_adv[14] = 0x06;
    uni_bt_le_on_gap_event_advertising_report(mismatch_adv, 15);
    free(mismatch_adv);
    EXPECT_EQ(0, g_discovered_count);

    // 3. GATTSERVICE_SUBEVENT_DEVICE_INFORMATION_DONE with orphan con_handle (0x0bad):
    uint8_t dis_done_orphan[6] = {
        HCI_EVENT_GATTSERVICE_META, 4, GATTSERVICE_SUBEVENT_DEVICE_INFORMATION_DONE, 0xad, 0x0b, ERROR_CODE_SUCCESS,
    };
    uni_bt_le_on_hci_event_gattservice_meta(dis_done_orphan, sizeof(dis_done_orphan));

    // 4. GATTSERVICE_SUBEVENT_HID_SERVICE_CONNECTED with orphan hids_cid (0x0bad):
    uint8_t hid_conn_orphan[8] = {
        HCI_EVENT_GATTSERVICE_META,
        6,
        GATTSERVICE_SUBEVENT_HID_SERVICE_CONNECTED,
        0xad,
        0x0b,  // hids_cid = 0x0bad
        ERROR_CODE_SUCCESS,
        HID_PROTOCOL_MODE_REPORT,
        1,
    };
    uni_bt_le_on_hci_event_gattservice_meta(hid_conn_orphan, sizeof(hid_conn_orphan));

    // 5. GATTSERVICE_SUBEVENT_HID_SERVICE_CONNECTED with non-zero status (0x0c) on valid device:
    bd_addr_t ble_addr = {0xB1, 0xB2, 0xB3, 0xB4, 0xB5, 0x01};
    uni_hid_device_t* d = uni_hid_device_create(ble_addr);
    ASSERT_NE(NULL, d);
    d->hids_cid = 0x0022;
    d->conn.handle = HCI_CON_HANDLE_INVALID;
    d->report_parser.parse_input_report = mock_parse_input_report;
    // Set non-zero hid_descriptor_len so parse_report does not query hids_host descriptor storage.
    uint8_t dummy_desc[4] = {0x05, 0x01, 0x09, 0x05};
    uni_hid_device_set_hid_descriptor(d, dummy_desc, sizeof(dummy_desc));

    uint8_t hid_conn_fail[8] = {
        HCI_EVENT_GATTSERVICE_META,
        6,
        GATTSERVICE_SUBEVENT_HID_SERVICE_CONNECTED,
        0x22,
        0x00,  // hids_cid = 0x0022
        ERROR_CODE_COMMAND_DISALLOWED,
        HID_PROTOCOL_MODE_REPORT,
        0,
    };
    uni_bt_le_on_hci_event_gattservice_meta(hid_conn_fail, sizeof(hid_conn_fail));
    EXPECT_EQ(0xffff, d->hids_cid);

    // 6. GATTSERVICE_SUBEVENT_HID_REPORT with orphan hids_cid (0x0bad) and with report_len == 0:
    d->hids_cid = 0x0022;
    uint8_t hid_rpt_orphan[10] = {
        HCI_EVENT_GATTSERVICE_META,
        8,
        GATTSERVICE_SUBEVENT_HID_REPORT,
        0xad,
        0x0b,  // hids_cid = 0x0bad
        0x00,  // service_index
        0x01,  // report_id
        0x00,
        0x00,  // report_len = 0
        0x00,
    };
    uni_bt_le_on_hci_event_gattservice_meta(hid_rpt_orphan, sizeof(hid_rpt_orphan));
    EXPECT_EQ(0, g_mock_input_report_count);

    uint8_t hid_rpt_empty[10] = {
        HCI_EVENT_GATTSERVICE_META,
        8,
        GATTSERVICE_SUBEVENT_HID_REPORT,
        0x22,
        0x00,  // hids_cid = 0x0022
        0x00,  // service_index
        0x01,  // report_id
        0x00,
        0x00,  // report_len = 0 (< 1)
        0x00,
    };
    uni_bt_le_on_hci_event_gattservice_meta(hid_rpt_empty, sizeof(hid_rpt_empty));
    EXPECT_EQ(0, g_mock_input_report_count);
}

// ============================================================================
// 14. TEST(bt_service_device_lifecycle_and_att_write_validation)
// ============================================================================

TEST(bt_service_device_lifecycle_and_att_write_validation) {
    reset_test_fixture();

    // Enable the Bluepad32 BLE GATT service (registers profile_data and ATT read/write callbacks).
    uni_bt_service_set_enabled(false);
    EXPECT_FALSE(uni_bt_service_is_enabled());
    uni_bt_service_set_enabled(true);
    EXPECT_TRUE(uni_bt_service_is_enabled());

    bd_addr_t addr = {0xCA, 0xFE, 0xBA, 0xBE, 0x00, 0x01};
    uni_hid_device_t* d = uni_hid_device_create(addr);
    ASSERT_NE(NULL, d);
    uni_hid_device_set_vendor_id(d, 0x054c);
    uni_hid_device_set_product_id(d, 0x09cc);
    d->controller_type = CONTROLLER_TYPE_PS4Controller;
    d->controller_subtype = CONTROLLER_SUBTYPE_NONE;
    d->conn.state = UNI_BT_CONN_STATE_L2CAP_INTERRUPT_CONNECTED;
    d->conn.incoming = 1;

    uni_bt_service_on_device_connected(d);
    d->controller_subtype = CONTROLLER_SUBTYPE_WIIMOTE_HORIZONTAL;
    d->conn.state = UNI_BT_CONN_STATE_DEVICE_READY;
    uni_bt_service_on_device_ready(d);

    // Prepare an ATT connection context with MTU = 256 to read compact_devices (AC05).
    att_connection_t att_conn;
    memset(&att_conn, 0, sizeof(att_conn));
    att_conn.con_handle = 0x0040;
    att_conn.mtu = 256;
    att_conn.max_mtu = 256;

    const uint16_t k_ac04_handle = ATT_CHARACTERISTIC_4627C4A4_AC04_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE;
    const uint16_t k_ac05_handle = ATT_CHARACTERISTIC_4627C4A4_AC05_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE;
    const uint16_t k_ac05_cccd_handle =
        ATT_CHARACTERISTIC_4627C4A4_AC05_46B9_B688_AFC5C1BF7F63_01_CLIENT_CONFIGURATION_HANDLE;
    const uint16_t k_ac06_handle = ATT_CHARACTERISTIC_4627C4A4_AC06_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE;
    const uint16_t k_ac08_handle = ATT_CHARACTERISTIC_4627C4A4_AC08_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE;
    const uint16_t k_ac0a_handle = ATT_CHARACTERISTIC_4627C4A4_AC0A_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE;
    const uint16_t k_ac0b_handle = ATT_CHARACTERISTIC_4627C4A4_AC0B_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE;
    const uint16_t k_svc_chg_cccd_handle = ATT_CHARACTERISTIC_GATT_SERVICE_CHANGED_01_CLIENT_CONFIGURATION_HANDLE;

    uint8_t req_read_devices[3] = {
        ATT_READ_REQUEST,
        (uint8_t)(k_ac05_handle & 0xff),
        (uint8_t)(k_ac05_handle >> 8),
    };
    uint8_t rsp_buf[256];
    memset(rsp_buf, 0, sizeof(rsp_buf));
    uint16_t rsp_len = att_handle_request(&att_conn, req_read_devices, sizeof(req_read_devices), rsp_buf);
    ASSERT_TRUE(rsp_len >= 1 + 16);
    EXPECT_EQ(ATT_READ_RESPONSE, rsp_buf[0]);
    // Verify compact_devices[0] layout: idx (u8), addr (6B), vendor_id (le16), product_id (le16),
    // state (u8), incoming (u8), controller_type (le16), controller_subtype (u8).
    EXPECT_EQ(0, rsp_buf[1]);
    EXPECT_EQ(0, memcmp(&rsp_buf[2], addr, 6));
    EXPECT_EQ(0x054c, little_endian_read_16(rsp_buf, 8));
    EXPECT_EQ(0x09cc, little_endian_read_16(rsp_buf, 10));
    EXPECT_EQ(UNI_BT_CONN_STATE_DEVICE_READY, rsp_buf[12]);
    EXPECT_EQ(1, rsp_buf[13]);
    EXPECT_EQ(CONTROLLER_TYPE_PS4Controller, little_endian_read_16(rsp_buf, 14));
    EXPECT_EQ(CONTROLLER_SUBTYPE_WIIMOTE_HORIZONTAL, rsp_buf[16]);

    // Disconnect device and verify compact_devices[0] is cleared while preserving idx = 0.
    uni_bt_service_on_device_disconnected(d);
    memset(rsp_buf, 0, sizeof(rsp_buf));
    rsp_len = att_handle_request(&att_conn, req_read_devices, sizeof(req_read_devices), rsp_buf);
    ASSERT_TRUE(rsp_len >= 1 + 16);
    EXPECT_EQ(ATT_READ_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(0, rsp_buf[1]);
    EXPECT_EQ(0, little_endian_read_16(rsp_buf, 8));
    EXPECT_EQ(0, little_endian_read_16(rsp_buf, 10));

    // Validate GATT Service Changed (0x2A05) CCCD read/write (handle 0x0007):
    uint8_t req_short_svc_chg_cccd[4] = {
        ATT_WRITE_REQUEST,
        (uint8_t)(k_svc_chg_cccd_handle & 0xff),
        (uint8_t)(k_svc_chg_cccd_handle >> 8),
        0x02,
    };
    rsp_len = att_handle_request(&att_conn, req_short_svc_chg_cccd, sizeof(req_short_svc_chg_cccd), rsp_buf);
    ASSERT_EQ(5, rsp_len);
    EXPECT_EQ(ATT_ERROR_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(ATT_ERROR_INVALID_ATTRIBUTE_VALUE_LENGTH, rsp_buf[4]);

    uint8_t req_enable_svc_chg_cccd[5] = {
        ATT_WRITE_REQUEST, (uint8_t)(k_svc_chg_cccd_handle & 0xff), (uint8_t)(k_svc_chg_cccd_handle >> 8), 0x02, 0x00,
    };
    rsp_len = att_handle_request(&att_conn, req_enable_svc_chg_cccd, sizeof(req_enable_svc_chg_cccd), rsp_buf);
    ASSERT_EQ(1, rsp_len);
    EXPECT_EQ(ATT_WRITE_RESPONSE, rsp_buf[0]);

    uint8_t req_read_svc_chg_cccd[3] = {
        ATT_READ_REQUEST,
        (uint8_t)(k_svc_chg_cccd_handle & 0xff),
        (uint8_t)(k_svc_chg_cccd_handle >> 8),
    };
    rsp_len = att_handle_request(&att_conn, req_read_svc_chg_cccd, sizeof(req_read_svc_chg_cccd), rsp_buf);
    ASSERT_EQ(3, rsp_len);
    EXPECT_EQ(ATT_READ_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(GATT_CLIENT_CHARACTERISTICS_CONFIGURATION_INDICATION, little_endian_read_16(rsp_buf, 1));

    // Validate ATT_WRITE_REQUEST error paths in uni_att_write_callback:
    // 1. Short 1-byte write to AC05 CCCD handle -> ATT_ERROR_INVALID_ATTRIBUTE_VALUE_LENGTH (0x0d).
    uint8_t req_short_cccd[4] = {
        ATT_WRITE_REQUEST,
        (uint8_t)(k_ac05_cccd_handle & 0xff),
        (uint8_t)(k_ac05_cccd_handle >> 8),
        0x01,
    };
    rsp_len = att_handle_request(&att_conn, req_short_cccd, sizeof(req_short_cccd), rsp_buf);
    ASSERT_EQ(5, rsp_len);
    EXPECT_EQ(ATT_ERROR_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(ATT_WRITE_REQUEST, rsp_buf[1]);
    EXPECT_EQ(k_ac05_cccd_handle, little_endian_read_16(rsp_buf, 2));
    EXPECT_EQ(ATT_ERROR_INVALID_ATTRIBUTE_VALUE_LENGTH, rsp_buf[4]);

    // 2a. Out-of-bounds mappings type write (UNI_GAMEPAD_MAPPINGS_TYPE_COUNT) to AC06 ->
    //     ATT_ERROR_VALUE_NOT_ALLOWED (0x13).
    uint8_t req_oob_map[4] = {
        ATT_WRITE_REQUEST,
        (uint8_t)(k_ac06_handle & 0xff),
        (uint8_t)(k_ac06_handle >> 8),
        UNI_GAMEPAD_MAPPINGS_TYPE_COUNT,
    };
    rsp_len = att_handle_request(&att_conn, req_oob_map, sizeof(req_oob_map), rsp_buf);
    ASSERT_EQ(5, rsp_len);
    EXPECT_EQ(ATT_ERROR_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(k_ac06_handle, little_endian_read_16(rsp_buf, 2));
    EXPECT_EQ(ATT_ERROR_VALUE_NOT_ALLOWED, rsp_buf[4]);

    // 2b. Out-of-bounds device index write (CONFIG_BLUEPAD32_MAX_DEVICES) to AC0A ->
    //     ATT_ERROR_REQUEST_NOT_SUPPORTED (0x06).
    uint8_t req_oob_disc[4] = {
        ATT_WRITE_REQUEST,
        (uint8_t)(k_ac0a_handle & 0xff),
        (uint8_t)(k_ac0a_handle >> 8),
        CONFIG_BLUEPAD32_MAX_DEVICES,
    };
    rsp_len = att_handle_request(&att_conn, req_oob_disc, sizeof(req_oob_disc), rsp_buf);
    ASSERT_EQ(5, rsp_len);
    EXPECT_EQ(ATT_ERROR_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(k_ac0a_handle, little_endian_read_16(rsp_buf, 2));
    EXPECT_EQ(ATT_ERROR_REQUEST_NOT_SUPPORTED, rsp_buf[4]);

    // 3. Write 0 (false) to AC0B (delete Bluetooth keys) ->
    //    ATT_ERROR_REQUEST_NOT_SUPPORTED (0x06).
    uint8_t req_false_del_keys[4] = {
        ATT_WRITE_REQUEST,
        (uint8_t)(k_ac0b_handle & 0xff),
        (uint8_t)(k_ac0b_handle >> 8),
        0x00,
    };
    rsp_len = att_handle_request(&att_conn, req_false_del_keys, sizeof(req_false_del_keys), rsp_buf);
    ASSERT_EQ(5, rsp_len);
    EXPECT_EQ(ATT_ERROR_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(k_ac0b_handle, little_endian_read_16(rsp_buf, 2));
    EXPECT_EQ(ATT_ERROR_REQUEST_NOT_SUPPORTED, rsp_buf[4]);

    // 4. Valid 1-byte write to AC04 (scan for new connections) toggles uni_bt_is_scanning().
    uint8_t req_scan_on[4] = {
        ATT_WRITE_REQUEST,
        (uint8_t)(k_ac04_handle & 0xff),
        (uint8_t)(k_ac04_handle >> 8),
        0x01,
    };
    rsp_len = att_handle_request(&att_conn, req_scan_on, sizeof(req_scan_on), rsp_buf);
    ASSERT_EQ(1, rsp_len);
    EXPECT_EQ(ATT_WRITE_RESPONSE, rsp_buf[0]);
    EXPECT_TRUE(uni_bt_is_scanning());

    uint8_t req_scan_off[4] = {
        ATT_WRITE_REQUEST,
        (uint8_t)(k_ac04_handle & 0xff),
        (uint8_t)(k_ac04_handle >> 8),
        0x00,
    };
    rsp_len = att_handle_request(&att_conn, req_scan_off, sizeof(req_scan_off), rsp_buf);
    ASSERT_EQ(1, rsp_len);
    EXPECT_EQ(ATT_WRITE_RESPONSE, rsp_buf[0]);
    EXPECT_FALSE(uni_bt_is_scanning());

    // 5. Write and read back AC08 (allowlist MAC addresses).
    uint8_t req_write_allowlist[3 + 12] = {
        ATT_WRITE_REQUEST,
        (uint8_t)(k_ac08_handle & 0xff),
        (uint8_t)(k_ac08_handle >> 8),
        0x11,
        0x22,
        0x33,
        0x44,
        0x55,
        0x66,
        0xAA,
        0xBB,
        0xCC,
        0xDD,
        0xEE,
        0xFF,
    };
    rsp_len = att_handle_request(&att_conn, req_write_allowlist, sizeof(req_write_allowlist), rsp_buf);
    ASSERT_EQ(1, rsp_len);
    EXPECT_EQ(ATT_WRITE_RESPONSE, rsp_buf[0]);

    uint8_t req_read_allowlist[3] = {
        ATT_READ_REQUEST,
        (uint8_t)(k_ac08_handle & 0xff),
        (uint8_t)(k_ac08_handle >> 8),
    };
    memset(rsp_buf, 0, sizeof(rsp_buf));
    rsp_len = att_handle_request(&att_conn, req_read_allowlist, sizeof(req_read_allowlist), rsp_buf);
    ASSERT_EQ(1 + 12, rsp_len);
    EXPECT_EQ(ATT_READ_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(0, memcmp(&rsp_buf[1], &req_write_allowlist[3], 12));

    // Clear allowlist with a 6-byte all-zero MAC payload.
    uint8_t req_clear_allowlist[3 + 6] = {
        ATT_WRITE_REQUEST, (uint8_t)(k_ac08_handle & 0xff), (uint8_t)(k_ac08_handle >> 8), 0, 0, 0, 0, 0, 0,
    };
    rsp_len = att_handle_request(&att_conn, req_clear_allowlist, sizeof(req_clear_allowlist), rsp_buf);
    ASSERT_EQ(1, rsp_len);
    EXPECT_EQ(ATT_WRITE_RESPONSE, rsp_buf[0]);

    memset(rsp_buf, 0, sizeof(rsp_buf));
    rsp_len = att_handle_request(&att_conn, req_read_allowlist, sizeof(req_read_allowlist), rsp_buf);
    ASSERT_EQ(1, rsp_len);
    EXPECT_EQ(ATT_READ_RESPONSE, rsp_buf[0]);

    uni_hid_device_delete(d);
    uni_bt_service_set_enabled(false);
    EXPECT_FALSE(uni_bt_service_is_enabled());
}

// ============================================================================
// 15. TEST(bt_le_connection_and_hids_failure_resumes_scanning)
// ============================================================================

TEST(bt_le_connection_and_hids_failure_resumes_scanning) {
    reset_test_fixture();

    // Enable BLE scanning synchronously so `is_scanning == true` inside `uni_bt_le.c`.
    uni_bt_le_set_enabled(true);
    uni_bt_start_scanning_and_autoconnect_unsafe();
    EXPECT_TRUE(uni_bt_is_scanning());

    // Sub-test 1: HCI_SUBEVENT_LE_CONNECTION_COMPLETE with error status 0x3e
    // (ERROR_CODE_CONNECTION_FAILED_TO_BE_ESTABLISHED) deletes the device and resumes scanning.
    bd_addr_t peer_addr1 = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0x01};
    uint8_t adv_pkt[64];
    uint16_t adv_len = build_le_adv_report_pkt(adv_pkt, peer_addr1, 210, UNI_BT_HID_APPEARANCE_GAMEPAD, "BLE Pad 1", 9);
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, adv_pkt, adv_len);
    ASSERT_NE(NULL, uni_hid_device_get_instance_for_address(peer_addr1));

    uint8_t le_conn_evt[21];
    memset(le_conn_evt, 0, sizeof(le_conn_evt));
    le_conn_evt[0] = HCI_EVENT_LE_META;
    le_conn_evt[1] = 19;
    le_conn_evt[2] = HCI_SUBEVENT_LE_CONNECTION_COMPLETE;
    le_conn_evt[3] = ERROR_CODE_CONNECTION_FAILED_TO_BE_ESTABLISHED;  // 0x3e
    little_endian_store_16(le_conn_evt, 4, 0x0040);
    le_conn_evt[6] = HCI_ROLE_MASTER;
    le_conn_evt[7] = BD_ADDR_TYPE_LE_PUBLIC;
    put_bd_addr_reversed(&le_conn_evt[8], peer_addr1);

    uni_bt_le_on_hci_event_le_meta(le_conn_evt, sizeof(le_conn_evt));
    EXPECT_EQ(NULL, uni_hid_device_get_instance_for_address(peer_addr1));
    EXPECT_TRUE(uni_bt_is_scanning());

    // Sub-test 2: HCI_SUBEVENT_LE_CONNECTION_COMPLETE for an unknown address AA:BB:CC:DD:EE:99
    // with error status 0x02 and success status 0x00 does not crash and keeps scanning active.
    bd_addr_t unknown_addr = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0x99};
    le_conn_evt[3] = 0x02;
    put_bd_addr_reversed(&le_conn_evt[8], unknown_addr);
    uni_bt_le_on_hci_event_le_meta(le_conn_evt, sizeof(le_conn_evt));
    EXPECT_EQ(NULL, uni_hid_device_get_instance_for_address(unknown_addr));
    EXPECT_TRUE(uni_bt_is_scanning());

    le_conn_evt[3] = ERROR_CODE_SUCCESS;
    uni_bt_le_on_hci_event_le_meta(le_conn_evt, sizeof(le_conn_evt));
    EXPECT_EQ(NULL, uni_hid_device_get_instance_for_address(unknown_addr));
    EXPECT_TRUE(uni_bt_is_scanning());

    // Sub-test 3: GATTSERVICE_SUBEVENT_HID_SERVICE_CONNECTED with non-zero status
    // (ATT_ERROR_INSUFFICIENT_ENCRYPTION = 0x0f) clears hids_cid and resumes scanning.
    bd_addr_t peer_addr2 = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0x02};
    adv_len = build_le_adv_report_pkt(adv_pkt, peer_addr2, 210, UNI_BT_HID_APPEARANCE_GAMEPAD, "BLE Pad 2", 9);
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, adv_pkt, adv_len);
    uni_hid_device_t* d2 = uni_hid_device_get_instance_for_address(peer_addr2);
    ASSERT_NE(NULL, d2);

    le_conn_evt[3] = ERROR_CODE_SUCCESS;
    little_endian_store_16(le_conn_evt, 4, 0x0041);
    put_bd_addr_reversed(&le_conn_evt[8], peer_addr2);
    uni_bt_le_on_hci_event_le_meta(le_conn_evt, sizeof(le_conn_evt));
    EXPECT_EQ(0x0041, d2->conn.handle);
    d2->hids_cid = 0x0033;

    uint8_t hid_conn_err[8] = {
        HCI_EVENT_GATTSERVICE_META,
        6,
        GATTSERVICE_SUBEVENT_HID_SERVICE_CONNECTED,
        0x33,
        0x00,                               // hids_cid = 0x0033
        ATT_ERROR_INSUFFICIENT_ENCRYPTION,  // 0x0f != ERROR_CODE_SUCCESS
        HID_PROTOCOL_MODE_REPORT,
        0,
    };
    uni_bt_le_on_hci_event_gattservice_meta(hid_conn_err, sizeof(hid_conn_err));
    EXPECT_EQ(0xffff, d2->hids_cid);
    EXPECT_TRUE(uni_bt_is_scanning());

    // Clean up connection via HCI_EVENT_DISCONNECTION_COMPLETE.
    uint8_t disc_pkt[6] = {HCI_EVENT_DISCONNECTION_COMPLETE, 4, 0x00, 0x41, 0x00, 0x13};
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, disc_pkt, sizeof(disc_pkt));
    EXPECT_EQ(NULL, uni_hid_device_get_instance_for_address(peer_addr2));

    // Sub-test 4: Incoming LE peripheral connection (HCI_ROLE_SLAVE = 0x01, e.g. bluepad32-ble-client)
    // must be ignored by uni_bt_le_on_hci_event_le_meta and uni_bt_le_on_hci_event_encryption_change
    // without issuing HCI_Disconnect (0x0406).
    bd_addr_t central_client_addr = {0x84, 0x2F, 0x57, 0xA1, 0x07, 0x63};
    le_conn_evt[3] = ERROR_CODE_SUCCESS;
    little_endian_store_16(le_conn_evt, 4, 0x0014);
    le_conn_evt[6] = HCI_ROLE_SLAVE;
    le_conn_evt[7] = BD_ADDR_TYPE_LE_PUBLIC;
    put_bd_addr_reversed(&le_conn_evt[8], central_client_addr);
    g_transport_packet_handler(HCI_EVENT_PACKET, le_conn_evt, sizeof(le_conn_evt));
    EXPECT_EQ(HCI_ROLE_SLAVE, gap_get_role(0x0014));

    g_last_hci_cmd_opcode = 0;
    uni_bt_le_on_hci_event_le_meta(le_conn_evt, sizeof(le_conn_evt));
    EXPECT_NE(0x0406, g_last_hci_cmd_opcode);

    uint8_t enc_evt[6] = {HCI_EVENT_ENCRYPTION_CHANGE, 4, ERROR_CODE_SUCCESS, 0x14, 0x00, 0x01};
    uni_bt_le_on_hci_event_encryption_change(enc_evt, sizeof(enc_evt));
    EXPECT_NE(0x0406, g_last_hci_cmd_opcode);

    uint8_t disc_slave_pkt[6] = {HCI_EVENT_DISCONNECTION_COMPLETE, 4, 0x00, 0x14, 0x00, 0x13};
    g_transport_packet_handler(HCI_EVENT_PACKET, disc_slave_pkt, sizeof(disc_slave_pkt));
    uni_bt_stop_scanning_unsafe();
}

// ============================================================================
// 16. TEST(bt_sdp_query_attribute_value_oob_data_offset_guard)
// ============================================================================

TEST(bt_sdp_query_attribute_value_oob_data_offset_guard) {
    reset_test_fixture();

    bd_addr_t addr = {0x44, 0x55, 0x66, 0x77, 0x88, 0x99};
    uni_hid_device_t* d = uni_hid_device_create(addr);
    ASSERT_NE(NULL, d);
    uni_hid_device_set_incoming(d, true);
    uni_bt_sdp_set_device_for_test(d);

    uint8_t pkt[11];
    pkt[0] = SDP_EVENT_QUERY_ATTRIBUTE_VALUE;
    pkt[1] = 9;
    little_endian_store_16(pkt, 2, 1);  // record_id = 1

    // 1. PID query handler (uni_handle_sdp_pid_query_result):
    //    attribute_length = 10 (<= 512), data_offset = 10 (boundary == attribute_length) and 2000 (> 512).
    little_endian_store_16(pkt, 4, BLUETOOTH_ATTRIBUTE_VENDOR_ID);
    little_endian_store_16(pkt, 6, 10);  // attribute_length = 10
    little_endian_store_16(pkt, 8, 10);  // data_offset = 10 (== attribute_length)
    pkt[10] = 0xAA;
    uni_handle_sdp_pid_query_result(HCI_EVENT_PACKET, 0, pkt, sizeof(pkt));

    little_endian_store_16(pkt, 8, 2000);  // data_offset = 2000 (> 512)
    uni_handle_sdp_pid_query_result(HCI_EVENT_PACKET, 0, pkt, sizeof(pkt));
    EXPECT_EQ(0, uni_hid_device_get_vendor_id(d));

    // 2. HID descriptor query handler (uni_handle_sdp_hid_query_result):
    //    attribute_length = 16 (<= 512), data_offset = 16 (== attribute_length) and 512 (== buffer_size).
    little_endian_store_16(pkt, 4, BLUETOOTH_ATTRIBUTE_HID_DESCRIPTOR_LIST);
    little_endian_store_16(pkt, 6, 16);  // attribute_length = 16
    little_endian_store_16(pkt, 8, 16);  // data_offset = 16 (== attribute_length)
    pkt[10] = 0xBB;
    uni_handle_sdp_hid_query_result(HCI_EVENT_PACKET, 0, pkt, sizeof(pkt));

    little_endian_store_16(pkt, 8, 512);  // data_offset = 512 (== MAX_ATTRIBUTE_VALUE_SIZE)
    uni_handle_sdp_hid_query_result(HCI_EVENT_PACKET, 0, pkt, sizeof(pkt));
    EXPECT_EQ(0, d->hid_descriptor_len);

    // 3. Follow immediately with a valid 3-byte DE_UINT16 attribute sequence (0x054c) to confirm
    //    normal SDP attribute reassembly still functions after rejecting malformed offsets.
    const uint8_t de_vid_sony[] = {0x09, 0x05, 0x4c};
    stream_sdp_attribute_bytes(uni_handle_sdp_pid_query_result, 1, BLUETOOTH_ATTRIBUTE_VENDOR_ID, de_vid_sony,
                               sizeof(de_vid_sony));
    EXPECT_EQ(0x054c, uni_hid_device_get_vendor_id(d));

    uni_bt_sdp_set_device_for_test(NULL);
    uni_hid_device_delete(d);
}

// ============================================================================
// 17. TEST(bt_le_adv_detection_switch2_and_steam_triton)
// ============================================================================

/**
 * @brief Synthesize a `GAP_EVENT_ADVERTISING_REPORT` packet from raw AD payload bytes.
 */
static uint16_t build_raw_le_adv_report_pkt(uint8_t* pkt,
                                            const bd_addr_t addr,
                                            uint8_t rssi,
                                            const uint8_t* ad_payload,
                                            uint8_t ad_len) {
    pkt[0] = GAP_EVENT_ADVERTISING_REPORT;
    pkt[1] = (uint8_t)(10 + ad_len);
    pkt[2] = 0x00;  // advertising_event_type
    pkt[3] = BD_ADDR_TYPE_LE_RANDOM;
    put_bd_addr_reversed(&pkt[4], addr);
    pkt[10] = rssi;
    pkt[11] = ad_len;
    if (ad_len > 0 && ad_payload != NULL) {
        memcpy(&pkt[12], ad_payload, ad_len);
    }
    return (uint16_t)(12 + ad_len);
}

TEST(bt_le_adv_detection_switch2_and_steam_triton) {
    reset_test_fixture();
    uint8_t pkt[128];

    // Case 1a: Switch 2 advertising 18-byte 0xFF Manufacturer Specific Data (Company ID 0x0553 at [0..1],
    // Nintendo VID 0x057e at [5..6], Pro 2 PID 0x2069 at [7..8], zero reconnect_mac at [12..17]).
    uint8_t sw2_ad_18[] = {
        19,                                              // AD item length (1 type + 18 data)
        BLUETOOTH_DATA_TYPE_MANUFACTURER_SPECIFIC_DATA,  // 0xFF
        0x53,
        0x05,  // [0..1] Company ID 0x0553
        0x00,
        0x00,
        0x00,  // [2..4] prefix
        0x7e,
        0x05,  // [5..6] Nintendo VID 0x057e
        0x69,
        0x20,  // [7..8] Switch 2 Pro PID 0x2069
        0x00,
        0x00,
        0x00,  // [9..11] flags
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,
        0x00,  // [12..17] reconnect_mac = 00:00:00:00:00:00 (SYNC pair)
    };
    bd_addr_t sw2_pro_addr = {0x98, 0xB6, 0xE9, 0x10, 0x20, 0x01};
    uint16_t pkt_len = build_raw_le_adv_report_pkt(pkt, sw2_pro_addr, 215, sw2_ad_18, sizeof(sw2_ad_18));
    EXPECT_TRUE(uni_hid_parser_switch2_does_packet_match(pkt, pkt_len));
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, pkt, pkt_len);

    uni_hid_device_t* d_sw2_pro = uni_hid_device_get_instance_for_address(sw2_pro_addr);
    ASSERT_NE(NULL, d_sw2_pro);
    EXPECT_EQ(UNI_SW2_NINTENDO_VID, d_sw2_pro->vendor_id);
    EXPECT_EQ(UNI_SW2_PRO_PID, d_sw2_pro->product_id);
    EXPECT_EQ(CONTROLLER_TYPE_Switch2ProController, d_sw2_pro->controller_type);
    EXPECT_TRUE(uni_hid_parser_switch2_needs_pair(d_sw2_pro));

    // Case 1b: Switch 2 compact 0xFF Manufacturer Specific Data (Nintendo VID 0x057e at [0..1],
    // Joy-Con 2 Left PID 0x2067 at [2..3] and Joy-Con 2 Right PID 0x2066 at [5..6]).
    uint8_t sw2_ad_compact_l[] = {
        5, BLUETOOTH_DATA_TYPE_MANUFACTURER_SPECIFIC_DATA, 0x7e, 0x05, 0x67, 0x20,
    };
    bd_addr_t sw2_jcl_addr = {0x98, 0xB6, 0xE9, 0x10, 0x20, 0x02};
    pkt_len = build_raw_le_adv_report_pkt(pkt, sw2_jcl_addr, 215, sw2_ad_compact_l, sizeof(sw2_ad_compact_l));
    EXPECT_TRUE(uni_hid_parser_switch2_does_packet_match(pkt, pkt_len));
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, pkt, pkt_len);
    uni_hid_device_t* d_sw2_jcl = uni_hid_device_get_instance_for_address(sw2_jcl_addr);
    ASSERT_NE(NULL, d_sw2_jcl);
    EXPECT_EQ(UNI_SW2_NINTENDO_VID, d_sw2_jcl->vendor_id);
    EXPECT_EQ(UNI_SW2_JOYCON_L_PID, d_sw2_jcl->product_id);
    EXPECT_EQ(CONTROLLER_TYPE_Switch2JoyConLeft, d_sw2_jcl->controller_type);

    uint8_t sw2_ad_compact_r[] = {
        8, BLUETOOTH_DATA_TYPE_MANUFACTURER_SPECIFIC_DATA, 0x7e, 0x05, 0x00, 0x00, 0x00, 0x66, 0x20,
    };
    bd_addr_t sw2_jcr_addr = {0x98, 0xB6, 0xE9, 0x10, 0x20, 0x03};
    pkt_len = build_raw_le_adv_report_pkt(pkt, sw2_jcr_addr, 215, sw2_ad_compact_r, sizeof(sw2_ad_compact_r));
    EXPECT_TRUE(uni_hid_parser_switch2_does_packet_match(pkt, pkt_len));
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, pkt, pkt_len);
    uni_hid_device_t* d_sw2_jcr = uni_hid_device_get_instance_for_address(sw2_jcr_addr);
    ASSERT_NE(NULL, d_sw2_jcr);
    EXPECT_EQ(UNI_SW2_NINTENDO_VID, d_sw2_jcr->vendor_id);
    EXPECT_EQ(UNI_SW2_JOYCON_R_PID, d_sw2_jcr->product_id);
    EXPECT_EQ(CONTROLLER_TYPE_Switch2JoyConRight, d_sw2_jcr->controller_type);

    // Case 1c: Truncated Switch 2 advertisement under ASan (packet[11] claims 20 bytes, but size is 16).
    uint8_t* trunc_sw2 = (uint8_t*)malloc(16);
    ASSERT_NE(NULL, trunc_sw2);
    memcpy(trunc_sw2, pkt, 16);
    trunc_sw2[11] = 20;
    EXPECT_FALSE(uni_hid_parser_switch2_does_packet_match(trunc_sw2, 16));
    EXPECT_FALSE(uni_bt_le_switch2_handle_advertisement(trunc_sw2, 16));
    free(trunc_sw2);

    uni_hid_device_delete(d_sw2_pro);
    uni_hid_device_delete(d_sw2_jcl);
    uni_hid_device_delete(d_sw2_jcr);

    // Case 2: Steam Triton advertising via 0xFF Manufacturer Specific Data (0x28de, 0x1303),
    // 0x16 Service Data (0x1812, 0x1303), and 0x09 Complete Local Name "Steam Controller" (exact 16 bytes).
    uint8_t triton_ad_mfg[] = {
        5, BLUETOOTH_DATA_TYPE_MANUFACTURER_SPECIFIC_DATA, 0xde, 0x28, 0x03, 0x13,
    };
    bd_addr_t triton_addr1 = {0xD4, 0x35, 0x1D, 0x13, 0x03, 0x01};
    pkt_len = build_raw_le_adv_report_pkt(pkt, triton_addr1, 210, triton_ad_mfg, sizeof(triton_ad_mfg));
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, pkt, pkt_len);
    uni_hid_device_t* d_tri1 = uni_hid_device_get_instance_for_address(triton_addr1);
    ASSERT_NE(NULL, d_tri1);
    EXPECT_EQ(UNI_TRITON_VALVE_VID, d_tri1->vendor_id);
    EXPECT_EQ(UNI_TRITON_PID_BLE, d_tri1->product_id);
    EXPECT_EQ(CONTROLLER_TYPE_SteamControllerTriton, d_tri1->controller_type);

    uint8_t triton_ad_svc[] = {
        5, BLUETOOTH_DATA_TYPE_SERVICE_DATA, 0x12, 0x18, 0x03, 0x13,
    };
    bd_addr_t triton_addr2 = {0xD4, 0x35, 0x1D, 0x13, 0x03, 0x02};
    pkt_len = build_raw_le_adv_report_pkt(pkt, triton_addr2, 210, triton_ad_svc, sizeof(triton_ad_svc));
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, pkt, pkt_len);
    uni_hid_device_t* d_tri2 = uni_hid_device_get_instance_for_address(triton_addr2);
    ASSERT_NE(NULL, d_tri2);
    EXPECT_EQ(UNI_TRITON_VALVE_VID, d_tri2->vendor_id);
    EXPECT_EQ(UNI_TRITON_PID_BLE, d_tri2->product_id);
    EXPECT_EQ(CONTROLLER_TYPE_SteamControllerTriton, d_tri2->controller_type);

    uint8_t triton_ad_name[] = {
        17,  // 1 type + 16 name bytes
        BLUETOOTH_DATA_TYPE_COMPLETE_LOCAL_NAME,
        'S',
        't',
        'e',
        'a',
        'm',
        ' ',
        'C',
        'o',
        'n',
        't',
        'r',
        'o',
        'l',
        'l',
        'e',
        'r',
    };
    bd_addr_t triton_addr3 = {0xD4, 0x35, 0x1D, 0x13, 0x03, 0x03};
    pkt_len = build_raw_le_adv_report_pkt(pkt, triton_addr3, 210, triton_ad_name, sizeof(triton_ad_name));
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, pkt, pkt_len);
    uni_hid_device_t* d_tri3 = uni_hid_device_get_instance_for_address(triton_addr3);
    ASSERT_NE(NULL, d_tri3);
    EXPECT_EQ(0, strcmp("Steam Controller", d_tri3->name));
    EXPECT_EQ(UNI_TRITON_VALVE_VID, d_tri3->vendor_id);
    EXPECT_EQ(UNI_TRITON_PID_BLE, d_tri3->product_id);

    uni_hid_device_delete(d_tri1);
    uni_hid_device_delete(d_tri2);
    uni_hid_device_delete(d_tri3);

    // Case 3: Advertising packet with Complete Local Name "Steam Controller Pro" (20 bytes) and no
    // HID service UUID / appearance -> Rejected (verifies exact length guard size == 16).
    uint8_t non_triton_ad_name[] = {
        21,  // 1 type + 20 name bytes
        BLUETOOTH_DATA_TYPE_COMPLETE_LOCAL_NAME,
        'S',
        't',
        'e',
        'a',
        'm',
        ' ',
        'C',
        'o',
        'n',
        't',
        'r',
        'o',
        'l',
        'l',
        'e',
        'r',
        ' ',
        'P',
        'r',
        'o',
    };
    bd_addr_t non_triton_addr = {0xD4, 0x35, 0x1D, 0x13, 0x03, 0x99};
    pkt_len = build_raw_le_adv_report_pkt(pkt, non_triton_addr, 210, non_triton_ad_name, sizeof(non_triton_ad_name));
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, pkt, pkt_len);
    EXPECT_EQ(NULL, uni_hid_device_get_instance_for_address(non_triton_addr));

    // Case 4: Standard HOGP BLE gamepad advertising 0x03 Complete List of 16-bit Service Class UUIDs (0x1812)
    // and 0x19 Appearance (0x03C4) -> Detected as standard HOGP device (no regression).
    uint8_t hogp_ad[] = {
        3,    BLUETOOTH_DATA_TYPE_COMPLETE_LIST_OF_16_BIT_SERVICE_CLASS_UUIDS,
        0x12, 0x18,
        3,    BLUETOOTH_DATA_TYPE_APPEARANCE,
        0xc4, 0x03,
        9,    BLUETOOTH_DATA_TYPE_COMPLETE_LOCAL_NAME,
        'H',  'O',
        'G',  'P',
        ' ',  'P',
        'a',  'd',
    };
    bd_addr_t hogp_addr = {0xAA, 0xBB, 0xCC, 0x11, 0x22, 0x33};
    pkt_len = build_raw_le_adv_report_pkt(pkt, hogp_addr, 210, hogp_ad, sizeof(hogp_ad));
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, pkt, pkt_len);
    uni_hid_device_t* d_hogp = uni_hid_device_get_instance_for_address(hogp_addr);
    ASSERT_NE(NULL, d_hogp);
    EXPECT_EQ(0, strcmp("HOGP Pad", d_hogp->name));
    EXPECT_EQ(0, d_hogp->vendor_id);
    EXPECT_EQ(0, d_hogp->product_id);
    uni_hid_device_delete(d_hogp);
}

// ============================================================================
// 18. TEST(bt_le_dis_done_custom_gatt_routing_bypasses_hogp)
// ============================================================================

TEST(bt_le_dis_done_custom_gatt_routing_bypasses_hogp) {
    reset_test_fixture();
    char extra[128];

    // 1. Switch 2 Pro Controller (0x057e:0x2069) on con_handle = 0x0040:
    //    GATTSERVICE_SUBEVENT_DEVICE_INFORMATION_DONE with ERROR_CODE_SUCCESS bypasses hids_host_connect()
    //    (hids_cid remains 0xffff) and transitions Switch 2 GATT FSM to discover_services.
    bd_addr_t sw2_addr1 = {0x98, 0xB6, 0xE9, 0x30, 0x01, 0x01};
    uni_hid_device_t* d_sw2_ok = uni_hid_device_create(sw2_addr1);
    ASSERT_NE(NULL, d_sw2_ok);
    uni_bt_conn_set_protocol(&d_sw2_ok->conn, UNI_BT_CONN_PROTOCOL_BLE);
    uni_hid_device_set_connection_handle(d_sw2_ok, 0x0040);
    uni_hid_device_set_vendor_id(d_sw2_ok, UNI_SW2_NINTENDO_VID);
    uni_hid_device_set_product_id(d_sw2_ok, UNI_SW2_PRO_PID);

    uint8_t dis_done_pkt[6] = {
        HCI_EVENT_GATTSERVICE_META,
        4,
        GATTSERVICE_SUBEVENT_DEVICE_INFORMATION_DONE,
        0x40,
        0x00,                // con_handle = 0x0040 at [3..4]
        ERROR_CODE_SUCCESS,  // att_status at [5]
    };
    uni_bt_le_on_hci_event_gattservice_meta(dis_done_pkt, sizeof(dis_done_pkt));
    EXPECT_EQ(0xffff, d_sw2_ok->hids_cid);
    EXPECT_TRUE(d_sw2_ok->conn.connected);
    EXPECT_EQ(UNI_BT_CONN_STATE_DEVICE_PENDING_READY, uni_bt_conn_get_state(&d_sw2_ok->conn));
    ASSERT_NE(NULL, d_sw2_ok->report_parser.device_extra_info);
    EXPECT_GT(d_sw2_ok->report_parser.device_extra_info(d_sw2_ok, extra, sizeof(extra)), 0);
    EXPECT_NE(NULL, strstr(extra, "state=discover_services"));

    // 2. Switch 2 Joy-Con 2 Left (0x057e:0x2067) on con_handle = 0x0041 with non-zero ATT status
    //    (ATT_ERROR_ATTRIBUTE_NOT_FOUND = 0x0a) under UNI_HID_DEVICE_ALLOW_NO_DIS.
    bd_addr_t sw2_addr2 = {0x98, 0xB6, 0xE9, 0x30, 0x01, 0x02};
    uni_hid_device_t* d_sw2_nodis = uni_hid_device_create(sw2_addr2);
    ASSERT_NE(NULL, d_sw2_nodis);
    uni_bt_conn_set_protocol(&d_sw2_nodis->conn, UNI_BT_CONN_PROTOCOL_BLE);
    uni_hid_device_set_connection_handle(d_sw2_nodis, 0x0041);
    uni_hid_device_set_vendor_id(d_sw2_nodis, UNI_SW2_NINTENDO_VID);
    uni_hid_device_set_product_id(d_sw2_nodis, UNI_SW2_JOYCON_L_PID);

    little_endian_store_16(dis_done_pkt, 3, 0x0041);
    dis_done_pkt[5] = ATT_ERROR_ATTRIBUTE_NOT_FOUND;
    uni_bt_le_on_hci_event_gattservice_meta(dis_done_pkt, sizeof(dis_done_pkt));
    EXPECT_EQ(0xffff, d_sw2_nodis->hids_cid);
    EXPECT_TRUE(d_sw2_nodis->conn.connected);
    EXPECT_EQ(UNI_BT_CONN_STATE_DEVICE_PENDING_READY, uni_bt_conn_get_state(&d_sw2_nodis->conn));
    EXPECT_GT(d_sw2_nodis->report_parser.device_extra_info(d_sw2_nodis, extra, sizeof(extra)), 0);
    EXPECT_NE(NULL, strstr(extra, "state=discover_services"));

    // 3. Steam Triton (0x28de:0x1303) on con_handle = 0x0042 with ERROR_CODE_SUCCESS and
    //    on con_handle = 0x0043 with ATT_ERROR_ATTRIBUTE_NOT_FOUND under UNI_HID_DEVICE_ALLOW_NO_DIS.
    bd_addr_t tri_addr1 = {0xD4, 0x35, 0x1D, 0x30, 0x01, 0x03};
    uni_hid_device_t* d_tri_ok = uni_hid_device_create(tri_addr1);
    ASSERT_NE(NULL, d_tri_ok);
    uni_bt_conn_set_protocol(&d_tri_ok->conn, UNI_BT_CONN_PROTOCOL_BLE);
    uni_hid_device_set_connection_handle(d_tri_ok, 0x0042);
    uni_hid_device_set_vendor_id(d_tri_ok, UNI_TRITON_VALVE_VID);
    uni_hid_device_set_product_id(d_tri_ok, UNI_TRITON_PID_BLE);

    little_endian_store_16(dis_done_pkt, 3, 0x0042);
    dis_done_pkt[5] = ERROR_CODE_SUCCESS;
    uni_bt_le_on_hci_event_gattservice_meta(dis_done_pkt, sizeof(dis_done_pkt));
    EXPECT_EQ(0xffff, d_tri_ok->hids_cid);
    EXPECT_TRUE(d_tri_ok->conn.connected);
    EXPECT_EQ(UNI_BT_CONN_STATE_DEVICE_PENDING_READY, uni_bt_conn_get_state(&d_tri_ok->conn));
    ASSERT_NE(NULL, d_tri_ok->report_parser.device_extra_info);
    EXPECT_GT(d_tri_ok->report_parser.device_extra_info(d_tri_ok, extra, sizeof(extra)), 0);
    EXPECT_NE(NULL, strstr(extra, "state=find_service"));

    bd_addr_t tri_addr2 = {0xD4, 0x35, 0x1D, 0x30, 0x01, 0x04};
    uni_hid_device_t* d_tri_nodis = uni_hid_device_create(tri_addr2);
    ASSERT_NE(NULL, d_tri_nodis);
    uni_bt_conn_set_protocol(&d_tri_nodis->conn, UNI_BT_CONN_PROTOCOL_BLE);
    uni_hid_device_set_connection_handle(d_tri_nodis, 0x0043);
    uni_hid_device_set_vendor_id(d_tri_nodis, UNI_TRITON_VALVE_VID);
    uni_hid_device_set_product_id(d_tri_nodis, UNI_TRITON_PID_BLE);

    little_endian_store_16(dis_done_pkt, 3, 0x0043);
    dis_done_pkt[5] = ATT_ERROR_ATTRIBUTE_NOT_FOUND;
    uni_bt_le_on_hci_event_gattservice_meta(dis_done_pkt, sizeof(dis_done_pkt));
    EXPECT_EQ(0xffff, d_tri_nodis->hids_cid);
    EXPECT_TRUE(d_tri_nodis->conn.connected);
    EXPECT_EQ(UNI_BT_CONN_STATE_DEVICE_PENDING_READY, uni_bt_conn_get_state(&d_tri_nodis->conn));
    EXPECT_GT(d_tri_nodis->report_parser.device_extra_info(d_tri_nodis, extra, sizeof(extra)), 0);
    EXPECT_NE(NULL, strstr(extra, "state=find_service"));

    uni_hid_device_disconnect(d_sw2_ok);
    uni_hid_device_delete(d_sw2_ok);
    uni_hid_device_disconnect(d_sw2_nodis);
    uni_hid_device_delete(d_sw2_nodis);
    uni_hid_device_disconnect(d_tri_ok);
    uni_hid_device_delete(d_tri_ok);
    uni_hid_device_disconnect(d_tri_nodis);
    uni_hid_device_delete(d_tri_nodis);
}

// ============================================================================
// GATT Event Packet Builders for Custom GATT State Machine Tests
// ============================================================================

static void build_gatt_query_complete_pkt(uint8_t pkt[9], hci_con_handle_t con_handle, uint8_t att_status) {
    memset(pkt, 0, 9);
    pkt[0] = GATT_EVENT_QUERY_COMPLETE;
    pkt[1] = 7;
    little_endian_store_16(pkt, 2, con_handle);
    pkt[8] = att_status;
}

static void build_gatt_service_query_result_pkt(uint8_t pkt[28],
                                                hci_con_handle_t con_handle,
                                                uint16_t start_handle,
                                                uint16_t end_handle,
                                                const uint8_t uuid128_be[16]) {
    memset(pkt, 0, 28);
    pkt[0] = GATT_EVENT_SERVICE_QUERY_RESULT;
    pkt[1] = 26;
    little_endian_store_16(pkt, 2, con_handle);
    little_endian_store_16(pkt, 8, start_handle);
    little_endian_store_16(pkt, 10, end_handle);
    reverse_128(uuid128_be, &pkt[12]);
}

static void build_gatt_char_query_result_pkt(uint8_t pkt[32],
                                             hci_con_handle_t con_handle,
                                             uint16_t start_handle,
                                             uint16_t value_handle,
                                             uint16_t end_handle,
                                             uint16_t properties,
                                             const uint8_t uuid128_be[16]) {
    memset(pkt, 0, 32);
    pkt[0] = GATT_EVENT_CHARACTERISTIC_QUERY_RESULT;
    pkt[1] = 30;
    little_endian_store_16(pkt, 2, con_handle);
    little_endian_store_16(pkt, 8, start_handle);
    little_endian_store_16(pkt, 10, value_handle);
    little_endian_store_16(pkt, 12, end_handle);
    little_endian_store_16(pkt, 14, properties);
    reverse_128(uuid128_be, &pkt[16]);
}

static void build_gatt_desc_query_result_uuid16_pkt(uint8_t pkt[26],
                                                    hci_con_handle_t con_handle,
                                                    uint16_t desc_handle,
                                                    uint16_t uuid16) {
    uint8_t uuid128_be[16];
    uuid_add_bluetooth_prefix(uuid128_be, uuid16);
    memset(pkt, 0, 26);
    pkt[0] = GATT_EVENT_ALL_CHARACTERISTIC_DESCRIPTORS_QUERY_RESULT;
    pkt[1] = 24;
    little_endian_store_16(pkt, 2, con_handle);
    little_endian_store_16(pkt, 8, desc_handle);
    reverse_128(uuid128_be, &pkt[10]);
}

static uint16_t build_gatt_notification_pkt(uint8_t* pkt,
                                            hci_con_handle_t con_handle,
                                            uint16_t value_handle,
                                            const uint8_t* value,
                                            uint16_t value_len) {
    memset(pkt, 0, 12);
    pkt[0] = GATT_EVENT_NOTIFICATION;
    pkt[1] = (uint8_t)(10 + value_len);
    little_endian_store_16(pkt, 2, con_handle);
    little_endian_store_16(pkt, 8, value_handle);
    little_endian_store_16(pkt, 10, value_len);
    if (value_len > 0 && value != NULL) {
        memcpy(&pkt[12], value, value_len);
    }
    return (uint16_t)(12 + value_len);
}

// ============================================================================
// 19. TEST(bt_le_switch2_gatt_state_machine_and_teardown)
// ============================================================================

TEST(bt_le_switch2_gatt_state_machine_and_teardown) {
    reset_test_fixture();
    char extra[160];

    // ------------------------------------------------------------------------
    // Sub-case A: Full unbonded SYNC pairing + bootstrap gate + 13-step init
    // ------------------------------------------------------------------------
    // Discover & create Switch 2 Pro Controller (0x057e:0x2069) via SYNC advertisement (needs_pair = true).
    uint8_t sw2_ad[] = {
        19,   BLUETOOTH_DATA_TYPE_MANUFACTURER_SPECIFIC_DATA,
        0x53, 0x05,
        0x01, 0x00,
        0x00, 0x7e,
        0x05, 0x69,
        0x20, 0x00,
        0x00, 0x00,
        0x00, 0x00,
        0x00, 0x00,
        0x00, 0x00,
    };
    bd_addr_t sw2_addr = {0x98, 0xB6, 0xE9, 0x40, 0x50, 0x01};
    uint8_t adv_pkt[64];
    uint16_t adv_len = build_raw_le_adv_report_pkt(adv_pkt, sw2_addr, 215, sw2_ad, sizeof(sw2_ad));
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, adv_pkt, adv_len);

    uni_hid_device_t* d = uni_hid_device_get_instance_for_address(sw2_addr);
    ASSERT_NE(NULL, d);
    hci_con_handle_t con_handle = 0x0050;
    uni_hid_device_set_connection_handle(d, con_handle);
    uni_hid_parser_switch2_on_le_connected(d);
    EXPECT_EQ(UNI_BT_CONN_STATE_DEVICE_PENDING_READY, uni_bt_conn_get_state(&d->conn));

    // 1. SW2_STATE_DISCOVER_SERVICES -> SW2_STATE_DISCOVER_CHARS
    uint8_t svc_pkt[28];
    uint8_t qc_pkt[9];
    static const uint8_t k_sw2_service_uuid[16] = {
        0xab, 0x7d, 0xe9, 0xbe, 0x89, 0xfe, 0x49, 0xad, 0x82, 0x8f, 0x11, 0x8f, 0x09, 0xdf, 0x7f, 0xd0,
    };
    build_gatt_service_query_result_pkt(svc_pkt, con_handle, 0x0001, 0x002f, k_sw2_service_uuid);
    uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, svc_pkt, sizeof(svc_pkt));
    build_gatt_query_complete_pkt(qc_pkt, con_handle, ATT_ERROR_SUCCESS);
    uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, qc_pkt, sizeof(qc_pkt));
    d->report_parser.device_extra_info(d, extra, sizeof(extra));
    EXPECT_NE(NULL, strstr(extra, "state=discover_chars"));

    // 2. SW2_STATE_DISCOVER_CHARS -> SW2_STATE_WRITE_BOOTSTRAP_GATE
    //    Use the exact 128-bit UUIDs from uni_hid_parser_switch2.c at non-default ATT handles
    //    (0x0020, 0x0024, 0x0026, 0x002a) plus the 16-bit 0x2b29 bootstrap gate (0x0004)
    //    to verify UUID matching overrides the fallback handles and derives CCCDs (value_handle + 1).
    static const uint8_t k_sw2_input_uuid[16] = {
        0xd2, 0x7f, 0xdf, 0x09, 0x8f, 0x11, 0x8f, 0x82, 0xad, 0x49, 0xfe, 0x89, 0xbe, 0xe9, 0x7d, 0xab,
    };
    static const uint8_t k_sw2_cmd_write_uuid[16] = {
        0x05, 0xf0, 0xe5, 0x4f, 0xa5, 0x1e, 0x44, 0xaf, 0x6c, 0x4e, 0xb7, 0x8e, 0x64, 0x9d, 0x4a, 0xc9,
    };
    static const uint8_t k_sw2_cmd_resp_uuid[16] = {
        0x6a, 0x83, 0x11, 0xb1, 0x15, 0x53, 0x0a, 0xa2, 0x36, 0x4d, 0xd8, 0xd9, 0x61, 0xa9, 0x65, 0xc7,
    };
    static const uint8_t k_sw2_vib_pro_uuid[16] = {
        0x05, 0x2b, 0xf7, 0x31, 0x0c, 0x63, 0x39, 0xa9, 0x7d, 0x42, 0x58, 0x92, 0x51, 0x3f, 0x48, 0xcc,
    };
    uint8_t k_sw2_gate_2b29_uuid[16];
    uuid_add_bluetooth_prefix(k_sw2_gate_2b29_uuid, 0x2b29);

    uint8_t chr_pkt[32];
    build_gatt_char_query_result_pkt(chr_pkt, con_handle, 0x0003, 0x0004, 0x0005, 0x0a, k_sw2_gate_2b29_uuid);
    uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, chr_pkt, sizeof(chr_pkt));
    build_gatt_char_query_result_pkt(chr_pkt, con_handle, 0x001f, 0x0020, 0x0021, 0x10, k_sw2_input_uuid);
    uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, chr_pkt, sizeof(chr_pkt));
    build_gatt_char_query_result_pkt(chr_pkt, con_handle, 0x0023, 0x0024, 0x0025, 0x04, k_sw2_cmd_write_uuid);
    uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, chr_pkt, sizeof(chr_pkt));
    build_gatt_char_query_result_pkt(chr_pkt, con_handle, 0x0025, 0x0026, 0x0027, 0x04, k_sw2_vib_pro_uuid);
    uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, chr_pkt, sizeof(chr_pkt));
    build_gatt_char_query_result_pkt(chr_pkt, con_handle, 0x0029, 0x002a, 0x002b, 0x10, k_sw2_cmd_resp_uuid);
    uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, chr_pkt, sizeof(chr_pkt));
    uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, qc_pkt, sizeof(qc_pkt));
    d->report_parser.device_extra_info(d, extra, sizeof(extra));
    EXPECT_NE(NULL, strstr(extra, "state=bootstrap_gate"));
    EXPECT_NE(NULL, strstr(extra, "in=0x0020/0x0021 cmd=0x0024/0x002a/0x002b vib=0x0026"));

    // 3. Optional 0x2902 descriptor events in SW2_STATE_WRITE_BOOTSTRAP_GATE + GATT_EVENT_QUERY_COMPLETE
    //    -> SW2_STATE_ENABLE_CMD_NOTIFY -> SW2_STATE_INIT_SEQUENCE
    uint8_t desc_pkt[26];
    build_gatt_desc_query_result_uuid16_pkt(desc_pkt, con_handle, 0x002b,
                                            ORG_BLUETOOTH_DESCRIPTOR_GATT_CLIENT_CHARACTERISTIC_CONFIGURATION);
    uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, desc_pkt, sizeof(desc_pkt));
    build_gatt_desc_query_result_uuid16_pkt(desc_pkt, con_handle, 0x0021,
                                            ORG_BLUETOOTH_DESCRIPTOR_GATT_CLIENT_CHARACTERISTIC_CONFIGURATION);
    uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, desc_pkt, sizeof(desc_pkt));

    uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, qc_pkt, sizeof(qc_pkt));
    d->report_parser.device_extra_info(d, extra, sizeof(extra));
    EXPECT_NE(NULL, strstr(extra, "state=enable_cmd_notify"));

    uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, qc_pkt, sizeof(qc_pkt));
    d->report_parser.device_extra_info(d, extra, sizeof(extra));
    EXPECT_NE(NULL, strstr(extra, "state=init_sequence"));

    // 4. SW2_STATE_INIT_SEQUENCE (all 14 steps matching sw2_init_sequence[]) -> SW2_STATE_READ_CALIBRATION
    uint8_t notify_pkt[128];
    uint16_t notify_len = 0;
    const uint8_t init_cmds[14][2] = {
        {0x03, 0x0d}, {0x07, 0x01}, {0x16, 0x01}, {0x15, 0x03}, {0x0c, 0x02}, {0x11, 0x03}, {0x0a, 0x08},
        {0x11, 0x01}, {0x0c, 0x04}, {0x03, 0x0a}, {0x10, 0x01}, {0x01, 0x0c}, {0x01, 0x01}, {0x09, 0x07},
    };
    for (int step = 0; step < 14; step++) {
        uint8_t init_rsp[8] = {init_cmds[step][0], 0x91, 0x01, init_cmds[step][1], 0x00, 0x00, 0x00, 0x00};
        notify_len = build_gatt_notification_pkt(notify_pkt, con_handle, 0x002a, init_rsp, sizeof(init_rsp));
        uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, notify_pkt, notify_len);
    }
    d->report_parser.device_extra_info(d, extra, sizeof(extra));
    EXPECT_NE(NULL, strstr(extra, "state=read_calibration"));

    // 5. SW2_STATE_READ_CALIBRATION -> SW2_STATE_PAIRING (since needs_pair == true)
    uint8_t spi_cal_rsp[34];
    memset(spi_cal_rsp, 0, sizeof(spi_cal_rsp));
    spi_cal_rsp[0] = 0x02;  // SW2_CMD_SPI
    spi_cal_rsp[1] = 0x91;
    spi_cal_rsp[3] = 0x04;  // SW2_SUBCMD_SPI_READ
    little_endian_store_32(spi_cal_rsp, 12, 0x001fc042u);
    notify_len = build_gatt_notification_pkt(notify_pkt, con_handle, 0x002a, spi_cal_rsp, sizeof(spi_cal_rsp));
    uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, notify_pkt, notify_len);
    d->report_parser.device_extra_info(d, extra, sizeof(extra));
    EXPECT_NE(NULL, strstr(extra, "state=pairing"));

    // 6. SW2_STATE_PAIRING (4 steps: subcmds 0x01, 0x04, 0x02, 0x03) -> SW2_STATE_ENABLE_INPUT_NOTIFY
    const uint8_t pair_subcmds[4] = {0x01, 0x04, 0x02, 0x03};
    for (int step = 0; step < 4; step++) {
        uint8_t pair_rsp[8] = {0x15, 0x91, 0x01, pair_subcmds[step], 0x00, 0x00, 0x00, 0x00};
        notify_len = build_gatt_notification_pkt(notify_pkt, con_handle, 0x002a, pair_rsp, sizeof(pair_rsp));
        uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, notify_pkt, notify_len);
    }
    d->report_parser.device_extra_info(d, extra, sizeof(extra));
    EXPECT_NE(NULL, strstr(extra, "state=enable_input_notify"));

    // 7. SW2_STATE_ENABLE_INPUT_NOTIFY -> SW2_STATE_READY & UNI_BT_CONN_STATE_DEVICE_READY
    int prev_ready = g_ready_count;
    uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, qc_pkt, sizeof(qc_pkt));
    EXPECT_EQ(prev_ready + 1, g_ready_count);
    EXPECT_EQ(UNI_BT_CONN_STATE_DEVICE_READY, uni_bt_conn_get_state(&d->conn));
    d->report_parser.device_extra_info(d, extra, sizeof(extra));
    EXPECT_NE(NULL, strstr(extra, "state=ready"));

    // 8. Inject a 63-byte Switch 2 input notification on handle 0x0020 -> routes to parser and updates gamepad.
    uint8_t sw2_input[63];
    memset(sw2_input, 0, sizeof(sw2_input));
    sw2_input[3] = 80;                                  // 80% battery
    little_endian_store_32(sw2_input, 4, 0x00000008u);  // East A -> BUTTON_B
    sw2_input[10] = 0x00;
    sw2_input[11] = 0x08;
    sw2_input[12] = 0x80;  // left stick center (2048, 2048)
    sw2_input[13] = 0x00;
    sw2_input[14] = 0x08;
    sw2_input[15] = 0x80;  // right stick center (2048, 2048)
    int prev_data = g_controller_data_count;
    notify_len = build_gatt_notification_pkt(notify_pkt, con_handle, 0x0020, sw2_input, sizeof(sw2_input));
    uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, notify_pkt, notify_len);
    EXPECT_EQ(prev_data + 1, g_controller_data_count);
    EXPECT_EQ(BUTTON_B, d->controller.gamepad.buttons);

    // 9. Teardown via uni_hid_device_disconnect(d) + uni_hid_device_delete(d):
    //    Verify timers are removed from BTstack's run loop and post-disconnect notifications are ignored.
    uni_hid_device_disconnect(d);
    d->report_parser.device_extra_info(d, extra, sizeof(extra));
    EXPECT_NE(NULL, strstr(extra, "state=disconnected"));
    EXPECT_EQ(NULL, btstack_run_loop_base_timers);

    prev_data = g_controller_data_count;
    uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, notify_pkt, notify_len);
    EXPECT_EQ(prev_data, g_controller_data_count);

    uni_hid_device_delete(d);
    uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, notify_pkt, notify_len);
    EXPECT_EQ(prev_data, g_controller_data_count);

    // ------------------------------------------------------------------------
    // Sub-case B: Bonded reconnect (needs_pair == false) + 500ms stabilize timer
    // ------------------------------------------------------------------------
    // Joy-Con 2 Left (0x057e:0x2067) with non-zero reconnect MAC advertisement (needs_pair = false).
    uint8_t sw2_reconnect_ad[] = {
        19,   BLUETOOTH_DATA_TYPE_MANUFACTURER_SPECIFIC_DATA,
        0x53, 0x05,
        0x00, 0x00,
        0x00, 0x7e,
        0x05, 0x67,
        0x20, 0x00,
        0x00, 0x00,
        0xAA, 0xBB,
        0xCC, 0xDD,
        0xEE, 0xFF,
    };
    bd_addr_t sw2_bond_addr = {0x98, 0xB6, 0xE9, 0x40, 0x50, 0x02};
    adv_len = build_raw_le_adv_report_pkt(adv_pkt, sw2_bond_addr, 212, sw2_reconnect_ad, sizeof(sw2_reconnect_ad));
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, adv_pkt, adv_len);

    uni_hid_device_t* d2 = uni_hid_device_get_instance_for_address(sw2_bond_addr);
    ASSERT_NE(NULL, d2);
    hci_con_handle_t bond_handle = 0x0051;
    uni_hid_device_set_connection_handle(d2, bond_handle);
    uni_hid_parser_switch2_on_le_connected(d2);
    uni_hid_parser_switch2_on_encrypted(d2);  // Marks paired_from_bond = true

    build_gatt_service_query_result_pkt(svc_pkt, bond_handle, 0x0001, 0x003f, k_sw2_service_uuid);
    uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, svc_pkt, sizeof(svc_pkt));
    build_gatt_query_complete_pkt(qc_pkt, bond_handle, ATT_ERROR_SUCCESS);
    uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, qc_pkt, sizeof(qc_pkt));

    static const uint8_t k_sw2_vib_joycon_l_uuid[16] = {
        0x41, 0x82, 0xf1, 0x14, 0x0c, 0x24, 0xf4, 0xa8, 0x5d, 0x48, 0x71, 0xa4, 0xcb, 0x26, 0x93, 0x28,
    };
    static const uint8_t k_sw2_vib_cmd_uuid[16] = {
        0x21, 0x9d, 0x2b, 0xa4, 0x13, 0x2b, 0x16, 0xa3, 0x76, 0x41, 0x0b, 0x66, 0x3c, 0x00, 0xa7, 0xc4,
    };
    build_gatt_char_query_result_pkt(chr_pkt, bond_handle, 0x002f, 0x0030, 0x0031, 0x10, k_sw2_input_uuid);
    uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, chr_pkt, sizeof(chr_pkt));
    build_gatt_char_query_result_pkt(chr_pkt, bond_handle, 0x0033, 0x0034, 0x0035, 0x04, k_sw2_cmd_write_uuid);
    uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, chr_pkt, sizeof(chr_pkt));
    build_gatt_char_query_result_pkt(chr_pkt, bond_handle, 0x0035, 0x0036, 0x0037, 0x04, k_sw2_vib_joycon_l_uuid);
    uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, chr_pkt, sizeof(chr_pkt));
    // Verify that the Vibration + Command characteristic at handle 0x0016 does NOT overwrite vibration_handle!
    build_gatt_char_query_result_pkt(chr_pkt, bond_handle, 0x0015, 0x0016, 0x0017, 0x04, k_sw2_vib_cmd_uuid);
    uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, chr_pkt, sizeof(chr_pkt));
    build_gatt_char_query_result_pkt(chr_pkt, bond_handle, 0x0039, 0x003a, 0x003b, 0x10, k_sw2_cmd_resp_uuid);
    uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, chr_pkt, sizeof(chr_pkt));
    uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, qc_pkt, sizeof(qc_pkt));

    d2->report_parser.device_extra_info(d2, extra, sizeof(extra));
    EXPECT_NE(NULL, strstr(extra, "state=bootstrap_gate"));
    EXPECT_NE(NULL, strstr(extra, "in=0x0030/0x0031 cmd=0x0034/0x003a/0x003b vib=0x0036"));

    // Fire the 500 ms stabilization timer (sw2_on_setup_stabilized):
    // Since bond_handle (0x0051) has no lower-level BTstack hci_connection_t, the bootstrap gate
    // write returns non-zero and immediately advances to SW2_STATE_ENABLE_CMD_NOTIFY.
    ASSERT_NE(NULL, btstack_run_loop_base_timers);
    btstack_timer_source_t* stab_ts = (btstack_timer_source_t*)btstack_run_loop_base_timers;
    stab_ts->process(stab_ts);
    d2->report_parser.device_extra_info(d2, extra, sizeof(extra));
    EXPECT_NE(NULL, strstr(extra, "state=enable_cmd_notify"));

    // Advance enable_cmd_notify -> init_sequence -> read_calibration -> skips SW2_STATE_PAIRING
    // (since needs_pair == false) and goes directly to enable_input_notify.
    uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, qc_pkt, sizeof(qc_pkt));
    d2->report_parser.device_extra_info(d2, extra, sizeof(extra));
    EXPECT_NE(NULL, strstr(extra, "state=init_sequence"));

    for (int step = 0; step < 14; step++) {
        uint8_t init_rsp[8] = {init_cmds[step][0], 0x91, 0x01, init_cmds[step][1], 0x00, 0x00, 0x00, 0x00};
        notify_len = build_gatt_notification_pkt(notify_pkt, bond_handle, 0x003a, init_rsp, sizeof(init_rsp));
        uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, notify_pkt, notify_len);
    }
    d2->report_parser.device_extra_info(d2, extra, sizeof(extra));
    EXPECT_NE(NULL, strstr(extra, "state=read_calibration"));

    // Inject real 27-byte hardware SPI calibration response (16B header + 11B payload at 0x001fc042)
    static const uint8_t hw_spi_cal_rsp_27[27] = {
        0x02, 0x01, 0x01, 0x04, 0x10, 0x78, 0x00, 0x00, 0x0b, 0x00, 0x00, 0x00, 0x42, 0xc0,
        0x1f, 0x00, 0x1c, 0x78, 0x81, 0x0f, 0x26, 0x60, 0x09, 0x26, 0x60, 0x00, 0x00,
    };
    notify_len =
        build_gatt_notification_pkt(notify_pkt, bond_handle, 0x003a, hw_spi_cal_rsp_27, sizeof(hw_spi_cal_rsp_27));
    uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, notify_pkt, notify_len);
    d2->report_parser.device_extra_info(d2, extra, sizeof(extra));
    EXPECT_NE(NULL, strstr(extra, "state=enable_input_notify"));
    EXPECT_NE(NULL, strstr(extra, "cal=user"));

    prev_ready = g_ready_count;
    uni_hid_parser_switch2_handle_gatt_event(HCI_EVENT_PACKET, 0, qc_pkt, sizeof(qc_pkt));
    EXPECT_EQ(prev_ready + 1, g_ready_count);
    uni_hid_device_disconnect(d2);
    uni_hid_device_delete(d2);

    // ------------------------------------------------------------------------
    // Sub-case C: Setup timeout watchdog firing (sw2_setup_timeout_cb)
    // ------------------------------------------------------------------------
    bd_addr_t sw2_timeout_addr = {0x98, 0xB6, 0xE9, 0x40, 0x50, 0x03};
    adv_len = build_raw_le_adv_report_pkt(adv_pkt, sw2_timeout_addr, 210, sw2_ad, sizeof(sw2_ad));
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, adv_pkt, adv_len);
    uni_hid_device_t* d3 = uni_hid_device_get_instance_for_address(sw2_timeout_addr);
    ASSERT_NE(NULL, d3);
    uni_hid_device_set_connection_handle(d3, 0x0052);
    uni_hid_parser_switch2_on_le_connected(d3);
    ASSERT_NE(NULL, btstack_run_loop_base_timers);
    btstack_timer_source_t* sw2_ts = (btstack_timer_source_t*)btstack_run_loop_base_timers;
    sw2_ts->process(sw2_ts);
    d3->report_parser.device_extra_info(d3, extra, sizeof(extra));
    EXPECT_NE(NULL, strstr(extra, "state=disconnected"));
    EXPECT_EQ(NULL, btstack_run_loop_base_timers);
    uni_hid_device_delete(d3);
}

// ============================================================================
// 20. TEST(bt_le_steam_triton_gatt_state_machine_and_teardown)
// ============================================================================

TEST(bt_le_steam_triton_gatt_state_machine_and_teardown) {
    reset_test_fixture();
    char extra[160];

    // Create & setup a Steam Triton BLE device (0x28de:0x1303) on con_handle = 0x0060.
    bd_addr_t tri_addr = {0xD4, 0x35, 0x1D, 0x60, 0x01, 0x01};
    uni_hid_device_t* d = uni_hid_device_create(tri_addr);
    ASSERT_NE(NULL, d);
    hci_con_handle_t con_handle = 0x0060;
    uni_bt_conn_set_protocol(&d->conn, UNI_BT_CONN_PROTOCOL_BLE);
    uni_hid_device_set_connection_handle(d, con_handle);
    uni_hid_device_set_vendor_id(d, UNI_TRITON_VALVE_VID);
    uni_hid_device_set_product_id(d, UNI_TRITON_PID_BLE);
    uni_hid_device_guess_controller_type_from_pid_vid(d);
    uni_hid_device_connect(d);
    uni_hid_device_set_ready(d);
    EXPECT_EQ(UNI_BT_CONN_STATE_DEVICE_PENDING_READY, uni_bt_conn_get_state(&d->conn));

    // 1. TRITON_GATT_FIND_SERVICE -> TRITON_GATT_FIND_CHARS
    static const uint8_t k_triton_service_uuid[16] = {
        0x10, 0x0f, 0x6c, 0x32, 0x17, 0x35, 0x43, 0x13, 0xb4, 0x02, 0x38, 0x56, 0x71, 0x31, 0xe5, 0xf3,
    };
    uint8_t svc_pkt[28];
    uint8_t qc_pkt[9];
    build_gatt_service_query_result_pkt(svc_pkt, con_handle, 0x0020, 0x004f, k_triton_service_uuid);
    uni_hid_parser_steam_triton_handle_gatt_event(HCI_EVENT_PACKET, 0, svc_pkt, sizeof(svc_pkt));
    build_gatt_query_complete_pkt(qc_pkt, con_handle, ATT_ERROR_SUCCESS);
    uni_hid_parser_steam_triton_handle_gatt_event(HCI_EVENT_PACKET, 0, qc_pkt, sizeof(qc_pkt));
    d->report_parser.device_extra_info(d, extra, sizeof(extra));
    EXPECT_NE(NULL, strstr(extra, "state=find_chars"));

    // 2. TRITON_GATT_FIND_CHARS -> TRITON_GATT_ENABLE_NOTIFY
    //    Inject BOTH 0x7a (report 0x46, handle 0x0021) and 0x7c (report 0x47, handle 0x0022)
    //    to verify 0x7c is preferred over 0x7a, plus 0x34 (report control) and 0xb5 (rumble).
    static const uint8_t k_triton_input_7a_uuid[16] = {
        0x10, 0x0f, 0x6c, 0x7a, 0x17, 0x35, 0x43, 0x13, 0xb4, 0x02, 0x38, 0x56, 0x71, 0x31, 0xe5, 0xf3,
    };
    static const uint8_t k_triton_input_7c_uuid[16] = {
        0x10, 0x0f, 0x6c, 0x7c, 0x17, 0x35, 0x43, 0x13, 0xb4, 0x02, 0x38, 0x56, 0x71, 0x31, 0xe5, 0xf3,
    };
    static const uint8_t k_triton_report_34_uuid[16] = {
        0x10, 0x0f, 0x6c, 0x34, 0x17, 0x35, 0x43, 0x13, 0xb4, 0x02, 0x38, 0x56, 0x71, 0x31, 0xe5, 0xf3,
    };
    static const uint8_t k_triton_rumble_b5_uuid[16] = {
        0x10, 0x0f, 0x6c, 0xb5, 0x17, 0x35, 0x43, 0x13, 0xb4, 0x02, 0x38, 0x56, 0x71, 0x31, 0xe5, 0xf3,
    };
    uint8_t chr_pkt[32];
    build_gatt_char_query_result_pkt(chr_pkt, con_handle, 0x0020, 0x0021, 0x0021, 0x10, k_triton_input_7a_uuid);
    uni_hid_parser_steam_triton_handle_gatt_event(HCI_EVENT_PACKET, 0, chr_pkt, sizeof(chr_pkt));
    build_gatt_char_query_result_pkt(chr_pkt, con_handle, 0x0021, 0x0022, 0x0023, 0x10, k_triton_input_7c_uuid);
    uni_hid_parser_steam_triton_handle_gatt_event(HCI_EVENT_PACKET, 0, chr_pkt, sizeof(chr_pkt));
    build_gatt_char_query_result_pkt(chr_pkt, con_handle, 0x0024, 0x0025, 0x0026, 0x0a, k_triton_report_34_uuid);
    uni_hid_parser_steam_triton_handle_gatt_event(HCI_EVENT_PACKET, 0, chr_pkt, sizeof(chr_pkt));
    build_gatt_char_query_result_pkt(chr_pkt, con_handle, 0x0027, 0x0028, 0x0029, 0x04, k_triton_rumble_b5_uuid);
    uni_hid_parser_steam_triton_handle_gatt_event(HCI_EVENT_PACKET, 0, chr_pkt, sizeof(chr_pkt));
    uni_hid_parser_steam_triton_handle_gatt_event(HCI_EVENT_PACKET, 0, qc_pkt, sizeof(qc_pkt));
    d->report_parser.device_extra_info(d, extra, sizeof(extra));
    EXPECT_NE(NULL, strstr(extra, "state=enable_notify"));

    // 3. TRITON_GATT_ENABLE_NOTIFY -> sends Enter Valve Mode on report handle 0x0025,
    //    transitions to TRITON_GATT_READY & UNI_BT_CONN_STATE_DEVICE_READY.
    int prev_ready = g_ready_count;
    uni_hid_parser_steam_triton_handle_gatt_event(HCI_EVENT_PACKET, 0, qc_pkt, sizeof(qc_pkt));
    EXPECT_EQ(prev_ready + 1, g_ready_count);
    EXPECT_EQ(UNI_BT_CONN_STATE_DEVICE_READY, uni_bt_conn_get_state(&d->conn));
    d->report_parser.device_extra_info(d, extra, sizeof(extra));
    EXPECT_NE(NULL, strstr(extra, "state=ready"));
    EXPECT_NE(NULL, strstr(extra, "stream=0x47"));
    EXPECT_NE(NULL, strstr(extra, "notify=0x0022"));
    EXPECT_NE(NULL, strstr(extra, "report=0x0025"));
    EXPECT_NE(NULL, strstr(extra, "rumble=0x0028"));

    // 4a. Inject a 46-byte report 0x47 GATT notification (prefixed with 0x47) on input handle 0x0022 -> routes to
    // parser.
    uint8_t triton_report[46];
    memset(triton_report, 0, sizeof(triton_report));
    triton_report[0] = 0x47;
    triton_report[1] = 1;                                    // sequence number
    little_endian_store_32(triton_report, 2, TRITON_BTN_A);  // TRITON_BTN_A -> BUTTON_A
    uint8_t notify_pkt[128];
    uint16_t notify_len =
        build_gatt_notification_pkt(notify_pkt, con_handle, 0x0022, triton_report, sizeof(triton_report));
    int prev_data = g_controller_data_count;
    uni_hid_parser_steam_triton_handle_gatt_event(HCI_EVENT_PACKET, 0, notify_pkt, notify_len);
    EXPECT_EQ(prev_data + 1, g_controller_data_count);
    EXPECT_EQ(BUTTON_A, d->controller.gamepad.buttons);

    // 4b. Inject a 45-byte RAW notification (without leading report ID) on input handle 0x0022 ->
    //     verifies stream_report_id (0x47) is automatically prepended before parsing.
    uint8_t triton_raw_body[45];
    memset(triton_raw_body, 0, sizeof(triton_raw_body));
    triton_raw_body[0] = 2;                                    // sequence number
    little_endian_store_32(triton_raw_body, 1, TRITON_BTN_B);  // TRITON_BTN_B -> BUTTON_B
    notify_len = build_gatt_notification_pkt(notify_pkt, con_handle, 0x0022, triton_raw_body, sizeof(triton_raw_body));
    prev_data = g_controller_data_count;
    uni_hid_parser_steam_triton_handle_gatt_event(HCI_EVENT_PACKET, 0, notify_pkt, notify_len);
    EXPECT_EQ(prev_data + 1, g_controller_data_count);
    EXPECT_EQ(BUTTON_B, d->controller.gamepad.buttons);

    // 5. Exercise rumble timer firing, immediate zero-magnitude stop, and disconnect cleanup.
    d->report_parser.play_dual_rumble(d, 0, 200, 128, 255);
    ASSERT_NE(NULL, btstack_run_loop_base_timers);
    btstack_timer_source_t* tri_rumble_ts = (btstack_timer_source_t*)btstack_run_loop_base_timers;
    tri_rumble_ts->process(tri_rumble_ts);  // Fires rumble_timer_cb
    EXPECT_EQ(NULL, btstack_run_loop_base_timers);

    d->report_parser.play_dual_rumble(d, 0, 200, 128, 255);
    ASSERT_NE(NULL, btstack_run_loop_base_timers);
    d->report_parser.play_dual_rumble(d, 0, 0, 0, 0);  // Immediate stop removes timer
    EXPECT_EQ(NULL, btstack_run_loop_base_timers);

    d->report_parser.play_dual_rumble(d, 0, 200, 128, 255);
    ASSERT_NE(NULL, btstack_run_loop_base_timers);
    uni_hid_device_disconnect(d);
    d->report_parser.device_extra_info(d, extra, sizeof(extra));
    EXPECT_NE(NULL, strstr(extra, "state=disconnected"));
    EXPECT_EQ(NULL, btstack_run_loop_base_timers);

    prev_data = g_controller_data_count;
    uni_hid_parser_steam_triton_handle_gatt_event(HCI_EVENT_PACKET, 0, notify_pkt, notify_len);
    EXPECT_EQ(prev_data, g_controller_data_count);

    uni_hid_device_delete(d);
    uni_hid_parser_steam_triton_handle_gatt_event(HCI_EVENT_PACKET, 0, notify_pkt, notify_len);
    EXPECT_EQ(prev_data, g_controller_data_count);

    // 6. Connection timeout watchdog firing (conn_timeout_cb) when stalled in TRITON_GATT_FIND_SERVICE.
    bd_addr_t tri_timeout_addr = {0xD4, 0x35, 0x1D, 0x60, 0x01, 0x02};
    uni_hid_device_t* d2 = uni_hid_device_create(tri_timeout_addr);
    ASSERT_NE(NULL, d2);
    uni_bt_conn_set_protocol(&d2->conn, UNI_BT_CONN_PROTOCOL_BLE);
    uni_hid_device_set_connection_handle(d2, 0x0061);
    uni_hid_device_set_vendor_id(d2, UNI_TRITON_VALVE_VID);
    uni_hid_device_set_product_id(d2, UNI_TRITON_PID_BLE);
    uni_hid_device_guess_controller_type_from_pid_vid(d2);
    uni_hid_device_connect(d2);
    uni_hid_device_set_ready(d2);
    ASSERT_NE(NULL, btstack_run_loop_base_timers);
    btstack_timer_source_t* tri_conn_ts = (btstack_timer_source_t*)btstack_run_loop_base_timers;
    tri_conn_ts->process(tri_conn_ts);
    d2->report_parser.device_extra_info(d2, extra, sizeof(extra));
    EXPECT_NE(NULL, strstr(extra, "state=disconnected"));
    EXPECT_EQ(NULL, btstack_run_loop_base_timers);
    uni_hid_device_delete(d2);
}

// ============================================================================
// 21. TEST(bt_service_custom_name_adv_scan_rsp_and_ac0d_gatt)
// ============================================================================

TEST(bt_service_custom_name_adv_scan_rsp_and_ac0d_gatt) {
    reset_test_fixture();

    // 0. Pre-Init / Disabled Name Change (Test Plan 1.2.B.1):
    // While service_initialized == false, uni_bt_service_set_name("Bluepad32 Posix") updates
    // uni_bt_service_get_name() and UNI_PROPERTY_IDX_BLE_SERVICE_NAME, and enabling the service
    // afterwards registers the updated adv_data and scan_rsp_data with GAP.
    uni_bt_service_set_enabled(false);
    EXPECT_FALSE(uni_bt_service_is_enabled());
    uni_bt_service_set_name("Bluepad32 Posix");
    EXPECT_EQ(0, strcmp(uni_bt_service_get_name(), "Bluepad32 Posix"));
    uni_property_value_t pre_prop = uni_property_get(UNI_PROPERTY_IDX_BLE_SERVICE_NAME);
    ASSERT_NE(NULL, pre_prop.str);
    EXPECT_EQ(0, strcmp(pre_prop.str, "Bluepad32 Posix"));

    uni_bt_service_set_enabled(true);
    EXPECT_TRUE(uni_bt_service_is_enabled());
    ASSERT_NE(NULL, hci_get_stack());
    ASSERT_NE(NULL, hci_get_stack()->le_advertisements_data);
    ASSERT_NE(NULL, hci_get_stack()->le_scan_response_data);
    EXPECT_EQ(31, hci_get_stack()->le_advertisements_data_len);
    EXPECT_EQ(0x09, hci_get_stack()->le_advertisements_data[21]);
    EXPECT_EQ(BLUETOOTH_DATA_TYPE_SHORTENED_LOCAL_NAME, hci_get_stack()->le_advertisements_data[22]);
    EXPECT_EQ(0, memcmp(&hci_get_stack()->le_advertisements_data[23], "Bluepad3", 8));
    EXPECT_EQ(17, hci_get_stack()->le_scan_response_data_len);
    EXPECT_EQ(0x10, hci_get_stack()->le_scan_response_data[0]);
    EXPECT_EQ(BLUETOOTH_DATA_TYPE_COMPLETE_LOCAL_NAME, hci_get_stack()->le_scan_response_data[1]);
    EXPECT_EQ(0, memcmp(&hci_get_stack()->le_scan_response_data[2], "Bluepad32 Posix", 15));

    // 1. Default Name & Dual-PDU Split:
    uni_bt_service_set_name("Bluepad32");
    EXPECT_EQ(0, strcmp(uni_bt_service_get_name(), "Bluepad32"));

    // Verify adv_data (31 bytes for "Bluepad32"):
    //   [0..2]   Flags (3B): 0x02, 0x01, 0x06
    //   [3..20]  128-bit Service UUID 4627C4A4-AC00-46B9-B688-AFC5C1BF7F63 (18B)
    //   [21..30] Shortened Local Name (10B, type 0x08): "Bluepad3" (first 8 bytes)
    static const uint8_t k_expected_adv_data[31] = {
        0x02, 0x01, 0x06, 0x11, 0x07, 0x63, 0x7f, 0xbf, 0xc1, 0xc5, 0xaf, 0x88, 0xb6, 0xb9, 0x46, 0x00,
        0xac, 0xa4, 0xc4, 0x27, 0x46, 0x09, 0x08, 'B',  'l',  'u',  'e',  'p',  'a',  'd',  '3',
    };
    EXPECT_EQ((int)sizeof(k_expected_adv_data), hci_get_stack()->le_advertisements_data_len);
    EXPECT_EQ(0, memcmp(hci_get_stack()->le_advertisements_data, k_expected_adv_data, sizeof(k_expected_adv_data)));

    // Verify scan_rsp_data (11 bytes for "Bluepad32"): [0x0a, 0x09, 'B', 'l', 'u', 'e', 'p', 'a', 'd', '3', '2'].
    static const uint8_t k_expected_scan_rsp_default[11] = {
        0x0a, 0x09, 'B', 'l', 'u', 'e', 'p', 'a', 'd', '3', '2',
    };
    EXPECT_EQ((int)sizeof(k_expected_scan_rsp_default), hci_get_stack()->le_scan_response_data_len);
    EXPECT_EQ(0, memcmp(hci_get_stack()->le_scan_response_data, k_expected_scan_rsp_default,
                        sizeof(k_expected_scan_rsp_default)));

    // 1b. Short Name <= 8 Bytes ("RC-Car", 6B) & Exact 8-Byte Boundary ("12345678", 8B) (Test Plan 1.2.B.2 & B.3):
    uni_bt_service_set_name("RC-Car");
    EXPECT_EQ(29, hci_get_stack()->le_advertisements_data_len);
    EXPECT_EQ(7, hci_get_stack()->le_advertisements_data[21]);
    EXPECT_EQ(BLUETOOTH_DATA_TYPE_COMPLETE_LOCAL_NAME, hci_get_stack()->le_advertisements_data[22]);
    EXPECT_EQ(0, memcmp(&hci_get_stack()->le_advertisements_data[23], "RC-Car", 6));
    EXPECT_EQ(8, hci_get_stack()->le_scan_response_data_len);
    EXPECT_EQ(7, hci_get_stack()->le_scan_response_data[0]);
    EXPECT_EQ(BLUETOOTH_DATA_TYPE_COMPLETE_LOCAL_NAME, hci_get_stack()->le_scan_response_data[1]);
    EXPECT_EQ(0, memcmp(&hci_get_stack()->le_scan_response_data[2], "RC-Car", 6));

    uni_bt_service_set_name("12345678");
    EXPECT_EQ(31, hci_get_stack()->le_advertisements_data_len);
    EXPECT_EQ(9, hci_get_stack()->le_advertisements_data[21]);
    EXPECT_EQ(BLUETOOTH_DATA_TYPE_COMPLETE_LOCAL_NAME, hci_get_stack()->le_advertisements_data[22]);
    EXPECT_EQ(0, memcmp(&hci_get_stack()->le_advertisements_data[23], "12345678", 8));
    EXPECT_EQ(10, hci_get_stack()->le_scan_response_data_len);

    // 1c. Multi-Word Long Names ("Bluepad32 rc car", 16B & "Bluepad32 on esp32", 18B) (Test Plan 1.2.B.4):
    uni_bt_service_set_name("Bluepad32 rc car");
    EXPECT_EQ(31, hci_get_stack()->le_advertisements_data_len);
    EXPECT_EQ(9, hci_get_stack()->le_advertisements_data[21]);
    EXPECT_EQ(BLUETOOTH_DATA_TYPE_SHORTENED_LOCAL_NAME, hci_get_stack()->le_advertisements_data[22]);
    EXPECT_EQ(0, memcmp(&hci_get_stack()->le_advertisements_data[23], "Bluepad3", 8));
    EXPECT_EQ(18, hci_get_stack()->le_scan_response_data_len);
    EXPECT_EQ(17, hci_get_stack()->le_scan_response_data[0]);
    EXPECT_EQ(BLUETOOTH_DATA_TYPE_COMPLETE_LOCAL_NAME, hci_get_stack()->le_scan_response_data[1]);
    EXPECT_EQ(0, memcmp(&hci_get_stack()->le_scan_response_data[2], "Bluepad32 rc car", 16));

    uni_bt_service_set_name("Bluepad32 on esp32");
    EXPECT_EQ(31, hci_get_stack()->le_advertisements_data_len);
    EXPECT_EQ(20, hci_get_stack()->le_scan_response_data_len);
    EXPECT_EQ(19, hci_get_stack()->le_scan_response_data[0]);
    EXPECT_EQ(BLUETOOTH_DATA_TYPE_COMPLETE_LOCAL_NAME, hci_get_stack()->le_scan_response_data[1]);
    EXPECT_EQ(0, memcmp(&hci_get_stack()->le_scan_response_data[2], "Bluepad32 on esp32", 18));

    // Reset back to "Bluepad32" for GATT read/write checks below.
    uni_bt_service_set_name("Bluepad32");

    // 2. GAP Device Name (0x2A00, handle 0x0003), GATT Service Changed (0x2A05, handle 0x0006, CCCD 0x0007),
    //    and AC0D (handle 0x0025) Read:
    EXPECT_EQ(0x0003, ATT_CHARACTERISTIC_GAP_DEVICE_NAME_01_VALUE_HANDLE);
    EXPECT_EQ(0x0006, ATT_CHARACTERISTIC_GATT_SERVICE_CHANGED_01_VALUE_HANDLE);
    EXPECT_EQ(0x0007, ATT_CHARACTERISTIC_GATT_SERVICE_CHANGED_01_CLIENT_CONFIGURATION_HANDLE);
    EXPECT_EQ(0x0025, ATT_CHARACTERISTIC_4627C4A4_AC0D_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE);

    att_connection_t att_conn;
    memset(&att_conn, 0, sizeof(att_conn));
    att_conn.con_handle = 0x0040;
    att_conn.mtu = 256;
    att_conn.max_mtu = 256;

    uint8_t rsp_buf[256];
    uint8_t req_read_gap_name[3] = {
        ATT_READ_REQUEST,
        (uint8_t)(ATT_CHARACTERISTIC_GAP_DEVICE_NAME_01_VALUE_HANDLE & 0xff),
        (uint8_t)(ATT_CHARACTERISTIC_GAP_DEVICE_NAME_01_VALUE_HANDLE >> 8),
    };
    memset(rsp_buf, 0, sizeof(rsp_buf));
    uint16_t rsp_len = att_handle_request(&att_conn, req_read_gap_name, sizeof(req_read_gap_name), rsp_buf);
    ASSERT_EQ(1 + 9, rsp_len);
    EXPECT_EQ(ATT_READ_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(0, memcmp(&rsp_buf[1], "Bluepad32", 9));

    uint8_t req_read_ac0d[3] = {
        ATT_READ_REQUEST,
        (uint8_t)(ATT_CHARACTERISTIC_4627C4A4_AC0D_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE & 0xff),
        (uint8_t)(ATT_CHARACTERISTIC_4627C4A4_AC0D_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE >> 8),
    };
    memset(rsp_buf, 0, sizeof(rsp_buf));
    rsp_len = att_handle_request(&att_conn, req_read_ac0d, sizeof(req_read_ac0d), rsp_buf);
    ASSERT_EQ(1 + 9, rsp_len);
    EXPECT_EQ(ATT_READ_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(0, memcmp(&rsp_buf[1], "Bluepad32", 9));

    // 3. AC0D Write Updates Name, Property, and Scan Response Live:
    const char* k_custom_name = "RetroCabinet-1";
    const size_t k_custom_len = strlen(k_custom_name);  // 14 bytes
    uint8_t req_write_ac0d[3 + 14];
    req_write_ac0d[0] = ATT_WRITE_REQUEST;
    little_endian_store_16(req_write_ac0d, 1, ATT_CHARACTERISTIC_4627C4A4_AC0D_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE);
    memcpy(&req_write_ac0d[3], k_custom_name, k_custom_len);

    memset(rsp_buf, 0, sizeof(rsp_buf));
    rsp_len = att_handle_request(&att_conn, req_write_ac0d, sizeof(req_write_ac0d), rsp_buf);
    ASSERT_EQ(1, rsp_len);
    EXPECT_EQ(ATT_WRITE_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(0, strcmp(uni_bt_service_get_name(), "RetroCabinet-1"));

    uni_property_value_t prop_name = uni_property_get(UNI_PROPERTY_IDX_BLE_SERVICE_NAME);
    ASSERT_NE(NULL, prop_name.str);
    EXPECT_EQ(0, strcmp(prop_name.str, "RetroCabinet-1"));

    // Both GAP_DEVICE_NAME (0x0003) and AC0D (0x0022) must return "RetroCabinet-1".
    memset(rsp_buf, 0, sizeof(rsp_buf));
    rsp_len = att_handle_request(&att_conn, req_read_gap_name, sizeof(req_read_gap_name), rsp_buf);
    ASSERT_EQ(1 + 14, rsp_len);
    EXPECT_EQ(ATT_READ_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(0, memcmp(&rsp_buf[1], "RetroCabinet-1", 14));

    memset(rsp_buf, 0, sizeof(rsp_buf));
    rsp_len = att_handle_request(&att_conn, req_read_ac0d, sizeof(req_read_ac0d), rsp_buf);
    ASSERT_EQ(1 + 14, rsp_len);
    EXPECT_EQ(ATT_READ_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(0, memcmp(&rsp_buf[1], "RetroCabinet-1", 14));

    // Verify scan_rsp_data updated to length 16 ([0x0f, 0x09, 'R', 'e', 't', ...]).
    EXPECT_EQ(16, hci_get_stack()->le_scan_response_data_len);
    EXPECT_EQ(0x0f, hci_get_stack()->le_scan_response_data[0]);
    EXPECT_EQ(BLUETOOTH_DATA_TYPE_COMPLETE_LOCAL_NAME, hci_get_stack()->le_scan_response_data[1]);
    EXPECT_EQ(0, memcmp(&hci_get_stack()->le_scan_response_data[2], "RetroCabinet-1", 14));

    // 4. AC0D Write Validation Errors:
    // 4a. Empty 0-byte write to AC0D -> ATT_ERROR_INVALID_ATTRIBUTE_VALUE_LENGTH (0x0d).
    uint8_t req_empty_ac0d[3] = {
        ATT_WRITE_REQUEST,
        (uint8_t)(ATT_CHARACTERISTIC_4627C4A4_AC0D_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE & 0xff),
        (uint8_t)(ATT_CHARACTERISTIC_4627C4A4_AC0D_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE >> 8),
    };
    rsp_len = att_handle_request(&att_conn, req_empty_ac0d, sizeof(req_empty_ac0d), rsp_buf);
    ASSERT_EQ(5, rsp_len);
    EXPECT_EQ(ATT_ERROR_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(ATT_ERROR_INVALID_ATTRIBUTE_VALUE_LENGTH, rsp_buf[4]);

    // 4b. 30-byte (> 29 max) write to AC0D -> ATT_ERROR_INVALID_ATTRIBUTE_VALUE_LENGTH (0x0d).
    uint8_t req_30b_ac0d[3 + 30];
    req_30b_ac0d[0] = ATT_WRITE_REQUEST;
    little_endian_store_16(req_30b_ac0d, 1, ATT_CHARACTERISTIC_4627C4A4_AC0D_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE);
    memset(&req_30b_ac0d[3], 'A', 30);
    rsp_len = att_handle_request(&att_conn, req_30b_ac0d, sizeof(req_30b_ac0d), rsp_buf);
    ASSERT_EQ(5, rsp_len);
    EXPECT_EQ(ATT_ERROR_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(ATT_ERROR_INVALID_ATTRIBUTE_VALUE_LENGTH, rsp_buf[4]);
    EXPECT_EQ(0, strcmp(uni_bt_service_get_name(), "RetroCabinet-1"));

    // 4c. Non-zero offset prepared write (ATT_PREPARE_WRITE_REQUEST with offset = 1) ->
    //     ATT_ERROR_REQUEST_NOT_SUPPORTED (0x06).
    uint8_t req_prep_ac0d[5 + 4];
    req_prep_ac0d[0] = ATT_PREPARE_WRITE_REQUEST;
    little_endian_store_16(req_prep_ac0d, 1, ATT_CHARACTERISTIC_4627C4A4_AC0D_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE);
    little_endian_store_16(req_prep_ac0d, 3, 1);  // offset = 1
    memcpy(&req_prep_ac0d[5], "Test", 4);
    rsp_len = att_handle_request(&att_conn, req_prep_ac0d, sizeof(req_prep_ac0d), rsp_buf);
    ASSERT_EQ(5, rsp_len);
    EXPECT_EQ(ATT_ERROR_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(ATT_ERROR_REQUEST_NOT_SUPPORTED, rsp_buf[4]);

    // 4d. Exact 29-byte write ("12345678901234567890123456789") to AC0D -> succeeds, scan_rsp_data length == 31.
    const char* k_name_29 = "12345678901234567890123456789";
    uint8_t req_29b_ac0d[3 + 29];
    req_29b_ac0d[0] = ATT_WRITE_REQUEST;
    little_endian_store_16(req_29b_ac0d, 1, ATT_CHARACTERISTIC_4627C4A4_AC0D_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE);
    memcpy(&req_29b_ac0d[3], k_name_29, 29);
    rsp_len = att_handle_request(&att_conn, req_29b_ac0d, sizeof(req_29b_ac0d), rsp_buf);
    ASSERT_EQ(1, rsp_len);
    EXPECT_EQ(ATT_WRITE_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(0, strcmp(uni_bt_service_get_name(), k_name_29));
    EXPECT_EQ(31, hci_get_stack()->le_scan_response_data_len);
    EXPECT_EQ(0x1e, hci_get_stack()->le_scan_response_data[0]);
    EXPECT_EQ(BLUETOOTH_DATA_TYPE_COMPLETE_LOCAL_NAME, hci_get_stack()->le_scan_response_data[1]);
    EXPECT_EQ(0, memcmp(&hci_get_stack()->le_scan_response_data[2], k_name_29, 29));

    // 5. uni_bt_service_set_name Clamping & Reset:
    uni_bt_service_set_name("ThisNameIsDefinitelyLongerThan29Bytes!");
    EXPECT_EQ(29, (int)strlen(uni_bt_service_get_name()));
    EXPECT_EQ(0, memcmp(uni_bt_service_get_name(), "ThisNameIsDefinitelyLongerTha", 29));
    EXPECT_EQ(31, hci_get_stack()->le_scan_response_data_len);

    uni_bt_service_set_name("");
    EXPECT_EQ(0, strcmp(uni_bt_service_get_name(), "Bluepad32"));
    uni_bt_service_set_name("TempName");
    EXPECT_EQ(0, strcmp(uni_bt_service_get_name(), "TempName"));
    uni_bt_service_set_name(NULL);
    EXPECT_EQ(0, strcmp(uni_bt_service_get_name(), "Bluepad32"));

    uni_bt_service_set_enabled(false);
}

// ============================================================================
// 22. TEST(bt_service_password_auth_gate_ac0e_and_session_lifecycle)
// ============================================================================

static uint16_t send_att_read_req(att_connection_t* att_conn, uint16_t handle, uint8_t* rsp_buf) {
    uint8_t req[3] = {ATT_READ_REQUEST, (uint8_t)(handle & 0xff), (uint8_t)(handle >> 8)};
    memset(rsp_buf, 0, 256);
    return att_handle_request(att_conn, req, sizeof(req), rsp_buf);
}

static uint16_t send_att_write_req(att_connection_t* att_conn,
                                   uint16_t handle,
                                   const void* payload,
                                   uint16_t payload_len,
                                   uint8_t* rsp_buf) {
    uint8_t req[64];
    req[0] = ATT_WRITE_REQUEST;
    little_endian_store_16(req, 1, handle);
    if (payload_len > 0 && payload != NULL) {
        memcpy(&req[3], payload, payload_len);
    }
    memset(rsp_buf, 0, 256);
    return att_handle_request(att_conn, req, (uint16_t)(3 + payload_len), rsp_buf);
}

TEST(bt_service_password_auth_gate_ac0e_and_session_lifecycle) {
    reset_test_fixture();

    uni_bt_service_set_enabled(false);
    uni_bt_service_set_enabled(true);
    EXPECT_EQ(0x0027, ATT_CHARACTERISTIC_4627C4A4_AC0E_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE);

    att_connection_t att_conn;
    memset(&att_conn, 0, sizeof(att_conn));
    att_conn.con_handle = 0x0040;
    att_conn.mtu = 256;
    att_conn.max_mtu = 256;
    uint8_t rsp_buf[256];

    // 1. Open Mode — No Password Configured:
    uni_bt_service_set_password(NULL);
    EXPECT_FALSE(uni_bt_service_is_password_required());

    uint16_t rsp_len =
        send_att_read_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0E_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE, rsp_buf);
    ASSERT_EQ(2, rsp_len);
    EXPECT_EQ(ATT_READ_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(UNI_BT_SERVICE_AUTH_STATE_OPEN, rsp_buf[1]);

    // Reading protected characteristic AC02 (0x000b) succeeds in Open Mode.
    rsp_len =
        send_att_read_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC02_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE, rsp_buf);
    ASSERT_EQ(2, rsp_len);
    EXPECT_EQ(ATT_READ_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(CONFIG_BLUEPAD32_MAX_DEVICES, rsp_buf[1]);

    // Writing AC0E with "anything" in Open Mode succeeds and subsequent read of AC0E still returns 0x00 (OPEN).
    rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0E_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                 "anything", 8, rsp_buf);
    ASSERT_EQ(1, rsp_len);
    EXPECT_EQ(ATT_WRITE_RESPONSE, rsp_buf[0]);

    rsp_len =
        send_att_read_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0E_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE, rsp_buf);
    ASSERT_EQ(2, rsp_len);
    EXPECT_EQ(ATT_READ_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(UNI_BT_SERVICE_AUTH_STATE_OPEN, rsp_buf[1]);

    // 2. Password Mode — Unauthenticated Rejection Across All Protected Handles:
    uni_bt_service_set_password("opensesame");
    EXPECT_TRUE(uni_bt_service_is_password_required());
    EXPECT_EQ(0, strcmp(uni_bt_service_get_password(), "opensesame"));

    // Publicly readable handles remain accessible while unauthenticated:
    // - GAP_DEVICE_NAME (0x0003)
    rsp_len = send_att_read_req(&att_conn, ATT_CHARACTERISTIC_GAP_DEVICE_NAME_01_VALUE_HANDLE, rsp_buf);
    ASSERT_EQ(1 + 9, rsp_len);
    EXPECT_EQ(ATT_READ_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(0, memcmp(&rsp_buf[1], "Bluepad32", 9));

    // - AC01 (0x0009, Version)
    rsp_len =
        send_att_read_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC01_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE, rsp_buf);
    ASSERT_TRUE(rsp_len > 1);
    EXPECT_EQ(ATT_READ_RESPONSE, rsp_buf[0]);

    // - AC0D (0x0022, Service Name)
    rsp_len =
        send_att_read_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0D_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE, rsp_buf);
    ASSERT_EQ(1 + 9, rsp_len);
    EXPECT_EQ(ATT_READ_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(0, memcmp(&rsp_buf[1], "Bluepad32", 9));

    // - AC0E (0x0024, Auth Status) -> returns 0x01 (UNI_BT_SERVICE_AUTH_STATE_REQUIRED)
    rsp_len =
        send_att_read_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0E_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE, rsp_buf);
    ASSERT_EQ(2, rsp_len);
    EXPECT_EQ(ATT_READ_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(UNI_BT_SERVICE_AUTH_STATE_REQUIRED, rsp_buf[1]);

    // Every protected read handle (AC02..AC09, AC0F, AC10) must return ATT_ERROR_INSUFFICIENT_AUTHENTICATION (0x05):
    static const uint16_t k_protected_read_handles[] = {
        ATT_CHARACTERISTIC_4627C4A4_AC02_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,  // 0x000b
        ATT_CHARACTERISTIC_4627C4A4_AC03_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,  // 0x000d
        ATT_CHARACTERISTIC_4627C4A4_AC04_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,  // 0x000f
        ATT_CHARACTERISTIC_4627C4A4_AC05_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,  // 0x0011
        ATT_CHARACTERISTIC_4627C4A4_AC06_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,  // 0x0014
        ATT_CHARACTERISTIC_4627C4A4_AC07_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,  // 0x0016
        ATT_CHARACTERISTIC_4627C4A4_AC08_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,  // 0x0018
        ATT_CHARACTERISTIC_4627C4A4_AC09_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,  // 0x001a
        ATT_CHARACTERISTIC_4627C4A4_AC0F_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,  // 0x0026 (FW-GATT-01)
        ATT_CHARACTERISTIC_4627C4A4_AC10_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,  // 0x0028
    };
    for (size_t i = 0; i < ARRAY_SIZE(k_protected_read_handles); i++) {
        rsp_len = send_att_read_req(&att_conn, k_protected_read_handles[i], rsp_buf);
        ASSERT_EQ(5, rsp_len);
        EXPECT_EQ(ATT_ERROR_RESPONSE, rsp_buf[0]);
        EXPECT_EQ(ATT_READ_REQUEST, rsp_buf[1]);
        EXPECT_EQ(k_protected_read_handles[i], little_endian_read_16(rsp_buf, 2));
        EXPECT_EQ(ATT_ERROR_INSUFFICIENT_AUTHENTICATION, rsp_buf[4]);
    }

    // Every protected write handle (AC03..AC0D, AC0F, AC10 + AC05 CCCD) must return
    // ATT_ERROR_INSUFFICIENT_AUTHENTICATION (0x05) and produce zero side effects:
    uni_bt_stop_scanning_unsafe();
    EXPECT_FALSE(uni_bt_is_scanning());
    const uint8_t one_byte = 0x01;
    const uint8_t cccd_on[2] = {0x01, 0x00};
    const uint8_t mac_6b[6] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
    static const uint16_t k_protected_1b_write_handles[] = {
        ATT_CHARACTERISTIC_4627C4A4_AC03_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,  // 0x000d
        ATT_CHARACTERISTIC_4627C4A4_AC04_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,  // 0x000f
        ATT_CHARACTERISTIC_4627C4A4_AC06_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,  // 0x0014
        ATT_CHARACTERISTIC_4627C4A4_AC07_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,  // 0x0016
        ATT_CHARACTERISTIC_4627C4A4_AC09_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,  // 0x001a
        ATT_CHARACTERISTIC_4627C4A4_AC0A_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,  // 0x001c
        ATT_CHARACTERISTIC_4627C4A4_AC0B_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,  // 0x001e
        ATT_CHARACTERISTIC_4627C4A4_AC0C_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,  // 0x0020
        ATT_CHARACTERISTIC_4627C4A4_AC10_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,  // 0x0028
    };
    for (size_t i = 0; i < ARRAY_SIZE(k_protected_1b_write_handles); i++) {
        rsp_len = send_att_write_req(&att_conn, k_protected_1b_write_handles[i], &one_byte, 1, rsp_buf);
        ASSERT_EQ(5, rsp_len);
        EXPECT_EQ(ATT_ERROR_RESPONSE, rsp_buf[0]);
        EXPECT_EQ(ATT_WRITE_REQUEST, rsp_buf[1]);
        EXPECT_EQ(k_protected_1b_write_handles[i], little_endian_read_16(rsp_buf, 2));
        EXPECT_EQ(ATT_ERROR_INSUFFICIENT_AUTHENTICATION, rsp_buf[4]);
    }
    // AC05 CCCD (0x0012)
    rsp_len = send_att_write_req(&att_conn,
                                 ATT_CHARACTERISTIC_4627C4A4_AC05_46B9_B688_AFC5C1BF7F63_01_CLIENT_CONFIGURATION_HANDLE,
                                 cccd_on, 2, rsp_buf);
    ASSERT_EQ(5, rsp_len);
    EXPECT_EQ(ATT_ERROR_INSUFFICIENT_AUTHENTICATION, rsp_buf[4]);
    // AC08 (0x0018)
    rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC08_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                 mac_6b, 6, rsp_buf);
    ASSERT_EQ(5, rsp_len);
    EXPECT_EQ(ATT_ERROR_INSUFFICIENT_AUTHENTICATION, rsp_buf[4]);
    // AC0D (0x0022)
    rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0D_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                 "HackedName", 10, rsp_buf);
    ASSERT_EQ(5, rsp_len);
    EXPECT_EQ(ATT_ERROR_INSUFFICIENT_AUTHENTICATION, rsp_buf[4]);

    // FW-GATT-02: Unauthenticated 28-byte write to AC0F (0x0026) and 29-byte write to AC06 (0x0014) -> 0x05
    uni_gamepad_mappings_t unauth_map = GAMEPAD_DEFAULT_MAPPINGS;
    unauth_map.button_a = UNI_GAMEPAD_MAPPINGS_BUTTON_B;
    rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0F_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                 &unauth_map, sizeof(unauth_map), rsp_buf);
    ASSERT_EQ(5, rsp_len);
    EXPECT_EQ(ATT_ERROR_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(ATT_WRITE_REQUEST, rsp_buf[1]);
    EXPECT_EQ(ATT_CHARACTERISTIC_4627C4A4_AC0F_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
              little_endian_read_16(rsp_buf, 2));
    EXPECT_EQ(ATT_ERROR_INSUFFICIENT_AUTHENTICATION, rsp_buf[4]);

    uint8_t unauth_ac06_29b[1 + sizeof(uni_gamepad_mappings_t)];
    unauth_ac06_29b[0] = UNI_GAMEPAD_MAPPINGS_TYPE_CUSTOM;
    memcpy(&unauth_ac06_29b[1], &unauth_map, sizeof(unauth_map));
    rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC06_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                 unauth_ac06_29b, sizeof(unauth_ac06_29b), rsp_buf);
    ASSERT_EQ(5, rsp_len);
    EXPECT_EQ(ATT_ERROR_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(ATT_WRITE_REQUEST, rsp_buf[1]);
    EXPECT_EQ(ATT_CHARACTERISTIC_4627C4A4_AC06_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
              little_endian_read_16(rsp_buf, 2));
    EXPECT_EQ(ATT_ERROR_INSUFFICIENT_AUTHENTICATION, rsp_buf[4]);

    // Verify zero side effects occurred on scanning, allowlist, service name, gamepad mappings, or allowed HID types.
    EXPECT_FALSE(uni_bt_is_scanning());
    EXPECT_FALSE(uni_bt_allowlist_is_enabled());
    EXPECT_EQ(0, strcmp(uni_bt_service_get_name(), "Bluepad32"));
    EXPECT_EQ(UNI_GAMEPAD_MAPPINGS_TYPE_XBOX, uni_gamepad_get_mappings_type());
    uni_gamepad_mappings_t check_map = {0};
    uni_gamepad_get_mappings(&check_map);
    EXPECT_EQ(0, memcmp(&check_map, &GAMEPAD_DEFAULT_MAPPINGS, sizeof(check_map)));
    EXPECT_EQ(UNI_HID_DEVICE_TYPE_ALL, uni_hid_device_get_allowed_types());

    // 3. Wrong Password & Length/Offset Validation on AC0E:
    // - Wrong password of identical length (10 bytes: "wrongpass!") -> ATT_ERROR_INSUFFICIENT_AUTHENTICATION (0x05)
    rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0E_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                 "wrongpass!", 10, rsp_buf);
    ASSERT_EQ(5, rsp_len);
    EXPECT_EQ(ATT_ERROR_INSUFFICIENT_AUTHENTICATION, rsp_buf[4]);

    // - Prefix "opensesam" (length 9) and superstring "opensesame!" (length 11) -> 0x05
    rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0E_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                 "opensesam", 9, rsp_buf);
    ASSERT_EQ(5, rsp_len);
    EXPECT_EQ(ATT_ERROR_INSUFFICIENT_AUTHENTICATION, rsp_buf[4]);

    rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0E_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                 "opensesame!", 11, rsp_buf);
    ASSERT_EQ(5, rsp_len);
    EXPECT_EQ(ATT_ERROR_INSUFFICIENT_AUTHENTICATION, rsp_buf[4]);

    // - Empty 0-byte payload or 32-byte (> UNI_BT_SERVICE_PASSWORD_MAX_LEN == 31) payload ->
    //   ATT_ERROR_INVALID_ATTRIBUTE_VALUE_LENGTH (0x0d)
    rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0E_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                 NULL, 0, rsp_buf);
    ASSERT_EQ(5, rsp_len);
    EXPECT_EQ(ATT_ERROR_INVALID_ATTRIBUTE_VALUE_LENGTH, rsp_buf[4]);

    char pass_32b[UNI_BT_SERVICE_PASSWORD_MAX_LEN + 1];
    memset(pass_32b, 'P', sizeof(pass_32b));
    rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0E_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                 pass_32b, sizeof(pass_32b), rsp_buf);
    ASSERT_EQ(5, rsp_len);
    EXPECT_EQ(ATT_ERROR_INVALID_ATTRIBUTE_VALUE_LENGTH, rsp_buf[4]);

    // - Non-zero offset prepared write on AC0E -> ATT_ERROR_REQUEST_NOT_SUPPORTED (0x06)
    uint8_t req_prep_ac0e[5 + 4];
    req_prep_ac0e[0] = ATT_PREPARE_WRITE_REQUEST;
    little_endian_store_16(req_prep_ac0e, 1, ATT_CHARACTERISTIC_4627C4A4_AC0E_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE);
    little_endian_store_16(req_prep_ac0e, 3, 1);
    memcpy(&req_prep_ac0e[5], "open", 4);
    rsp_len = att_handle_request(&att_conn, req_prep_ac0e, sizeof(req_prep_ac0e), rsp_buf);
    ASSERT_EQ(5, rsp_len);
    EXPECT_EQ(ATT_ERROR_REQUEST_NOT_SUPPORTED, rsp_buf[4]);

    // Read AC0E -> still 0x01 (REQUIRED).
    rsp_len =
        send_att_read_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0E_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE, rsp_buf);
    ASSERT_EQ(2, rsp_len);
    EXPECT_EQ(UNI_BT_SERVICE_AUTH_STATE_REQUIRED, rsp_buf[1]);

    // 4. Correct Password Unlocks Session for con_handle = 0x0040:
    rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0E_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                 "opensesame", 10, rsp_buf);
    ASSERT_EQ(1, rsp_len);
    EXPECT_EQ(ATT_WRITE_RESPONSE, rsp_buf[0]);

    rsp_len =
        send_att_read_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0E_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE, rsp_buf);
    ASSERT_EQ(2, rsp_len);
    EXPECT_EQ(UNI_BT_SERVICE_AUTH_STATE_AUTHENTICATED, rsp_buf[1]);

    // Protected reads and writes now succeed on con_handle = 0x0040:
    rsp_len =
        send_att_read_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC02_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE, rsp_buf);
    ASSERT_EQ(2, rsp_len);
    EXPECT_EQ(ATT_READ_RESPONSE, rsp_buf[0]);

    rsp_len =
        send_att_read_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC05_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE, rsp_buf);
    ASSERT_TRUE(rsp_len >= 1 + 16);
    EXPECT_EQ(ATT_READ_RESPONSE, rsp_buf[0]);

    rsp_len = send_att_write_req(&att_conn,
                                 ATT_CHARACTERISTIC_4627C4A4_AC05_46B9_B688_AFC5C1BF7F63_01_CLIENT_CONFIGURATION_HANDLE,
                                 cccd_on, 2, rsp_buf);
    ASSERT_EQ(1, rsp_len);
    EXPECT_EQ(ATT_WRITE_RESPONSE, rsp_buf[0]);

    rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC04_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                 &one_byte, 1, rsp_buf);
    ASSERT_EQ(1, rsp_len);
    EXPECT_EQ(ATT_WRITE_RESPONSE, rsp_buf[0]);
    EXPECT_TRUE(uni_bt_is_scanning());
    uni_bt_stop_scanning_unsafe();

    rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0D_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                 "UnlockedPad", 11, rsp_buf);
    ASSERT_EQ(1, rsp_len);
    EXPECT_EQ(ATT_WRITE_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(0, strcmp(uni_bt_service_get_name(), "UnlockedPad"));

    // 5. Per-Connection Isolation:
    att_connection_t att_conn_2;
    memset(&att_conn_2, 0, sizeof(att_conn_2));
    att_conn_2.con_handle = 0x0041;
    att_conn_2.mtu = 256;
    att_conn_2.max_mtu = 256;

    rsp_len = send_att_read_req(&att_conn_2, ATT_CHARACTERISTIC_4627C4A4_AC0E_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                rsp_buf);
    ASSERT_EQ(2, rsp_len);
    EXPECT_EQ(UNI_BT_SERVICE_AUTH_STATE_REQUIRED, rsp_buf[1]);

    // Meanwhile con_handle = 0x0040 remains AUTHENTICATED (0x02):
    rsp_len =
        send_att_read_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0E_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE, rsp_buf);
    ASSERT_EQ(2, rsp_len);
    EXPECT_EQ(UNI_BT_SERVICE_AUTH_STATE_AUTHENTICATED, rsp_buf[1]);

    // Protected read on unauthenticated con_handle = 0x0041 is rejected with 0x05:
    rsp_len = send_att_read_req(&att_conn_2, ATT_CHARACTERISTIC_4627C4A4_AC02_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                rsp_buf);
    ASSERT_EQ(5, rsp_len);
    EXPECT_EQ(ATT_ERROR_INSUFFICIENT_AUTHENTICATION, rsp_buf[4]);

    // 6. Disconnect & Reconnect Resets Session Authentication:
    // Establish LE peripheral connection on handle 0x0040 via HCI_SUBEVENT_LE_CONNECTION_COMPLETE
    // (which dispatches ATT_EVENT_CONNECTED to uni_att_packet_handler), authenticate, then disconnect
    // via HCI_EVENT_DISCONNECTION_COMPLETE (which dispatches ATT_EVENT_DISCONNECTED) and reconnect.
    bd_addr_t central_addr = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66};
    uint8_t le_conn_evt[21];
    memset(le_conn_evt, 0, sizeof(le_conn_evt));
    le_conn_evt[0] = HCI_EVENT_LE_META;
    le_conn_evt[1] = 19;
    le_conn_evt[2] = HCI_SUBEVENT_LE_CONNECTION_COMPLETE;
    le_conn_evt[3] = ERROR_CODE_SUCCESS;
    little_endian_store_16(le_conn_evt, 4, 0x0040);
    le_conn_evt[6] = HCI_ROLE_SLAVE;
    le_conn_evt[7] = BD_ADDR_TYPE_LE_PUBLIC;
    put_bd_addr_reversed(&le_conn_evt[8], central_addr);
    little_endian_store_16(le_conn_evt, 14, 0x0018);
    little_endian_store_16(le_conn_evt, 16, 0x0000);
    little_endian_store_16(le_conn_evt, 18, 0x0048);

    // First connect -> authenticate -> disconnect -> reconnect:
    g_transport_packet_handler(HCI_EVENT_PACKET, le_conn_evt, sizeof(le_conn_evt));
    rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0E_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                 "opensesame", 10, rsp_buf);
    ASSERT_EQ(1, rsp_len);
    EXPECT_EQ(ATT_WRITE_RESPONSE, rsp_buf[0]);

    uint8_t disc_evt[6] = {HCI_EVENT_DISCONNECTION_COMPLETE, 4, 0x00, 0x40, 0x00, 0x13};
    g_transport_packet_handler(HCI_EVENT_PACKET, disc_evt, sizeof(disc_evt));
    g_transport_packet_handler(HCI_EVENT_PACKET, le_conn_evt, sizeof(le_conn_evt));

    // Read AC0E on 0x0040 -> returns 0x01 (REQUIRED) and reading AC02 is rejected with 0x05.
    rsp_len =
        send_att_read_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0E_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE, rsp_buf);
    ASSERT_EQ(2, rsp_len);
    EXPECT_EQ(UNI_BT_SERVICE_AUTH_STATE_REQUIRED, rsp_buf[1]);

    rsp_len =
        send_att_read_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC02_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE, rsp_buf);
    ASSERT_EQ(5, rsp_len);
    EXPECT_EQ(ATT_ERROR_INSUFFICIENT_AUTHENTICATION, rsp_buf[4]);

    // 7. Runtime Password Change Re-Locks Active Authenticated Sessions & Exact 31-Byte Max Password:
    rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0E_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                 "opensesame", 10, rsp_buf);
    ASSERT_EQ(1, rsp_len);
    EXPECT_EQ(ATT_WRITE_RESPONSE, rsp_buf[0]);
    rsp_len = send_att_write_req(&att_conn,
                                 ATT_CHARACTERISTIC_4627C4A4_AC05_46B9_B688_AFC5C1BF7F63_01_CLIENT_CONFIGURATION_HANDLE,
                                 cccd_on, 2, rsp_buf);
    ASSERT_EQ(1, rsp_len);
    EXPECT_EQ(ATT_WRITE_RESPONSE, rsp_buf[0]);

    // Change password at runtime -> revokes authenticated & notification_enabled on all active connections.
    uni_bt_service_set_password("newsecret");
    rsp_len =
        send_att_read_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0E_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE, rsp_buf);
    ASSERT_EQ(2, rsp_len);
    EXPECT_EQ(UNI_BT_SERVICE_AUTH_STATE_REQUIRED, rsp_buf[1]);

    rsp_len =
        send_att_read_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC02_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE, rsp_buf);
    ASSERT_EQ(5, rsp_len);
    EXPECT_EQ(ATT_ERROR_INSUFFICIENT_AUTHENTICATION, rsp_buf[4]);

    // Authenticate with "newsecret" -> AC0E == 0x02 (AUTHENTICATED).
    rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0E_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                 "newsecret", 9, rsp_buf);
    ASSERT_EQ(1, rsp_len);
    EXPECT_EQ(ATT_WRITE_RESPONSE, rsp_buf[0]);
    rsp_len =
        send_att_read_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0E_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE, rsp_buf);
    ASSERT_EQ(2, rsp_len);
    EXPECT_EQ(UNI_BT_SERVICE_AUTH_STATE_AUTHENTICATED, rsp_buf[1]);

    // Exact 31-byte maximum length password ("1234567890123456789012345678901") round-trip:
    const char* k_pass_31 = "1234567890123456789012345678901";
    uni_bt_service_set_password(k_pass_31);
    EXPECT_EQ(UNI_BT_SERVICE_PASSWORD_MAX_LEN, (int)strlen(uni_bt_service_get_password()));
    rsp_len =
        send_att_read_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0E_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE, rsp_buf);
    ASSERT_EQ(2, rsp_len);
    EXPECT_EQ(UNI_BT_SERVICE_AUTH_STATE_REQUIRED, rsp_buf[1]);

    rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0E_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                 k_pass_31, 31, rsp_buf);
    ASSERT_EQ(1, rsp_len);
    EXPECT_EQ(ATT_WRITE_RESPONSE, rsp_buf[0]);
    rsp_len =
        send_att_read_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0E_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE, rsp_buf);
    ASSERT_EQ(2, rsp_len);
    EXPECT_EQ(UNI_BT_SERVICE_AUTH_STATE_AUTHENTICATED, rsp_buf[1]);

    // Clear password via uni_bt_service_set_password("") -> !uni_bt_service_is_password_required(), AC0E == 0x00
    // (OPEN).
    uni_bt_service_set_password("");
    EXPECT_FALSE(uni_bt_service_is_password_required());
    rsp_len =
        send_att_read_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0E_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE, rsp_buf);
    ASSERT_EQ(2, rsp_len);
    EXPECT_EQ(UNI_BT_SERVICE_AUTH_STATE_OPEN, rsp_buf[1]);

    // Clean up LE connection on 0x0040.
    g_transport_packet_handler(HCI_EVENT_PACKET, disc_evt, sizeof(disc_evt));
    uni_bt_service_set_enabled(false);
}

// ============================================================================
// 23. TEST(bt_service_custom_mappings_ac0f_and_ac06_roundtrip)
// ============================================================================

/**
 * @brief End-to-end ATT read/write/validation contract test for `AC06` (`0x0014`) and `AC0F` (`0x0026`)
 * custom controller remapping (`FW-GATT-01..09`).
 *
 * Verifies:
 * - **FW-GATT-01..03:** Default 28-byte `AC0F` (`0x0026`) read returns `GAMEPAD_DEFAULT_MAPPINGS`
 *   (including asymmetric D-pad `{0, 1, 3, 2}` and misc `{1, 2, 0, 3}` bytes) and supports
 *   `ATT_READ_BLOB_REQUEST` offset reads (`offset = 14`).
 * - **FW-GATT-04:** Non-zero write offset (`ATT_PREPARE_WRITE_REQUEST`, `offset = 1`) on `AC0F`
 *   is rejected with `ATT_ERROR_REQUEST_NOT_SUPPORTED` (`0x06`).
 * - **FW-GATT-05:** Malformed payload lengths (`0`, `27`, `29` bytes) on `AC0F` are rejected with
 *   `ATT_ERROR_INVALID_ATTRIBUTE_VALUE_LENGTH` (`0x0d`).
 * - **FW-GATT-06:** Malformed payload lengths (`0`, `2`, `28`, `30` bytes) on `AC06` return `0x06`,
 *   and 29-byte writes on `AC06` with `buffer[0] != UNI_GAMEPAD_MAPPINGS_TYPE_CUSTOM` (`0`, `1`, `99`)
 *   return `ATT_ERROR_VALUE_NOT_ALLOWED` (`0x13`).
 * - **FW-GATT-07:** Out-of-range field values across all 6 mapping domains on both `AC0F` (28B) and
 *   `AC06` (29B) are rejected with `ATT_ERROR_VALUE_NOT_ALLOWED` (`0x13`) with zero side effects.
 * - **FW-GATT-08:** Valid 28-byte write to `AC0F` promotes `AC06` to `UNI_GAMEPAD_MAPPINGS_TYPE_CUSTOM` (`2`),
 *   reads back identically from `AC0F`, and remaps `uni_gamepad_remap()` outputs accurately.
 * - **FW-GATT-09:** Valid 29-byte atomic write (`[2, ...28B...]`) to `AC06` updates both `AC06` and
 *   `AC0F` and applies the new custom remapping in `uni_gamepad_remap()`.
 */
TEST(bt_service_custom_mappings_ac0f_and_ac06_roundtrip) {
    reset_test_fixture();

    uni_bt_service_set_enabled(false);
    uni_bt_service_set_enabled(true);
    EXPECT_EQ(0x0017, ATT_CHARACTERISTIC_4627C4A4_AC06_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE);
    EXPECT_EQ(0x0029, ATT_CHARACTERISTIC_4627C4A4_AC0F_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE);

    att_connection_t att_conn;
    memset(&att_conn, 0, sizeof(att_conn));
    att_conn.con_handle = 0x0040;
    att_conn.mtu_exchanged = true;
    att_conn.mtu = 185;
    att_conn.max_mtu = 185;
    uint8_t rsp_buf[256];

    // 1. FW-GATT-03: Default AC0F (0x0029) 28-byte read & ATT_READ_BLOB_REQUEST offset read:
    uint16_t rsp_len =
        send_att_read_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0F_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE, rsp_buf);
    ASSERT_EQ(1 + sizeof(uni_gamepad_mappings_t), rsp_len);
    EXPECT_EQ(ATT_READ_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(0, memcmp(&rsp_buf[1], &GAMEPAD_DEFAULT_MAPPINGS, sizeof(uni_gamepad_mappings_t)));
    // Verify asymmetric D-pad (offsets 0..3: {0, 1, 3, 2}) and misc button (offsets 14..17: {1, 2, 0, 3}) bytes:
    EXPECT_EQ(0, rsp_buf[1]);
    EXPECT_EQ(1, rsp_buf[2]);
    EXPECT_EQ(3, rsp_buf[3]);
    EXPECT_EQ(2, rsp_buf[4]);
    EXPECT_EQ(1, rsp_buf[15]);
    EXPECT_EQ(2, rsp_buf[16]);
    EXPECT_EQ(0, rsp_buf[17]);
    EXPECT_EQ(3, rsp_buf[18]);

    // Blob read at offset = 14 on AC0F:
    uint8_t req_blob_ac0f[5] = {
        ATT_READ_BLOB_REQUEST,
        (uint8_t)(ATT_CHARACTERISTIC_4627C4A4_AC0F_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE & 0xff),
        (uint8_t)(ATT_CHARACTERISTIC_4627C4A4_AC0F_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE >> 8),
        14,
        0x00,
    };
    memset(rsp_buf, 0, sizeof(rsp_buf));
    rsp_len = att_handle_request(&att_conn, req_blob_ac0f, sizeof(req_blob_ac0f), rsp_buf);
    ASSERT_EQ(1 + 14, rsp_len);
    EXPECT_EQ(ATT_READ_BLOB_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(0, memcmp(&rsp_buf[1], ((const uint8_t*)&GAMEPAD_DEFAULT_MAPPINGS) + 14, 14));

    // 2. FW-GATT-04: Non-zero write offset rejection on AC0F (0x0026) -> ATT_ERROR_REQUEST_NOT_SUPPORTED (0x06):
    uint8_t req_prep_ac0f[5 + sizeof(uni_gamepad_mappings_t)];
    req_prep_ac0f[0] = ATT_PREPARE_WRITE_REQUEST;
    little_endian_store_16(req_prep_ac0f, 1, ATT_CHARACTERISTIC_4627C4A4_AC0F_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE);
    little_endian_store_16(req_prep_ac0f, 3, 1);  // offset = 1
    memcpy(&req_prep_ac0f[5], &GAMEPAD_DEFAULT_MAPPINGS, sizeof(uni_gamepad_mappings_t));
    memset(rsp_buf, 0, sizeof(rsp_buf));
    rsp_len = att_handle_request(&att_conn, req_prep_ac0f, sizeof(req_prep_ac0f), rsp_buf);
    ASSERT_EQ(5, rsp_len);
    EXPECT_EQ(ATT_ERROR_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(ATT_PREPARE_WRITE_REQUEST, rsp_buf[1]);
    EXPECT_EQ(ATT_CHARACTERISTIC_4627C4A4_AC0F_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
              little_endian_read_16(rsp_buf, 2));
    EXPECT_EQ(ATT_ERROR_REQUEST_NOT_SUPPORTED, rsp_buf[4]);

    // 3. FW-GATT-05: AC0F (0x0026) invalid payload lengths (0, 27, 29 bytes) ->
    //    ATT_ERROR_INVALID_ATTRIBUTE_VALUE_LENGTH (0x0d):
    uint8_t dummy_29b[29];
    memset(dummy_29b, 0, sizeof(dummy_29b));
    static const uint16_t k_invalid_ac0f_lengths[] = {0, 27, 29};
    for (size_t i = 0; i < ARRAY_SIZE(k_invalid_ac0f_lengths); i++) {
        rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0F_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                     dummy_29b, k_invalid_ac0f_lengths[i], rsp_buf);
        ASSERT_EQ(5, rsp_len);
        EXPECT_EQ(ATT_ERROR_RESPONSE, rsp_buf[0]);
        EXPECT_EQ(ATT_WRITE_REQUEST, rsp_buf[1]);
        EXPECT_EQ(ATT_CHARACTERISTIC_4627C4A4_AC0F_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                  little_endian_read_16(rsp_buf, 2));
        EXPECT_EQ(ATT_ERROR_INVALID_ATTRIBUTE_VALUE_LENGTH, rsp_buf[4]);
    }
    EXPECT_EQ(UNI_GAMEPAD_MAPPINGS_TYPE_XBOX, uni_gamepad_get_mappings_type());

    // 4. FW-GATT-06: AC06 (0x0014) invalid payload lengths (0, 2, 28, 30 bytes -> 0x06) &
    //    non-custom 29-byte header (buffer[0] != 2 -> 0x13):
    uint8_t dummy_30b[30];
    memset(dummy_30b, 0, sizeof(dummy_30b));
    static const uint16_t k_invalid_ac06_lengths[] = {0, 2, 28, 30};
    for (size_t i = 0; i < ARRAY_SIZE(k_invalid_ac06_lengths); i++) {
        rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC06_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                     dummy_30b, k_invalid_ac06_lengths[i], rsp_buf);
        ASSERT_EQ(5, rsp_len);
        EXPECT_EQ(ATT_ERROR_RESPONSE, rsp_buf[0]);
        EXPECT_EQ(ATT_WRITE_REQUEST, rsp_buf[1]);
        EXPECT_EQ(ATT_CHARACTERISTIC_4627C4A4_AC06_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                  little_endian_read_16(rsp_buf, 2));
        EXPECT_EQ(ATT_ERROR_REQUEST_NOT_SUPPORTED, rsp_buf[4]);
    }

    static const uint8_t k_non_custom_types[] = {
        UNI_GAMEPAD_MAPPINGS_TYPE_XBOX,
        UNI_GAMEPAD_MAPPINGS_TYPE_SWITCH,
        99,
    };
    for (size_t i = 0; i < ARRAY_SIZE(k_non_custom_types); i++) {
        uint8_t bad_ac06_header[1 + sizeof(uni_gamepad_mappings_t)];
        bad_ac06_header[0] = k_non_custom_types[i];
        memcpy(&bad_ac06_header[1], &GAMEPAD_DEFAULT_MAPPINGS, sizeof(uni_gamepad_mappings_t));
        rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC06_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                     bad_ac06_header, sizeof(bad_ac06_header), rsp_buf);
        ASSERT_EQ(5, rsp_len);
        EXPECT_EQ(ATT_ERROR_RESPONSE, rsp_buf[0]);
        EXPECT_EQ(ATT_WRITE_REQUEST, rsp_buf[1]);
        EXPECT_EQ(ATT_CHARACTERISTIC_4627C4A4_AC06_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                  little_endian_read_16(rsp_buf, 2));
        EXPECT_EQ(ATT_ERROR_VALUE_NOT_ALLOWED, rsp_buf[4]);
    }
    EXPECT_EQ(UNI_GAMEPAD_MAPPINGS_TYPE_XBOX, uni_gamepad_get_mappings_type());

    // 5. FW-GATT-07: Out-of-range field bytes across all 6 domains on AC0F (28B) and AC06 (29B) ->
    //    ATT_ERROR_VALUE_NOT_ALLOWED (0x13) with zero side effects:
    struct {
        size_t offset;
        uint8_t bad_val;
    } k_bad_domain_cases[] = {
        {offsetof(uni_gamepad_mappings_t, dpad_up), UNI_GAMEPAD_MAPPINGS_DPAD_COUNT},                    // dpad >= 4
        {offsetof(uni_gamepad_mappings_t, button_a), UNI_GAMEPAD_MAPPINGS_BUTTON_COUNT},                 // button >= 10
        {offsetof(uni_gamepad_mappings_t, misc_button_select), UNI_GAMEPAD_MAPPINGS_MISC_BUTTON_COUNT},  // misc >= 4
        {offsetof(uni_gamepad_mappings_t, axis_rx), UNI_GAMEPAD_MAPPINGS_AXIS_COUNT},                    // axis >= 4
        {offsetof(uni_gamepad_mappings_t, axis_y_inverted), 2},                                          // inverted > 1
        {offsetof(uni_gamepad_mappings_t, throttle), UNI_GAMEPAD_MAPPINGS_PEDAL_COUNT},                  // pedal >= 2
    };

    for (size_t i = 0; i < ARRAY_SIZE(k_bad_domain_cases); i++) {
        uni_gamepad_mappings_t bad_map = GAMEPAD_DEFAULT_MAPPINGS;
        ((uint8_t*)&bad_map)[k_bad_domain_cases[i].offset] = k_bad_domain_cases[i].bad_val;

        // 28B write to AC0F (0x0026) -> 0x13
        rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0F_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                     &bad_map, sizeof(bad_map), rsp_buf);
        ASSERT_EQ(5, rsp_len);
        EXPECT_EQ(ATT_ERROR_RESPONSE, rsp_buf[0]);
        EXPECT_EQ(ATT_ERROR_VALUE_NOT_ALLOWED, rsp_buf[4]);

        // 29B write to AC06 (0x0014) -> 0x13
        uint8_t bad_ac06[1 + sizeof(uni_gamepad_mappings_t)];
        bad_ac06[0] = UNI_GAMEPAD_MAPPINGS_TYPE_CUSTOM;
        memcpy(&bad_ac06[1], &bad_map, sizeof(bad_map));
        rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC06_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                     bad_ac06, sizeof(bad_ac06), rsp_buf);
        ASSERT_EQ(5, rsp_len);
        EXPECT_EQ(ATT_ERROR_RESPONSE, rsp_buf[0]);
        EXPECT_EQ(ATT_ERROR_VALUE_NOT_ALLOWED, rsp_buf[4]);

        // Verify zero side effects:
        EXPECT_EQ(UNI_GAMEPAD_MAPPINGS_TYPE_XBOX, uni_gamepad_get_mappings_type());
        rsp_len = send_att_read_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0F_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                    rsp_buf);
        ASSERT_EQ(1 + sizeof(uni_gamepad_mappings_t), rsp_len);
        EXPECT_EQ(0, memcmp(&rsp_buf[1], &GAMEPAD_DEFAULT_MAPPINGS, sizeof(uni_gamepad_mappings_t)));
    }

    // 6. FW-GATT-08: Valid 28-byte AC0F (0x0026) write -> AC06 type update -> AC0F readback ->
    //    uni_gamepad_remap() verification:
    uni_gamepad_mappings_t custom1 = GAMEPAD_DEFAULT_MAPPINGS;
    custom1.button_a = UNI_GAMEPAD_MAPPINGS_BUTTON_B;
    custom1.button_b = UNI_GAMEPAD_MAPPINGS_BUTTON_A;
    custom1.dpad_left = UNI_GAMEPAD_MAPPINGS_DPAD_RIGHT;
    custom1.dpad_right = UNI_GAMEPAD_MAPPINGS_DPAD_LEFT;
    custom1.misc_button_select = UNI_GAMEPAD_MAPPINGS_MISC_BUTTON_CAPTURE;
    custom1.axis_ry_inverted = 1;
    custom1.brake = UNI_GAMEPAD_MAPPINGS_PEDAL_THROTTLE;
    custom1.throttle = UNI_GAMEPAD_MAPPINGS_PEDAL_BRAKE;

    rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0F_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                 &custom1, sizeof(custom1), rsp_buf);
    ASSERT_EQ(1, rsp_len);
    EXPECT_EQ(ATT_WRITE_RESPONSE, rsp_buf[0]);

    // Reading AC06 (0x0014) returns 1 byte [2] (UNI_GAMEPAD_MAPPINGS_TYPE_CUSTOM):
    rsp_len =
        send_att_read_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC06_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE, rsp_buf);
    ASSERT_EQ(2, rsp_len);
    EXPECT_EQ(ATT_READ_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(UNI_GAMEPAD_MAPPINGS_TYPE_CUSTOM, rsp_buf[1]);

    // Reading AC0F (0x0026) returns the exact 28-byte custom1 payload:
    rsp_len =
        send_att_read_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0F_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE, rsp_buf);
    ASSERT_EQ(1 + sizeof(custom1), rsp_len);
    EXPECT_EQ(ATT_READ_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(0, memcmp(&rsp_buf[1], &custom1, sizeof(custom1)));

    // Verify uni_gamepad_remap() applies custom1 accurately:
    uni_gamepad_t gp_in = {0};
    gp_in.buttons = BUTTON_A;
    gp_in.dpad = DPAD_LEFT;
    gp_in.misc_buttons = MISC_BUTTON_SELECT;
    gp_in.axis_x = 120;
    gp_in.axis_ry = -250;
    gp_in.brake = 300;
    gp_in.throttle = 900;

    uni_gamepad_t gp_out1 = uni_gamepad_remap(&gp_in);
    EXPECT_EQ(BUTTON_B, gp_out1.buttons);
    EXPECT_EQ(DPAD_RIGHT, gp_out1.dpad);
    EXPECT_EQ(MISC_BUTTON_CAPTURE, gp_out1.misc_buttons);
    EXPECT_EQ(120, gp_out1.axis_x);
    EXPECT_EQ(250, gp_out1.axis_ry);
    EXPECT_EQ(900, gp_out1.brake);
    EXPECT_EQ(300, gp_out1.throttle);

    // 7. FW-GATT-09: Valid 29-byte AC06 (0x0014) atomic write ([2, ...28B...]) -> AC0F readback ->
    //    uni_gamepad_remap() verification:
    const uint8_t xbox_preset = UNI_GAMEPAD_MAPPINGS_TYPE_XBOX;
    rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC06_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                 &xbox_preset, 1, rsp_buf);
    ASSERT_EQ(1, rsp_len);
    EXPECT_EQ(ATT_WRITE_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(UNI_GAMEPAD_MAPPINGS_TYPE_XBOX, uni_gamepad_get_mappings_type());

    uni_gamepad_mappings_t custom2 = GAMEPAD_DEFAULT_MAPPINGS;
    custom2.button_a = UNI_GAMEPAD_MAPPINGS_BUTTON_X;
    custom2.axis_x = UNI_GAMEPAD_MAPPINGS_AXIS_RY;
    custom2.axis_x_inverted = 1;

    uint8_t atomic_ac06[1 + sizeof(uni_gamepad_mappings_t)];
    atomic_ac06[0] = UNI_GAMEPAD_MAPPINGS_TYPE_CUSTOM;
    memcpy(&atomic_ac06[1], &custom2, sizeof(custom2));

    rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC06_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                 atomic_ac06, sizeof(atomic_ac06), rsp_buf);
    ASSERT_EQ(1, rsp_len);
    EXPECT_EQ(ATT_WRITE_RESPONSE, rsp_buf[0]);

    rsp_len =
        send_att_read_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC06_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE, rsp_buf);
    ASSERT_EQ(2, rsp_len);
    EXPECT_EQ(ATT_READ_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(UNI_GAMEPAD_MAPPINGS_TYPE_CUSTOM, rsp_buf[1]);

    rsp_len =
        send_att_read_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0F_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE, rsp_buf);
    ASSERT_EQ(1 + sizeof(custom2), rsp_len);
    EXPECT_EQ(ATT_READ_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(0, memcmp(&rsp_buf[1], &custom2, sizeof(custom2)));

    uni_gamepad_t gp_out2 = uni_gamepad_remap(&gp_in);
    EXPECT_EQ(BUTTON_X, gp_out2.buttons);
    EXPECT_EQ(250, gp_out2.axis_x);

    uni_bt_service_set_enabled(false);
}

// ============================================================================
// 24. TEST(bt_service_allowed_hid_types_ac10_and_discovery_prefilter)
// ============================================================================

/**
 * @brief End-to-end ATT read/write/error contract test for `AC10` (`0x0028`) allowed HID device types
 * and multi-transport discovery pre-filtering (BR/EDR Inquiry, BLE Advertising, Switch 2 BLE Advertising).
 */
TEST(bt_service_allowed_hid_types_ac10_and_discovery_prefilter) {
    reset_test_fixture();

    uni_bt_service_set_enabled(false);
    uni_bt_service_set_enabled(true);
    EXPECT_EQ(0x002b, ATT_CHARACTERISTIC_4627C4A4_AC10_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE);

    att_connection_t att_conn;
    memset(&att_conn, 0, sizeof(att_conn));
    att_conn.con_handle = 0x0040;
    att_conn.mtu_exchanged = true;
    att_conn.mtu = 185;
    att_conn.max_mtu = 185;
    uint8_t rsp_buf[256];

    // 1. Default AC10 (0x002b) 1-byte read returns UNI_HID_DEVICE_TYPE_ALL (0x07):
    uint16_t rsp_len =
        send_att_read_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC10_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE, rsp_buf);
    ASSERT_EQ(2, rsp_len);
    EXPECT_EQ(ATT_READ_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(UNI_HID_DEVICE_TYPE_ALL, rsp_buf[1]);

    // Blob read at offset = 1 returns 0 payload bytes:
    uint8_t req_blob_ac10[5] = {
        ATT_READ_BLOB_REQUEST,
        (uint8_t)(ATT_CHARACTERISTIC_4627C4A4_AC10_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE & 0xff),
        (uint8_t)(ATT_CHARACTERISTIC_4627C4A4_AC10_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE >> 8),
        1,
        0x00,
    };
    memset(rsp_buf, 0, sizeof(rsp_buf));
    rsp_len = att_handle_request(&att_conn, req_blob_ac10, sizeof(req_blob_ac10), rsp_buf);
    ASSERT_EQ(1, rsp_len);
    EXPECT_EQ(ATT_READ_BLOB_RESPONSE, rsp_buf[0]);

    // 2. Invalid payload lengths (0 bytes, 2 bytes) and non-zero offset -> ATT_ERROR_REQUEST_NOT_SUPPORTED (0x06):
    uint8_t two_bytes[2] = {UNI_HID_DEVICE_TYPE_GAMEPAD, 0x00};
    rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC10_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                 NULL, 0, rsp_buf);
    ASSERT_EQ(5, rsp_len);
    EXPECT_EQ(ATT_ERROR_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(ATT_ERROR_REQUEST_NOT_SUPPORTED, rsp_buf[4]);

    rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC10_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                 two_bytes, sizeof(two_bytes), rsp_buf);
    ASSERT_EQ(5, rsp_len);
    EXPECT_EQ(ATT_ERROR_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(ATT_ERROR_REQUEST_NOT_SUPPORTED, rsp_buf[4]);

    uint8_t req_prep_ac10[6] = {
        ATT_PREPARE_WRITE_REQUEST,
        (uint8_t)(ATT_CHARACTERISTIC_4627C4A4_AC10_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE & 0xff),
        (uint8_t)(ATT_CHARACTERISTIC_4627C4A4_AC10_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE >> 8),
        0x01,
        0x00,
        UNI_HID_DEVICE_TYPE_GAMEPAD,
    };
    memset(rsp_buf, 0, sizeof(rsp_buf));
    rsp_len = att_handle_request(&att_conn, req_prep_ac10, sizeof(req_prep_ac10), rsp_buf);
    ASSERT_EQ(5, rsp_len);
    EXPECT_EQ(ATT_ERROR_RESPONSE, rsp_buf[0]);
    EXPECT_EQ(ATT_ERROR_REQUEST_NOT_SUPPORTED, rsp_buf[4]);
    EXPECT_EQ(UNI_HID_DEVICE_TYPE_ALL, uni_hid_device_get_allowed_types());

    // 3. Reserved upper bits (buffer[0] > 0x07) -> ATT_ERROR_VALUE_NOT_ALLOWED (0x13) with zero side effects:
    static const uint8_t k_invalid_masks[] = {0x08, 0x09, 0x10, 0x80, 0xFF};
    for (size_t i = 0; i < ARRAY_SIZE(k_invalid_masks); i++) {
        rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC10_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                     &k_invalid_masks[i], 1, rsp_buf);
        ASSERT_EQ(5, rsp_len);
        EXPECT_EQ(ATT_ERROR_RESPONSE, rsp_buf[0]);
        EXPECT_EQ(ATT_CHARACTERISTIC_4627C4A4_AC10_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                  little_endian_read_16(rsp_buf, 2));
        EXPECT_EQ(ATT_ERROR_VALUE_NOT_ALLOWED, rsp_buf[4]);
        EXPECT_EQ(UNI_HID_DEVICE_TYPE_ALL, uni_hid_device_get_allowed_types());
    }

    // 4. Valid 1-byte bitmasks write -> readback -> property store verification:
    static const uint8_t k_valid_masks[] = {
        UNI_HID_DEVICE_TYPE_GAMEPAD,  UNI_HID_DEVICE_TYPE_MOUSE,
        UNI_HID_DEVICE_TYPE_KEYBOARD, UNI_HID_DEVICE_TYPE_GAMEPAD | UNI_HID_DEVICE_TYPE_KEYBOARD,
        UNI_HID_DEVICE_TYPE_NONE,     UNI_HID_DEVICE_TYPE_ALL,
    };
    for (size_t i = 0; i < ARRAY_SIZE(k_valid_masks); i++) {
        rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC10_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                     &k_valid_masks[i], 1, rsp_buf);
        ASSERT_EQ(1, rsp_len);
        EXPECT_EQ(ATT_WRITE_RESPONSE, rsp_buf[0]);
        EXPECT_EQ(k_valid_masks[i], uni_hid_device_get_allowed_types());
        EXPECT_EQ(k_valid_masks[i], uni_property_get(UNI_PROPERTY_IDX_HID_ALLOW_TYPES).u8);

        rsp_len = send_att_read_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC10_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                    rsp_buf);
        ASSERT_EQ(2, rsp_len);
        EXPECT_EQ(ATT_READ_RESPONSE, rsp_buf[0]);
        EXPECT_EQ(k_valid_masks[i], rsp_buf[1]);
    }

    // 5. End-to-End Discovery Pre-Filter & Non-Disconnection of Active Connections:
    bd_addr_t addr_active_mouse = {0x77, 0x88, 0x99, 0x00, 0x01, 0x01};
    uni_hid_device_t* d_active_mouse = uni_hid_device_create(addr_active_mouse);
    ASSERT_NE(NULL, d_active_mouse);
    uni_hid_device_set_cod(d_active_mouse, UNI_BT_COD_MAJOR_PERIPHERAL | UNI_BT_COD_MINOR_MICE);
    uni_hid_device_connect(d_active_mouse);
    EXPECT_TRUE(d_active_mouse->conn.connected);

    // Restrict AC10 to Gamepad-only (0x01):
    const uint8_t mask_gamepad_only = UNI_HID_DEVICE_TYPE_GAMEPAD;
    rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC10_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                 &mask_gamepad_only, 1, rsp_buf);
    ASSERT_EQ(1, rsp_len);
    EXPECT_EQ(ATT_WRITE_RESPONSE, rsp_buf[0]);

    // Already-connected Mouse must remain connected:
    EXPECT_EQ(d_active_mouse, uni_hid_device_get_instance_for_address(addr_active_mouse));
    EXPECT_TRUE(d_active_mouse->conn.connected);

    // 5a. BR/EDR GAP Inquiry Result: Mouse (0x0580) and Keyboard (0x0540) blocked before platform callback:
    uint8_t inq_pkt[128];
    bd_addr_t addr_bredr_mouse = {0x77, 0x88, 0x99, 0x00, 0x02, 0x01};
    bd_addr_t addr_bredr_kb = {0x77, 0x88, 0x99, 0x00, 0x02, 0x02};
    bd_addr_t addr_bredr_gp = {0x77, 0x88, 0x99, 0x00, 0x02, 0x03};

    uint16_t inq_len = build_gap_inquiry_result_pkt(inq_pkt, addr_bredr_mouse, 0x01,
                                                    UNI_BT_COD_MAJOR_PERIPHERAL | UNI_BT_COD_MINOR_MICE, 0x1234, 1, 210,
                                                    0, 0, 0, "BR/EDR Mouse");
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, inq_pkt, inq_len);
    EXPECT_EQ(NULL, uni_hid_device_get_instance_for_address(addr_bredr_mouse));
    EXPECT_EQ(0, g_discovered_count);

    inq_len = build_gap_inquiry_result_pkt(inq_pkt, addr_bredr_kb, 0x01,
                                           UNI_BT_COD_MAJOR_PERIPHERAL | UNI_BT_COD_MINOR_KEYBOARD, 0x1234, 1, 210, 0,
                                           0, 0, "BR/EDR Keyboard");
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, inq_pkt, inq_len);
    EXPECT_EQ(NULL, uni_hid_device_get_instance_for_address(addr_bredr_kb));
    EXPECT_EQ(0, g_discovered_count);

    inq_len = build_gap_inquiry_result_pkt(inq_pkt, addr_bredr_gp, 0x01,
                                           UNI_BT_COD_MAJOR_PERIPHERAL | UNI_BT_COD_MINOR_GAMEPAD, 0x1234, 1, 210, 1,
                                           0x054c, 0x0268, "PLAYSTATION(R)3 Controller");
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, inq_pkt, inq_len);
    uni_hid_device_t* d_bredr_gp = uni_hid_device_get_instance_for_address(addr_bredr_gp);
    ASSERT_NE(NULL, d_bredr_gp);
    EXPECT_EQ(1, g_discovered_count);
    uni_hid_device_delete(d_bredr_gp);

    // 5b. Standard BLE Advertising Report: block Mouse (0x03C2) and Keyboard (0x03C1), accept Gamepad (0x03C4):
    uint8_t adv_pkt[128];
    bd_addr_t addr_ble_mouse = {0x77, 0x88, 0x99, 0x00, 0x03, 0x01};
    bd_addr_t addr_ble_kb = {0x77, 0x88, 0x99, 0x00, 0x03, 0x02};
    bd_addr_t addr_ble_gp = {0x77, 0x88, 0x99, 0x00, 0x03, 0x03};

    uint16_t adv_len =
        build_le_adv_report_pkt(adv_pkt, addr_ble_mouse, 210, UNI_BT_HID_APPEARANCE_MOUSE, "BLE Mouse", 9);
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, adv_pkt, adv_len);
    EXPECT_EQ(NULL, uni_hid_device_get_instance_for_address(addr_ble_mouse));
    EXPECT_EQ(1, g_discovered_count);

    adv_len = build_le_adv_report_pkt(adv_pkt, addr_ble_kb, 210, UNI_BT_HID_APPEARANCE_KEYBOARD, "BLE KB", 6);
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, adv_pkt, adv_len);
    EXPECT_EQ(NULL, uni_hid_device_get_instance_for_address(addr_ble_kb));
    EXPECT_EQ(1, g_discovered_count);

    adv_len = build_le_adv_report_pkt(adv_pkt, addr_ble_gp, 210, UNI_BT_HID_APPEARANCE_GAMEPAD, "BLE Pad", 7);
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, adv_pkt, adv_len);
    uni_hid_device_t* d_ble_gp = uni_hid_device_get_instance_for_address(addr_ble_gp);
    ASSERT_NE(NULL, d_ble_gp);
    EXPECT_EQ(2, g_discovered_count);
    uni_hid_device_delete(d_ble_gp);

    // 5c. Switch 2 BLE Advertisement blocked when AC10 is Mouse-only (0x02):
    const uint8_t mask_mouse_only = UNI_HID_DEVICE_TYPE_MOUSE;
    rsp_len = send_att_write_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC10_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE,
                                 &mask_mouse_only, 1, rsp_buf);
    ASSERT_EQ(1, rsp_len);

    uint8_t sw2_ad_18[] = {
        19,   BLUETOOTH_DATA_TYPE_MANUFACTURER_SPECIFIC_DATA,
        0x53, 0x05,
        0x00, 0x00,
        0x00, 0x7e,
        0x05, 0x69,
        0x20, 0x00,
        0x00, 0x00,
        0x00, 0x00,
        0x00, 0x00,
        0x00, 0x00,
    };
    bd_addr_t addr_sw2 = {0x77, 0x88, 0x99, 0x00, 0x04, 0x01};
    adv_len = build_raw_le_adv_report_pkt(adv_pkt, addr_sw2, 215, sw2_ad_18, sizeof(sw2_ad_18));
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, adv_pkt, adv_len);
    EXPECT_EQ(NULL, uni_hid_device_get_instance_for_address(addr_sw2));
    EXPECT_EQ(2, g_discovered_count);

    // Meanwhile BLE Mouse is now accepted under Mouse-only (0x02):
    adv_len = build_le_adv_report_pkt(adv_pkt, addr_ble_mouse, 210, UNI_BT_HID_APPEARANCE_MOUSE, "BLE Mouse", 9);
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, adv_pkt, adv_len);
    uni_hid_device_t* d_ble_mouse = uni_hid_device_get_instance_for_address(addr_ble_mouse);
    ASSERT_NE(NULL, d_ble_mouse);
    EXPECT_EQ(3, g_discovered_count);

    // Cleanup:
    uni_hid_device_delete(d_ble_mouse);
    uni_hid_device_delete(d_active_mouse);
    uni_hid_device_set_allowed_types(UNI_HID_DEVICE_TYPE_ALL);
    uni_bt_service_set_enabled(false);
}

// ============================================================================
// 25. TEST(bt_allowlist_rejects_zero_addr_when_enforced)
// ============================================================================

/**
 * @brief Regression test verifying that `00:00:00:00:00:00` (the empty-slot sentinel)
 * can never bypass the Bluetooth MAC allowlist when enforcement is enabled.
 */
TEST(bt_allowlist_rejects_zero_addr_when_enforced) {
    reset_test_fixture();

    bd_addr_t zero_addr = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    bd_addr_t allowed_addr = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0x01};
    bd_addr_t other_addr = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0x02};

    // 1. Enforcement disabled -> all addresses (including zero_addr) are allowed.
    uni_bt_allowlist_set_enabled(false);
    EXPECT_TRUE(uni_bt_allowlist_is_allowed_addr(zero_addr));

    // 2. Enforcement enabled with empty allowlist -> zero_addr MUST be rejected.
    uni_bt_allowlist_set_enabled(true);
    EXPECT_FALSE(uni_bt_allowlist_is_allowed_addr(zero_addr));
    EXPECT_FALSE(uni_bt_allowlist_is_allowed_addr(other_addr));

    // Incoming L2CAP connection from 00:00:00:00:00:00 must be declined (no device assigned CID 0x0068).
    uint8_t pkt[16];
    build_l2cap_incoming_conn_pkt(pkt, zero_addr, 0x0058, PSM_HID_CONTROL, 0x0068, 0x0078);
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0x0068, pkt, sizeof(pkt));
    EXPECT_EQ(NULL, uni_hid_device_get_instance_for_cid(0x0068));

    // 3. Enforcement enabled with partially populated allowlist (empty sentinel slots remain)
    //    -> allowed_addr passes, zero_addr MUST still be rejected.
    EXPECT_TRUE(uni_bt_allowlist_add_addr(allowed_addr));
    EXPECT_FALSE(uni_bt_allowlist_add_addr(zero_addr));
    EXPECT_TRUE(uni_bt_allowlist_is_allowed_addr(allowed_addr));
    EXPECT_FALSE(uni_bt_allowlist_is_allowed_addr(zero_addr));
    EXPECT_FALSE(uni_bt_allowlist_is_allowed_addr(other_addr));

    uni_bt_allowlist_set_enabled(false);
}

// ============================================================================
// 26. TEST(bt_service_ignores_master_role_and_survives_deinit_with_pending_indication)
// ============================================================================

/**
 * @brief Regression test for two `uni_bt_service` bugs:
 * 1. Outgoing BLE controller connections (`HCI_ROLE_MASTER`) must be ignored in
 *    `ATT_EVENT_CONNECTED` so they never steal the sole peripheral client slot or
 *    receive unsolicited `0x2A05` Service Changed indications.
 * 2. `uni_bt_service_deinit()` / `uni_bt_service_init()` must never zero a linked
 *    `btstack_context_callback_registration_t` while it remains queued in
 *    `hci_connection->att_server.indication_requests`.
 */
TEST(bt_service_ignores_master_role_and_survives_deinit_with_pending_indication) {
    reset_test_fixture();

    uni_bt_service_set_enabled(false);
    uni_bt_service_set_password("secret123");
    uni_bt_service_set_enabled(true);
    btstack_run_loop_base_timers = NULL;

    // 1. Establish outgoing Central/Master LE connection (handle 0x0060, HCI_ROLE_MASTER):
    bd_addr_t controller_addr = {0xAA, 0x11, 0x22, 0x33, 0x44, 0x60};
    uint8_t le_master_evt[21];
    memset(le_master_evt, 0, sizeof(le_master_evt));
    le_master_evt[0] = HCI_EVENT_LE_META;
    le_master_evt[1] = 19;
    le_master_evt[2] = HCI_SUBEVENT_LE_CONNECTION_COMPLETE;
    le_master_evt[3] = ERROR_CODE_SUCCESS;
    little_endian_store_16(le_master_evt, 4, 0x0060);
    le_master_evt[6] = HCI_ROLE_MASTER;
    le_master_evt[7] = BD_ADDR_TYPE_LE_PUBLIC;
    put_bd_addr_reversed(&le_master_evt[8], controller_addr);
    little_endian_store_16(le_master_evt, 14, 0x0018);
    little_endian_store_16(le_master_evt, 18, 0x0048);

    g_transport_packet_handler(HCI_EVENT_PACKET, le_master_evt, sizeof(le_master_evt));
    EXPECT_EQ(HCI_ROLE_MASTER, gap_get_role(0x0060));
    // Master-role controller must NOT arm the 0x2A05 Service Changed timer.
    EXPECT_EQ(NULL, btstack_run_loop_base_timers);

    // 2. Establish incoming Peripheral/Slave LE connection (handle 0x0061, HCI_ROLE_SLAVE):
    bd_addr_t client_addr = {0xBB, 0x11, 0x22, 0x33, 0x44, 0x61};
    uint8_t le_slave_evt[21];
    memset(le_slave_evt, 0, sizeof(le_slave_evt));
    le_slave_evt[0] = HCI_EVENT_LE_META;
    le_slave_evt[1] = 19;
    le_slave_evt[2] = HCI_SUBEVENT_LE_CONNECTION_COMPLETE;
    le_slave_evt[3] = ERROR_CODE_SUCCESS;
    little_endian_store_16(le_slave_evt, 4, 0x0061);
    le_slave_evt[6] = HCI_ROLE_SLAVE;
    le_slave_evt[7] = BD_ADDR_TYPE_LE_PUBLIC;
    put_bd_addr_reversed(&le_slave_evt[8], client_addr);
    little_endian_store_16(le_slave_evt, 14, 0x0018);
    little_endian_store_16(le_slave_evt, 18, 0x0048);

    g_transport_packet_handler(HCI_EVENT_PACKET, le_slave_evt, sizeof(le_slave_evt));
    EXPECT_EQ(HCI_ROLE_SLAVE, gap_get_role(0x0061));
    // Slave-role companion app DOES claim the client slot and arms the Service Changed timer.
    ASSERT_NE(NULL, btstack_run_loop_base_timers);

    att_connection_t att_conn;
    memset(&att_conn, 0, sizeof(att_conn));
    att_conn.con_handle = 0x0061;
    att_conn.mtu = 185;
    att_conn.max_mtu = 185;
    uint8_t rsp_buf[256];

    // Authenticate on 0x0061 -> proves 0x0060 did not steal client_connections[0].
    uint16_t rsp_len = send_att_write_req(
        &att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0E_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE, "secret123", 9, rsp_buf);
    ASSERT_EQ(1, rsp_len);
    EXPECT_EQ(ATT_WRITE_RESPONSE, rsp_buf[0]);

    // Disconnect master-role controller 0x0060 -> 0x0061 must remain authenticated.
    uint8_t disc_master_evt[6] = {HCI_EVENT_DISCONNECTION_COMPLETE, 4, 0x00, 0x60, 0x00, 0x13};
    g_transport_packet_handler(HCI_EVENT_PACKET, disc_master_evt, sizeof(disc_master_evt));

    rsp_len =
        send_att_read_req(&att_conn, ATT_CHARACTERISTIC_4627C4A4_AC0E_46B9_B688_AFC5C1BF7F63_01_VALUE_HANDLE, rsp_buf);
    ASSERT_EQ(2, rsp_len);
    EXPECT_EQ(UNI_BT_SERVICE_AUTH_STATE_AUTHENTICATED, rsp_buf[1]);

    // 3. Hold an in-flight indication on 0x0061 (so ATT_SERVER_RUN_PHASE_2_INDICATIONS defers
    //    dispatch) and fire the Service Changed timer to link `service_changed_indication_cb`
    //    into `hci_connection->att_server.indication_requests`.
    hci_connection_t* conn_slave = hci_connection_for_handle(0x0061);
    ASSERT_NE(NULL, conn_slave);
    conn_slave->att_server.value_indication_handle = ATT_CHARACTERISTIC_GATT_SERVICE_CHANGED_01_VALUE_HANDLE;

    btstack_timer_source_t* sc_timer = (btstack_timer_source_t*)btstack_run_loop_base_timers;
    ASSERT_NE(NULL, sc_timer);
    btstack_run_loop_remove_timer(sc_timer);
    sc_timer->process(sc_timer);

    ASSERT_NE(NULL, conn_slave->att_server.indication_requests);
    btstack_context_callback_registration_t* linked_cb =
        (btstack_context_callback_registration_t*)conn_slave->att_server.indication_requests;
    ASSERT_NE(NULL, linked_cb->callback);

    // Firing the retry timer while the indication is still pending must not duplicate or corrupt the list.
    btstack_timer_source_t* retry_timer = (btstack_timer_source_t*)btstack_run_loop_base_timers;
    ASSERT_NE(NULL, retry_timer);
    btstack_run_loop_remove_timer(retry_timer);
    retry_timer->process(retry_timer);
    EXPECT_EQ(1, btstack_linked_list_count(&conn_slave->att_server.indication_requests));

    // 4. Call deinit() then init() while `service_changed_indication_cb` is STILL linked in BTstack!
    uni_bt_service_deinit();
    EXPECT_NE(NULL, linked_cb->callback);
    uni_bt_service_init();
    EXPECT_NE(NULL, linked_cb->callback);

    // Simulate BTstack ATT_SERVER_RUN_PHASE_2_INDICATIONS popping and invoking the linked callback:
    // must not dereference NULL or send an indication on an unowned connection handle.
    conn_slave->att_server.value_indication_handle = 0;
    btstack_linked_list_remove(&conn_slave->att_server.indication_requests, (btstack_linked_item_t*)linked_cb);
    linked_cb->callback(linked_cb->context);

    // Clean up slave connection and restore service state.
    uint8_t disc_slave_evt[6] = {HCI_EVENT_DISCONNECTION_COMPLETE, 4, 0x00, 0x61, 0x00, 0x13};
    g_transport_packet_handler(HCI_EVENT_PACKET, disc_slave_evt, sizeof(disc_slave_evt));
    uni_bt_service_set_password("");
    uni_bt_service_set_enabled(false);
}

// ============================================================================
// 27. TEST(bt_bredr_duplicate_inquiry_and_timer_rearm_safety)
// ============================================================================

/**
 * @brief Regression test verifying that duplicate `GAP_EVENT_INQUIRY_RESULT` events and
 * re-entering `process_fsm_device_discovered()` while `inquiry_remote_name_timer` is active
 * never double-add the timer (`btstack_assert(false)` crash).
 */
TEST(bt_bredr_duplicate_inquiry_and_timer_rearm_safety) {
    reset_test_fixture();

    uint8_t pkt[128];
    bd_addr_t addr_gp = {0x44, 0x55, 0x66, 0x77, 0x88, 0x01};
    uint32_t gamepad_cod = UNI_BT_COD_MAJOR_PERIPHERAL | UNI_BT_COD_MINOR_GAMEPAD;

    // 1. First inquiry result WITHOUT an EIR name creates the device and arms `inquiry_remote_name_timer`.
    uint16_t pkt_len = build_gap_inquiry_result_pkt(pkt, addr_gp, 0x01, gamepad_cod, 0x1234, 1, 215, 0, 0, 0, NULL);
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, pkt, pkt_len);

    uni_hid_device_t* d = uni_hid_device_get_instance_for_address(addr_gp);
    ASSERT_NE(NULL, d);
    EXPECT_EQ(UNI_BT_CONN_STATE_REMOTE_NAME_INQUIRED, uni_bt_conn_get_state(&d->conn));

    int timer_hits = 0;
    for (btstack_linked_item_t* it = btstack_run_loop_base_timers; it != NULL; it = it->next) {
        if (it == (btstack_linked_item_t*)&d->inquiry_remote_name_timer) {
            timer_hits++;
        }
    }
    EXPECT_EQ(1, timer_hits);

    // 2. Duplicate inquiry result for the same device while still discovering must return early
    //    without re-entering the FSM or double-adding the timer.
    uni_bt_conn_set_state(&d->conn, UNI_BT_CONN_STATE_DEVICE_DISCOVERED);
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, pkt, pkt_len);
    EXPECT_EQ(UNI_BT_CONN_STATE_DEVICE_DISCOVERED, uni_bt_conn_get_state(&d->conn));

    // 3. Directly invoking `uni_bt_bredr_process_fsm(d)` in DEVICE_DISCOVERED while
    //    `inquiry_remote_name_timer` is ALREADY linked must cleanly remove & re-add it once.
    uni_bt_bredr_process_fsm(d);
    EXPECT_EQ(UNI_BT_CONN_STATE_REMOTE_NAME_INQUIRED, uni_bt_conn_get_state(&d->conn));

    timer_hits = 0;
    for (btstack_linked_item_t* it = btstack_run_loop_base_timers; it != NULL; it = it->next) {
        if (it == (btstack_linked_item_t*)&d->inquiry_remote_name_timer) {
            timer_hits++;
        }
    }
    EXPECT_EQ(1, timer_hits);

    uni_hid_device_delete(d);
}

TEST(bt_le_scan_params_and_short_hid_report) {
    reset_test_fixture();

    // 1. Exact 6-byte heap-allocated GATTSERVICE_SUBEVENT_SCAN_PARAMETERS_SERVICE_CONNECTED:
    //    Previously read 7 bytes OOB via device_information_pnp_id_get_*!
    uint8_t* scan_pkt = (uint8_t*)malloc(6);
    ASSERT_NE(NULL, scan_pkt);
    scan_pkt[0] = HCI_EVENT_GATTSERVICE_META;
    scan_pkt[1] = 4;
    scan_pkt[2] = GATTSERVICE_SUBEVENT_SCAN_PARAMETERS_SERVICE_CONNECTED;
    little_endian_store_16(scan_pkt, 3, 0x0050);
    scan_pkt[5] = ERROR_CODE_SUCCESS;
    uni_bt_le_on_hci_event_gattservice_meta(scan_pkt, 6);
    // Also verify truncated 5-byte packet is rejected safely:
    uni_bt_le_on_hci_event_gattservice_meta(scan_pkt, 5);
    free(scan_pkt);

    // 2. Truncated GATTSERVICE_SUBEVENT_HID_REPORT (< 9 bytes and report_len > size - 9).
    bd_addr_t addr = {0x90, 0x01, 0x02, 0x03, 0x04, 0x05};
    uni_hid_device_t* d = uni_hid_device_create(addr);
    ASSERT_NE(NULL, d);
    d->hids_cid = 0x0015;
    uni_bt_conn_set_state(&d->conn, UNI_BT_CONN_STATE_DEVICE_READY);

    int prev_data = g_controller_data_count;
    uint8_t* short_hdr = (uint8_t*)malloc(5);
    ASSERT_NE(NULL, short_hdr);
    short_hdr[0] = HCI_EVENT_GATTSERVICE_META;
    short_hdr[1] = 3;
    short_hdr[2] = GATTSERVICE_SUBEVENT_HID_REPORT;
    little_endian_store_16(short_hdr, 3, 0x0015);
    uni_bt_le_on_hci_event_gattservice_meta(short_hdr, 5);
    free(short_hdr);
    EXPECT_EQ(prev_data, g_controller_data_count);

    // Claim report_len = 40 when only 2 payload bytes exist (size = 11 -> size - 9 = 2):
    uint8_t* trunc_rpt = (uint8_t*)malloc(11);
    ASSERT_NE(NULL, trunc_rpt);
    trunc_rpt[0] = HCI_EVENT_GATTSERVICE_META;
    trunc_rpt[1] = 9;
    trunc_rpt[2] = GATTSERVICE_SUBEVENT_HID_REPORT;
    little_endian_store_16(trunc_rpt, 3, 0x0015);
    trunc_rpt[5] = 0;                          // service_index
    trunc_rpt[6] = 1;                          // report_id
    little_endian_store_16(trunc_rpt, 7, 40);  // report_len > (11 - 9)
    trunc_rpt[9] = 0x01;
    trunc_rpt[10] = 0x02;
    uni_bt_le_on_hci_event_gattservice_meta(trunc_rpt, 11);
    free(trunc_rpt);
    EXPECT_EQ(prev_data, g_controller_data_count);

    uni_hid_device_delete(d);
}

TEST(bt_bredr_remote_name_non_nul_248b_and_truncated_hci_sdp) {
    reset_test_fixture();

    // 1. Non-NUL-terminated 248-byte HCI_EVENT_REMOTE_NAME_REQUEST_COMPLETE (9B header + 248B name = 257B).
    bd_addr_t addr = {0x91, 0x02, 0x03, 0x04, 0x05, 0x06};
    uni_hid_device_t* d = uni_hid_device_create(addr);
    ASSERT_NE(NULL, d);
    uni_bt_conn_set_state(&d->conn, UNI_BT_CONN_STATE_DEVICE_READY);

    uint8_t* name_pkt = (uint8_t*)malloc(257);
    ASSERT_NE(NULL, name_pkt);
    name_pkt[0] = HCI_EVENT_REMOTE_NAME_REQUEST_COMPLETE;
    name_pkt[1] = 255;
    name_pkt[2] = 0x00;  // status = success
    reverse_bd_addr(addr, &name_pkt[3]);
    memset(&name_pkt[9], 'X', 248);  // Deliberately NO NUL byte!
    uni_bt_bredr_on_hci_remote_name_request_complete(0, name_pkt, 257);
    EXPECT_TRUE(uni_hid_device_has_name(d));
    EXPECT_EQ(HID_MAX_NAME_LEN - 1, strlen(d->name));
    EXPECT_EQ('X', d->name[0]);
    EXPECT_EQ('X', d->name[HID_MAX_NAME_LEN - 2]);
    EXPECT_EQ('\0', d->name[HID_MAX_NAME_LEN - 1]);

    // Truncated (< 9 bytes) remote name event must be rejected safely:
    uni_bt_bredr_on_hci_remote_name_request_complete(0, name_pkt, 8);
    free(name_pkt);

    // 2. Truncated HCI_EVENT_COMMAND_COMPLETE (5 bytes) and HCI_EVENT_USER_CONFIRMATION_REQUEST (10 bytes).
    uint8_t* cmd_short = (uint8_t*)malloc(5);
    ASSERT_NE(NULL, cmd_short);
    cmd_short[0] = HCI_EVENT_COMMAND_COMPLETE;
    cmd_short[1] = 3;
    cmd_short[2] = 1;
    little_endian_store_16(cmd_short, 3, 0x0c03);
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, cmd_short, 5);
    free(cmd_short);

    uint8_t* ssp_short = (uint8_t*)malloc(10);
    ASSERT_NE(NULL, ssp_short);
    memset(ssp_short, 0, 10);
    ssp_short[0] = HCI_EVENT_USER_CONFIRMATION_REQUEST;
    ssp_short[1] = 8;
    uni_bt_packet_handler(HCI_EVENT_PACKET, 0, ssp_short, 10);
    free(ssp_short);

    // 3. Truncated SDP_EVENT_QUERY_ATTRIBUTE_VALUE (10 bytes < 11) in both HID and PID SDP handlers.
    uni_bt_sdp_set_device_for_test(d);
    uint8_t* sdp_short = (uint8_t*)malloc(10);
    ASSERT_NE(NULL, sdp_short);
    memset(sdp_short, 0, 10);
    sdp_short[0] = SDP_EVENT_QUERY_ATTRIBUTE_VALUE;
    sdp_short[1] = 8;
    uni_handle_sdp_hid_query_result(HCI_EVENT_PACKET, 0, sdp_short, 10);
    uni_handle_sdp_pid_query_result(HCI_EVENT_PACKET, 0, sdp_short, 10);
    free(sdp_short);
    uni_bt_sdp_set_device_for_test(NULL);

    uni_hid_device_delete(d);
}

// ============================================================================
// Thread-safe uni_bt_*_safe() slot pool burst & reuse test
// ============================================================================

TEST(bt_safe_callback_burst_and_slot_reuse) {
    reset_test_fixture();

    // Ensure no leftover run-loop callbacks before starting.
    btstack_run_loop_base_execute_callbacks();
    ASSERT_EQ(NULL, btstack_run_loop_base_callbacks);

    // 1. Burst 12 safe calls (> CMD_CALLBACK_MAX = 8) before draining the BTstack run loop.
    // The first 8 calls must enqueue cleanly into the 8 static slots, and calls 9..12 must
    // be dropped rather than overwriting an in-flight btstack_linked_item_t node and creating
    // a cycle in btstack_run_loop_base_callbacks.
    for (int i = 0; i < 6; i++) {
        uni_bt_start_scanning_and_autoconnect_safe();
        uni_bt_stop_scanning_safe();
    }

    // Walk btstack_run_loop_base_callbacks with a bounded loop to verify acyclicity and exact count (8).
    int queued_count = 0;
    btstack_linked_item_t* it = (btstack_linked_item_t*)btstack_run_loop_base_callbacks;
    while (it != NULL && queued_count < 32) {
        queued_count++;
        it = it->next;
    }
    EXPECT_EQ(8, queued_count);
    EXPECT_EQ(NULL, it);

    // Drain all 8 queued callbacks; each slot must release its in_use flag.
    int prev_oob = g_oob_event_count;
    btstack_run_loop_base_execute_callbacks();
    EXPECT_EQ(NULL, btstack_run_loop_base_callbacks);
    EXPECT_EQ(prev_oob + 8, g_oob_event_count);
    EXPECT_FALSE(uni_bt_is_scanning());

    // 2. Verify all 8 slots were released and are reusable across the safe wrappers
    // (BLE service name/password/enable and allowlist add/remove/list/enable).
    bd_addr_t addr1 = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x01};
    bd_addr_t addr2 = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x02};

    uni_bt_service_set_name_safe("SafeName");
    uni_bt_service_set_password_safe("safepass");
    uni_bt_allowlist_add_addr_safe(addr1);
    uni_bt_allowlist_add_addr_safe(addr2);
    uni_bt_allowlist_set_enabled_safe(true);
    uni_bt_allowlist_list_safe();
    uni_bt_allowlist_remove_addr_safe(addr2);
    uni_bt_start_scanning_and_autoconnect_safe();

    // All 8 slots should be queued again cleanly.
    queued_count = 0;
    it = (btstack_linked_item_t*)btstack_run_loop_base_callbacks;
    while (it != NULL && queued_count < 32) {
        queued_count++;
        it = it->next;
    }
    EXPECT_EQ(8, queued_count);
    EXPECT_EQ(NULL, it);

    btstack_run_loop_base_execute_callbacks();
    EXPECT_EQ(NULL, btstack_run_loop_base_callbacks);

    EXPECT_EQ(0, strcmp("SafeName", uni_bt_service_get_name()));
    EXPECT_TRUE(uni_bt_service_is_password_required());
    EXPECT_TRUE(uni_bt_allowlist_is_enabled());
    EXPECT_TRUE(uni_bt_allowlist_is_allowed_addr(addr1));
    EXPECT_FALSE(uni_bt_allowlist_is_allowed_addr(addr2));
    EXPECT_TRUE(uni_bt_is_scanning());

    // Clean up scanning and service state for any subsequent tests.
    uni_bt_stop_scanning_safe();
    uni_bt_service_set_password_safe("");
    uni_bt_service_set_name_safe("Bluepad32");
    uni_bt_allowlist_set_enabled_safe(false);
    btstack_run_loop_base_execute_callbacks();
    EXPECT_FALSE(uni_bt_is_scanning());
    EXPECT_FALSE(uni_bt_service_is_password_required());
    EXPECT_FALSE(uni_bt_allowlist_is_enabled());
}

// ============================================================================
// Main Test Runner
// ============================================================================

int main(void) {
    btstack_memory_init();
    btstack_run_loop_init(btstack_run_loop_posix_get_instance());
    uni_property_init();
    hci_init(&g_dummy_transport, NULL);
    l2cap_init();
    uni_hid_device_setup();
    uni_bt_allowlist_init();
    uni_virtual_device_init();

    RUN_TEST(bt_setup_state_machine_full_walk);
    RUN_TEST(bt_gap_inquiry_result_with_rssi_and_cod_filter);
    RUN_TEST(bt_l2cap_channel_opened_psm_routing_and_error_cleanup);
    RUN_TEST(bt_l2cap_incoming_connection_accept_and_decline);
    RUN_TEST(bt_sdp_pid_and_hid_query_result_chunks_and_truncation);
    RUN_TEST(bt_le_adv_report_64byte_name_overflow_regression);
    RUN_TEST(bt_bredr_l2cap_data_packet_strips_header_and_routes);
    RUN_TEST(bt_disconnect_cleans_up_device);
    RUN_TEST(bt_sdp_query_abort_on_disconnect_and_failure_b5);
    RUN_TEST(bt_le_pnp_id_att_error_status_guard_b6);
    RUN_TEST(bt_le_setup_legacy_pairing_steam_controller_regression);
    RUN_TEST(bredr_l2cap_data_packet_bounds_and_orphan_channel);
    RUN_TEST(le_hogp_truncated_packet_and_discovery_bounds);
    RUN_TEST(bt_service_device_lifecycle_and_att_write_validation);
    RUN_TEST(bt_le_connection_and_hids_failure_resumes_scanning);
    RUN_TEST(bt_sdp_query_attribute_value_oob_data_offset_guard);
    RUN_TEST(bt_le_adv_detection_switch2_and_steam_triton);
    RUN_TEST(bt_le_dis_done_custom_gatt_routing_bypasses_hogp);
    RUN_TEST(bt_le_switch2_gatt_state_machine_and_teardown);
    RUN_TEST(bt_le_steam_triton_gatt_state_machine_and_teardown);
    RUN_TEST(bt_service_custom_name_adv_scan_rsp_and_ac0d_gatt);
    RUN_TEST(bt_service_password_auth_gate_ac0e_and_session_lifecycle);
    RUN_TEST(bt_service_custom_mappings_ac0f_and_ac06_roundtrip);
    RUN_TEST(bt_service_allowed_hid_types_ac10_and_discovery_prefilter);
    RUN_TEST(bt_allowlist_rejects_zero_addr_when_enforced);
    RUN_TEST(bt_service_ignores_master_role_and_survives_deinit_with_pending_indication);
    RUN_TEST(bt_bredr_duplicate_inquiry_and_timer_rearm_safety);
    RUN_TEST(bt_le_scan_params_and_short_hid_report);
    RUN_TEST(bt_bredr_remote_name_non_nul_248b_and_truncated_hci_sdp);
    RUN_TEST(bt_safe_callback_burst_and_slot_reuse);

    return test_summary();
}
