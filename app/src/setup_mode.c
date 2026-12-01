#include "setup_mode.h"

#include <stdio.h>
#include <unistd.h>

#include "hal/button.h"
#include "debug_log.h"

typedef enum {
    EV_NONE,
    EV_UP,
    EV_DOWN,
    EV_LEFT,
    EV_RIGHT,
    EV_SELECT
} ui_event_t;

static const char *event_name(ui_event_t event)
{
    switch (event) {
    case EV_UP:     return "UP";
    case EV_DOWN:   return "DOWN";
    case EV_LEFT:   return "LEFT";
    case EV_RIGHT:  return "RIGHT";
    case EV_SELECT: return "SELECT";
    case EV_NONE:   return "NONE";
    }
    return "UNKNOWN";
}

static void debug_print_settings(const char *label, unsigned int plant,
                                const settings_t *settings)
{
    debug_log(stdout, "[setup][P%u] %s: mode=%s freq=%u %s duration=%u sec "
               "moisture_threshold=%u burst=%u sec soak=%u sec max=%u sec\n",
              plant + 1,
              label,
              settings->mode == MODE_AUTO ? "AUTO" : "TIMED",
              (unsigned int)settings->freqValue,
              settings->freqUnit == UNIT_MIN
                  ? "MIN"
                  : settings->freqUnit == UNIT_HOUR ? "HOUR" : "DAY",
              (unsigned int)settings->durationSec,
              (unsigned int)settings->moistureThreshold,
              (unsigned int)settings->burstSec,
              (unsigned int)settings->soakDelaySec,
              (unsigned int)settings->maxWaterSec);
}

/* ---------- input ---------- */

bool setup_mode_input_active(joystick_hal_t *joystick, joystick_pos_t *pos)
{
    if (button_is_button_pressed()) {
        usleep(20 * 1000);
        if (button_is_button_pressed())
            return true;
    }

    if (joystick_hal_read(joystick, pos) == 0 && pos->direction != NO_DIR)
        return true;

    return false;
}

/* Instantaneous read of the inputs (button has priority). */
static ui_event_t ui_read_raw(const setup_mode_ctx_t *ctx)
{
    if (button_is_button_pressed())
        return EV_SELECT;

    joystick_pos_t pos = {0};
    if (joystick_hal_read(ctx->joystick, &pos) == 0) {
        switch (pos.direction) {
        case UP:    return EV_UP;
        case DOWN:  return EV_DOWN;
        case LEFT:  return EV_LEFT;
        case RIGHT: return EV_RIGHT;
        default:    break;
        }
    }
    return EV_NONE;
}

#define RELEASE_STABLE_MS 50
#define PRESS_CONFIRM_MS  30

/* Returns only after inputs have read "idle" continuously for RELEASE_STABLE_MS */
static void wait_for_stable_release(const setup_mode_ctx_t *ctx)
{
    unsigned int quiet = 0;
    while (quiet < RELEASE_STABLE_MS && !*ctx->stop_requested) {
        if (ui_read_raw(ctx) == EV_NONE)
            quiet += 10;
        else
            quiet = 0;              /* any activity restarts the timer */
        usleep(10 * 1000);
    }
}

/* Blocks until one input event. A held direction auto-repeats. */
static ui_event_t ui_wait_event(const setup_mode_ctx_t *ctx, unsigned int plant)
{
    static ui_event_t held = EV_NONE;
    static bool repeating = false;

    if (*ctx->stop_requested)
        return EV_NONE;

    if (held != EV_NONE && held != EV_SELECT) {
        unsigned int delay_ms = repeating ? 80 : 400;
        bool still_held = true;

        for (unsigned int t = 0; t < delay_ms; t += 10) {
            if (*ctx->stop_requested)
                return EV_NONE;
            usleep(10 * 1000);
            if (ui_read_raw(ctx) != held) {
                still_held = false;
                break;
            }
        }
        if (still_held) {
            repeating = true;
            return held;
        }
    }

    held = EV_NONE;
    repeating = false;

    ui_event_t ev;
    for (; !*ctx->stop_requested;) {
        wait_for_stable_release(ctx);      /* also swallows the press that triggered setup */
        if (*ctx->stop_requested)
            return EV_NONE;

        while ((ev = ui_read_raw(ctx)) == EV_NONE && !*ctx->stop_requested)
            usleep(10 * 1000);
        if (*ctx->stop_requested)
            return EV_NONE;

        usleep(PRESS_CONFIRM_MS * 1000);
        if (ui_read_raw(ctx) == ev)        /* still pressed? then it's real */
            break;
        /* otherwise it was a glitch; loop and wait again */
    }
    if (*ctx->stop_requested)
        return EV_NONE;

    held = ev;
    if (plant)
        debug_log(stdout, "[setup][P%u] input event: %s\n", plant, event_name(ev));
    else
        debug_log(stdout, "[setup] input event: %s\n", event_name(ev));
    return ev;
}

