#ifndef DISCORD_LITE_QR_H
#define DISCORD_LITE_QR_H

#define QR_MAX_SIZE 57
#define QR_MAX_TEXT 160

int qr_generate(const char *text, unsigned char *modules, int *size);

#endif
