// SPDX-License-Identifier: Apache-2.0
// Copyright 2022 Ricardo Quesada
// http://retro.moe/unijoysticle2

/*
 * Based on SmallyMouse2 by Simon Inns
 * https://github.com/simoninns/SmallyMouse2
 */
#include "uni_mouse_quadrature.h"

#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <driver/gpio.h>
#include <driver/gptimer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include "uni_gpio.h"
#include "uni_log.h"
#include "uni_property.h"

// Probably I could use a smaller divider, and only do "1 tick per 80us".
// That would work Ok except that it will lose resolution when we divide "128 steps by delta".
// APB clock runs at 80Mhz.
//   Option A:
//   80Mhz / 80 = 1Mhz = tick every 1us
// #define TIMER_DIVIDER (80)
// #define TICKS_PER_80US (80)  // How many ticks are in 80us
// #define ONE_SECOND (1000000)
//
//   Option B:
//   80Mhz / 6400 = 12500Hz = tick every 80us
#define TIMER_RESOLUTION_HZ (12500)
#define TICKS_PER_80US (1)  // How many ticks are in 80us, with 12500Hz resolution
#define ONE_SECOND (12500)
#define IDLE_RELOAD_TICKS (ONE_SECOND * 60)

#define TASK_TIMER_STACK_SIZE (4096)
#define TASK_TIMER_PRIO (10)

// Quadrature phases
#define QUADRATURE_PHASES 4

// Helper to pack port and encoder indexes into a single argument for a task.
#define PACK_TIMER_ARG(port, encoder) ((void*)(uintptr_t)(((uint32_t)(port) << 16) | (uint32_t)(encoder)))

enum direction {
    PHASE_DIRECTION_NEG,
    PHASE_DIRECTION_POS,
};

// A mouse has two encoders.
struct quadrature_state {
    // Current direction
    enum direction dir;
    // Current value
    int32_t value;
    // Current quadrature phase
    int phase;

    // GPIOs used
    struct uni_mouse_quadrature_encoder_gpios gpios;
};

struct init_task_ctx {
    SemaphoreHandle_t done_sem;
    bool ok;
};

static portMUX_TYPE s_quad_spinlock = portMUX_INITIALIZER_UNLOCKED;

static struct quadrature_state s_quadratures[UNI_MOUSE_QUADRATURE_PORT_MAX][UNI_MOUSE_QUADRATURE_ENCODER_MAX];
// Cache to prevent enabling/disabling timers that were already enabled/disabled
static bool timer_started[UNI_MOUSE_QUADRATURE_PORT_MAX];

static gptimer_handle_t s_gptimers[UNI_MOUSE_QUADRATURE_PORT_MAX][UNI_MOUSE_QUADRATURE_ENCODER_MAX];
static TaskHandle_t volatile s_timer_tasks[UNI_MOUSE_QUADRATURE_PORT_MAX][UNI_MOUSE_QUADRATURE_ENCODER_MAX];
static SemaphoreHandle_t s_task_done_sems[UNI_MOUSE_QUADRATURE_PORT_MAX][UNI_MOUSE_QUADRATURE_ENCODER_MAX];
static atomic_bool s_stop_requested;

// "Scale factor" for mouse movement. To make the mouse move faster or slower.
// Bigger means slower movement.
static float s_scale_factor;

static bool initialized;

// Quadrature phase outputs for GPIO A and B.
// Index is the phase (0-3).
static const int phase_to_a[] = {0, 1, 1, 0};
static const int phase_to_b[] = {0, 0, 1, 1};

