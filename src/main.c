#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include <orbis/libkernel.h>

#include "GoldHEN.h"
#include "Utilities.h"

#include "log.h"
#include "runtime.h"
#include "voice.h"
#include "web_ui.h"

#define PLUGIN_NAME "discord_lite"

int module_start(size_t args, const void *argp)
{
    int rc;

    (void)args;
    (void)argp;

    dl_log_init();
    dl_logf(PLUGIN_NAME ": loaded (GoldHEN SDK 0x%08X)", sys_sdk_version());

    rc = dl_worker_start();
    if (rc == 0) {
        dl_logf(PLUGIN_NAME ": background worker started");
    } else if (rc > 0) {
        dl_logf(PLUGIN_NAME ": another instance owns the Discord session");
    } else {
        dl_logf(PLUGIN_NAME ": background worker failed to start");
        klog(PLUGIN_NAME ": worker start failed\n");
    }
    if (web_ui_start() == 0) {
        dl_logf(PLUGIN_NAME ": web ui at http://0.0.0.0:8090");
    } else {
        dl_logf(PLUGIN_NAME ": web ui failed to start");
    }
    return 0;
}

int module_stop(size_t args, const void *argp)
{
    (void)args;
    (void)argp;

    dl_logf(PLUGIN_NAME ": unloading");
    web_ui_stop();
    dl_worker_stop();
    dl_voice_stop();
    dl_log_close();
    return 0;
}