/* ---------- display ---------- */

/* Two-line LCD update. Lines are padded to 16 chars, so no clear/flicker. */
static void lcd_show(const setup_mode_ctx_t *ctx, const char *line1,
                     const char *line2)
{
    char buf[LCD_HAL_COLUMNS + 1];

    snprintf(buf, sizeof buf, "%-16.16s", line1);
    lcd_hal_set_cursor(ctx->lcd, 0, 0);
    lcd_hal_write(ctx->lcd, buf);

    snprintf(buf, sizeof buf, "%-16.16s", line2);
    lcd_hal_set_cursor(ctx->lcd, 0, 1);
    lcd_hal_write(ctx->lcd, buf);
}

/* ---------- widgets ---------- */

/* Pick one of N options. Returns the chosen index. */
static int ui_choose_option(const setup_mode_ctx_t *ctx, const char *title,
                            const char *const *options, int count, int initial,
                            unsigned int plant)
{
    int idx = initial;

    while (!*ctx->stop_requested) {
        char line[24];
        snprintf(line, sizeof line, "< %s >", options[idx]);
        lcd_show(ctx, title, line);

        switch (ui_wait_event(ctx, plant)) {
        case EV_UP:
        case EV_RIGHT:
            idx = (idx + 1) % count;
            break;
        case EV_DOWN:
        case EV_LEFT:
            idx = (idx + count - 1) % count;
            break;
        case EV_SELECT:
            if (plant)
                debug_log(stdout, "[setup][P%u] %s selected: %s\n", plant,
                          title, options[idx]);
            else
                debug_log(stdout, "[setup] %s selected: %s\n", title,
                          options[idx]);
            return idx;
        default:
            break;
        }
    }
    return idx;
}

/* Pick a number in [min, max]. Up/down = fine step, left/right = coarse. */
static uint16_t ui_choose_value(const setup_mode_ctx_t *ctx, const char *title,
                                uint16_t min, uint16_t max, uint16_t initial,
                                int fine, int coarse, const char *suffix,
                                unsigned int plant)
{
    int value = initial;
    if (value < min) value = min;
    if (value > max) value = max;

    while (!*ctx->stop_requested) {
        char line[24];
        snprintf(line, sizeof line, "%d %s", value, suffix);
        lcd_show(ctx, title, line);

        switch (ui_wait_event(ctx, plant)) {
        case EV_UP:     value += fine;   break;
        case EV_DOWN:   value -= fine;   break;
        case EV_RIGHT:  value += coarse; break;
        case EV_LEFT:   value -= coarse; break;
        case EV_SELECT:
                 debug_log(stdout, "[setup][P%u] %s selected: %u %s\n", plant,
                     title, (unsigned int)value, suffix);
            return (uint16_t)value;
        default:        break;
        }

        if (value < min) value = min;
        if (value > max) value = max;
    }
    return (uint16_t)value;
}

/* ---------- public entry point ---------- */

static void plant_title(char *out, size_t size, int plant, const char *text)
{
    snprintf(out, size, "P%d %s", plant + 1, text);   /* keep text <= 12 chars */
}

static const char *plant_summary(const settings_t *s)
{
    if (!s->enabled) return "Off";
    return s->mode == MODE_AUTO ? "Auto" : "Timed";
}