// Advances one quadrature encoder step and updates its A/B GPIO levels.
static void process_quadrature(struct quadrature_state* q) {
    int32_t value;
    int phase;
    int gpio_a;
    int gpio_b;

    taskENTER_CRITICAL(&s_quad_spinlock);
    if (q->value <= 0) {
        taskEXIT_CRITICAL(&s_quad_spinlock);
        return;
    }
    q->value--;

    if (q->dir == PHASE_DIRECTION_NEG) {
        q->phase = (q->phase - 1 + QUADRATURE_PHASES) % QUADRATURE_PHASES;
    } else /* PHASE_DIRECTION_POS */ {
        q->phase = (q->phase + 1) % QUADRATURE_PHASES;
    }

    value = q->value;
    phase = q->phase;
    gpio_a = q->gpios.a;
    gpio_b = q->gpios.b;
    taskEXIT_CRITICAL(&s_quad_spinlock);

    int a = phase_to_a[phase];
    int b = phase_to_b[phase];

    uni_gpio_set_level((gpio_num_t)gpio_a, a);
    uni_gpio_set_level((gpio_num_t)gpio_b, b);
    logd("value: %" PRId32 ", quadrature phase: %d, a=%d, b=%d (%d,%d)\n", value, phase, a, b, gpio_a, gpio_b);
}

// This function is the entry point for each of the timer tasks.
static void timer_task(void* arg) {
    uint32_t task_arg = (uint32_t)(uintptr_t)arg;
    uint16_t port_idx = (task_arg >> 16);
    uint16_t encoder_idx = (task_arg & 0xffff);

    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (atomic_load(&s_stop_requested)) {
            break;
        }
        process_quadrature(&s_quadratures[port_idx][encoder_idx]);
    }

    if (s_task_done_sems[port_idx][encoder_idx] != NULL) {
        xSemaphoreGive(s_task_done_sems[port_idx][encoder_idx]);
    }
    vTaskDelete(NULL);
}

static bool IRAM_ATTR timer_handler(gptimer_handle_t timer, const gptimer_alarm_event_data_t* edata, void* user_ctx) {
    ARG_UNUSED(timer);
    ARG_UNUSED(edata);
    uint32_t task_arg = (uint32_t)(uintptr_t)user_ctx;
    uint16_t port_idx = (task_arg >> 16);
    uint16_t encoder_idx = (task_arg & 0xffff);

    BaseType_t high_task_awoken = pdFALSE;
    TaskHandle_t task = s_timer_tasks[port_idx][encoder_idx];
    if (task != NULL) {
        vTaskNotifyGiveFromISR(task, &high_task_awoken);
    }
    return (high_task_awoken == pdTRUE);
}

// Stops/deletes all GPTimers first (halting ISRs), then cooperatively shuts down all timer tasks.
static void cleanup_quadrature_resources(void) {
    // ESP-IDF gptimer state machine requires an enabled timer to be stopped (if running)
    // and disabled before gptimer_del_timer() is called; otherwise deletion fails with ESP_ERR_INVALID_STATE.
    for (int i = 0; i < UNI_MOUSE_QUADRATURE_PORT_MAX; i++) {
        for (int j = 0; j < UNI_MOUSE_QUADRATURE_ENCODER_MAX; j++) {
            if (s_gptimers[i][j] == NULL) {
                continue;
            }
            if (timer_started[i]) {
                esp_err_t err = gptimer_stop(s_gptimers[i][j]);
                if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
                    loge("%s: gptimer_stop(%d,%d) failed: %d\n", __func__, i, j, err);
                }
            }
            esp_err_t err = gptimer_disable(s_gptimers[i][j]);
            if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
                loge("%s: gptimer_disable(%d,%d) failed: %d\n", __func__, i, j, err);
            }
            err = gptimer_del_timer(s_gptimers[i][j]);
            if (err != ESP_OK) {
                loge("%s: gptimer_del_timer(%d,%d) failed: %d\n", __func__, i, j, err);
            }
            s_gptimers[i][j] = NULL;
        }
        timer_started[i] = false;
    }

    // Cooperatively stop every timer task so none are externally deleted while holding a log/UART mutex.
    atomic_store(&s_stop_requested, true);
    for (int i = 0; i < UNI_MOUSE_QUADRATURE_PORT_MAX; i++) {
        for (int j = 0; j < UNI_MOUSE_QUADRATURE_ENCODER_MAX; j++) {
            TaskHandle_t task = s_timer_tasks[i][j];
            if (task != NULL) {
                xTaskNotifyGive(task);
            }
        }
    }
    for (int i = 0; i < UNI_MOUSE_QUADRATURE_PORT_MAX; i++) {
        for (int j = 0; j < UNI_MOUSE_QUADRATURE_ENCODER_MAX; j++) {
            if (s_timer_tasks[i][j] != NULL) {
                if (s_task_done_sems[i][j] != NULL) {
                    xSemaphoreTake(s_task_done_sems[i][j], portMAX_DELAY);
                }
                s_timer_tasks[i][j] = NULL;
            }
            if (s_task_done_sems[i][j] != NULL) {
                vSemaphoreDelete(s_task_done_sems[i][j]);
                s_task_done_sems[i][j] = NULL;
            }
        }
    }
    atomic_store(&s_stop_requested, false);
}

