// SPDX-License-Identifier: Apache-2.0
// Copyright 2022 Ricardo Quesada
// http://retro.moe/unijoysticle2

// Unijoysticle C64 platform
// Paddle code from:
// https://github.com/LeifBloomquist/JoystickEmulator/blob/master/Arduino/PaddleEmulator/PaddleEmulator.ino

#include "platform/uni_platform_unijoysticle_c64.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <argtable3/argtable3.h>
#include <esp_console.h>
#include <esp_err.h>
#include <esp_rom_sys.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include "sdkconfig.h"

#include "platform/uni_platform_unijoysticle.h"
#include "uni_common.h"
#include "uni_gpio.h"
#include "uni_log.h"
#include "uni_property.h"

#define TASK_SYNC_IRQ_PRIO (9)
#define uS_MIN 3
#define uS_MAX 243  // Larger values cause the interrupt to take too long

// CPU where the Pot task runs
#define POT_TASK_CPU 1

enum {
    EVENT_SYNC_IRQ_0,
    EVENT_SYNC_IRQ_1,
    EVENT_SYNC_STOP,
};

struct pot_mode_task_ctx {
    uni_platform_unijoysticle_c64_pot_mode_t mode;
    SemaphoreHandle_t done_sem;
};

static volatile bool pot_x_leads = true;  // if false, y leads
static volatile uint16_t pot_x_delay_us = uS_MAX;
static volatile uint16_t pot_y_delay_us = 0;

// --- Consts (ROM)

// Unijoysticle v2 C64 / Flash Party edition
static const struct uni_platform_unijoysticle_gpio_config gpio_config_univ2c64 = {
    .port_a = {GPIO_NUM_26, GPIO_NUM_18, GPIO_NUM_19, GPIO_NUM_23, GPIO_NUM_14, GPIO_NUM_33, GPIO_NUM_16},
    .port_b = {GPIO_NUM_27, GPIO_NUM_25, GPIO_NUM_32, GPIO_NUM_17, GPIO_NUM_13, GPIO_NUM_21, GPIO_NUM_22},
    .leds = {GPIO_NUM_5, GPIO_NUM_12, GPIO_NUM_15},
    .push_buttons = {{
                         .gpio = GPIO_NUM_34,
                         .callback = uni_platform_unijoysticle_on_push_button_mode_pressed,
                     },
#ifdef CONFIG_BLUEPAD32_UNIJOYSTICLE_ENABLE_SWAP_FOR_C64
                     // Flash Party edition should have this disabled
                     {
                         .gpio = GPIO_NUM_35,
                         .callback = uni_platform_unijoysticle_on_push_button_swap_pressed,
                     }},
#else
                     {
                         .gpio = -1,
                         .callback = NULL,
                     }},
#endif
    .sync_irq = {GPIO_NUM_36, GPIO_NUM_39},
};

// Keep them in the order of the defines
static const char* const c64_pot_modes[] = {
    "invalid",   // UNI_PLATFORM_UNIJOYSTICLE_C64_POT_MODE_INVALID
    "3buttons",  // UNI_PLATFORM_UNIJOYSTICLE_C64_POT_MODE_3BUTTONS
    "5buttons",  // UNI_PLATFORM_UNIJOYSTICLE_C64_POT_MODE_5BUTTONS
    "rumble",    // UNI_PLATFORM_UNIJOYSTICLE_C64_POT_MODE_RUMBLE
    "paddle",    // UNI_PLATFORM_UNIJOYSTICLE_C64_POT_MODE_PADDLE
};
_Static_assert(ARRAY_SIZE(c64_pot_modes) == UNI_PLATFORM_UNIJOYSTICLE_C64_POT_MODE_COUNT,
               "c64_pot_modes size mismatch");
_Static_assert(UNI_PLATFORM_UNIJOYSTICLE_C64_POT_MODE_COUNT <= 0xff,
               "uni_platform_unijoysticle_c64_pot_mode_t must fit in uint8_t");

