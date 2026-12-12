#ifndef DISCORD_LITE_AUDIO_IN_H
#define DISCORD_LITE_AUDIO_IN_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int sceAudioInInit(void);
int sceAudioInOpen(uint32_t userId, uint32_t type, uint32_t index,
                   uint32_t len, uint32_t freq, uint32_t param);
int sceAudioInInput(int handle, void *buf);
int sceAudioInClose(int handle);

#ifdef __cplusplus
}
#endif

#endif
