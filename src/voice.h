#ifndef DISCORD_LITE_VOICE_H
#define DISCORD_LITE_VOICE_H

#include <stddef.h>

int dl_voice_start(const char *token, const char *guild_id, const char *channel_id);
void dl_voice_on_state(const char *user_id, const char *session_id,
                       const char *channel_id, const char *guild_id);
void dl_voice_on_server(const char *token, const char *endpoint);
void dl_voice_stop(void);
void dl_voice_get_status(char *channel_id, size_t cap, int *active);

#endif
