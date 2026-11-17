// main/usage_parse.c — minimal JSON field scanner for the usage response.
// See usage_parse.h for the contract.
#define _POSIX_C_SOURCE 200809L  // gmtime_r under strict -std=c11
#include "usage_parse.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// JSON permits only these whitespace characters (RFC 8259).
static bool json_ws(char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static unsigned month_days(int y, unsigned mo)
{
    static const unsigned char dim[12] = {
        31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31
    };
    if (mo < 1U || mo > 12U) return 0;
    unsigned limit = dim[mo - 1U];
    if (mo == 2U &&
        ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) limit = 29;
    return limit;
}

// Days since 1970-01-01 (Howard Hinnant's algorithm), valid for all int years.
static int64_t days_from_civil(int y, unsigned m, unsigned d)
{
    y -= (int)(m <= 2);
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153U * (m + (m > 2 ? -3U : 9U)) + 2U) / 5U + d - 1U;
    const unsigned doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
    return (int64_t)era * 146097 + (int64_t)doe - 719468;
}

const usage_window_desc_t USAGE_WINDOWS[USAGE_WINDOW_COUNT] = {
    { "\"rolling\"", "5H ROLLING" },
    { "\"weekly\"", "WEEKLY" },
    { "\"monthly\"", "MONTHLY" },
};

usage_window_t *usage_window_at(usage_info_t *info, int i)
{
    if (!info || i < 0 || i >= USAGE_WINDOW_COUNT) return NULL;
    switch (i) {
    case 0: return &info->rolling;
    case 1: return &info->weekly;
    default: return &info->monthly;
    }
}

int64_t usage_window_period_to_reset(int i, int64_t reset_utc)
{
    switch (i) {
    case 0: return USAGE_ROLLING_PERIOD_S;
    case 1: return USAGE_WEEKLY_PERIOD_S;
    case 2: return usage_month_period_to_reset(reset_utc);
    default: return -1;
    }
}

// Locate the object following key (with its quotes, e.g. "\"weekly\""),
// bounded by its braces. Window objects contain only scalars, so the first
// '{' ... first '}' pair is sufficient.
static bool window_span(const char *json, const char *key,
                        const char **begin, const char **end)
{
    const char *k = strstr(json, key);
    if (!k) return false;
    const char *open = strchr(k + strlen(key), '{');
    if (!open) return false;
    const char *close = strchr(open, '}');
    if (!close) return false;
    *begin = open;
    *end = close;
    return true;
}

// Find `:"value"` or `:value` for a quoted field inside [begin, end).
static const char *field_value(const char *begin, const char *end,
                               const char *field)
{
    const size_t field_len = strlen(field);
    const char *p = begin;
    while (p < end) {
        p = strstr(p, field);
        if (!p || p >= end) return NULL;
        const char *colon = strchr(p + field_len, ':');
        if (!colon || colon >= end) return NULL;
        // Reject matches from a longer name such as "percent_x".
        const char *after_key = p + field_len;
        if (after_key < colon && !json_ws(*after_key)) {
            p = after_key;
            continue;
        }
        p = colon + 1;
        while (p < end && json_ws(*p)) p++;
        return (p < end) ? p : NULL;
    }
    return NULL;
}

static bool parse_status_ok(const char *begin, const char *end)
{
    const char *v = field_value(begin, end, "\"status\"");
    if (!v || v + 4 > end || *v != '"') return false;
    return strncmp(v + 1, "ok\"", 3) == 0;
}

static bool parse_percent(const char *begin, const char *end, int *percent)
{
    const char *v = field_value(begin, end, "\"percent\"");
    if (!v) return false;
    char *stop = NULL;
    // strtod tolerates both "4" and "4.0"; trailing text is ignored.
    double d = strtod(v, &stop);
    if (stop == v || d < 0.0 || d > 100.0) return false;
    *percent = (int)(d + 0.5);
    if (*percent < 0) *percent = 0;
    if (*percent > 100) *percent = 100;
    return true;
}

int64_t usage_parse_time(const char *iso8601)
{
    if (!iso8601) return -1;
    int y = 0, mo = 0, d = 0, hh = 0, mm = 0, ss = 0;
    // Requires the full date-time prefix; fraction and 'Z' are optional.
    if (sscanf(iso8601, "%4d-%2d-%2dT%2d:%2d:%2d",
               &y, &mo, &d, &hh, &mm, &ss) != 6) return -1;
    if (y < 1970 || mo < 1 || mo > 12 || d < 1 || d > 31 ||
        hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 60) return -1;
    // Reject impossible month/day combos (leap years included).
    if ((unsigned)d > month_days(y, (unsigned)mo)) return -1;
    return days_from_civil(y, (unsigned)mo, (unsigned)d) * 86400 +
           (int64_t)hh * 3600 + (int64_t)mm * 60 + ss;
}

