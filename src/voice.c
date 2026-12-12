#include "voice.h"
#include "compat.h"
#include "log.h"
#include "b64.h"
#include "jsonlite.h"
#include "ws.h"
#include "ws_frame.h"

#include <mbedtls/gcm.h>
#include <orbis/AudioIn.h>
#include <orbis/AudioOut.h>
#include <orbis/Net.h>
#include <orbis/OpusCelt.h>
#include <orbis/libkernel.h>

#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define V_SAMPLE_RATE 48000
#define V_FRAME_SAMPLES 960
#define V_CHANNELS 2
#define V_PCM_SAMPLES (V_FRAME_SAMPLES * V_CHANNELS)
#define V_MAX_OPUS 1275
#define V_MIX_SLOTS 16
#define V_AUDIO_USER 255
#define V_AUDIO_IN_VOICE 0
#define V_AUDIO_IN_GENERAL 1
#define V_AUDIO_FORMAT_MONO 0
#define V_AUDIO_OUT_VOICE 2
#define V_AUDIO_OUT_MAIN 0
#define V_AUDIO_FORMAT_STEREO 1
#define V_ENC_APPLICATION 2051

#define VF_HELLO 1
#define VF_READY 2
#define VF_SESSION 4

typedef struct {
    volatile int lock;
    uint32_t base_ts;
    int started;
    int read;
    int32_t pcm[V_MIX_SLOTS][V_PCM_SAMPLES];
    unsigned char have[V_MIX_SLOTS];
} voice_mix_t;

typedef struct {
    ws_t ws;
    int udp;
    int in_fd;
    int out_fd;
    void *encoder;
    void *decoder;
    int play_started;
    volatile int play_stop;
    int out_error_logged;
    int in_error_logged;
    int tx_logged;
    int rx_logged;
    int text_error_logged;
    int decoder_error_logged;
    uint32_t ssrc;
    uint32_t timestamp;
    uint32_t nonce;
    uint16_t sequence;
    uint32_t flags;
    int hb_interval_ms;
    int64_t last_hb;
    int seq_ack;
    int have_seq_ack;
    int aes_ready;
    char ready_ip[64];
    int ready_port;
    char external_ip[64];
    int external_port;
    struct sockaddr_in remote;
    unsigned char key[32];
    mbedtls_gcm_context gcm;
    int gcm_ready;
    voice_mix_t mix;
    OrbisPthread play_thread;
} voice_rt_t;

typedef struct {
    volatile int lock;
    volatile int stop;
    volatile int running;
    int pending;
    int thread_created;
    int have_state;
    int have_server;
    char self_user[32];
    char guild_id[64];
    char channel_id[64];
    char session_id[128];
    char endpoint[256];
    char host[256];
    int port;
    char vtoken[512];
    OrbisPthread thread;
} voice_ctl_t;

static voice_ctl_t g_ctl;
static voice_rt_t g_rt;

static void vlock(void)
{
    while (__sync_lock_test_and_set(&g_ctl.lock, 1)) {
        usleep(1000);
    }
}

static void vunlock(void)
{
    __sync_lock_release(&g_ctl.lock);
}

static void copy_text(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0) {
        return;
    }
    if (!src) {
        src = "";
    }
    strncpy(dst, src, cap - 1);
    dst[cap - 1] = 0;
}

static int json_string(const jl_val_t *v, char *out, size_t cap)
{
    if (!v || v->type != JL_STRING || !v->str || !cap) {
        return -1;
    }
    if (v->strlen >= cap) {
        return -1;
    }
    memcpy(out, v->str, v->strlen);
    out[v->strlen] = 0;
    return 0;
}

static int json_u32(const jl_val_t *v, uint32_t *out)
{
    if (!v || v->type != JL_NUMBER || v->num < 0.0 || v->num > 4294967295.0) {
        return -1;
    }
    *out = (uint32_t)v->num;
    return 0;
}

static int b64url_value(char c)
{
    if (c >= 'A' && c <= 'Z') {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9') {
        return c - '0' + 52;
    }
    if (c == '-') {
        return 62;
    }
    if (c == '_') {
        return 63;
    }
    return -1;
}

static int user_from_token(const char *token, char *out, size_t cap)
{
    const char *p = token;
    const char *dot;
    unsigned char decoded[32];
    uint32_t bits = 0;
    int nbits = 0;
    size_t n = 0;

    if (!token || !out || cap < 2) {
        return -1;
    }
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (!strncmp(p, "Bot ", 4)) {
        p += 4;
    }
    dot = strchr(p, '.');
    if (!dot) {
        dot = p + strlen(p);
    }
    while (p < dot) {
        int v = b64url_value(*p++);
        if (v < 0) {
            break;
        }
        bits = (bits << 6) | (uint32_t)v;
        nbits += 6;
        if (nbits >= 8) {
            nbits -= 8;
            if (n < sizeof(decoded)) {
                decoded[n++] = (unsigned char)((bits >> nbits) & 0xff);
            }
        }
    }
    if (n == 0 || n >= cap) {
        memset(decoded, 0, sizeof(decoded));
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        if (decoded[i] < '0' || decoded[i] > '9') {
            memset(decoded, 0, sizeof(decoded));
            return -1;
        }
        out[i] = (char)decoded[i];
    }
    out[n] = 0;
    memset(decoded, 0, sizeof(decoded));
    return 0;
}

