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

typedef struct {
    int connected;
    int presence;
    int voice_active;
    char game[128];
    char title_id[16];
    char voice_channel[64];
} dl_status_t;

int dl_discord_set_activity(const dl_activity_t *activity);
int dl_discord_clear_activity(void);
void dl_discord_get_status(dl_status_t *st);

#endif