static void parse_window(const char *json, const char *key,
                         usage_window_t *w)
{
    *w = (usage_window_t){ .resets_at_utc = -1 };
    const char *begin = NULL, *end = NULL;
    if (!window_span(json, key, &begin, &end)) return;
    if (!parse_status_ok(begin, end)) return;
    if (!parse_percent(begin, end, &w->percent)) return;
    w->valid = true;
    const char *v = field_value(begin, end, "\"resetsAt\"");
    if (v && *v == '"') {
        char stamp[40];
        size_t i = 0;
        v++;
        while (v < end && *v != '"' && i + 1 < sizeof(stamp)) {
            stamp[i++] = *v++;
        }
        stamp[i] = '\0';
        int64_t t = usage_parse_time(stamp);
        if (t >= 0) {
            w->resets_at_utc = t;
            w->has_reset = true;
        }
    }
}

void usage_parse(const char *json, usage_info_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    for (int i = 0; i < USAGE_WINDOW_COUNT; i++) {
        usage_window_at(out, i)->resets_at_utc = -1;
    }
    if (!json) return;
    for (int i = 0; i < USAGE_WINDOW_COUNT; i++) {
        parse_window(json, USAGE_WINDOWS[i].json_key, usage_window_at(out, i));
    }
}

void usage_format_countdown(int64_t now_utc, int64_t reset_utc,
                            char *buf, size_t len)
{
    if (!buf || len == 0) return;
    if (reset_utc < 0) {
        snprintf(buf, len, "--");
        return;
    }
    int64_t diff = reset_utc - now_utc;
    if (diff < 0) diff = 0;
    long days = (long)(diff / 86400);
    unsigned hh = (unsigned)((diff % 86400) / 3600);
    unsigned mm = (unsigned)((diff % 3600) / 60);
    unsigned ss = (unsigned)(diff % 60);
    if (days > 0) {
        snprintf(buf, len, "%ldd %02u:%02u:%02u", days, hh, mm, ss);
    } else {
        snprintf(buf, len, "%02u:%02u:%02u", hh, mm, ss);
    }
}

void usage_format_remaining(int window, int64_t now_utc, int64_t reset_utc,
                            char *buf, size_t len)
{
    if (!buf || len == 0) return;
    if (reset_utc < 0 || window < 0 || window >= USAGE_WINDOW_COUNT) {
        snprintf(buf, len, "--");
        return;
    }
    int64_t diff = reset_utc - now_utc;
    if (diff < 0) diff = 0;
    if (window == 0) {
        const long hh = (long)(diff / 3600);
        const long mm = (long)((diff % 3600) / 60);
        snprintf(buf, len, "%ldH %02ldM", hh, mm);
    } else {
        const long days = (long)(diff / 86400);
        const long hh = (long)((diff % 86400) / 3600);
        snprintf(buf, len, "%ldD %02ldH", days, hh);
    }
}

int64_t usage_month_period_to_reset(int64_t reset_utc)
{
    if (reset_utc < 0) return -1;
    time_t t = (time_t)reset_utc;
    struct tm tm_rst = { 0 };
    if (!gmtime_r(&t, &tm_rst)) return -1;

    int prev_y = tm_rst.tm_year + 1900;
    unsigned prev_mo = (unsigned)tm_rst.tm_mon;  // 0-based -> previous month
    if (prev_mo == 0U) {
        prev_mo = 12U;
        prev_y--;
    }
    const unsigned dim = month_days(prev_y, prev_mo);
    if (dim == 0U) return -1;
    unsigned day = (unsigned)tm_rst.tm_mday;
    if (day > dim) day = dim;
    const int64_t prev_epoch =
        days_from_civil(prev_y, prev_mo, day) * 86400 +
        (int64_t)tm_rst.tm_hour * 3600 + (int64_t)tm_rst.tm_min * 60 +
        tm_rst.tm_sec;
    const int64_t period = reset_utc - prev_epoch;
    return period > 0 ? period : -1;
}

int usage_time_progress(int64_t now_utc, int64_t reset_utc, int64_t period_s)
{
    if (reset_utc < 0 || period_s <= 0 || now_utc < 0) return -1;
    int64_t remaining = reset_utc - now_utc;
    if (remaining <= 0) return 100;
    if (remaining >= period_s) return 0;
    int64_t elapsed = period_s - remaining;
    long pct = (long)((elapsed * 100 + period_s / 2) / period_s);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    return (int)pct;
}

int usage_projected_percent(int used_percent, int64_t now_utc,
                            int64_t reset_utc, int64_t period_s)
{
    if (used_percent < 0 || now_utc < 0 || reset_utc < 0 || period_s <= 0) {
        return -1;
    }
    const int64_t remaining = reset_utc - now_utc;
    if (remaining <= 0 || remaining >= period_s) return -1;
    const int64_t elapsed = period_s - remaining;
    int64_t projected =
        ((int64_t)used_percent * period_s + elapsed / 2) / elapsed;
    if (projected > USAGE_PROJECT_CAP) projected = USAGE_PROJECT_CAP;
    return (int)projected;
}