static int endpoint_parse(const char *endpoint, char *host, size_t cap, int *port)
{
    const char *p = endpoint;
    size_t n;

    if (!endpoint || !host || !port) {
        return -1;
    }
    if (!strncmp(p, "wss://", 6)) {
        p += 6;
    } else if (!strncmp(p, "ws://", 5)) {
        p += 5;
    }
    n = strcspn(p, "/?#");
    if (n == 0 || n >= cap) {
        return -1;
    }
    memcpy(host, p, n);
    host[n] = 0;
    *port = 443;
    {
        char *colon = strchr(host, ':');
        if (colon) {
            char *end = NULL;
            long v;
            *colon = 0;
            v = strtol(colon + 1, &end, 10);
            if (!end || *end || v <= 0 || v > 65535 || !host[0]) {
                return -1;
            }
            *port = (int)v;
        }
    }
    return 0;
}

static int make_ws_key(char *out, size_t cap)
{
    unsigned char bytes[16];

    if (!out || cap < 25) {
        return -1;
    }
    if (dl_random_bytes(bytes, sizeof(bytes)) != 0) {
        memset(bytes, 0, sizeof(bytes));
        return -1;
    }
    b64_encode(bytes, sizeof(bytes), out);
    memset(bytes, 0, sizeof(bytes));
    return 0;
}

static int voice_send_json(voice_rt_t *rt, const char *json)
{
    if (!rt || !json || !rt->ws.connected) {
        return -1;
    }
    return ws_send_text(&rt->ws, json, strlen(json)) < 0 ? -1 : 0;
}

static int voice_send_identify(voice_rt_t *rt, const char *guild,
                               const char *user, const char *session,
                               const char *token)
{
    char payload[1024];
    int n;
    int rc;

    n = snprintf(payload, sizeof(payload),
                 "{\"op\":0,\"d\":{\"server_id\":\"%s\",\"user_id\":\"%s\","
                 "\"session_id\":\"%s\",\"token\":\"%s\"}}",
                 guild, user, session, token);
    if (n <= 0 || (size_t)n >= sizeof(payload)) {
        return -1;
    }
    rc = voice_send_json(rt, payload);
    memset(payload, 0, sizeof(payload));
    return rc;
}

static void voice_heartbeat_tick(voice_rt_t *rt)
{
    char payload[160];
    int64_t now;
    long interval_s;

    if (!rt || !(rt->flags & VF_HELLO) || rt->hb_interval_ms <= 0) {
        return;
    }
    now = orbis_mono_s();
    interval_s = rt->hb_interval_ms / 1000;
    if (interval_s < 1) {
        interval_s = 1;
    }
    if (now - rt->last_hb < interval_s) {
        return;
    }
    snprintf(payload, sizeof(payload),
             "{\"op\":3,\"d\":{\"t\":%lld,\"seq_ack\":%d}}",
             (long long)time(NULL) * 1000,
             rt->have_seq_ack ? rt->seq_ack : -1);
    if (voice_send_json(rt, payload) != 0) {
        if (!rt->text_error_logged) {
            rt->text_error_logged = 1;
            dl_logf("voice: heartbeat send failed");
        }
        return;
    }
    rt->last_hb = now;
}

static int voice_handle_hello(voice_rt_t *rt, const jl_val_t *root)
{
    const jl_val_t *d = jl_obj_get(root, "d");
    const jl_val_t *hi = d ? jl_obj_get(d, "heartbeat_interval") : NULL;

    if (hi && hi->type == JL_NUMBER && hi->num >= 0.0) {
        rt->hb_interval_ms = (int)hi->num;
    }
    if (rt->hb_interval_ms <= 0) {
        rt->hb_interval_ms = 41250;
    }
    rt->last_hb = orbis_mono_s();
    rt->flags |= VF_HELLO;
    return 0;
}

static int voice_handle_ready(voice_rt_t *rt, const jl_val_t *root)
{
    const jl_val_t *d = jl_obj_get(root, "d");
    const jl_val_t *ip;
    const jl_val_t *port;
    const jl_val_t *ssrc;
    const jl_val_t *modes;

    if (!d) {
        return -1;
    }
    ip = jl_obj_get(d, "ip");
    port = jl_obj_get(d, "port");
    ssrc = jl_obj_get(d, "ssrc");
    modes = jl_obj_get(d, "modes");
    if (json_string(ip, rt->ready_ip, sizeof(rt->ready_ip)) != 0 ||
        !port || port->type != JL_NUMBER || port->num <= 0.0 ||
        port->num > 65535.0 || json_u32(ssrc, &rt->ssrc) != 0) {
        return -1;
    }
    rt->ready_port = (int)port->num;
    rt->aes_ready = 0;
    if (modes && modes->type == JL_ARRAY) {
        for (size_t i = 0; i < (size_t)modes->count; i++) {
            const jl_val_t *m = jl_arr_at(modes, i);
            if (m && m->type == JL_STRING && m->str &&
                m->strlen == 25 &&
                !memcmp(m->str, "aead_aes256_gcm_rtpsize", 25)) {
                rt->aes_ready = 1;
            }
        }
    }
    rt->flags |= VF_READY;
    return 0;
}

