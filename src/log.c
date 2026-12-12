#include "log.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <orbis/libkernel.h>

#include "Utilities.h"

#define DL_LOG_PATH "/data/GoldHEN/plugins/discord_lite.log"
#define DL_LOG_PATH_ALT "/data/discord_lite/discord_lite.log"
#define DL_LOG_PATH_FALLBACK "/data/discord_lite.log"

static FILE *g_file;
static volatile int g_lock;
static volatile int g_debug;
static unsigned g_retry;

static void lock_log(void)
{
    while (__sync_lock_test_and_set(&g_lock, 1)) {
        usleep(1000);
    }
}

static void unlock_log(void)
{
    __sync_lock_release(&g_lock);
}

static FILE *open_log_file(void)
{
    static const char *const paths[] = {
        DL_LOG_PATH,
        DL_LOG_PATH_ALT,
        DL_LOG_PATH_FALLBACK,
        NULL
    };

    for (size_t i = 0; paths[i]; i++) {
        FILE *fp = fopen(paths[i], "ab");
        if (fp) {
            return fp;
        }
    }
    return NULL;
}

static FILE *log_file(void)
{
    if (!g_file && (g_retry++ & 0x3fu) == 0) {
        g_file = open_log_file();
    }
    return g_file;
}

void dl_log_init(void)
{
    if (g_file) {
        return;
    }
    g_file = open_log_file();
}

void dl_log_set_debug(int on)
{
    g_debug = on ? 1 : 0;
}

int dl_log_debug(void)
{
    return g_debug;
}

static void log_line(const char *line)
{
    FILE *fp;

    if (!line || !line[0]) {
        return;
    }
    lock_log();
    klog("[discord_lite] %s\n", line);
    fp = log_file();
    if (fp) {
        fprintf(fp, "[%lld] %s\n", (long long)time(NULL), line);
        fflush(fp);
    }
    unlock_log();
}

void dl_logf(const char *fmt, ...)
{
    char line[1024];
    va_list ap;
    int n;

    if (!fmt) {
        return;
    }
    va_start(ap, fmt);
    n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    if ((size_t)n >= sizeof(line)) {
        n = (int)sizeof(line) - 1;
    }
    while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
        line[--n] = 0;
    }
    log_line(line);
}

void dl_dbgf(const char *fmt, ...)
{
    char line[1024];
    va_list ap;
    int n;

    if (!g_debug || !fmt) {
        return;
    }
    va_start(ap, fmt);
    n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    if ((size_t)n >= sizeof(line)) {
        n = (int)sizeof(line) - 1;
    }
    while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
        line[--n] = 0;
    }
    log_line(line);
}

void dl_notify(const char *fmt, ...)
{
    OrbisNotificationRequest request;
    char message[1024];
    va_list ap;

    if (!fmt) {
        return;
    }
    va_start(ap, fmt);
    vsnprintf(message, sizeof(message), fmt, ap);
    va_end(ap);
    message[sizeof(message) - 1] = 0;

    memset(&request, 0, sizeof(request));
    request.type = NotificationRequest;
    request.msgId = -1;
    strncpy(request.message, message, sizeof(request.message) - 1);
    sceKernelSendNotificationRequest(0, &request, sizeof(request), 0);
}

void dl_log_close(void)
{
    lock_log();
    if (g_file) {
        fclose(g_file);
        g_file = NULL;
    }
    unlock_log();
}
