#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include <orbis/Sysmodule.h>
#include <orbis/libkernel.h>

extern int sceSystemServiceLaunchWebBrowser(const char *uri);

#define PLUGIN_DIR "/data/GoldHEN/plugins"
#define PLUGIN_PRX PLUGIN_DIR "/discord_lite.prx"
#define PLUGINS_INI "/data/GoldHEN/plugins.ini"
#define INSTALL_LOG PLUGIN_DIR "/discord_lite_install.log"
#define WEB_URL "http://127.0.0.1:8090"
#define APP_PRX "/app0/discord_lite.prx"

static FILE *g_log;

static void logmsg(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    if (g_log) {
        vfprintf(g_log, fmt, ap);
        fputc('\n', g_log);
        fflush(g_log);
    }
    va_end(ap);
}

static long file_size(const char *path)
{
    FILE *fp = fopen(path, "rb");
    long size;

    if (!fp) {
        return -1;
    }
    fseek(fp, 0, SEEK_END);
    size = ftell(fp);
    fclose(fp);
    return size;
}

static int copy_file(const char *src, const char *dst)
{
    FILE *in = fopen(src, "rb");
    FILE *out;
    char buf[16384];
    size_t n;

    if (!in) {
        return -1;
    }
    out = fopen(dst, "wb");
    if (!out) {
        fclose(in);
        return -1;
    }
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) {
            fclose(in);
            fclose(out);
            return -1;
        }
    }
    fclose(in);
    if (fclose(out) != 0) {
        return -1;
    }
    return 0;
}

static int install_prx(void)
{
    if (file_size(APP_PRX) < 0) {
        logmsg("bundled prx missing: %s", APP_PRX);
        return file_size(PLUGIN_PRX) >= 0 ? 0 : -1;
    }
    if (file_size(APP_PRX) == file_size(PLUGIN_PRX)) {
        logmsg("prx already installed");
        return 0;
    }
    if (copy_file(APP_PRX, PLUGIN_PRX) != 0) {
        logmsg("prx copy failed");
        return -1;
    }
    logmsg("prx installed to %s", PLUGIN_PRX);
    return 0;
}

static int ini_register(void)
{
    const size_t cap = 262144;
    char *old = malloc(cap);
    char *out;
    FILE *fp;
    size_t olen = 0;
    char *def;

    if (!old) {
        return -1;
    }
    old[0] = 0;
    fp = fopen(PLUGINS_INI, "rb");
    if (fp) {
        olen = fread(old, 1, cap - 1, fp);
        old[olen] = 0;
        fclose(fp);
    }
    if (strstr(old, "discord_lite.prx")) {
        logmsg("plugins.ini already registered");
        free(old);
        return 0;
    }
    out = malloc(cap + 256);
    if (!out) {
        free(old);
        return -1;
    }
    def = strstr(old, "[default]");
    if (def) {
        char *nl = strchr(def, '\n');
        size_t head;
        if (!nl) {
            nl = def + strlen(def);
        } else {
            nl++;
        }
        head = (size_t)(nl - old);
        memcpy(out, old, head);
        snprintf(out + head, cap + 256 - head,
                 "/data/GoldHEN/plugins/discord_lite.prx\n%s", old + head);
    } else {
        snprintf(out, cap + 256,
                 "%s%s[default]\n/data/GoldHEN/plugins/discord_lite.prx\n",
                 old, olen && old[olen - 1] != '\n' ? "\n" : "");
    }
    fp = fopen(PLUGINS_INI, "wb");
    if (!fp) {
        free(old);
        free(out);
        return -1;
    }
    fwrite(out, 1, strlen(out), fp);
    fclose(fp);
    logmsg("plugins.ini updated under [default]");
    free(old);
    free(out);
    return 0;
}

static void preload_modules(void)
{
    static const uint32_t internal_ids[] = {
        ORBIS_SYSMODULE_INTERNAL_NET,
        ORBIS_SYSMODULE_INTERNAL_NETCTL,
        ORBIS_SYSMODULE_INTERNAL_AUDIOOUT,
        ORBIS_SYSMODULE_INTERNAL_AUDIOIN
    };

    for (size_t i = 0; i < sizeof(internal_ids) / sizeof(internal_ids[0]); i++) {
        uint32_t rc = sceSysmoduleLoadModuleInternal(internal_ids[i]);
        logmsg("sysmodule 0x%08x -> 0x%08x", internal_ids[i], rc);
    }
    {
        int rc = sceSysmoduleLoadModule(ORBIS_SYSMODULE_RANDOM);
        logmsg("sysmodule 0x%04x -> 0x%08x", ORBIS_SYSMODULE_RANDOM, (unsigned)rc);
    }
}

int main(void)
{
    uint32_t handle;
    int modres = 0;
    int rc;

    mkdir("/data/GoldHEN", 0777);
    mkdir(PLUGIN_DIR, 0777);
    g_log = fopen(INSTALL_LOG, "wb");
    logmsg("discord_lite launcher start");

    install_prx();
    ini_register();
    preload_modules();

    handle = sceKernelLoadStartModule(PLUGIN_PRX, 0, NULL, 0, NULL, &modres);
    logmsg("load %s -> 0x%08x (res %d)", PLUGIN_PRX, handle, modres);

    rc = sceSystemServiceLaunchWebBrowser(WEB_URL);
    logmsg("launch browser %s -> 0x%08x", WEB_URL, (unsigned)rc);

    if (g_log) {
        fclose(g_log);
        g_log = NULL;
    }
    for (;;) {
        sleep(3600);
    }
    return 0;
}