// Globals to the file (RAM)
static StaticSemaphore_t s_pot_mode_mutex_buf;
static SemaphoreHandle_t s_pot_mode_mutex;
static EventGroupHandle_t s_sync_irq_group;
static SemaphoreHandle_t s_sync_task_done_sem;
static TaskHandle_t s_sync_task;
static atomic_int s_pot_mode = UNI_PLATFORM_UNIJOYSTICLE_C64_POT_MODE_INVALID;

static struct {
    struct arg_str* value;
    struct arg_end* end;
} c64_pot_mode_args;

static btstack_context_callback_registration_t syncirq_callback_registration[UNI_PLATFORM_UNIJOYSTICLE_SYNC_IRQ_MAX];

//
// Helpers
//

static void set_c64_pot_mode_to_nvs(int mode) {
    uni_property_value_t value;
    value.u8 = mode;

    uni_property_set(UNI_PROPERTY_IDX_UNI_C64_POT_MODE, value);
    logi("Done\n");
}

static int get_c64_pot_mode_from_nvs(void) {
    uni_property_value_t value;

    value = uni_property_get(UNI_PROPERTY_IDX_UNI_C64_POT_MODE);
    return value.u8;
}

static void enable_rumble_callback(void* context) {
    int seat = (int)(uintptr_t)context;
    uni_hid_device_t* d;

    for (int i = 0; i < CONFIG_BLUEPAD32_MAX_DEVICES; i++) {
        d = uni_hid_device_get_instance_for_idx(i);
        if (!uni_bt_conn_is_connected(&d->conn))
            continue;
        uni_platform_unijoysticle_instance_t* ins = uni_platform_unijoysticle_get_instance(d);
        // Use mask instead of == since Rumble should be active when the gamepad is in Twin Stick Mode.
        if ((ins->seat & seat) == 0)
            continue;
        if (d->report_parser.play_dual_rumble != NULL)
            d->report_parser.play_dual_rumble(d, 0 /* delayed start ms */, 30 /* duration ms */,
                                              0x80 /* weak magnitude */, 0x40 /* strong magnitude */);
    }
}

static void sync_irq_event_task(void* arg) {
    ARG_UNUSED(arg);
    // timeout of 100s
    const TickType_t xTicksToWait = pdMS_TO_TICKS(100000);
    while (true) {
        EventBits_t bits =
            xEventGroupWaitBits(s_sync_irq_group, BIT(EVENT_SYNC_IRQ_0) | BIT(EVENT_SYNC_IRQ_1) | BIT(EVENT_SYNC_STOP),
                                pdTRUE, pdFALSE, xTicksToWait);

        // timeout ?
        if (bits == 0)
            continue;

        if (bits & BIT(EVENT_SYNC_STOP))
            break;

        // EVENT_SYNC_IRQ_ events come from the C64.
        // They should be considered "hi" events.
        if (bits & BIT(EVENT_SYNC_IRQ_0)) {
            syncirq_callback_registration[0].callback = &enable_rumble_callback;
            syncirq_callback_registration[0].context = (void*)(uintptr_t)(GAMEPAD_SEAT_A);
            btstack_run_loop_execute_on_main_thread(&syncirq_callback_registration[0]);
        }

        if (bits & BIT(EVENT_SYNC_IRQ_1)) {
            syncirq_callback_registration[1].callback = &enable_rumble_callback;
            syncirq_callback_registration[1].context = (void*)(uintptr_t)(GAMEPAD_SEAT_B);
            btstack_run_loop_execute_on_main_thread(&syncirq_callback_registration[1]);
        }
    }

    if (s_sync_task_done_sem != NULL) {
        xSemaphoreGive(s_sync_task_done_sem);
    }
    vTaskDelete(NULL);
}

static IRAM_ATTR void gpio_isr_handler_sync(void* arg) {
    int sync_idx = (int)(uintptr_t)arg;
    BaseType_t xHigherPriorityTaskWoken = pdFALSE;

    xEventGroupSetBitsFromISR(s_sync_irq_group, BIT(sync_idx), &xHigherPriorityTaskWoken);
    if (xHigherPriorityTaskWoken == pdTRUE)
        portYIELD_FROM_ISR();
}

static inline void delay_us(uint32_t delay) {
    esp_rom_delay_us(delay);
}

