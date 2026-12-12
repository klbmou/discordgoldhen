/*
 * discord_lite - minimal GoldHEN background plugin (.prx)
 *
 * Shows a PS4 system notification on load, then idles. Built against the
 * GoldHEN Plugins SDK CRT (crt/crtprx.c), which provides _init/_fini and
 * dispatches to module_start/module_stop.
 */

#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include <orbis/libkernel.h>

#include "GoldHEN.h"
#include "Utilities.h"

#define PLUGIN_NAME "discord_lite"
#define NOTIFY_TEXT "Discord Lite Plugin Loaded!"

static void plugin_notify(const char *text)
{
    OrbisNotificationRequest request;

    memset(&request, 0, sizeof(request));
    request.type = NotificationRequest;
    request.msgId = -1;
    strncpy(request.message, text, sizeof(request.message) - 1);

    sceKernelSendNotificationRequest(0, &request, sizeof(request), 0);
}

int module_start(size_t args, const void *argp)
{
    (void)args;
    (void)argp;

    klog(PLUGIN_NAME ": loaded (GoldHEN SDK 0x%08X)\n", sys_sdk_version());
    plugin_notify(NOTIFY_TEXT);
    return 0;
}

int module_stop(size_t args, const void *argp)
{
    (void)args;
    (void)argp;

    klog(PLUGIN_NAME ": unloaded\n");
    return 0;
}