static int voice_handle_session(voice_rt_t *rt, const jl_val_t *root)
{
    const jl_val_t *d = jl_obj_get(root, "d");
    const jl_val_t *mode;
    const jl_val_t *key;
    const jl_val_t *dave;
    unsigned char secret[32];
    int have_secret = 0;
    int rc;

    if (!d) {
        return -1;
    }
    mode = jl_obj_get(d, "mode");
    key = jl_obj_get(d, "secret_key");
    if (!mode || mode->type != JL_STRING || !mode->str ||
        mode->strlen != 25 ||
        memcmp(mode->str, "aead_aes256_gcm_rtpsize", 25) != 0) {
        dl_logf("voice: unsupported encryption mode");
        return -1;
    }
    if (!key || key->type != JL_ARRAY || key->count < 32) {
        dl_logf("voice: invalid session key");
        return -1;
    }
    memset(secret, 0, sizeof(secret));
    for (size_t i = 0; i < 32; i++) {
        const jl_val_t *v = jl_arr_at(key, i);
        if (!v || v->type != JL_NUMBER || v->num < 0.0 || v->num > 255.0) {
            memset(secret, 0, sizeof(secret));
            dl_logf("voice: invalid session key");
            return -1;
        }
        secret[i] = (unsigned char)v->num;
    }
    mbedtls_gcm_init(&rt->gcm);
    rc = mbedtls_gcm_setkey(&rt->gcm, MBEDTLS_CIPHER_ID_AES, secret, 256);
    if (rc != 0) {
        memset(secret, 0, sizeof(secret));
        mbedtls_gcm_free(&rt->gcm);
        dl_logf("voice: session key setup failed (%d)", rc);
        return -1;
    }
    memcpy(rt->key, secret, sizeof(rt->key));
    memset(secret, 0, sizeof(secret));
    rt->gcm_ready = 1;
    have_secret = 1;
    dave = jl_obj_get(d, "dave_protocol_version");
    if (dave && dave->type == JL_NUMBER && dave->num > 0.0) {
        dl_logf("voice: DAVE protocol %d negotiated; incoming audio may be unavailable",
                (int)dave->num);
    }
    if (have_secret) {
        rt->flags |= VF_SESSION;
    }
    return 0;
}

static int voice_handle_ws_payload(voice_rt_t *rt, const char *buf, int len)
{
    jl_val_t *root;
    const jl_val_t *op;
    const jl_val_t *seq;
    int opcode;
    int rc = 0;

    if (!rt || !buf || len <= 0) {
        return -1;
    }
    root = jl_parse(buf, (size_t)len);
    if (!root || root->type != JL_OBJECT) {
        jl_free(root);
        return -1;
    }
    seq = jl_obj_get(root, "seq");
    if (seq && seq->type == JL_NUMBER && seq->num >= 0.0 && seq->num <= 2147483647.0) {
        rt->seq_ack = (int)seq->num;
        rt->have_seq_ack = 1;
    }
    op = jl_obj_get(root, "op");
    opcode = op && op->type == JL_NUMBER ? (int)op->num : -1;
    switch (opcode) {
    case 8:
        rc = voice_handle_hello(rt, root);
        break;
    case 2:
        rc = voice_handle_ready(rt, root);
        break;
    case 4:
        rc = voice_handle_session(rt, root);
        break;
    case 6:
    case 9:
    case 5:
        break;
    default:
        break;
    }
    jl_free(root);
    return rc;
}

static int voice_ws_pump(voice_rt_t *rt, uint32_t need, int timeout_s)
{
    char buf[2048];
    int64_t deadline = orbis_mono_s() + timeout_s;

    for (;;) {
        for (int i = 0; i < 16; i++) {
            int op = 0;
            int fin = 0;
            int nr = ws_recv_frame(&rt->ws, buf, sizeof(buf), &op, &fin);
            if (nr == -3) {
                continue;
            }
            if (nr < 0) {
                return -1;
            }
            if (nr == 0) {
                break;
            }
            if (op == 8) {
                unsigned code = 0;
                if (ws_close_payload_valid((const unsigned char *)buf, (size_t)nr, &code)) {
                    dl_logf("voice: gateway closed (%u)", code);
                } else {
                    dl_logf("voice: gateway closed");
                }
                return -1;
            }
            if (op == 9) {
                if (ws_pong(&rt->ws, (const unsigned char *)buf, (size_t)nr) < 0) {
                    return -1;
                }
                continue;
            }
            if (op == 1 || op == 0) {
                if (voice_handle_ws_payload(rt, buf, nr) != 0) {
                    return -1;
                }
            }
        }
        if ((rt->flags & need) == need) {
            return 0;
        }
        if (g_ctl.stop) {
            return -2;
        }
        voice_heartbeat_tick(rt);
        if (orbis_mono_s() >= deadline) {
            return -4;
        }
        usleep(20000);
    }
}

static int voice_ws_nonblock(voice_rt_t *rt)
{
    char buf[2048];

    for (int i = 0; i < 16; i++) {
        int op = 0;
        int fin = 0;
        int nr = ws_recv_frame(&rt->ws, buf, sizeof(buf), &op, &fin);
        if (nr == -3) {
            continue;
        }
        if (nr < 0) {
            return -1;
        }
        if (nr == 0) {
            return 0;
        }
        if (op == 8) {
            unsigned code = 0;
            if (ws_close_payload_valid((const unsigned char *)buf, (size_t)nr, &code)) {
                dl_logf("voice: gateway closed (%u)", code);
            } else {
                dl_logf("voice: gateway closed");
            }
            return -1;
        }
        if (op == 9) {
            if (ws_pong(&rt->ws, (const unsigned char *)buf, (size_t)nr) < 0) {
                return -1;
            }
            continue;
        }
        if (op == 1 || op == 0) {
            if (voice_handle_ws_payload(rt, buf, nr) != 0) {
                return -1;
            }
        }
    }
    return 0;
}

