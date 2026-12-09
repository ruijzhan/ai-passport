// main/power_idle.h — idle tracking and terminal deep sleep.
//
// Any button event counts as activity. After CONFIG_APP_IDLE_SLEEP_S
// seconds without input the app stops refreshing and enters deep sleep,
// unless the power state inhibits it: charging (USB host or rising
// voltage), or an unplugged pack at or above 10% SOC. Wakeup is by any
// button (all three pull GPIO0 low) or power cycle.
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    // Charge source inferred (USB host or rising battery voltage). Selects
    // the full-brightness backlight level.
    bool charging;
    // Automatic idle deep sleep is currently inhibited.
    bool inhibit_sleep;
} power_idle_power_t;

// Remember boot as activity. Call once from app_main.
void power_idle_init(void);
// Call on every button event (any type).
void power_idle_mark_activity(void);
// Seconds since the last input.
int64_t power_idle_idle_s(void);
// True when the idle timeout has elapsed.
bool power_idle_expired(void);
// Sample USB/SOC/voltage once and return the current power state. Costs a
// few short I2C reads, so call at most once per worker-loop wake, not per
// button event. Only gates the idle path — a manual long-press sleep
// always proceeds.
power_idle_power_t power_idle_sample_power(void);
// Stop UI/network/peripherals and enter deep sleep. Never returns.
void power_idle_enter_deep_sleep(void);
