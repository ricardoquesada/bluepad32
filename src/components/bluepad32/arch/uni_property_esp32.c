// SPDX-License-Identifier: Apache-2.0
// Copyright 2023 Ricardo Quesada
// http://retro.moe/unijoysticle2

#include "uni_property.h"

#include <string.h>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <nvs.h>
#include <nvs_flash.h>

#include "uni_log.h"

#define PROPERTY_STRING_MAX_LEN 128

static const char STORAGE_NAMESPACE[] = "bp32";

static StaticSemaphore_t s_property_mutex_buf;
static SemaphoreHandle_t s_property_mutex;
static char s_str_ret[PROPERTY_STRING_MAX_LEN];

// Uses NVS for storage. Used in all ESP32 Bluepad32 platforms.

void uni_property_set_with_property(const uni_property_t* p, uni_property_value_t value) {
    nvs_handle_t nvs_handle;
    esp_err_t err;
    bool handle_open = false;

    if (!p) {
        loge("Cannot set invalid property\n");
        return;
    }

    if (p->flags & UNI_PROPERTY_FLAG_READ_ONLY) {
        loge("Cannot set READ_ONLY property: '%s'\n", p->name);
        return;
    }

    if (s_property_mutex != NULL) {
        xSemaphoreTake(s_property_mutex, portMAX_DELAY);
    }

    err = nvs_open(STORAGE_NAMESPACE, NVS_READWRITE, &nvs_handle);
    if (err != ESP_OK) {
        loge("Could not open readwrite NVS storage, key: %s, err=%#x\n", p->name, err);
        goto out;
    }
    handle_open = true;

    switch (p->type) {
        case UNI_PROPERTY_TYPE_BOOL:
            err = nvs_set_u8(nvs_handle, p->name, (value.u8 != 0) ? 1 : 0);
            break;
        case UNI_PROPERTY_TYPE_U8:
            err = nvs_set_u8(nvs_handle, p->name, value.u8);
            break;
        case UNI_PROPERTY_TYPE_U32:
            err = nvs_set_u32(nvs_handle, p->name, value.u32);
            break;
        case UNI_PROPERTY_TYPE_FLOAT:
            err = nvs_set_u32(nvs_handle, p->name, value.u32);
            break;
        case UNI_PROPERTY_TYPE_STRING:
            if (!value.str) {
                loge("uni_property_set_with_property: NULL string for %s\n", p->name);
                err = ESP_ERR_INVALID_ARG;
                break;
            }
            if (strlen(value.str) + 1 > PROPERTY_STRING_MAX_LEN) {
                loge("uni_property_set_with_property: string too long for %s (max %d bytes)\n", p->name,
                     PROPERTY_STRING_MAX_LEN - 1);
                err = ESP_ERR_INVALID_SIZE;
                break;
            }
            err = nvs_set_str(nvs_handle, p->name, value.str);
            break;
        default:
            loge("uni_property_set_with_property: unsupported type %d\n", p->type);
            err = ESP_ERR_INVALID_ARG;
            break;
    }

    if (err != ESP_OK) {
        loge("Could not store '%s' in NVS, err=%#x\n", p->name, err);
        goto out;
    }

    err = nvs_commit(nvs_handle);
    if (err != ESP_OK) {
        loge("Could not commit '%s' in NVS, err=%#x\n", p->name, err);
    }

out:
    if (handle_open) {
        nvs_close(nvs_handle);
    }
    if (s_property_mutex != NULL) {
        xSemaphoreGive(s_property_mutex);
    }
}

uni_property_value_t uni_property_get_with_property(const uni_property_t* p) {
    nvs_handle_t nvs_handle;
    esp_err_t err;
    // Zero-initialize the entire union so any error path returns deterministic 0/NULL across all widths.
    uni_property_value_t ret;
    size_t str_len = sizeof(s_str_ret);
    bool handle_open = false;

    memset(&ret, 0, sizeof(ret));
    if (!p) {
        loge("Cannot get invalid property\n");
        return ret;
    }

    if (s_property_mutex != NULL) {
        xSemaphoreTake(s_property_mutex, portMAX_DELAY);
    }

    err = nvs_open(STORAGE_NAMESPACE, NVS_READONLY, &nvs_handle);
    if (err != ESP_OK) {
        // Might be valid if no bp32 keys were stored
        logd("Could not open readonly NVS storage, key:'%s'\n", p->name);
        ret = p->default_value;
        goto out;
    }
    handle_open = true;

    switch (p->type) {
        case UNI_PROPERTY_TYPE_BOOL: {
            uint8_t raw = 0;
            err = nvs_get_u8(nvs_handle, p->name, &raw);
            if (err == ESP_OK) {
                ret.boolean = (raw != 0);
            }
            break;
        }
        case UNI_PROPERTY_TYPE_U8:
            err = nvs_get_u8(nvs_handle, p->name, &ret.u8);
            break;
        case UNI_PROPERTY_TYPE_U32:
            err = nvs_get_u32(nvs_handle, p->name, &ret.u32);
            break;
        case UNI_PROPERTY_TYPE_FLOAT:
            err = nvs_get_u32(nvs_handle, p->name, &ret.u32);
            break;
        case UNI_PROPERTY_TYPE_STRING:
            ret.str = s_str_ret;
            memset(s_str_ret, 0, sizeof(s_str_ret));
            err = nvs_get_str(nvs_handle, p->name, s_str_ret, &str_len);
            break;
        default:
            loge("uni_property_get_with_property: unsupported type %d\n", p->type);
            err = ESP_ERR_INVALID_ARG;
            break;
    }

    if (err != ESP_OK) {
        // Might be valid if the key was not previously stored.
        logd("could not read property '%s' from NVS, err=%#x\n", p->name, err);
        ret = p->default_value;
    }

out:
    if (handle_open) {
        nvs_close(nvs_handle);
    }
    if (s_property_mutex != NULL) {
        xSemaphoreGive(s_property_mutex);
    }
    return ret;
}

void uni_property_init(void) {
    if (s_property_mutex == NULL) {
        s_property_mutex = xSemaphoreCreateMutexStatic(&s_property_mutex_buf);
    }

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        logi("Erasing flash\n");
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    uni_property_init_debug();
}
