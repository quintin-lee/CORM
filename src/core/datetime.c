/**
 * @file datetime.c
 * @brief Strict ISO-8601 datetime parser and UTC ISO-8601 formatter.
 */
#include "corm/corm_pub.h"
#include "internal/corm_internal.h"
#include <string.h>
#include <time.h>

/* Parse exactly `count` ASCII decimal digits from `p`. */
static bool
dt_parse_digits(const char* p, int count, int* out)
{
    int val = 0;
    for (int i = 0; i < count; i++) {
        if (p[i] < '0' || p[i] > '9') {
            return false;
        }
        val = val * 10 + (p[i] - '0');
    }
    *out = val;
    return true;
}

/* Parse optional fractional seconds (.d{1,9}) and UTC/numeric timezone offset,
 * verifying that no trailing garbage follows the timestamp. */
static bool
dt_parse_frac_and_tz(const char** pp, int64_t* out_offset_sec)
{
    const char* p = *pp;
    if (*p == '.') {
        p++;
        int frac_digits = 0;
        while (*p >= '0' && *p <= '9') {
            frac_digits++;
            p++;
        }
        if (frac_digits < 1 || frac_digits > 9) {
            return false;
        }
    }

    int64_t tz_offset_sec = 0;
    if (*p == 'Z' || *p == 'z') {
        p++;
    } else if (*p == '+' || *p == '-') {
        int sign = (*p == '+') ? 1 : -1;
        int tz_h = 0, tz_m = 0;
        p++;
        if (!dt_parse_digits(p, 2, &tz_h)) {
            return false;
        }
        p += 2;
        if (*p == ':') {
            p++;
            if (!dt_parse_digits(p, 2, &tz_m)) {
                return false;
            }
            p += 2;
        } else if (*p >= '0' && *p <= '9') {
            if (!dt_parse_digits(p, 2, &tz_m)) {
                return false;
            }
            p += 2;
        }
        if (tz_h < 0 || tz_h > 23 || tz_m < 0 || tz_m > 59) {
            return false;
        }
        tz_offset_sec = (int64_t)sign * ((int64_t)tz_h * 3600 + (int64_t)tz_m * 60);
    }

    if (*p != '\0') {
        return false;
    }
    *pp = p;
    *out_offset_sec = tz_offset_sec;
    return true;
}

/* Parse strict ISO-8601 date/time with calendar/leap-year validation and overflow-checked offset. */
int64_t
corm_datetime_from_iso(const char* s, corm_err_t* err)
{
    if (!s) {
        if (err) {
            *err = CORM_ERR_NULL;
        }
        return 0;
    }

    int year = 0, mon = 0, day = 0, hour = 0, min = 0, sec = 0;
    if (!dt_parse_digits(s, 4, &year) || s[4] != '-' || !dt_parse_digits(s + 5, 2, &mon) ||
        s[7] != '-' || !dt_parse_digits(s + 8, 2, &day) ||
        (s[10] != 'T' && s[10] != 't' && s[10] != ' ') || !dt_parse_digits(s + 11, 2, &hour) ||
        s[13] != ':' || !dt_parse_digits(s + 14, 2, &min) || s[16] != ':' ||
        !dt_parse_digits(s + 17, 2, &sec)) {
        if (err) {
            *err = CORM_ERR_TYPE;
        }
        return 0;
    }

    const char* p = s + 19;
    int64_t     tz_offset_sec = 0;
    if (!dt_parse_frac_and_tz(&p, &tz_offset_sec)) {
        if (err) {
            *err = CORM_ERR_TYPE;
        }
        return 0;
    }

    if (mon < 1 || mon > 12 || hour < 0 || hour > 23 || min < 0 || min > 59 || sec < 0 ||
        sec > 60) {
        if (err) {
            *err = CORM_ERR_TYPE;
        }
        return 0;
    }
    static const int mdays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    bool             is_leap = (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
    int              max_day = mdays[mon - 1] + ((mon == 2 && is_leap) ? 1 : 0);
    if (day < 1 || day > max_day) {
        if (err) {
            *err = CORM_ERR_TYPE;
        }
        return 0;
    }

    struct tm tm = {0};
    tm.tm_year = year - 1900;
    tm.tm_mon = mon - 1;
    tm.tm_mday = day;
    tm.tm_hour = hour;
    tm.tm_min = min;
    tm.tm_sec = sec;
    tm.tm_isdst = 0;

    time_t t = timegm(&tm);
    if (t == (time_t)-1) {
        struct tm chk;
        if (!gmtime_r(&t, &chk) || chk.tm_year != tm.tm_year || chk.tm_mon != tm.tm_mon ||
            chk.tm_mday != tm.tm_mday || chk.tm_hour != tm.tm_hour || chk.tm_min != tm.tm_min ||
            chk.tm_sec != tm.tm_sec) {
            if (err) {
                *err = CORM_ERR_TYPE;
            }
            return 0;
        }
    }

    int64_t res = (int64_t)t;
    if ((tz_offset_sec > 0 && res < INT64_MIN + tz_offset_sec) ||
        (tz_offset_sec < 0 && res > INT64_MAX + tz_offset_sec)) {
        if (err) {
            *err = CORM_ERR_BOUNDS;
        }
        return 0;
    }
    if (err) {
        *err = CORM_OK;
    }
    return res - tz_offset_sec;
}

/* Format Unix epoch seconds into canonical UTC ISO-8601 ("YYYY-MM-DDTHH:MM:SSZ"). */
char*
corm_datetime_to_iso(int64_t ts, char* buf, size_t bufsz)
{
    struct tm tm;
    time_t    t = (time_t)ts;
    if (!buf || bufsz == 0) {
        return NULL;
    }
    buf[0] = '\0';
    if (bufsz < 24 || (int64_t)t != ts) {
        return NULL;
    }
    if (!gmtime_r(&t, &tm)) {
        return NULL;
    }
    if (strftime(buf, bufsz, "%Y-%m-%dT%H:%M:%SZ", &tm) == 0) {
        buf[0] = '\0';
        return NULL;
    }
    return buf;
}

/* Decompose Unix epoch seconds into UTC calendar components (year 0..9999). */
bool
corm_datetime_to_parts(int64_t       ts,
                       unsigned int* year,
                       unsigned int* mon,
                       unsigned int* day,
                       unsigned int* hour,
                       unsigned int* min,
                       unsigned int* sec)
{
    struct tm tm;
    time_t    t = (time_t)ts;
    if ((int64_t)t != ts || !gmtime_r(&t, &tm)) {
        return false;
    }
    int y = tm.tm_year + 1900;
    if (y < 0 || y > 9999) {
        return false;
    }
    if (year) {
        *year = (unsigned int)y;
    }
    if (mon) {
        *mon = (unsigned int)(tm.tm_mon + 1);
    }
    if (day) {
        *day = (unsigned int)tm.tm_mday;
    }
    if (hour) {
        *hour = (unsigned int)tm.tm_hour;
    }
    if (min) {
        *min = (unsigned int)tm.tm_min;
    }
    if (sec) {
        *sec = (unsigned int)tm.tm_sec;
    }
    return true;
}