// Not marked IRAM_ATTR because gpio_set_level() is flash-resident when CONFIG_GPIO_CTRL_FUNC_IN_IRAM is unset.
static void gpio_isr_handler_paddle(void* arg) {
    ARG_UNUSED(arg);
    // From:
    // https://github.com/LeifBloomquist/JoystickEmulator/blob/master/Arduino/PaddleEmulator/PaddleEmulator.ino
    bool x_leads = pot_x_leads;
    uint16_t x_delay = pot_x_delay_us;
    uint16_t y_delay = pot_y_delay_us;

    // Clamp total delay (220us discharge + first_delay + second_delay <= 463us) within the 512us SID window.
    uint16_t first_delay = x_leads ? x_delay : y_delay;
    uint16_t second_delay = x_leads ? y_delay : x_delay;
    if (first_delay > uS_MAX) {
        first_delay = uS_MAX;
    }
    if (second_delay > (uint16_t)(uS_MAX - first_delay)) {
        second_delay = (uint16_t)(uS_MAX - first_delay);
    }

    gpio_set_level(GPIO_NUM_16, 1);
    gpio_set_level(GPIO_NUM_33, 1);

    // Wait while the SID discharges the capacitor.
    // According to the spec, this should be 320 microseconds.
    // With function overhead and so on, this seems about right.
    delay_us(220);

    // Now, delay the amount required to represent the desired values.
    if (x_leads) {
        delay_us(first_delay);
        gpio_set_level(GPIO_NUM_16, 0);
        delay_us(second_delay);  // This is a delta!
        gpio_set_level(GPIO_NUM_33, 0);
    } else {
        delay_us(first_delay);
        gpio_set_level(GPIO_NUM_33, 0);
        delay_us(second_delay);  // This is a delta!
        gpio_set_level(GPIO_NUM_16, 0);
    }
}

static void disable_sync_irq_pin(gpio_num_t gpio) {
    if (gpio == -1) {
        return;
    }
    gpio_config_t io_conf = {
        .intr_type = GPIO_INTR_DISABLE,
        .mode = GPIO_MODE_INPUT,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pin_bit_mask = BIT64(gpio),
    };
    ESP_ERROR_CHECK(gpio_config(&io_conf));
    esp_err_t err = gpio_isr_handler_remove(gpio);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        loge("unijoysticle c64: gpio_isr_handler_remove(%d) failed: %d\n", gpio, err);
    }
}

static void set_gpio_level_for_pot_c64(gpio_num_t gpio_num, bool level) {
    uni_platform_unijoysticle_c64_pot_mode_t mode = (uni_platform_unijoysticle_c64_pot_mode_t)atomic_load(&s_pot_mode);

    if (mode == UNI_PLATFORM_UNIJOYSTICLE_C64_POT_MODE_3BUTTONS ||
        mode == UNI_PLATFORM_UNIJOYSTICLE_C64_POT_MODE_5BUTTONS) {
        // C64 uses pull-ups for Pot-x, Pot-y, so the value needs to be "inverted" to be off.
        uni_gpio_set_level(gpio_num, !level);
    } else if (mode == UNI_PLATFORM_UNIJOYSTICLE_C64_POT_MODE_RUMBLE) {
        // Leave it disabled to allow the SYNC to reach ESP32 without interference.
        uni_gpio_set_level(gpio_num, level);
    } else if (mode == UNI_PLATFORM_UNIJOYSTICLE_C64_POT_MODE_PADDLE) {
        // do nothing
    } else {
        loge("unijoysticle: unsupported pot_level mode: %d\n", mode);
    }
}

static void apply_idle_pot_levels(void) {
    set_gpio_level_for_pot_c64(gpio_config_univ2c64.port_a[UNI_PLATFORM_UNIJOYSTICLE_JOY_BUTTON2], 0);
    set_gpio_level_for_pot_c64(gpio_config_univ2c64.port_a[UNI_PLATFORM_UNIJOYSTICLE_JOY_BUTTON3], 0);
    set_gpio_level_for_pot_c64(gpio_config_univ2c64.port_b[UNI_PLATFORM_UNIJOYSTICLE_JOY_BUTTON2], 0);
    set_gpio_level_for_pot_c64(gpio_config_univ2c64.port_b[UNI_PLATFORM_UNIJOYSTICLE_JOY_BUTTON3], 0);
}

