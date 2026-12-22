// SPDX-License-Identifier: Apache-2.0
// Copyright 2023 Ricardo Quesada
// http://retro.moe/unijoysticle2

#include "bt/uni_bt_allowlist.h"

#include "sdkconfig.h"

#include "uni_common.h"
#include "uni_log.h"
#include "uni_property.h"

static bd_addr_t addr_allow_list[CONFIG_BLUEPAD32_MAX_ALLOWLIST];
static bool enforced = false;
static const bd_addr_t zero_addr = {0, 0, 0, 0, 0, 0};

//
// Private functions
//
static void update_allowlist_to_property(void) {
    // Convert binary address to a string list
    // Example of a list of two elements:
    // 00:22:33:44:55:66,11:AB:8B:99:44:8A
    uni_property_value_t val;

    char str[128];

    str[0] = 0;

    for (size_t i = 0; i < ARRAY_SIZE(addr_allow_list); i++) {
        if (bd_addr_cmp(addr_allow_list[i], zero_addr) == 0)
            continue;
        char* tmp_str = bd_addr_to_str(addr_allow_list[i]);
        // Append address and comma safely.
        // It consumes 18 bytes. 128 bytes is enough for ~7 addresses.
        size_t offset = strlen(str);
        snprintf(str + offset, sizeof(str) - offset, "%s,", tmp_str);
    }

    val.str = str;
    uni_property_set(UNI_PROPERTY_IDX_ALLOWLIST_LIST, val);
}

static bool is_address_in_allowlist(bd_addr_t addr) {
    // Reject the all-zero BD_ADDR since `zero_addr` is reserved as the empty-slot sentinel.
    if (bd_addr_cmp(addr, zero_addr) == 0)
        return false;

    for (size_t i = 0; i < ARRAY_SIZE(addr_allow_list); i++) {
        if (bd_addr_cmp(addr, addr_allow_list[i]) == 0)
            return true;
    }

    return false;
}

// Inserts `addr` into the in-memory `addr_allow_list` table.
// When `persist` is true, the updated table is serialized and written back to
// persistent property storage (NVS/TLV). When `persist` is false (used during
// boot-time hydration in `update_allowlist_from_property`), only the in-memory
// array is populated so the stored property string is not prematurely overwritten.
static bool add_addr_internal(bd_addr_t addr, bool persist) {
    // Reject the all-zero BD_ADDR since `zero_addr` is reserved as the empty-slot sentinel.
    if (bd_addr_cmp(addr, zero_addr) == 0)
        return false;
    // Don't add duplicate entries
    if (is_address_in_allowlist(addr))
        return false;

    for (size_t i = 0; i < ARRAY_SIZE(addr_allow_list); i++) {
        if (bd_addr_cmp(addr_allow_list[i], zero_addr) == 0) {
            bd_addr_copy(addr_allow_list[i], addr);
            if (persist)
                update_allowlist_to_property();
            return true;
        }
    }
    return false;
}

static void update_allowlist_from_property(void) {
    // Parses the comma-separated BD_ADDR list from persistent storage into `addr_allow_list`.
    uni_property_value_t val;
    bd_addr_t addr;
    size_t offset;
    size_t len;

    memset(addr_allow_list, 0, sizeof(addr_allow_list));

    val = uni_property_get(UNI_PROPERTY_IDX_ALLOWLIST_LIST);

    if (val.str == NULL)
        return;

    offset = 0;
    len = strlen(val.str);

    while (offset < len) {
        if (!sscanf_bd_addr(&val.str[offset], addr)) {
            loge("Failed to parse allowlist: '%s' ('%s')\n", &val.str[offset], val.str);
            return;
        }
        // Pass `persist = false` so adding the first address does not serialize a
        // 1-element list back to storage and clobber the remaining addresses in `val.str`.
        add_addr_internal(addr, false);
        // Each address takes 18 bytes:
        // 00:11:22:33:44:55,
        offset += 6 * 2 + 5 + 1;
    }
}

//
// Public functions
//
bool uni_bt_allowlist_is_allowed_addr(bd_addr_t addr) {
    // If not enforced, all addresses are allowed.
    if (!enforced)
        return true;

    return is_address_in_allowlist(addr);
}

bool uni_bt_allowlist_add_addr(bd_addr_t addr) {
    return add_addr_internal(addr, true);
}

bool uni_bt_allowlist_remove_addr(bd_addr_t addr) {
    if (bd_addr_cmp(addr, zero_addr) == 0)
        return false;

    for (size_t i = 0; i < ARRAY_SIZE(addr_allow_list); i++) {
        if (bd_addr_cmp(addr_allow_list[i], addr) == 0) {
            bd_addr_copy(addr_allow_list[i], zero_addr);
            update_allowlist_to_property();
            return true;
        }
    }
    return false;
}

bool uni_bt_allowlist_remove_all(void) {
    for (size_t i = 0; i < ARRAY_SIZE(addr_allow_list); i++) {
        bd_addr_copy(addr_allow_list[i], zero_addr);
    }
    update_allowlist_to_property();
    return true;
}

void uni_bt_allowlist_list(void) {
    logi("Bluetooth allowlist addresses:\n");
    for (size_t i = 0; i < ARRAY_SIZE(addr_allow_list); i++) {
        if (bd_addr_cmp(addr_allow_list[i], zero_addr) == 0)
            continue;
        logi(" - %s\n", bd_addr_to_str(addr_allow_list[i]));
    }
}

void uni_bt_allowlist_get_all(const bd_addr_t** addresses, int* total) {
    *addresses = addr_allow_list;
    *total = CONFIG_BLUEPAD32_MAX_ALLOWLIST;
}

bool uni_bt_allowlist_is_enabled(void) {
    return enforced;
}

void uni_bt_allowlist_set_enabled(bool enabled) {
    if (enabled == enforced)
        return;

    enforced = enabled;

    uni_property_value_t val;
    val.u8 = enforced;
    uni_property_set(UNI_PROPERTY_IDX_ALLOWLIST_ENABLED, val);
}

void uni_bt_allowlist_init(void) {
    uni_property_value_t val;

    // Whether it is enabled.
    val = uni_property_get(UNI_PROPERTY_IDX_ALLOWLIST_ENABLED);
    enforced = val.u8;

    // The list of allowed-list addresses.
    // Need to fetch it, even if it is not enabled.
    update_allowlist_from_property();

    logi("Bluetooth Allowlist: %s\n", enforced ? "Enabled" : "Disabled");
    if (enforced)
        uni_bt_allowlist_list();
}