static void init_from_cpu_task(void* pvParameters) {
    struct init_task_ctx* ctx = (struct init_task_ctx*)pvParameters;
    bool ok = true;

    // From ESP-IDF documentation:
    // "Register Timer interrupt handler, the handler is an ISR.
    // The handler will be attached to the same CPU core that this function is running on."

    /* Select and initialize basic parameters of the timer */
    gptimer_config_t timer_config = {
        .clk_src = GPTIMER_CLK_SRC_DEFAULT,
        .direction = GPTIMER_COUNT_DOWN,
        .resolution_hz = TIMER_RESOLUTION_HZ,
    };

    gptimer_event_callbacks_t cbs = {
        .on_alarm = timer_handler,
    };

    gptimer_alarm_config_t alarm_config = {
        .alarm_count = 0,
        .reload_count = IDLE_RELOAD_TICKS,
        .flags.auto_reload_on_alarm = true,
    };

    for (int i = 0; i < UNI_MOUSE_QUADRATURE_PORT_MAX && ok; i++) {
        for (int j = 0; j < UNI_MOUSE_QUADRATURE_ENCODER_MAX && ok; j++) {
            void* arg = PACK_TIMER_ARG(i, j);
            char name[32];

            s_task_done_sems[i][j] = xSemaphoreCreateBinary();
            if (s_task_done_sems[i][j] == NULL) {
                loge("%s: Failed to create done semaphore (%d,%d)\n", __func__, i, j);
                ok = false;
                break;
            }

            // Create timer task before registering callbacks and enabling the timer so
            // s_timer_tasks[i][j] is always valid before any ISR can fire.
            TaskHandle_t task_handle = NULL;
            snprintf(name, sizeof(name), "bp.quad.timer%d%c", i, (j == 0) ? 'H' : 'V');
            if (xTaskCreatePinnedToCore(timer_task, name, TASK_TIMER_STACK_SIZE, arg, TASK_TIMER_PRIO, &task_handle,
                                        xPortGetCoreID()) != pdPASS) {
                loge("%s: Failed to create timer task %s\n", __func__, name);
                ok = false;
                break;
            }
            s_timer_tasks[i][j] = task_handle;

            esp_err_t err = gptimer_new_timer(&timer_config, &s_gptimers[i][j]);
            if (err != ESP_OK) {
                loge("%s: gptimer_new_timer(%d,%d) failed: %d\n", __func__, i, j, err);
                ok = false;
                break;
            }
            err = gptimer_register_event_callbacks(s_gptimers[i][j], &cbs, arg);
            if (err != ESP_OK) {
                loge("%s: gptimer_register_event_callbacks(%d,%d) failed: %d\n", __func__, i, j, err);
                ok = false;
                break;
            }
            err = gptimer_enable(s_gptimers[i][j]);
            if (err != ESP_OK) {
                loge("%s: gptimer_enable(%d,%d) failed: %d\n", __func__, i, j, err);
                ok = false;
                break;
            }
            err = gptimer_set_alarm_action(s_gptimers[i][j], &alarm_config);
            if (err != ESP_OK) {
                loge("%s: gptimer_set_alarm_action(%d,%d) failed: %d\n", __func__, i, j, err);
                ok = false;
                break;
            }
            err = gptimer_set_raw_count(s_gptimers[i][j], IDLE_RELOAD_TICKS);
            if (err != ESP_OK) {
                loge("%s: gptimer_set_raw_count(%d,%d) failed: %d\n", __func__, i, j, err);
                ok = false;
                break;
            }
        }
    }

    if (!ok) {
        cleanup_quadrature_resources();
    }

    ctx->ok = ok;
    xSemaphoreGive(ctx->done_sem);

    // Kill itself
    vTaskDelete(NULL);
}