static void set_pot_mode_from_cpu(void* arg) {
    // From ESP-IDF documentation:
    // "Register Timer interrupt handler, the handler is an ISR.
    // The handler will be attached to the same CPU core that this function is running on."
    struct pot_mode_task_ctx* ctx = (struct pot_mode_task_ctx*)arg;
    uni_platform_unijoysticle_c64_pot_mode_t mode = ctx->mode;
    uni_platform_unijoysticle_c64_pot_mode_t prev_mode =
        (uni_platform_unijoysticle_c64_pot_mode_t)atomic_load(&s_pot_mode);

    if (prev_mode == mode) {
        goto exit;
    }

    // Tear down previous mode resources before configuring the new mode.
    if (prev_mode == UNI_PLATFORM_UNIJOYSTICLE_C64_POT_MODE_PADDLE) {
        disable_sync_irq_pin(gpio_config_univ2c64.sync_irq[0]);
    } else if (prev_mode == UNI_PLATFORM_UNIJOYSTICLE_C64_POT_MODE_RUMBLE) {
        for (int i = 0; i < UNI_PLATFORM_UNIJOYSTICLE_SYNC_IRQ_MAX; i++) {
            disable_sync_irq_pin(gpio_config_univ2c64.sync_irq[i]);
        }
        if (s_sync_task != NULL) {
            xEventGroupSetBits(s_sync_irq_group, BIT(EVENT_SYNC_STOP));
            if (s_sync_task_done_sem != NULL) {
                xSemaphoreTake(s_sync_task_done_sem, portMAX_DELAY);
            }
            s_sync_task = NULL;
        }
    }

    gpio_config_t io_conf = {0};

    if (mode == UNI_PLATFORM_UNIJOYSTICLE_C64_POT_MODE_3BUTTONS ||
        mode == UNI_PLATFORM_UNIJOYSTICLE_C64_POT_MODE_5BUTTONS) {
        // Nothing extra to initialize; previous mode resources were torn down above.
    } else if (mode == UNI_PLATFORM_UNIJOYSTICLE_C64_POT_MODE_RUMBLE) {
        if (s_sync_irq_group == NULL) {
            s_sync_irq_group = xEventGroupCreate();
        }
        if (s_sync_task_done_sem == NULL) {
            s_sync_task_done_sem = xSemaphoreCreateBinary();
        }
        if (s_sync_irq_group == NULL || s_sync_task_done_sem == NULL) {
            loge("unijoysticle c64: failed to allocate sync IRQ primitives\n");
            goto exit;
        }

        xEventGroupClearBits(s_sync_irq_group, BIT(EVENT_SYNC_IRQ_0) | BIT(EVENT_SYNC_IRQ_1) | BIT(EVENT_SYNC_STOP));
        (void)xSemaphoreTake(s_sync_task_done_sem, 0);

        if (xTaskCreatePinnedToCore(sync_irq_event_task, "bp.uni.sync_irq", 2048, NULL, TASK_SYNC_IRQ_PRIO,
                                    &s_sync_task, POT_TASK_CPU) != pdPASS) {
            loge("unijoysticle c64: failed to create sync_irq_event_task\n");
            s_sync_task = NULL;
            goto exit;
        }

        // Sync IRQs
        for (int i = 0; i < UNI_PLATFORM_UNIJOYSTICLE_SYNC_IRQ_MAX; i++) {
            gpio_num_t gpio = gpio_config_univ2c64.sync_irq[i];
            if (gpio == -1)
                continue;

            // Set Interrupt handler
            io_conf.intr_type = GPIO_INTR_NEGEDGE;
            io_conf.mode = GPIO_MODE_INPUT;
            io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
            // GPIOs 34~39 don't have internal Pull-up resistors.
            io_conf.pull_up_en = (gpio < GPIO_NUM_34) ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE;
            io_conf.pin_bit_mask = BIT64(gpio);
            ESP_ERROR_CHECK(gpio_config(&io_conf));
            // "i" must match EVENT_SYNC_IRQ_0, etc.
            ESP_ERROR_CHECK(gpio_isr_handler_add(gpio, gpio_isr_handler_sync, (void*)(uintptr_t)i));
        }
    } else if (mode == UNI_PLATFORM_UNIJOYSTICLE_C64_POT_MODE_PADDLE) {
        // Sync IRQs
        gpio_num_t gpio = gpio_config_univ2c64.sync_irq[0];
        if (gpio != -1) {
            // Set Interrupt handler
            io_conf.intr_type = GPIO_INTR_NEGEDGE;
            io_conf.mode = GPIO_MODE_INPUT;
            io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
            // GPIOs 34~39 don't have internal Pull-up resistors.
            io_conf.pull_up_en = (gpio < GPIO_NUM_34) ? GPIO_PULLUP_ENABLE : GPIO_PULLUP_DISABLE;
            io_conf.pin_bit_mask = BIT64(gpio);
            ESP_ERROR_CHECK(gpio_config(&io_conf));
            ESP_ERROR_CHECK(gpio_isr_handler_add(gpio, gpio_isr_handler_paddle, (void*)(uintptr_t)0));
        }
    } else {
        loge("unijoysticle: unsupported gamepad mode: %d\n", mode);
        goto exit;
    }

    atomic_store(&s_pot_mode, (int)mode);
    if (get_c64_pot_mode_from_nvs() != (int)mode) {
        set_c64_pot_mode_to_nvs(mode);
    }
    apply_idle_pot_levels();

exit:
    xSemaphoreGive(ctx->done_sem);
    // Kill itself
    vTaskDelete(NULL);
}

