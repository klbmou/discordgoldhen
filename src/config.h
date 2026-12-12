#ifndef DISCORD_LITE_CONFIG_H
#define DISCORD_LITE_CONFIG_H

#include <stddef.h>

#define DL_CONFIG_PATH "/data/GoldHEN/plugins/discord_lite.ini"
#define DL_CONFIG_PATH_ALT "/data/discord_lite/config.ini"
#define DL_TOKEN_MAX 512

typedef struct {
    char token[DL_TOKEN_MAX];
    char guild_id[64];
    char channel_id[64];
    char application_id[64];
    char details[128];
    char state[128];
    char large_image[64];
    char small_image[64];
    char name_override[128];
    char source_path[256];
    int enabled;
    int show_idle;
    int voice_enabled;
    int poll_interval_s;
    int debug;
} dl_config_t;

extern dl_config_t g_cfg;

void dl_config_defaults(dl_config_t *cfg);
int dl_config_load(dl_config_t *cfg);
int dl_config_load_silent(dl_config_t *cfg);
int dl_config_save(const dl_config_t *cfg);
void dl_config_mark_dirty(void);
int dl_config_take_dirty(void);
int dl_config_has_token(const dl_config_t *cfg);

#endif