// Schedules quadrature timer ticks for an encoder based on the incoming mouse delta.
static void process_update(struct quadrature_state* q, int64_t delta) {
    // If there is no update, set timer to update less frequently.
    uint64_t count_value = IDLE_RELOAD_TICKS;

    if (delta != 0) {
        int64_t abs_delta = (delta < 0) ? -delta : delta;
        int64_t scaled_value = abs_delta * 10;
        if (scaled_value > INT32_MAX) {
            scaled_value = INT32_MAX;
        }
        int32_t new_value = (int32_t)scaled_value;
        enum direction new_dir = (delta < 0) ? PHASE_DIRECTION_NEG : PHASE_DIRECTION_POS;

        // Don't update the phase, it should start from the previous phase.
        // Don't assume BT mouse reports come regularly in 125Hz, we may need to continue
        // to pulse at the current speed for longer, hence * 10.
        float scale;
        taskENTER_CRITICAL(&s_quad_spinlock);
        q->value = new_value;
        q->dir = new_dir;
        scale = s_scale_factor;
        taskEXIT_CRITICAL(&s_quad_spinlock);

        // SmallyMouse2 mentions that 100-120 reports are received per second.
        // According to my test, they are ~90, which is in the same order.
        // For simplicity, I'll use 100. It means that, at most, reports are received
        // every 10ms (1 second / 100 reports = 10ms per report).
        //
        // "delta" is a "somewhat normalized" value that goes from 0 to 127.
        // So we should split 10 milliseconds (ms) in 128 steps = ~80 microseconds (us).
        // That's good because the minimum "ISR" in ESP32 is 50us.
        // So the ESP32 timer is configured as:
        // - down timer
        // - ticks every 1us
        // - when it reaches 0, triggers the ISR.
        //
        // But a quadrature has 4 states (hence the name). So takes 4 "ticks" to have
        // complete "state.", which is represented with "s_scale_factor",
        // kind of "hand tuned" so that the mice movement feels "good" (to me).
        //
        // The smaller "units" is, the faster the mouse moves.
        //
        // But to avoid a "division" in the mouse driver, and a multiplication here,
        // (which will lose precision), we just use a "s_scale_factor" of 1 instead of 4,
        // and we don't divide by 4 here.
        // Alternative: Do not divide the time, and use a constant "tick" time. But if we do so,
        // the movement will have "jank".
        // Perhaps for small deltas we can have a predefined "count_value time".
        //
        // s_scale_factor is used as a divisor to honor the "scale" name:
        // smaller numbers make it slower, high number faster
        if (!isfinite(scale) || scale <= 0.0f) {
            scale = 1.0f;
        }
        float max_ticks = (float)(128 * TICKS_PER_80US);
        float delta_f = (float)abs_delta;
        float denom = delta_f * scale;
        float units_f;
        if (!isfinite(denom) || denom <= 0.0f) {
            units_f = (float)IDLE_RELOAD_TICKS;
        } else {
            units_f = max_ticks / denom;
        }
        if (!isfinite(units_f) || units_f > (float)IDLE_RELOAD_TICKS) {
            units_f = (float)IDLE_RELOAD_TICKS;
        } else if (units_f < (float)TICKS_PER_80US) {
            units_f = (float)TICKS_PER_80US;
        }
        count_value = (uint64_t)roundf(units_f);
        if (count_value < TICKS_PER_80US) {
            count_value = TICKS_PER_80US;
        } else if (count_value > IDLE_RELOAD_TICKS) {
            count_value = IDLE_RELOAD_TICKS;
        }
    }

    // Find which timer corresponds to this quadrature state.
    int port_idx = (q - &s_quadratures[0][0]) / UNI_MOUSE_QUADRATURE_ENCODER_MAX;
    int encoder_idx = (q - &s_quadratures[0][0]) % UNI_MOUSE_QUADRATURE_ENCODER_MAX;

    gptimer_alarm_config_t alarm_config = {
        .alarm_count = 0,
        .reload_count = count_value,
        .flags.auto_reload_on_alarm = true,
    };
    esp_err_t err = gptimer_set_alarm_action(s_gptimers[port_idx][encoder_idx], &alarm_config);
    if (err != ESP_OK) {
        loge("%s: gptimer_set_alarm_action(%d,%d) failed: %d\n", __func__, port_idx, encoder_idx, err);
    }
    err = gptimer_set_raw_count(s_gptimers[port_idx][encoder_idx], count_value);
    if (err != ESP_OK) {
        loge("%s: gptimer_set_raw_count(%d,%d) failed: %d\n", __func__, port_idx, encoder_idx, err);
    }
}