static int voice_udp_open(voice_rt_t *rt)
{
    struct sockaddr_in local;
    unsigned char packet[74];
    int on = 1;
    int fd;

    fd = sceNetSocket("discordVoice", ORBIS_NET_AF_INET, ORBIS_NET_SOCK_DGRAM,
                      ORBIS_NET_IPPROTO_UDP);
    if (fd < 0) {
        dl_logf("voice: UDP socket failed (%d)", fd);
        return -1;
    }
    sceNetSetsockopt(fd, SOL_SOCKET, SO_NBIO, &on, sizeof(on));
    memset(&local, 0, sizeof(local));
    local.sin_len = (uint8_t)sizeof(local);
    local.sin_family = ORBIS_NET_AF_INET;
    local.sin_port = 0;
    local.sin_addr.s_addr = 0;
    if (sceNetBind(fd, (const OrbisNetSockaddr *)&local, sizeof(local)) < 0) {
        dl_logf("voice: UDP bind failed");
        sceNetSocketClose(fd);
        return -1;
    }
    memset(&rt->remote, 0, sizeof(rt->remote));
    rt->remote.sin_len = (uint8_t)sizeof(rt->remote);
    rt->remote.sin_family = ORBIS_NET_AF_INET;
    rt->remote.sin_port = sceNetHtons((uint16_t)rt->ready_port);
    if (sceNetInetPton(ORBIS_NET_AF_INET, rt->ready_ip,
                       &rt->remote.sin_addr) != 1) {
        dl_logf("voice: unsupported voice address");
        sceNetSocketClose(fd);
        return -1;
    }
    memset(packet, 0, sizeof(packet));
    packet[0] = 0;
    packet[1] = 1;
    packet[2] = 0;
    packet[3] = 70;
    packet[4] = (unsigned char)(rt->ssrc >> 24);
    packet[5] = (unsigned char)(rt->ssrc >> 16);
    packet[6] = (unsigned char)(rt->ssrc >> 8);
    packet[7] = (unsigned char)rt->ssrc;
    if (sceNetSendto(fd, packet, sizeof(packet), 0,
                     (const OrbisNetSockaddr *)&rt->remote, sizeof(rt->remote)) < 0) {
        dl_logf("voice: UDP discovery send failed");
        sceNetSocketClose(fd);
        return -1;
    }
    {
        int64_t deadline = orbis_mono_s() + 5;
        unsigned char reply[128];
        while (orbis_mono_s() < deadline && !g_ctl.stop) {
            struct sockaddr_in from;
            OrbisNetSocklen_t fromlen = sizeof(from);
            int n = sceNetRecvfrom(fd, reply, sizeof(reply), 0,
                                   (OrbisNetSockaddr *)&from, &fromlen);
            if (n >= 74 && reply[0] == 0 && reply[1] == 2) {
                uint32_t got_ssrc = ((uint32_t)reply[4] << 24) |
                                    ((uint32_t)reply[5] << 16) |
                                    ((uint32_t)reply[6] << 8) |
                                    (uint32_t)reply[7];
                if (got_ssrc == rt->ssrc) {
                    size_t ip_len = strnlen((const char *)reply + 8, 64);
                    if (ip_len > 0 && ip_len < sizeof(rt->external_ip)) {
                        memcpy(rt->external_ip, reply + 8, ip_len);
                        rt->external_ip[ip_len] = 0;
                        rt->external_port = ((int)reply[72] << 8) | reply[73];
                        rt->udp = fd;
                        return 0;
                    }
                }
            }
            usleep(20000);
        }
    }
    dl_logf("voice: UDP discovery timed out");
    sceNetSocketClose(fd);
    return -1;
}

static int voice_select_protocol(voice_rt_t *rt)
{
    char payload[512];
    int n = snprintf(payload, sizeof(payload),
                     "{\"op\":1,\"d\":{\"protocol\":\"udp\",\"data\":{"
                     "\"address\":\"%s\",\"port\":%d,"
                     "\"mode\":\"aead_aes256_gcm_rtpsize\"}}}",
                     rt->external_ip, rt->external_port);

    if (n <= 0 || (size_t)n >= sizeof(payload)) {
        return -1;
    }
    return voice_send_json(rt, payload);
}

static void voice_send_speaking(voice_rt_t *rt, int speaking)
{
    char payload[128];

    snprintf(payload, sizeof(payload),
             "{\"op\":5,\"d\":{\"speaking\":%d,\"delay\":0,\"ssrc\":%u}}",
             speaking ? 1 : 0, rt->ssrc);
    voice_send_json(rt, payload);
}

static void mix_lock(voice_mix_t *m)
{
    while (__sync_lock_test_and_set(&m->lock, 1)) {
        usleep(500);
    }
}

static void mix_unlock(voice_mix_t *m)
{
    __sync_lock_release(&m->lock);
}

static void voice_mix_add(voice_rt_t *rt, uint32_t ts, const int16_t *pcm)
{
    voice_mix_t *m = &rt->mix;
    int frames;
    int slot;
    int32_t diff;

    if (!pcm) {
        return;
    }
    mix_lock(m);
    if (!m->started) {
        m->started = 1;
        m->base_ts = ts;
        m->read = 0;
        memset(m->have, 0, sizeof(m->have));
    }
    diff = (int32_t)(ts - m->base_ts);
    if (diff < 0) {
        mix_unlock(m);
        return;
    }
    frames = diff / V_FRAME_SAMPLES;
    if (frames >= V_MIX_SLOTS) {
        m->base_ts = ts;
        m->read = 0;
        frames = 0;
        memset(m->have, 0, sizeof(m->have));
    }
    slot = (m->read + frames) % V_MIX_SLOTS;
    for (int i = 0; i < V_PCM_SAMPLES; i++) {
        m->pcm[slot][i] += pcm[i];
    }
    m->have[slot] = 1;
    mix_unlock(m);
}

