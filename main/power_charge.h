// main/power_charge.h — host-testable power-state policy for idle sleep and
// the panel backlight.
//
// The board has no charger-status pin and the CW2017 exposes no charging
// bit, so "charging" is inferred from two weak signals:
//   - USB Serial/JTAG sees SOF packets from a host PC. Wall chargers and
//     power banks send no SOF, so they are NOT covered by this signal.
//   - Battery voltage trending up over a minutes-scale window (CC charge).
// Automatic idle deep sleep is inhibited while charging and while an
// unplugged pack still reports at least POWER_CHARGE_SOC_KEEP_AWAKE_PCT:
// the device is a desk monitor and stays on until the battery is nearly
// empty. Only an unplugged pack below that SOC (or an unreadable gauge)
// reaches the idle deadline. A manual OK long-press still sleeps.
#pragma once

#include <stdbool.h>
#include <stdint.h>

// An unplugged pack at or above this SOC keeps the device awake.
#define POWER_CHARGE_SOC_KEEP_AWAKE_PCT 10
// Newest-vs-oldest voltage delta that counts as "rising" (mV).
#define POWER_CHARGE_RISE_MIN_MV 8
// Samples older than this relative to the newest push fall off (s). The
// worker samples every few minutes (3 min refresh cadence), so the window
// must span several samples; at a 30 s cadence the ring fills first.
#define POWER_CHARGE_RISE_WINDOW_S 600
// Minimum samples in the window before a slope is trusted.
#define POWER_CHARGE_RISE_MIN_SAMPLES 3
// Ring capacity; the window above trims first, this only caps memory.
#define POWER_CHARGE_HISTORY 8

typedef struct {
    int64_t t_s;  // monotonic seconds (esp_timer_get_time() / 1000000)
    int mv;       // battery voltage, mV
} power_charge_sample_t;

typedef struct {
    power_charge_sample_t buf[POWER_CHARGE_HISTORY];
    int count;  // valid entries, oldest first
} power_charge_t;

void power_charge_reset(power_charge_t *c);
// Record a voltage sample. Ignores mv <= 0 (read failure) and
// non-monotonic timestamps; evicts samples outside the window.
void power_charge_push(power_charge_t *c, int64_t now_s, int mv);
// True when the window holds enough samples and the net rise covers
// POWER_CHARGE_RISE_MIN_MV. A single noisy read can only hold sleep off
// briefly; the next samples correct it.
bool power_charge_rising(const power_charge_t *c);
// True when a charge source is inferred (USB host or rising voltage). This
// selects the bright backlight level; it deliberately ignores SOC, which
// says nothing about whether the pack is charging.
bool power_charge_charging(bool usb_connected, const power_charge_t *c);
// Inhibit automatic idle sleep: charging, or an unplugged pack still at or
// above POWER_CHARGE_SOC_KEEP_AWAKE_PCT. soc_pct < 0 (gauge not ready)
// fails the SOC comparison, leaving the idle deadline armed.
bool power_charge_inhibit(bool usb_connected, int soc_pct, const power_charge_t *c);
