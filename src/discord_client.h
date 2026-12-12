#ifndef DISCORD_LITE_CLIENT_H
#define DISCORD_LITE_CLIENT_H

#include <stdint.h>

#include "config.h"

typedef struct {
    char name[128];
    char details[128];
    char state[128];
    char large_image[64];
    char small_image[64];
    char application_id[64];
    char title_id[16];
    int64_t started_epoch;
} dl_activity_t;

int dl_discord_set_activity(const dl_activity_t *activity);
int dl_discord_clear_activity(void);

#endif