static void print_c64_pot_mode(void) {
    int mode = get_c64_pot_mode_from_nvs();

    if (mode < 0 || mode >= UNI_PLATFORM_UNIJOYSTICLE_C64_POT_MODE_COUNT) {
        logi("Invalid C64 Pot mode: %d\n", mode);
        return;
    }

    logi("%s\n", c64_pot_modes[mode]);
}

static int cmd_c64_pot_mode(int argc, char** argv) {
    int nerrors = arg_parse(argc, argv, (void**)&c64_pot_mode_args);
    if (nerrors != 0) {
        arg_print_errors(stderr, c64_pot_mode_args.end, argv[0]);

        // Don't treat as error, just print current value.
        print_c64_pot_mode();
        return 0;
    }

    int mode = 0;

    if (strcmp(c64_pot_mode_args.value->sval[0], "3buttons") == 0) {
        mode = UNI_PLATFORM_UNIJOYSTICLE_CMD_SET_C64_POT_MODE_3BUTTONS;
    } else if (strcmp(c64_pot_mode_args.value->sval[0], "5buttons") == 0) {
        mode = UNI_PLATFORM_UNIJOYSTICLE_CMD_SET_C64_POT_MODE_5BUTTONS;
    } else if (strcmp(c64_pot_mode_args.value->sval[0], "rumble") == 0) {
        mode = UNI_PLATFORM_UNIJOYSTICLE_CMD_SET_C64_POT_MODE_RUMBLE;
    } else if (strcmp(c64_pot_mode_args.value->sval[0], "paddle") == 0) {
        mode = UNI_PLATFORM_UNIJOYSTICLE_CMD_SET_C64_POT_MODE_PADDLE;
    } else {
        loge("Invalid C64 Pot mode: : %s\n", c64_pot_mode_args.value->sval[0]);
        loge("Valid values: '3buttons', '5buttons', 'rumble' or 'paddle'\n");
        return 1;
    }

    uni_platform_unijoysticle_run_cmd(mode);
    return 0;
}

