#include "corm_pub.h"
#include <string.h>
#include <time.h>

int64_t
corm_datetime_from_iso(const char* s, corm_err_t* err)
{
    if (!s) {
        if (err) {
            *err = CORM_ERR_NULL;
        }
        return 0;
    }
    struct tm tm = {0};
    int       n = 0;
    int       r = sscanf(s,
                   "%d-%d-%d%*c%d:%d:%d%n",
                   &tm.tm_year,
                   &tm.tm_mon,
                   &tm.tm_mday,
                   &tm.tm_hour,
                   &tm.tm_min,
                   &tm.tm_sec,
                   &n);
    if (r < 6) {
        if (err) {
            *err = CORM_ERR_TYPE;
        }
        return 0;
    }
    if (s[n] != '\0' && s[n] != 'Z' && s[n] != '.') {
        if (err) {
            *err = CORM_ERR_TYPE;
        }
        return 0;
    }
    if (tm.tm_mon < 1 || tm.tm_mon > 12 || tm.tm_mday < 1 || tm.tm_mday > 31 || tm.tm_hour < 0 ||
        tm.tm_hour > 23 || tm.tm_min < 0 || tm.tm_min > 59 || tm.tm_sec < 0 || tm.tm_sec > 60) {
        if (err) {
            *err = CORM_ERR_TYPE;
        }
        return 0;
    }
    tm.tm_year -= 1900;
    tm.tm_mon -= 1;
    tm.tm_isdst = 0;
    time_t t = timegm(&tm);
    if (t == (time_t)-1) {
        if (err) {
            *err = CORM_ERR_TYPE;
        }
        return 0;
    }
    if (err) {
        *err = CORM_OK;
    }
    return (int64_t)t;
}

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