static void voice_mix_read(voice_rt_t *rt, int16_t *out)
{
    voice_mix_t *m = &rt->mix;
    int slot;

    if (!out) {
        return;
    }
    mix_lock(m);
    memset(out, 0, V_PCM_SAMPLES * sizeof(int16_t));
    if (!m->started) {
        mix_unlock(m);
        return;
    }
    slot = m->read;
    if (m->have[slot]) {
        for (int i = 0; i < V_PCM_SAMPLES; i++) {
            int32_t v = m->pcm[slot][i];
            if (v > 32767) {
                v = 32767;
            } else if (v < -32768) {
                v = -32768;
            }
            out[i] = (int16_t)v;
        }
        memset(m->pcm[slot], 0, sizeof(m->pcm[slot]));
        m->have[slot] = 0;
    }
    m->read = (m->read + 1) % V_MIX_SLOTS;
    m->base_ts += V_FRAME_SAMPLES;
    mix_unlock(m);
}

static void *voice_play_main(void *arg)
{
    voice_rt_t *rt = (voice_rt_t *)arg;
    int16_t pcm[V_PCM_SAMPLES];

    while (!rt->play_stop && !g_ctl.stop) {
        int rc;
        voice_mix_read(rt, pcm);
        rc = sceAudioOutOutput(rt->out_fd, pcm);
        if (rc < 0) {
            if (!rt->out_error_logged) {
                rt->out_error_logged = 1;
                dl_logf("voice: playback stopped (%d)", rc);
            }
            break;
        }
    }
    return NULL;
}

static int voice_play_start(voice_rt_t *rt)
{
    OrbisPthreadAttr attr;
    int rc;

    if (scePthreadAttrInit(&attr) != 0) {
        return -1;
    }
    scePthreadAttrSetstacksize(&attr, 512 * 1024);
    rc = scePthreadCreate(&rt->play_thread, &attr, (void *)voice_play_main,
                          rt, "discord_voice_play");
    scePthreadAttrDestroy(&attr);
    if (rc != 0) {
        dl_logf("voice: playback thread failed (%d)", rc);
        return -1;
    }
    rt->play_started = 1;
    return 0;
}

static void voice_audio_stop(voice_rt_t *rt)
{
    if (rt->play_started) {
        rt->play_stop = 1;
        scePthreadJoin(rt->play_thread, NULL);
        rt->play_started = 0;
    }
    if (rt->out_fd >= 0) {
        sceAudioOutClose(rt->out_fd);
        rt->out_fd = -1;
    }
    if (rt->decoder) {
        sceOpusCeltDecDestroy(rt->decoder);
        free(rt->decoder);
        rt->decoder = NULL;
    }
    if (rt->in_fd >= 0) {
        sceAudioInClose(rt->in_fd);
        rt->in_fd = -1;
    }
    if (rt->encoder) {
        sceOpusCeltEncDestroy(rt->encoder);
        free(rt->encoder);
        rt->encoder = NULL;
    }
}

static void voice_audio_start(voice_rt_t *rt)
{
    int rc;

    rc = sceAudioInInit();
    if (rc < 0) {
        dl_dbgf("voice: AudioIn init returned %d", rc);
    }
    rt->in_fd = sceAudioInOpen(V_AUDIO_USER, V_AUDIO_IN_VOICE, 0,
                               V_FRAME_SAMPLES, V_SAMPLE_RATE,
                               V_AUDIO_FORMAT_MONO);
    if (rt->in_fd < 0) {
        rt->in_fd = sceAudioInOpen(V_AUDIO_USER, V_AUDIO_IN_GENERAL, 0,
                                   V_FRAME_SAMPLES, V_SAMPLE_RATE,
                                   V_AUDIO_FORMAT_MONO);
    }
    if (rt->in_fd >= 0) {
        int enc_size = sceOpusCeltEncGetSize(1);
        if (enc_size > 0) {
            rt->encoder = malloc((size_t)enc_size);
            if (rt->encoder) {
                rc = sceOpusCeltEncCreate(rt->encoder, V_SAMPLE_RATE, 1,
                                          V_ENC_APPLICATION);
                if (rc != 0) {
                    dl_logf("voice: encoder create failed (%d)", rc);
                    free(rt->encoder);
                    rt->encoder = NULL;
                }
            }
        }
        if (!rt->encoder) {
            sceAudioInClose(rt->in_fd);
            rt->in_fd = -1;
        } else {
            dl_logf("voice: microphone capture started");
        }
    } else {
        dl_logf("voice: microphone unavailable");
    }

    rc = sceAudioOutInit();
    if (rc < 0) {
        dl_dbgf("voice: AudioOut init returned %d", rc);
    }
    rt->out_fd = sceAudioOutOpen(V_AUDIO_USER, V_AUDIO_OUT_VOICE, 0,
                                 V_FRAME_SAMPLES, V_SAMPLE_RATE,
                                 V_AUDIO_FORMAT_STEREO);
    if (rt->out_fd < 0) {
        rt->out_fd = sceAudioOutOpen(V_AUDIO_USER, V_AUDIO_OUT_MAIN, 0,
                                     V_FRAME_SAMPLES, V_SAMPLE_RATE,
                                     V_AUDIO_FORMAT_STEREO);
    }
    if (rt->out_fd >= 0) {
        int dec_size = sceOpusCeltDecGetSize(V_CHANNELS);
        if (dec_size > 0) {
            rt->decoder = malloc((size_t)dec_size);
            if (rt->decoder) {
                rc = sceOpusCeltDecCreate(rt->decoder, V_SAMPLE_RATE, V_CHANNELS);
                if (rc != 0) {
                    dl_logf("voice: decoder create failed (%d)", rc);
                    free(rt->decoder);
                    rt->decoder = NULL;
                }
            }
        }
        if (!rt->decoder) {
            sceAudioOutClose(rt->out_fd);
            rt->out_fd = -1;
        } else if (voice_play_start(rt) == 0) {
            dl_logf("voice: playback started");
        } else {
            sceAudioOutClose(rt->out_fd);
            rt->out_fd = -1;
            sceOpusCeltDecDestroy(rt->decoder);
            free(rt->decoder);
            rt->decoder = NULL;
        }
    } else {
        dl_logf("voice: playback unavailable");
    }
}