void uni_mouse_quadrature_init(int cpu_id) {
    if (initialized) {
        return;
    }

    memset(s_quadratures, 0, sizeof(s_quadratures));
    atomic_store(&s_stop_requested, false);

    for (int i = 0; i < UNI_MOUSE_QUADRATURE_PORT_MAX; i++) {
        timer_started[i] = false;
        for (int j = 0; j < UNI_MOUSE_QUADRATURE_ENCODER_MAX; j++) {
            s_quadratures[i][j].gpios.a = GPIO_NUM_NC;
            s_quadratures[i][j].gpios.b = GPIO_NUM_NC;
            s_gptimers[i][j] = NULL;
            s_timer_tasks[i][j] = NULL;
            s_task_done_sems[i][j] = NULL;
        }
    }

    // Default value that can be overridden from the console
    (void)uni_mouse_quadrature_get_scale_factor();

    struct init_task_ctx ctx = {
        .done_sem = xSemaphoreCreateBinary(),
        .ok = false,
    };
    if (ctx.done_sem == NULL) {
        loge("%s: Failed to create init semaphore\n", __func__);
        return;
    }

    // Create init task on the target CPU and wait until all timers and tasks are ready.
    if (xTaskCreatePinnedToCore(init_from_cpu_task, "uni.init_timers", TASK_TIMER_STACK_SIZE, &ctx, TASK_TIMER_PRIO,
                                NULL, cpu_id) != pdPASS) {
        loge("%s: Failed to create init task on CPU %d\n", __func__, cpu_id);
        vSemaphoreDelete(ctx.done_sem);
        return;
    }

    xSemaphoreTake(ctx.done_sem, portMAX_DELAY);
    vSemaphoreDelete(ctx.done_sem);

    if (!ctx.ok) {
        loge("%s: Timer/task initialization failed\n", __func__);
        return;
    }

    initialized = true;
}

void uni_mouse_quadrature_setup_port(int port_idx,
                                     struct uni_mouse_quadrature_encoder_gpios h,
                                     struct uni_mouse_quadrature_encoder_gpios v) {
    if (port_idx < 0 || port_idx >= UNI_MOUSE_QUADRATURE_PORT_MAX) {
        loge("%s: Invalid port idx=%d\n", __func__, port_idx);
        return;
    }
    taskENTER_CRITICAL(&s_quad_spinlock);
    s_quadratures[port_idx][UNI_MOUSE_QUADRATURE_ENCODER_H].gpios = h;
    s_quadratures[port_idx][UNI_MOUSE_QUADRATURE_ENCODER_V].gpios = v;
    taskEXIT_CRITICAL(&s_quad_spinlock);
}

void uni_mouse_quadrature_deinit(void) {
    if (!initialized)
        return;

    cleanup_quadrature_resources();
    initialized = false;
}

