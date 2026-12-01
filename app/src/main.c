// Main program to build the application
// Has main(); does initialization and cleanup and perhaps some basic logic.

#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include "hal/cap_moisture.h"
#include "hal/joystick.h"
#include "hal/lcd.h"
#include "hal/relay.h"
#include "hal/button.h"
#include "settings.h"
#include "setup_mode.h"
#include "state.h"
#include "update_display.h"
#include "automatic.h"
#include "timed.h"
#include "debug_log.h"

typedef struct {
    joystick_hal_t joystick;
    cap_moisture_hal_t moisture;
    relay_hal_t *relay;
    lcd_hal_t lcd;
    bool joystick_initialized;
    bool moisture_initialized;
    bool lcd_initialized;
    bool button_initialized;
} app_hal_t;

// typedef struct {
//   bool watering;
//   bool soaking;              // Auto mode: waiting after a burst
//   uint32_t lastWaterTime;    // millis() of last watering
//   uint32_t waterStartTime;
//   uint32_t totalThisCycle;   // for the safety cutoff
// } state_t;


#define PUMP_RELAY_CHANNEL 0U

static volatile sig_atomic_t stop_requested = 0;

static void handle_sigint(int signal_number)
{
    (void)signal_number;
    stop_requested = 1;
}

static void cleanup_hal(app_hal_t *hal)
{
    if (hal->button_initialized)
        button_cleanup();
    if (hal->lcd_initialized) {
        lcd_hal_status_t status = lcd_hal_clear(&hal->lcd);
        if (status != LCD_HAL_OK)
            debug_log(stderr, "LCD clear: %s\n", lcd_hal_strerror(status));
        lcd_hal_cleanup(&hal->lcd);
    }
    if (hal->relay)
        relay_hal_deinit(hal->relay);
    if (hal->moisture_initialized)
        cap_moisture_hal_cleanup(&hal->moisture);
    if (hal->joystick_initialized)
        joystick_hal_cleanup(&hal->joystick);
}

static int init_hal(app_hal_t *hal)
{
    const char *device = "/dev/spidev0.0";
    const uint32_t speed_hz = 250000;
    const relay_hal_config_t relay_config = {
        .lines = {
            { "/dev/gpiochip2", 8 },
            { "/dev/gpiochip1", 33 },
            { "/dev/gpiochip1", 41 },
            { "/dev/gpiochip0", 7 },
        },
        .active_low = true,
    };
    const lcd_hal_config_t lcd_config = {
        .device = LCD_HAL_DEFAULT_DEVICE,
        .address = LCD_HAL_DEFAULT_ADDRESS,
    };

    hal->relay = NULL;
    hal->joystick_initialized = false;
    hal->moisture_initialized = false;
    hal->lcd_initialized = false;
    hal->button_initialized = false;

    if (joystick_hal_init(&hal->joystick, device, speed_hz) != 0) {
        debug_log(stderr, "Joystick init failed\n");
        return 1;
    }
    hal->joystick_initialized = true;

    if (cap_moisture_hal_init(&hal->moisture, device, speed_hz) != 0) {
        debug_log(stderr, "Moisture sensor init failed\n");
        cleanup_hal(hal);
        return 1;
    }
    hal->moisture_initialized = true;

    relay_status_t relay_status = relay_hal_init(&relay_config, &hal->relay);
    if (relay_status != RELAY_OK) {
        debug_log(stderr, "Relay init: %s\n", relay_hal_strerror(relay_status));
        cleanup_hal(hal);
        return 1;
    }

    lcd_hal_status_t lcd_status = lcd_hal_init(&hal->lcd, &lcd_config);
    if (lcd_status != LCD_HAL_OK) {
        debug_log(stderr, "LCD init: %s\n", lcd_hal_strerror(lcd_status));
        cleanup_hal(hal);
        return 1;
    }
    hal->lcd_initialized = true;

    button_init();
    hal->button_initialized = true;
    return 0;
}

static bool any_watering(const state_t *states)
{
    for (int i = 0; i < MAX_PLANTS; i++)
        if (states[i].watering)
            return true;
    return false;
}

static void reset_state(state_t *st)
{
    memset(st, 0, sizeof *st);
    st->lastWaterTime = (uint32_t)time(NULL);
}

/* Returns non-zero on a fatal error (pump won't switch, or SPI is dead). */
static int update_plant(app_hal_t *hal, const settings_t *ps, state_t *st,
                        int *moisture, unsigned int plant)
{
    if (ps->mode == MODE_AUTO) {
        int m = cap_moisture_hal_read_channel(&hal->moisture, plant);
        if (m < 0) {
            debug_log(stderr, "[main][P%u] moisture read failed\n", plant + 1);
            return -1;
        }
        *moisture = m;
        return automatic_update(ps, st, &hal->moisture, hal->relay, plant, moisture);
    }
    return timed_update(ps, st, hal->relay, plant);
}

int main(void)
{
    struct sigaction action = {0};
    action.sa_handler = handle_sigint;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, NULL) != 0) {
        perror("sigaction");
        return 1;
    }

    if (setenv("TZ", "America/Vancouver", 1) != 0)
        debug_log(stderr, "Could not set timezone to America/Vancouver\n");
    tzset();

    app_hal_t hal = {0};
    app_settings_t settings;
    state_t state[MAX_PLANTS];
    int moisture[MAX_PLANTS];
    joystick_pos_t position = {0};
    bool input_was_pressed = false;

    for (int i = 0; i < MAX_PLANTS; i++) {
        reset_state(&state[i]);
        moisture[i] = -1;
    }

    if (init_hal(&hal) != 0)
        return 1;

    app_settings_set_defaults(&settings);

    const setup_mode_ctx_t setup_ctx = {
        .joystick = &hal.joystick,
        .lcd      = &hal.lcd,
        .relay    = hal.relay,
        .stop_requested = &stop_requested,
    };

    debug_log(stdout, "Plant Waterer Software Starting!!\n");

    while (!stop_requested) {
        /* Don't sample setup controls while ANY pump is running (relay noise). */
        bool input_now = !any_watering(state) &&
                         setup_mode_input_active(&hal.joystick, &position);

        if (input_now && !input_was_pressed) {
            debug_log(stdout, "Input detected, entering setup\n");
            if (setup_mode_run(&setup_ctx, &settings) != 0)
                break;   /* stop requested or pump failed to shut off */

            /* EEPROM save goes here once you add it */
            for (int i = 0; i < MAX_PLANTS; i++) {
                reset_state(&state[i]);
                moisture[i] = -1;
            }
            input_now = true;   /* don't treat the final SELECT as a new event */
        }
        input_was_pressed = input_now;

        bool failed = false;
        for (int i = 0; i < MAX_PLANTS; i++) {
            if (!settings.plant[i].enabled)
                continue;

            /* One pump at a time: an idle plant waits while another is running. */
            if (!state[i].watering && any_watering(state))
                continue;

            if (update_plant(&hal, &settings.plant[i], &state[i],
                             &moisture[i], (unsigned int)i) != 0) {
                failed = true;
                break;
            }
        }
        if (failed)
            break;

        update_display(&hal.lcd, &settings, state, moisture);
        usleep(50 * 1000);
    }

    
    cleanup_hal(&hal);   /* relay_hal_deinit -> all_off */
    return 0;
}