static int voice_send_audio(voice_rt_t *rt, const int16_t *pcm)
{
    unsigned char opus[V_MAX_OPUS];
    unsigned char packet[12 + V_MAX_OPUS + 16 + 4];
    unsigned char nonce[12];
    unsigned char tag[16];
    int opus_len;
    int rc;
    size_t total;

    opus_len = sceOpusCeltEncEncode(rt->encoder, pcm, V_FRAME_SAMPLES,
                                    opus, sizeof(opus));
    if (opus_len <= 0) {
        return -1;
    }
    packet[0] = 0x80;
    packet[1] = 0x78;
    packet[2] = (unsigned char)(rt->sequence >> 8);
    packet[3] = (unsigned char)rt->sequence;
    packet[4] = (unsigned char)(rt->timestamp >> 24);
    packet[5] = (unsigned char)(rt->timestamp >> 16);
    packet[6] = (unsigned char)(rt->timestamp >> 8);
    packet[7] = (unsigned char)rt->timestamp;
    packet[8] = (unsigned char)(rt->ssrc >> 24);
    packet[9] = (unsigned char)(rt->ssrc >> 16);
    packet[10] = (unsigned char)(rt->ssrc >> 8);
    packet[11] = (unsigned char)rt->ssrc;
    memset(nonce, 0, sizeof(nonce));
    nonce[0] = (unsigned char)(rt->nonce >> 24);
    nonce[1] = (unsigned char)(rt->nonce >> 16);
    nonce[2] = (unsigned char)(rt->nonce >> 8);
    nonce[3] = (unsigned char)rt->nonce;
    rc = mbedtls_gcm_crypt_and_tag(&rt->gcm, MBEDTLS_GCM_ENCRYPT,
                                   (size_t)opus_len, nonce, sizeof(nonce),
                                   packet, 12, opus, packet + 12,
                                   sizeof(tag), tag);
    if (rc != 0) {
        return -1;
    }
    memcpy(packet + 12 + opus_len, tag, sizeof(tag));
    memcpy(packet + 12 + opus_len + sizeof(tag), nonce, 4);
    total = 12 + (size_t)opus_len + sizeof(tag) + 4;
    rc = sceNetSendto(rt->udp, packet, total, 0,
                      (const OrbisNetSockaddr *)&rt->remote,
                      sizeof(rt->remote));
    rt->sequence++;
    rt->timestamp += V_FRAME_SAMPLES;
    rt->nonce++;
    if (rc < 0) {
        return -1;
    }
    if (!rt->tx_logged) {
        rt->tx_logged = 1;
        dl_logf("voice: microphone stream active");
    }
    return 0;
}

static int voice_decrypt(voice_rt_t *rt, const unsigned char *packet, int len,
                         unsigned char *plain, int *plain_len)
{
    size_t off;
    size_t cipher_len;
    unsigned char nonce[12];
    int cc;
    int ext = 0;

    if (!rt || !packet || !plain || !plain_len || len < 12) {
        return -1;
    }
    cc = packet[0] & 0x0f;
    off = 12 + (size_t)cc * 4;
    if (off > (size_t)len) {
        return -1;
    }
    if (packet[0] & 0x10) {
        if (off + 4 > (size_t)len) {
            return -1;
        }
        ext = packet[off + 2] * 256 + packet[off + 3];
        off += 4 + (size_t)ext * 4;
        if (off > (size_t)len) {
            return -1;
        }
    }
    if ((size_t)len < off + 16 + 4) {
        return -1;
    }
    cipher_len = (size_t)len - off - 16 - 4;
    memset(nonce, 0, sizeof(nonce));
    memcpy(nonce, packet + len - 4, 4);
    if (mbedtls_gcm_auth_decrypt(&rt->gcm, cipher_len, nonce, sizeof(nonce),
                                 packet, off, packet + off + cipher_len, 16,
                                 packet + off, plain) != 0) {
        return -1;
    }
    {
        int n = (int)cipher_len;
        if (ext) {
            int strip = ext * 4;
            if (strip > n) {
                return -1;
            }
            memmove(plain, plain + strip, (size_t)(n - strip));
            n -= strip;
        }
        if ((packet[0] & 0x20) && n > 0) {
            int pad = plain[n - 1];
            if (pad > 0 && pad <= n) {
                n -= pad;
            }
        }
        *plain_len = n;
    }
    return 0;
}

