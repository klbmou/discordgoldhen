#ifndef DISCORD_LITE_OPUS_CELT_H
#define DISCORD_LITE_OPUS_CELT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int sceOpusCeltEncGetSize(int channels);
int sceOpusCeltEncCreate(void *state, int sampleRate, int channels,
                         int application);
int sceOpusCeltEncEncode(void *state, const int16_t *samples, int frameSize,
                         uint8_t *data, int maxDataBytes);
int sceOpusCeltEncDestroy(void *state);

int sceOpusCeltDecGetSize(int channels);
int sceOpusCeltDecCreate(void *state, int sampleRate, int channels);
int sceOpusCeltDecDecode(void *state, const uint8_t *data, int bytes,
                         int16_t *pcm, int capacity);
int sceOpusCeltDecDestroy(void *state);

#ifdef __cplusplus
}
#endif

#endif