static void edit_plant(const setup_mode_ctx_t *ctx, settings_t *s, int plant)
{
    static const char *const onoff_names[] = { "Off", "On" };
    static const char *const mode_names[]  = { "Auto", "Timed" };
    static const char *const unit_names[]  = { "Min", "Hour", "Day" };
    static const uint16_t unit_max[]       = { 59, 23, 30 };
    char title[24];
    char line[24];

    debug_log(stdout, "[setup][P%u] editing plant\n", (unsigned int)plant + 1);

    plant_title(title, sizeof title, plant, "Enabled:");
    s->enabled = ui_choose_option(ctx, title, onoff_names, 2,
                                  s->enabled ? 1 : 0,
                                  (unsigned int)plant + 1) == 1;
    if (!s->enabled) {
        debug_print_settings("plant disabled", (unsigned int)plant, s);
        return;
    }

    plant_title(title, sizeof title, plant, "Mode:");
    s->mode = (enum Mode)ui_choose_option(ctx, title, mode_names, 2,
                                           (int)s->mode,
                                           (unsigned int)plant + 1);

    if (s->mode == MODE_AUTO) {
        plant_title(title, sizeof title, plant, "Moist thresh");
        s->moistureThreshold = ui_choose_value(ctx, title, 0, 4095,
                                               s->moistureThreshold, 1, 25, "",
                                               (unsigned int)plant + 1);
    } else {
        plant_title(title, sizeof title, plant, "Every:");
        s->freqUnit = (enum Unit)ui_choose_option(ctx, title, unit_names, 3,
                                                  (int)s->freqUnit,
                                                  (unsigned int)plant + 1);

        plant_title(title, sizeof title, plant, "Frequency");
        s->freqValue = ui_choose_value(ctx, title, 1, unit_max[s->freqUnit],
                                       s->freqValue, 1, 5, unit_names[s->freqUnit],
                                       (unsigned int)plant + 1);

        plant_title(title, sizeof title, plant, "Water length");
        s->durationSec = ui_choose_value(ctx, title, 1, 600,
                                         s->durationSec, 1, 10, "sec",
                                         (unsigned int)plant + 1);

        snprintf(line, sizeof line, "%lu ms", (unsigned long)settings_interval_ms(s));
        plant_title(title, sizeof title, plant, "Interval set");
        lcd_show(ctx, title, line);
        usleep(1500 * 1000);
    }
    debug_print_settings("final settings", (unsigned int)plant, s);
}

int setup_mode_run(const setup_mode_ctx_t *ctx, app_settings_t *settings)
{
    if (*ctx->stop_requested)
        return 1;

    debug_log(stdout, "[setup] entering setup mode\n");

    /* All pumps OFF */
    relay_status_t rs = relay_hal_all_off(ctx->relay);
    if (rs != RELAY_OK) {
        debug_log(stderr, "Pump shutdown failed: %s\n", relay_hal_strerror(rs));
        return -1;
    }
    lcd_show(ctx, "Setup Mode", "Pumps OFF");
    usleep(1000 * 1000);

    char labels[MAX_PLANTS + 1][16];
    const char *options[MAX_PLANTS + 1];
    int sel = 0;

    for (; !*ctx->stop_requested;) {
        for (int i = 0; i < MAX_PLANTS; i++) {
            snprintf(labels[i], sizeof labels[i], "P%d: %s", i + 1,
                     plant_summary(&settings->plant[i]));
            options[i] = labels[i];
        }
        snprintf(labels[MAX_PLANTS], sizeof labels[MAX_PLANTS], "Done");
        options[MAX_PLANTS] = labels[MAX_PLANTS];

        sel = ui_choose_option(ctx, "Plant (or Done)", options,
                               MAX_PLANTS + 1, sel, 0);
        if (*ctx->stop_requested)
            return 1;
        if (sel == MAX_PLANTS)
            break;

        edit_plant(ctx, &settings->plant[sel], sel);
        if (*ctx->stop_requested)
            return 1;
        sel = MAX_PLANTS;   /* after an edit, default to "Done" */
    }

    lcd_show(ctx, "Setup done", "Resuming...");
    usleep(1000 * 1000);
    return 0;
}