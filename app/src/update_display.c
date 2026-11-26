#include "update_display.h"

#include <stdio.h>
#include <time.h>

#define PANE_PERIOD_MS    5000U   // how long each pane is shown
#define REFRESH_PERIOD_MS 250U    // min time between LCD writes

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000U + (uint64_t)ts.tv_nsec / 1000000U;
}

/* Two-line update. Lines are padded to 16 chars, so no clear/flicker. */
static void show(lcd_hal_t *lcd, const char *line1, const char *line2)
{
    char buf[LCD_HAL_COLUMNS + 1];

    snprintf(buf, sizeof buf, "%-16.16s", line1);
    lcd_hal_set_cursor(lcd, 0, 0);
    lcd_hal_write(lcd, buf);

    snprintf(buf, sizeof buf, "%-16.16s", line2);
    lcd_hal_set_cursor(lcd, 0, 1);
    lcd_hal_write(lcd, buf);
}

static const char *state_name(const settings_t *settings, const state_t *state)
{
    if (state->watering)
        return "Watering";
    if (settings->mode == MODE_AUTO && state->soaking)
        return "Soaking";
    return "Idle";
}

/* "02:03:04" or "1d 02h 03m" -- caller adds the "P2 " prefix */
static void format_countdown(char *out, size_t size, const settings_t *settings,
                             const state_t *state)
{
    uint32_t now = (uint32_t)time(NULL);
    uint32_t elapsed = now - state->lastWaterTime;
    uint32_t interval_s = settings_interval_ms(settings) / 1000U;
    uint32_t remaining = (interval_s > elapsed) ? interval_s - elapsed : 0;

    uint32_t d = remaining / 86400U;
    uint32_t h = (remaining % 86400U) / 3600U;
    uint32_t m = (remaining % 3600U) / 60U;
    uint32_t s = remaining % 60U;

    if (d > 0)
        snprintf(out, size, "%ud %02uh %02um", (unsigned)d, (unsigned)h, (unsigned)m);
    else
        snprintf(out, size, "%02u:%02u:%02u", (unsigned)h, (unsigned)m, (unsigned)s);
}

void update_display(lcd_hal_t *lcd, const app_settings_t *settings,
                    const state_t *states, const int *moisture)
{
    static uint64_t last_refresh = 0;

    uint64_t t = now_ms();
    if (last_refresh != 0 && t - last_refresh < REFRESH_PERIOD_MS)
        return;
    last_refresh = t;

    int active[MAX_PLANTS], n = 0;
    for (int i = 0; i < MAX_PLANTS; i++)
        if (settings->plant[i].enabled)
            active[n++] = i;

    char line1[32];
    char line2[32];
    unsigned pane = (unsigned)((t / PANE_PERIOD_MS) % (uint64_t)(n + 1));

    if (pane == 0) {
        /* Clock + one-glance summary: A=auto T=timed W=watering -=off */
        time_t now = time(NULL);
        struct tm tm_now;
        localtime_r(&now, &tm_now);
        strftime(line1, sizeof line1, "%I:%M:%S", &tm_now);

        if (n == 0) {
            snprintf(line2, sizeof line2, "No plants on");
        } else {
            size_t off = 0;
            line2[0] = '\0';
            for (int i = 0; i < MAX_PLANTS; i++) {
                const settings_t *ps = &settings->plant[i];
                char c = !ps->enabled ? '-'
                       : states[i].watering ? 'W'
                       : ps->mode == MODE_AUTO ? 'A' : 'T';
                off += (size_t)snprintf(line2 + off, sizeof line2 - off,
                                        "%s%d%c", i ? " " : "", i + 1, c);
            }
        }
    } else {
        int p = active[pane - 1];
        const settings_t *ps = &settings->plant[p];

        if (ps->mode == MODE_AUTO) {
            snprintf(line1, sizeof line1, "P%d Moist: %d", p + 1, moisture[p]);
        } else {
            char cd[24];
            format_countdown(cd, sizeof cd, ps, &states[p]);
            snprintf(line1, sizeof line1, "P%d %.16s", p + 1, cd);
        }
        snprintf(line2, sizeof line2, "State: %s", state_name(ps, &states[p]));
    }

    show(lcd, line1, line2);
}