void uni_mouse_quadrature_start(int port_idx) {
    if (!initialized) {
        loge("%s: Error, Not initialized\n", __func__);
        return;
    }

    if (port_idx < 0 || port_idx >= UNI_MOUSE_QUADRATURE_PORT_MAX) {
        loge("%s: Invalid port idx=%d\n", __func__, port_idx);
        return;
    }

    if (timer_started[port_idx])
        return;

    for (int j = 0; j < UNI_MOUSE_QUADRATURE_ENCODER_MAX; j++) {
        esp_err_t err = gptimer_start(s_gptimers[port_idx][j]);
        if (err != ESP_OK) {
            loge("%s: gptimer_start(%d,%d) failed: %d\n", __func__, port_idx, j, err);
            for (int k = 0; k < j; k++) {
                esp_err_t stop_err = gptimer_stop(s_gptimers[port_idx][k]);
                if (stop_err != ESP_OK) {
                    loge("%s: rollback gptimer_stop(%d,%d) failed: %d\n", __func__, port_idx, k, stop_err);
                }
            }
            return;
        }
    }

    timer_started[port_idx] = true;
}

void uni_mouse_quadrature_pause(int port_idx) {
    if (!initialized) {
        loge("%s: Error, Not initialized\n", __func__);
        return;
    }

    if (port_idx < 0 || port_idx >= UNI_MOUSE_QUADRATURE_PORT_MAX) {
        loge("%s: Invalid port idx=%d\n", __func__, port_idx);
        return;
    }

    if (!timer_started[port_idx])
        return;

    bool all_stopped = true;
    for (int j = 0; j < UNI_MOUSE_QUADRATURE_ENCODER_MAX; j++) {
        esp_err_t err = gptimer_stop(s_gptimers[port_idx][j]);
        if (err != ESP_OK) {
            loge("%s: gptimer_stop(%d,%d) failed: %d\n", __func__, port_idx, j, err);
            all_stopped = false;
        }
    }

    if (all_stopped) {
        timer_started[port_idx] = false;
    }
}

// Should be called everytime that mouse report is received.
void uni_mouse_quadrature_update(int port_idx, int32_t dx, int32_t dy) {
    if (!initialized) {
        loge("%s: Error, Not initialized\n", __func__);
        return;
    }
    if (port_idx < 0 || port_idx >= UNI_MOUSE_QUADRATURE_PORT_MAX) {
        loge("%s: Invalid port idx=%d\n", __func__, port_idx);
        return;
    }
    process_update(&s_quadratures[port_idx][UNI_MOUSE_QUADRATURE_ENCODER_H], (int64_t)dx);
    // Invert delta Y so that mouse goes the right direction.
    // This is based on empiric evidence. Also, it seems that SmallyMouse is doing the same thing
    process_update(&s_quadratures[port_idx][UNI_MOUSE_QUADRATURE_ENCODER_V], -(int64_t)dy);
}

void uni_mouse_quadrature_set_scale_factor(float scale) {
    if (!isfinite(scale) || scale <= 0.0f) {
        loge("%s: Invalid scale factor=%f, must be finite and > 0\n", __func__, scale);
        return;
    }
    uni_property_value_t value;
    value.f32 = scale;

    taskENTER_CRITICAL(&s_quad_spinlock);
    s_scale_factor = scale;
    taskEXIT_CRITICAL(&s_quad_spinlock);

    uni_property_set(UNI_PROPERTY_IDX_MOUSE_SCALE, value);
}

float uni_mouse_quadrature_get_scale_factor(void) {
    uni_property_value_t value = uni_property_get(UNI_PROPERTY_IDX_MOUSE_SCALE);
    float scale = (isfinite(value.f32) && value.f32 > 0.0f) ? value.f32 : 1.0f;

    taskENTER_CRITICAL(&s_quad_spinlock);
    s_scale_factor = scale;
    taskEXIT_CRITICAL(&s_quad_spinlock);

    return scale;
}