static void voice_udp_drain(voice_rt_t *rt)
{
    unsigned char packet[2048];
    unsigned char plain[2048];
    int16_t pcm[V_PCM_SAMPLES];

    if (!rt->gcm_ready) {
        return;
    }
    for (int i = 0; i < 8; i++) {
        struct sockaddr_in from;
        OrbisNetSocklen_t fromlen = sizeof(from);
        int n = sceNetRecvfrom(rt->udp, packet, sizeof(packet), 0,
                               (OrbisNetSockaddr *)&from, &fromlen);
        int plain_len = 0;
        uint32_t ts;
        if (n <= 0) {
            return;
        }
        if (n < 12 || (packet[0] & 0xc0) != 0x80) {
            continue;
        }
        if ((packet[1] & 0x7f) != 0x78) {
            continue;
        }
        if (!rt->decoder) {
            continue;
        }
        if (voice_decrypt(rt, packet, n, plain, &plain_len) != 0) {
            continue;
        }
        if (plain_len <= 0) {
            continue;
        }
        ts = ((uint32_t)packet[4] << 24) | ((uint32_t)packet[5] << 16) |
             ((uint32_t)packet[6] << 8) | packet[7];
        if (sceOpusCeltDecDecode(rt->decoder, plain, plain_len, pcm,
                                 sizeof(pcm)) <= 0) {
            if (!rt->decoder_error_logged) {
                rt->decoder_error_logged = 1;
                dl_dbgf("voice: decoder rejected an incoming packet");
            }
            continue;
        }
        voice_mix_add(rt, ts, pcm);
        if (!rt->rx_logged) {
            rt->rx_logged = 1;
            dl_logf("voice: incoming audio active");
        }
    }
}

static int voice_session_loop(voice_rt_t *rt)
{
    int16_t pcm[V_FRAME_SAMPLES];

    for (;;) {
        if (g_ctl.stop) {
            return 0;
        }
        if (voice_ws_nonblock(rt) != 0) {
            return -1;
        }
        voice_udp_drain(rt);
        voice_heartbeat_tick(rt);
        if (rt->encoder && rt->in_fd >= 0) {
            int rc = sceAudioInInput(rt->in_fd, pcm);
            if (rc < 0) {
                if (!rt->in_error_logged) {
                    rt->in_error_logged = 1;
                    dl_logf("voice: microphone read failed (%d)", rc);
                }
                usleep(20000);
            } else {
                voice_send_audio(rt, pcm);
            }
        } else {
            usleep(20000);
        }
    }
}

static void voice_cleanup(voice_rt_t *rt)
{
    if (!rt) {
        return;
    }
    if (rt->ws.connected) {
        voice_send_speaking(rt, 0);
    }
    voice_audio_stop(rt);
    if (rt->udp >= 0) {
        sceNetSocketClose(rt->udp);
        rt->udp = -1;
    }
    ws_close(&rt->ws);
    if (rt->gcm_ready) {
        mbedtls_gcm_free(&rt->gcm);
        rt->gcm_ready = 0;
    }
    memset(rt->key, 0, sizeof(rt->key));
}

static void *voice_main(void *arg)
{
    char host[256];
    char token[512];
    char guild[64];
    char user[32];
    char session[128];
    char ws_key[32];
    int port;
    voice_rt_t *rt = &g_rt;
    int rc;

    (void)arg;
    vlock();
    copy_text(host, sizeof(host), g_ctl.host);
    copy_text(token, sizeof(token), g_ctl.vtoken);
    copy_text(guild, sizeof(guild), g_ctl.guild_id);
    copy_text(user, sizeof(user), g_ctl.self_user);
    copy_text(session, sizeof(session), g_ctl.session_id);
    port = g_ctl.port;
    memset(g_ctl.vtoken, 0, sizeof(g_ctl.vtoken));
    vunlock();

    memset(rt, 0, sizeof(*rt));
    rt->udp = -1;
    rt->in_fd = -1;
    rt->out_fd = -1;
    rt->ws.fd = -1;
    rt->ws.sock = -1;
    rt->play_stop = 0;

    if (!host[0] || !token[0] || !guild[0] || !user[0] || !session[0]) {
        dl_logf("voice: incomplete voice session");
        goto done;
    }
    dl_logf("voice: connecting gateway");
    if (make_ws_key(ws_key, sizeof(ws_key)) != 0) {
        dl_logf("voice: handshake key failed");
        goto done;
    }
    if (ws_connect(&rt->ws, host, port, "/?v=8", ws_key) != 0) {
        dl_logf("voice: websocket connect failed");
        goto done;
    }
    memset(ws_key, 0, sizeof(ws_key));
    if (voice_send_identify(rt, guild, user, session, token) != 0) {
        dl_logf("voice: identify send failed");
        goto done;
    }
    memset(token, 0, sizeof(token));
    rc = voice_ws_pump(rt, VF_HELLO | VF_READY, 20);
    if (rc != 0) {
        dl_logf("voice: ready failed (%d)", rc);
        goto done;
    }
    if (!rt->aes_ready) {
        dl_logf("voice: AES-GCM mode not offered");
        goto done;
    }
    rt->sequence = (uint16_t)time(NULL);
    rt->timestamp = (uint32_t)time(NULL);
    rt->nonce = 0;
    if (voice_udp_open(rt) != 0) {
        goto done;
    }
    if (voice_select_protocol(rt) != 0) {
        dl_logf("voice: select protocol failed");
        goto done;
    }
    rc = voice_ws_pump(rt, VF_SESSION, 10);
    if (rc != 0) {
        dl_logf("voice: session description failed (%d)", rc);
        goto done;
    }
    voice_audio_start(rt);
    voice_send_speaking(rt, 1);
    dl_logf("voice: session active");
    voice_session_loop(rt);

done:
    memset(token, 0, sizeof(token));
    memset(session, 0, sizeof(session));
    voice_cleanup(rt);
    vlock();
    g_ctl.running = 0;
    vunlock();
    return NULL;
}