static void process_5button(uni_hid_device_t* d, uni_gamepad_seat_t seat, uint8_t misc_buttons) {
    ARG_UNUSED(d);
    if (misc_buttons & MISC_BUTTON_SELECT) {
        if (seat & GAMEPAD_SEAT_A) {
            uni_gpio_set_level(gpio_config_univ2c64.port_a[UNI_PLATFORM_UNIJOYSTICLE_JOY_UP], 1);
            uni_gpio_set_level(gpio_config_univ2c64.port_a[UNI_PLATFORM_UNIJOYSTICLE_JOY_DOWN], 1);
        }
        if (seat & GAMEPAD_SEAT_B) {
            uni_gpio_set_level(gpio_config_univ2c64.port_b[UNI_PLATFORM_UNIJOYSTICLE_JOY_UP], 1);
            uni_gpio_set_level(gpio_config_univ2c64.port_b[UNI_PLATFORM_UNIJOYSTICLE_JOY_DOWN], 1);
        }
    }

    // "Start" buttons
    if (misc_buttons & MISC_BUTTON_START) {
        if (seat & GAMEPAD_SEAT_A) {
            uni_gpio_set_level(gpio_config_univ2c64.port_a[UNI_PLATFORM_UNIJOYSTICLE_JOY_LEFT], 1);
            uni_gpio_set_level(gpio_config_univ2c64.port_a[UNI_PLATFORM_UNIJOYSTICLE_JOY_RIGHT], 1);
        }
        if (seat & GAMEPAD_SEAT_B) {
            uni_gpio_set_level(gpio_config_univ2c64.port_b[UNI_PLATFORM_UNIJOYSTICLE_JOY_LEFT], 1);
            uni_gpio_set_level(gpio_config_univ2c64.port_b[UNI_PLATFORM_UNIJOYSTICLE_JOY_RIGHT], 1);
        }
    }
}

static void process_paddle(uni_hid_device_t* d, uni_gamepad_seat_t seat, uint8_t misc_buttons) {
    ARG_UNUSED(d);
    ARG_UNUSED(seat);
    ARG_UNUSED(misc_buttons);
#if 0
    // Disabled

    // A 1:1 mapping actually works pretty well.  If tweaking/scaling is required, do it here.
    int delay_x = (1024 - gp->brake) / 4;
    int delay_y = (1024 - gp->throttle) / 4;

    // Now the trick to keep everything in one interrupt.  Use the other delay as a delta!
    if (delay_x < delay_y) {
        pot_x_leads = true;
        delay_y -= delay_x;
    } else {
        pot_x_leads = false;
        delay_x -= delay_y;
    }

    if (delay_x > uS_MAX)
        delay_x = uS_MAX;
    else if (delay_x < uS_MIN)
        delay_x = uS_MIN;

    if (delay_y > uS_MAX)
        delay_y = uS_MAX;
    else if (delay_y < uS_MIN)
        delay_y = uS_MIN;

    pot_x_delay_us = delay_x;
    pot_y_delay_us = delay_y;
#endif
}

//
// Variant overrides
//

static void on_init_complete_c64(void) {
    int mode = get_c64_pot_mode_from_nvs();
    if (mode <= UNI_PLATFORM_UNIJOYSTICLE_C64_POT_MODE_INVALID ||
        mode >= UNI_PLATFORM_UNIJOYSTICLE_C64_POT_MODE_COUNT) {
        loge("unijoysticle c64: invalid NVS pot mode %d, defaulting to 3buttons\n", mode);
        mode = UNI_PLATFORM_UNIJOYSTICLE_C64_POT_MODE_3BUTTONS;
    }

    uni_platform_unijoysticle_c64_set_pot_mode((uni_platform_unijoysticle_c64_pot_mode_t)mode);
}

static bool process_gamepad_misc_buttons_c64(uni_hid_device_t* d, uni_gamepad_seat_t seat, uint8_t misc_buttons) {
    uni_platform_unijoysticle_c64_pot_mode_t mode = (uni_platform_unijoysticle_c64_pot_mode_t)atomic_load(&s_pot_mode);

    // Return true only if "select" and/or "start" were processed.
    if (mode == UNI_PLATFORM_UNIJOYSTICLE_C64_POT_MODE_5BUTTONS) {
        process_5button(d, seat, misc_buttons);
        return true;
    }

    if (mode == UNI_PLATFORM_UNIJOYSTICLE_C64_POT_MODE_PADDLE) {
        process_paddle(d, seat, misc_buttons);
    }

    return false;
}

