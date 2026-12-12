#include "compat.h"
#include "log.h"
#include "runtime.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <mbedtls/entropy.h>

extern unsigned long long sceKernelGetProcessTime(void);
extern int sceRandomGetRandomNumber(unsigned char *buf, size_t size);
extern int *__error(void);

int *__errno_location(void)
{
    return __error();
}

void log_init(const char *path)
{
    (void)path;
}

void log_msg(const char *fmt, ...)
{
    char line[1024];
    va_list ap;

    if (!fmt) {
        return;
    }
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    dl_logf("%s", line);
}

void log_set_debug(int on)
{
    dl_log_set_debug(on);
}

int log_is_debug(void)
{
    return dl_log_debug();
}

void log_dbg(const char *fmt, ...)
{
    char line[1024];
    va_list ap;

    if (!fmt || !dl_log_debug()) {
        return;
    }
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    dl_logf("%s", line);
}

void log_close(void)
{
}

int daemon_stop_requested(void)
{
    return dl_stop_requested();
}

int64_t orbis_mono_s(void)
{
    return (int64_t)(sceKernelGetProcessTime() / 1000000ull);
}

int dl_random_bytes(void *out, size_t len)
{
    unsigned char *p = (unsigned char *)out;

    if (!p && len) {
        return -1;
    }
    while (len) {
        size_t chunk = len > 64 ? 64 : len;
        if (sceRandomGetRandomNumber(p, chunk) != 0) {
            return -1;
        }
        p += chunk;
        len -= chunk;
    }
    return 0;
}

struct tm *gmtime_r(const time_t *t, struct tm *r)
{
    long long secs;
    long long days;
    long long rem;
    long long z;
    long long era;
    unsigned long doe;
    unsigned long yoe;
    long long y;
    unsigned long doy;
    unsigned long mp;
    unsigned long d;
    unsigned long m;
    static const int cum[12] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};

    if (!t || !r) {
        return NULL;
    }
    secs = (long long)*t;
    days = secs / 86400LL;
    rem = secs % 86400LL;
    if (rem < 0) {
        rem += 86400LL;
        days--;
    }
    r->tm_hour = (int)(rem / 3600);
    rem %= 3600;
    r->tm_min = (int)(rem / 60);
    r->tm_sec = (int)(rem % 60);

    z = days + 719468LL;
    era = (z >= 0 ? z : z - 146096LL) / 146097LL;
    doe = (unsigned long)(z - era * 146097LL);
    yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    y = (long long)yoe + era * 400LL;
    doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    mp = (5u * doy + 2u) / 153u;
    d = doy - (153u * mp + 2u) / 5u + 1u;
    m = mp + (mp < 10u ? 3u : (unsigned long)-9);
    y += (m <= 2u);
    r->tm_mday = (int)d;
    r->tm_mon = (int)(m - 1);
    r->tm_year = (int)(y - 1900LL);
    r->tm_wday = (int)((days % 7 + 7 + 4) % 7);
    r->tm_yday = cum[r->tm_mon] + (int)d - 1 +
                 (((y % 4 == 0 && y % 100 != 0) || y % 400 == 0) && r->tm_mon > 1 ? 1 : 0);
    r->tm_isdst = 0;
    return r;
}

int mbedtls_platform_entropy_poll(void *data, unsigned char *out,
                                  size_t len, size_t *olen)
{
    (void)data;
    if (!out && len) {
        return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
    }
    if (len == 0) {
        if (olen) {
            *olen = 0;
        }
        return 0;
    }
    if (dl_random_bytes(out, len) != 0) {
        return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
    }
    if (olen) {
        *olen = len;
    }
    return 0;
}
