#ifndef DISCORD_LITE_LOG_H
#define DISCORD_LITE_LOG_H

#include <stdio.h>

void dl_log_init(void);
void dl_log_close(void);
void dl_logf(const char *fmt, ...);
void dl_dbgf(const char *fmt, ...);
void dl_log_set_debug(int on);
int dl_log_debug(void);
void dl_notify(const char *fmt, ...);

void log_init(const char *path);
void log_msg(const char *fmt, ...);
void log_set_debug(int on);
int log_is_debug(void);
void log_dbg(const char *fmt, ...);
void log_close(void);

#endif