static int voice_try_launch_locked(void)
{
    OrbisPthreadAttr attr;
    int rc;

    if (!g_ctl.pending || !g_ctl.have_state || !g_ctl.have_server ||
        g_ctl.thread_created || g_ctl.running) {
        return 0;
    }
    if (!g_ctl.host[0] || !g_ctl.vtoken[0] || !g_ctl.self_user[0] ||
        !g_ctl.session_id[0]) {
        return 0;
    }
    if (scePthreadAttrInit(&attr) != 0) {
        dl_logf("voice: thread attr failed");
        return -1;
    }
    scePthreadAttrSetstacksize(&attr, 1024 * 1024);
    g_ctl.stop = 0;
    g_ctl.running = 1;
    g_ctl.thread_created = 1;
    rc = scePthreadCreate(&g_ctl.thread, &attr, (void *)voice_main, NULL,
                          "discord_voice");
    scePthreadAttrDestroy(&attr);
    if (rc != 0) {
        g_ctl.running = 0;
        g_ctl.thread_created = 0;
        dl_logf("voice: thread create failed (%d)", rc);
        return -1;
    }
    return 0;
}

int dl_voice_start(const char *token, const char *guild_id, const char *channel_id)
{
    char self[32];

    if (!token || !token[0]) {
        dl_logf("voice: no Discord token, voice disabled");
        return -1;
    }
    if (!guild_id || !guild_id[0]) {
        dl_logf("voice: guild_id empty, voice disabled");
        return -1;
    }
    if (!channel_id || !channel_id[0]) {
        dl_logf("voice: channel_id empty, voice disabled");
        return -1;
    }
    self[0] = 0;
    if (user_from_token(token, self, sizeof(self)) != 0) {
        dl_dbgf("voice: user id unavailable from token");
    }
    dl_voice_stop();
    vlock();
    memset(&g_ctl, 0, sizeof(g_ctl));
    g_ctl.pending = 1;
    copy_text(g_ctl.guild_id, sizeof(g_ctl.guild_id), guild_id);
    copy_text(g_ctl.channel_id, sizeof(g_ctl.channel_id), channel_id);
    copy_text(g_ctl.self_user, sizeof(g_ctl.self_user), self);
    vunlock();
    memset(self, 0, sizeof(self));
    return 0;
}

void dl_voice_on_state(const char *user_id, const char *session_id,
                       const char *channel_id, const char *guild_id)
{
    int leave = 0;

    vlock();
    if (!g_ctl.pending) {
        vunlock();
        return;
    }
    if (channel_id && channel_id[0] &&
        strcmp(channel_id, g_ctl.channel_id) != 0) {
        vunlock();
        return;
    }
    if (guild_id && guild_id[0] &&
        strcmp(guild_id, g_ctl.guild_id) != 0) {
        vunlock();
        return;
    }
    if (!channel_id || !channel_id[0]) {
        if (g_ctl.self_user[0] && user_id &&
            strcmp(user_id, g_ctl.self_user) == 0) {
            leave = 1;
        }
        vunlock();
        if (leave) {
            dl_voice_stop();
        }
        return;
    }
    if (!session_id || !session_id[0]) {
        vunlock();
        return;
    }
    if (g_ctl.self_user[0]) {
        if (!user_id || strcmp(user_id, g_ctl.self_user) != 0) {
            vunlock();
            return;
        }
    } else if (user_id && user_id[0]) {
        copy_text(g_ctl.self_user, sizeof(g_ctl.self_user), user_id);
    }
    if (!g_ctl.have_state) {
        copy_text(g_ctl.session_id, sizeof(g_ctl.session_id), session_id);
        g_ctl.have_state = 1;
        voice_try_launch_locked();
    }
    vunlock();
}

void dl_voice_on_server(const char *token, const char *endpoint)
{
    char host[256];
    int port;

    if (!token || !token[0] || !endpoint || !endpoint[0]) {
        return;
    }
    if (endpoint_parse(endpoint, host, sizeof(host), &port) != 0) {
        dl_logf("voice: invalid server endpoint");
        return;
    }
    vlock();
    if (!g_ctl.pending || g_ctl.have_server) {
        vunlock();
        return;
    }
    copy_text(g_ctl.host, sizeof(g_ctl.host), host);
    g_ctl.port = port;
    copy_text(g_ctl.vtoken, sizeof(g_ctl.vtoken), token);
    copy_text(g_ctl.endpoint, sizeof(g_ctl.endpoint), endpoint);
    g_ctl.have_server = 1;
    voice_try_launch_locked();
    vunlock();
}

void dl_voice_stop(void)
{
    int created;

    vlock();
    g_ctl.stop = 1;
    created = g_ctl.thread_created;
    g_ctl.thread_created = 0;
    vunlock();
    if (created) {
        scePthreadJoin(g_ctl.thread, NULL);
    }
    vlock();
    g_ctl.running = 0;
    g_ctl.pending = 0;
    g_ctl.have_state = 0;
    g_ctl.have_server = 0;
    memset(g_ctl.vtoken, 0, sizeof(g_ctl.vtoken));
    memset(g_ctl.session_id, 0, sizeof(g_ctl.session_id));
    memset(g_ctl.endpoint, 0, sizeof(g_ctl.endpoint));
    vunlock();
}

void dl_voice_get_status(char *channel_id, size_t cap, int *active)
{
    vlock();
    if (channel_id && cap) {
        copy_text(channel_id, cap, g_ctl.channel_id);
    }
    if (active) {
        *active = g_ctl.running ? 1 : 0;
    }
    vunlock();
}
