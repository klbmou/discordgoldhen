#ifndef DISCORD_LITE_DETECT_H
#define DISCORD_LITE_DETECT_H

#include <stddef.h>

#define DL_TITLE_ID_MAX 16

enum {
    DL_DETECT_UNKNOWN = -1,
    DL_DETECT_NONE = 0,
    DL_DETECT_GAME = 1
};

int dl_detect_title(char *title_id, size_t cap, int *own_process);
void dl_resolve_title_name(const char *title_id, int own_process,
                           char *out, size_t cap);

#endif