static void register_console_cmds_c64(void) {
    c64_pot_mode_args.value =
        arg_str1(NULL, NULL, "<mode>", "valid options: '3buttons', '5buttons', 'rumble' or 'paddle'");
    c64_pot_mode_args.end = arg_end(2);

    const esp_console_cmd_t c64_pot_mode = {
        .command = "c64_pot_mode",
        .help =
            "Get/Set C64 Pot mode.\n"
            "  Default: 3buttons",
        .hint = NULL,
        .func = &cmd_c64_pot_mode,
        .argtable = &c64_pot_mode_args,
    };

    ESP_ERROR_CHECK(esp_console_cmd_register(&c64_pot_mode));
}

//
// Public
//

void uni_platform_unijoysticle_c64_set_pot_mode(uni_platform_unijoysticle_c64_pot_mode_t mode) {
    if (mode <= UNI_PLATFORM_UNIJOYSTICLE_C64_POT_MODE_INVALID ||
        mode >= UNI_PLATFORM_UNIJOYSTICLE_C64_POT_MODE_COUNT) {
        loge("unijoysticle c64: invalid pot mode: %d\n", mode);
        return;
    }

    if (s_pot_mode_mutex == NULL) {
        s_pot_mode_mutex = xSemaphoreCreateMutexStatic(&s_pot_mode_mutex_buf);
    }

    xSemaphoreTake(s_pot_mode_mutex, portMAX_DELAY);

    struct pot_mode_task_ctx ctx = {
        .mode = mode,
        .done_sem = xSemaphoreCreateBinary(),
    };
    if (ctx.done_sem == NULL) {
        loge("unijoysticle c64: failed to create pot mode semaphore\n");
        xSemaphoreGive(s_pot_mode_mutex);
        return;
    }

    if (xTaskCreatePinnedToCore(set_pot_mode_from_cpu, "bp.uni.init_pot", 4096, &ctx, TASK_SYNC_IRQ_PRIO, NULL,
                                POT_TASK_CPU) != pdPASS) {
        loge("unijoysticle c64: failed to create pot mode task\n");
        vSemaphoreDelete(ctx.done_sem);
        xSemaphoreGive(s_pot_mode_mutex);
        return;
    }

    xSemaphoreTake(ctx.done_sem, portMAX_DELAY);
    vSemaphoreDelete(ctx.done_sem);
    xSemaphoreGive(s_pot_mode_mutex);
}

void uni_platform_unijoysticle_c64_version(void) {
    int mode = get_c64_pot_mode_from_nvs();
    if (mode < 0 || mode >= UNI_PLATFORM_UNIJOYSTICLE_C64_POT_MODE_COUNT) {
        logi("\tPot mode: invalid (%d)\n", mode);
        return;
    }
    logi("\tPot mode: %s\n", c64_pot_modes[mode]);
}

const struct uni_platform_unijoysticle_variant* uni_platform_unijoysticle_c64_create_variant(void) {
    if (s_pot_mode_mutex == NULL) {
        s_pot_mode_mutex = xSemaphoreCreateMutexStatic(&s_pot_mode_mutex_buf);
    }

    static const struct uni_platform_unijoysticle_variant variant = {
        .name = "2 C64",
        .gpio_config = &gpio_config_univ2c64,
        .flags = 0, /* Quadrature mouse not supported */
        .supported_modes =
            UNI_PLATFORM_UNIJOYSTICLE_GAMEPAD_MODE_NORMAL | UNI_PLATFORM_UNIJOYSTICLE_GAMEPAD_MODE_TWINSTICK,
        .print_version = uni_platform_unijoysticle_c64_version,
        .on_init_complete = on_init_complete_c64,
        .register_console_cmds = register_console_cmds_c64,
        .process_gamepad_misc_buttons = process_gamepad_misc_buttons_c64,
        .set_gpio_level_for_pot = set_gpio_level_for_pot_c64,
        .preferred_seat_for_mouse = GAMEPAD_SEAT_A,
        .preferred_seat_for_joystick = GAMEPAD_SEAT_B,
    };

    return &variant;
}
