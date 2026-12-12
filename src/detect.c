#include "detect.h"
#include "config.h"
#include "log.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "GoldHEN.h"
#include "sfo.h"

extern int32_t sceSystemServiceGetAppIdOfBigApp(void);
extern int sceLncUtilGetAppTitleId(uint32_t app_id, char *title_id);

static int valid_title_id(const char *tid)
{
    size_t len;

    if (!tid) {
        return 0;
    }
    len = strlen(tid);
    if (len != 9) {
        return 0;
    }
    for (size_t i = 0; i < len; i++) {
        char c = tid[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) {
            return 0;
        }
    }
    return 1;
}

static int system_title_id(const char *tid)
{
    return tid && strncmp(tid, "NPXS", 4) == 0;
}

static void copy_title(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0) {
        return;
    }
    if (!src) {
        src = "";
    }
    strncpy(dst, src, cap - 1);
    dst[cap - 1] = 0;
}

int dl_detect_title(char *title_id, size_t cap, int *own_process)
{
    struct proc_info info;
    int32_t app_id;
    char raw[16];

    if (own_process) {
        *own_process = 0;
    }
    if (!title_id || cap < 10) {
        return DL_DETECT_UNKNOWN;
    }
    title_id[0] = 0;

    memset(&info, 0, sizeof(info));
    if (sys_sdk_proc_info(&info) == 0) {
        raw[0] = 0;
        strncpy(raw, info.titleid, sizeof(raw) - 1);
        raw[sizeof(raw) - 1] = 0;
        if (valid_title_id(raw) && !system_title_id(raw)) {
            copy_title(title_id, cap, raw);
            if (own_process) {
                *own_process = 1;
            }
            return DL_DETECT_GAME;
        }
    }

    app_id = sceSystemServiceGetAppIdOfBigApp();
    if (app_id > 0) {
        memset(raw, 0, sizeof(raw));
        if (sceLncUtilGetAppTitleId((uint32_t)app_id, raw) != 0) {
            dl_dbgf("detect: title lookup failed for app 0x%08x", (unsigned)app_id);
            return DL_DETECT_UNKNOWN;
        }
        raw[sizeof(raw) - 1] = 0;
        if (!valid_title_id(raw)) {
            dl_dbgf("detect: app 0x%08x returned invalid title id", (unsigned)app_id);
            return DL_DETECT_UNKNOWN;
        }
        if (system_title_id(raw)) {
            return DL_DETECT_NONE;
        }
        copy_title(title_id, cap, raw);
        return DL_DETECT_GAME;
    }
    if (app_id == 0 || app_id == -1) {
        return DL_DETECT_NONE;
    }
    dl_dbgf("detect: big app query returned 0x%08x", (unsigned)app_id);
    return DL_DETECT_UNKNOWN;
}

static int read_prefix(const char *path, char *buf, size_t cap, size_t *out_len)
{
    FILE *fp;
    size_t n;

    if (out_len) {
        *out_len = 0;
    }
    if (!path || !buf || cap < 2) {
        return -1;
    }
    buf[0] = 0;
    fp = fopen(path, "rb");
    if (!fp) {
        return -1;
    }
    n = fread(buf, 1, cap - 1, fp);
    fclose(fp);
    if (n == 0) {
        return -1;
    }
    buf[n] = 0;
    if (out_len) {
        *out_len = n;
    }
    return 0;
}

static int name_from_xml(const char *buf, char *out, size_t cap)
{
    const char *start;
    const char *end;
    size_t n;
    size_t begin = 0;
    size_t finish;

    if (!buf || !out || cap == 0) {
        return -1;
    }
    start = strstr(buf, "<title>");
    if (!start) {
        return -1;
    }
    start += 7;
    end = strstr(start, "</title>");
    if (!end || end <= start) {
        return -1;
    }
    n = (size_t)(end - start);
    while (begin < n && isspace((unsigned char)start[begin])) {
        begin++;
    }
    finish = n;
    while (finish > begin && isspace((unsigned char)start[finish - 1])) {
        finish--;
    }
    if (finish <= begin || finish - begin >= cap) {
        return -1;
    }
    memcpy(out, start + begin, finish - begin);
    out[finish - begin] = 0;
    return 0;
}

static int name_from_sfo(const char *path, const char *buf, size_t len,
                         char *out, size_t cap)
{
    if (sfo_title((const unsigned char *)buf, len, out, cap) == 0 && out[0]) {
        dl_dbgf("name: %s from %s", out, path);
        return 0;
    }
    return -1;
}

void dl_resolve_title_name(const char *title_id, int own_process,
                           char *out, size_t cap)
{
    static const char *const sfo_paths[] = {
        "/system_data/priv/appmeta/%s/param.sfo",
        "/user/appmeta/%s/param.sfo",
        "/user/app/%s/sce_sys/param.sfo",
        "/data/app/%s/sce_sys/param.sfo",
        NULL
    };
    static const char *const xml_paths[] = {
        "/user/app/%s/app.xml",
        "/data/app/%s/app.xml",
        NULL
    };
    char path[256];
    char *buf;
    size_t len;

    if (!out || cap == 0) {
        return;
    }
    out[0] = 0;
    if (!title_id || !title_id[0]) {
        copy_title(out, cap, "PlayStation 4");
        return;
    }
    if (g_cfg.name_override[0]) {
        copy_title(out, cap, g_cfg.name_override);
        return;
    }

    buf = (char *)malloc(65536);
    if (!buf) {
        copy_title(out, cap, title_id);
        return;
    }

    if (own_process) {
        if (read_prefix("/app0/sce_sys/param.sfo", buf, 65536, &len) == 0 &&
            name_from_sfo("/app0/sce_sys/param.sfo", buf, len, out, cap) == 0) {
            free(buf);
            return;
        }
    }

    for (size_t i = 0; sfo_paths[i]; i++) {
        int n = snprintf(path, sizeof(path), sfo_paths[i], title_id);
        if (n <= 0 || (size_t)n >= sizeof(path)) {
            continue;
        }
        if (read_prefix(path, buf, 65536, &len) == 0 &&
            name_from_sfo(path, buf, len, out, cap) == 0) {
            free(buf);
            return;
        }
    }

    for (size_t i = 0; xml_paths[i]; i++) {
        int n = snprintf(path, sizeof(path), xml_paths[i], title_id);
        if (n <= 0 || (size_t)n >= sizeof(path)) {
            continue;
        }
        if (read_prefix(path, buf, 65536, &len) == 0 &&
            name_from_xml(buf, out, cap) == 0) {
            dl_dbgf("name: %s from %s", out, path);
            free(buf);
            return;
        }
    }

    free(buf);
    copy_title(out, cap, title_id);
}
