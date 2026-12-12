#include "discord_client.h"
#include "compat.h"
#include "detect.h"
#include "log.h"
#include "runtime.h"
#include "voice.h"

#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <orbis/libkernel.h>

#include "Utilities.h"
#include "b64.h"
#include "jsonlite.h"
#include "ws.h"
#include "ws_frame.h"

#define GW_HOST "gateway.discord.gg"
#define GW_PORT 443
#define GW_PATH "/?v=10&encoding=json"
#define LOCK_PATH "/data/GoldHEN/plugins/discord_lite.lock"
#define LOCK_STALE_S 600

typedef struct {
    ws_t ws;
    char token[512];
    char qos_token[512];
    int64_t last_heartbeat;
    int64_t last_ack;
    int64_t hb_interval_ms;
    int seq;
    int connected;
    int sent_hb;
    int64_t presence_sent_at[5];
    unsigned presence_next;
    size_t pending_presence_len;
    char pending_presence[4096];
} dl_session_t;

static dl_session_t g_session;
static volatile int g_stop;
static volatile int g_running;
static OrbisPthread g_thread;
static char g_current_tid[16];
static char g_current_game[128];
static int g_have_presence;
static int64_t g_started_epoch;
static int g_lock_owned;

static int lock_write(int fd)
{
    char text[64];
    int n = snprintf(text, sizeof(text), "%d %lld\n",
                     (int)getpid(), (long long)time(NULL));

    if (n <= 0) {
        return -1;
    }
    return write(fd, text, (size_t)n) == n ? 0 : -1;
}

static int lock_try_create(void)
{
    int fd = open(LOCK_PATH, O_CREAT | O_EXCL | O_WRONLY, 0644);

    if (fd < 0) {
        return -1;
    }
    if (lock_write(fd) != 0) {
        close(fd);
        unlink(LOCK_PATH);
        return -1;
    }
    close(fd);
    g_lock_owned = 1;
    return 0;
}

static int lock_acquire(void)
{
    char text[128];
    int fd;
    int pid = 0;
    long long stamp = 0;
    int n;

    if (lock_try_create() == 0) {
        return 0;
    }
    fd = open(LOCK_PATH, O_RDONLY);
    if (fd < 0) {
        return 0;
    }
    n = (int)read(fd, text, sizeof(text) - 1);
    close(fd);
    if (n <= 0) {
        return 1;
    }
    text[n] = 0;
    if (sscanf(text, "%d %lld", &pid, &stamp) == 2 &&
        stamp > 0 && time(NULL) - stamp > LOCK_STALE_S) {
        unlink(LOCK_PATH);
        if (lock_try_create() == 0) {
            return 0;
        }
    }
    (void)pid;
    return 1;
}

static void lock_refresh(void)
{
    int fd;

    if (!g_lock_owned) {
        return;
    }
    fd = open(LOCK_PATH, O_WRONLY | O_TRUNC);
    if (fd < 0) {
        return;
    }
    lock_write(fd);
    close(fd);
}

static void lock_release(void)
{
    if (!g_lock_owned) {
        return;
    }
    unlink(LOCK_PATH);
    g_lock_owned = 0;
}

static void make_key(char *out, size_t cap)
{
    unsigned char bytes[16];
    unsigned int fallback;
    size_t n;

    if (!out || cap < 25) {
        if (out && cap) {
            out[0] = 0;
        }
        return;
    }
    if (dl_random_bytes(bytes, sizeof(bytes)) != 0) {
        fallback = (unsigned int)time(NULL) ^ (unsigned int)orbis_mono_s();
        for (size_t i = 0; i < sizeof(bytes); i++) {
            fallback = fallback * 1664525u + 1013904223u;
            bytes[i] = (unsigned char)(fallback >> 24);
        }
    }
    n = b64_encode(bytes, sizeof(bytes), out);
    out[n < cap ? n : cap - 1] = 0;
    memset(bytes, 0, sizeof(bytes));
}

static uint32_t random_u32(void)
{
    uint32_t v = 0;

    if (dl_random_bytes(&v, sizeof(v)) != 0) {
        v = (uint32_t)time(NULL) ^ ((uint32_t)orbis_mono_s() * 2654435761u);
    }
    return v;
}

static const char *top_val(const char *json, size_t len, const char *key)
{
    size_t kl = strlen(key);
    int depth = 0;
    int instr = 0;
    int esc = 0;

    for (size_t i = 0; i < len; i++) {
        char c = json[i];
        if (instr) {
            if (esc) {
                esc = 0;
            } else if (c == '\\') {
                esc = 1;
            } else if (c == '"') {
                instr = 0;
            }
            continue;
        }
        if (c == '"') {
            size_t j = i + 1;
            size_t k = 0;
            while (j < len && k < kl && json[j] == key[k]) {
                j++;
                k++;
            }
            if (k == kl && j < len && json[j] == '"') {
                j++;
                while (j < len && (json[j] == ' ' || json[j] == '\t')) {
                    j++;
                }
                if (j < len && json[j] == ':') {
                    if (depth == 1) {
                        return json + j + 1;
                    }
                    i = j;
                    continue;
                }
            }
            instr = 1;
            continue;
        }
        if (c == '{' || c == '[') {
            depth++;
        } else if (c == '}' || c == ']') {
            depth--;
        }
    }
    return NULL;
}

static int gw_op(const char *json, size_t len)
{
    const char *v = top_val(json, len, "op");
    int op = 0;

    if (!v) {
        return -1;
    }
    while (v < json + len && (*v == ' ' || *v == '\t')) {
        v++;
    }
    if (v >= json + len || *v < '0' || *v > '9') {
        return -1;
    }
    while (v < json + len && *v >= '0' && *v <= '9') {
        int digit = *v++ - '0';
        if (op > (INT_MAX - digit) / 10) {
            return -1;
        }
        op = op * 10 + digit;
    }
    if (v < json + len && *v != ',' && *v != '}' && *v != ' ' &&
        *v != '\t' && *v != '\r' && *v != '\n') {
        return -1;
    }
    return op;
}

static void gw_seq(dl_session_t *s, const char *json, size_t len)
{
    const char *v = top_val(json, len, "s");
    int seq = 0;

    if (!v) {
        return;
    }
    while (v < json + len && (*v == ' ' || *v == '\t')) {
        v++;
    }
    if (v >= json + len || *v < '0' || *v > '9') {
        return;
    }
    while (v < json + len && *v >= '0' && *v <= '9') {
        int digit = *v++ - '0';
        if (seq > (INT_MAX - digit) / 10) {
            return;
        }
        seq = seq * 10 + digit;
    }
    if (v < json + len && *v != ',' && *v != '}' && *v != ' ' &&
        *v != '\t' && *v != '\r' && *v != '\n') {
        return;
    }
    s->seq = seq;
}

static int is_ready(const char *json, size_t len)
{
    const char *v = top_val(json, len, "t");

    if (!v) {
        return 0;
    }
    while (v < json + len && (*v == ' ' || *v == '\t')) {
        v++;
    }
    return (size_t)(json + len - v) >= 7 && memcmp(v, "\"READY\"", 7) == 0;
}

static int valid_gateway_json(const char *json)
{
    jl_val_t *v = jl_parse(json, strlen(json));
    int valid = v && v->type == JL_OBJECT;
    jl_free(v);
    return valid;
}

static int rx_frame(dl_session_t *s, char *buf, size_t cap, int *op,
                    int *fin, int64_t deadline)
{
    for (;;) {
        int nr = ws_recv_frame(&s->ws, buf, cap, op, fin);
        if (nr == -3) {
            dl_dbgf("gateway: skipped oversized frame");
            continue;
        }
        if (nr != 0) {
            return nr;
        }
        if (orbis_mono_s() > deadline) {
            return -4;
        }
        usleep(50000);
    }
}

static int close_status_payload(const char *buf, int len, unsigned *code)
{
    return ws_close_payload_valid((const unsigned char *)buf, (size_t)len, code);
}

static int send_identify(dl_session_t *s, const char *token, const char *qos)
{
    jl_val_t *root = jl_new_object();
    jl_val_t *d = jl_new_object();
    jl_val_t *props = jl_new_object();
    jl_val_t *presence = jl_new_object();
    char *text;

    if (!root || !d || !props || !presence) {
        jl_free(root);
        jl_free(d);
        jl_free(props);
        jl_free(presence);
        return -1;
    }
    jl_obj_set(root, "op", jl_new_int(2));
    jl_obj_set(d, "token", jl_new_string(token));
    jl_obj_set(props, "os", jl_new_string("windows"));
    jl_obj_set(props, "browser", jl_new_string("Discord Client"));
    jl_obj_set(props, "device", jl_new_string(""));
    jl_obj_set(d, "properties", props);
    jl_obj_set(presence, "status", jl_new_string("online"));
    jl_obj_set(presence, "activities", jl_new_array());
    jl_obj_set(presence, "afk", jl_new_bool(0));
    jl_obj_set(presence, "since", jl_new_null());
    jl_obj_set(d, "presence", presence);
    if (qos && qos[0]) {
        jl_obj_set(d, "qos_token", jl_new_string(qos));
    }
    jl_obj_set(root, "d", d);
    text = jl_stringify(root);
    jl_free(root);
    if (!text) {
        return -1;
    }
    int rc = ws_send_text(&s->ws, text, strlen(text));
    memset(text, 0, strlen(text));
    free(text);
    return rc < 0 ? -1 : 0;
}

static int heartbeat_send(dl_session_t *s, int64_t now)
{
    jl_val_t *root = jl_new_object();
    jl_val_t *d = jl_new_object();
    jl_val_t *qos = jl_new_object();
    char *text;

    if (!root || !d || !qos) {
        jl_free(root);
        jl_free(d);
        jl_free(qos);
        return -1;
    }
    jl_obj_set(root, "op", jl_new_int(1));
    jl_obj_set(d, "seq", s->seq > 0 ? jl_new_int(s->seq) : jl_new_null());
    jl_obj_set(qos, "active", jl_new_bool(1));
    jl_obj_set(qos, "reasons", jl_new_array());
    jl_obj_set(d, "qos", qos);
    jl_obj_set(root, "d", d);
    text = jl_stringify(root);
    jl_free(root);
    if (!text) {
        return -1;
    }
    int rc = ws_send_text(&s->ws, text, strlen(text));
    free(text);
    if (rc < 0) {
        return -1;
    }
    s->last_heartbeat = now;
    if (!s->sent_hb) {
        s->last_ack = now;
    }
    s->sent_hb = 1;
    return 0;
}

static void session_apply_rotation(dl_session_t *s)
{
    if (s->ws.rotated_token[0]) {
        strncpy(s->token, s->ws.rotated_token, sizeof(s->token) - 1);
        s->token[sizeof(s->token) - 1] = 0;
        memset(s->ws.rotated_token, 0, sizeof(s->ws.rotated_token));
    }
    if (s->ws.qos_token[0]) {
        strncpy(s->qos_token, s->ws.qos_token, sizeof(s->qos_token) - 1);
        s->qos_token[sizeof(s->qos_token) - 1] = 0;
        memset(s->ws.qos_token, 0, sizeof(s->ws.qos_token));
    }
}

static void session_clear(dl_session_t *s)
{
    memset(s->token, 0, sizeof(s->token));
    memset(s->qos_token, 0, sizeof(s->qos_token));
    memset(s->ws.rotated_token, 0, sizeof(s->ws.rotated_token));
    memset(s->ws.qos_token, 0, sizeof(s->ws.qos_token));
}

static int session_connect(dl_session_t *s, const char *token, const char *qos)
{
    char key[64];
    char buf[2048];
    int op = 0;
    int fin = 0;
    int nr;
    int64_t now;

    memset(s, 0, sizeof(*s));
    if (!token || !token[0]) {
        return -1;
    }
    if (strlen(token) >= sizeof(s->token) ||
        (qos && strlen(qos) >= sizeof(s->qos_token))) {
        dl_logf("discord: credential too large");
        return -1;
    }
    strncpy(s->token, token, sizeof(s->token) - 1);
    s->token[sizeof(s->token) - 1] = 0;
    if (qos && qos[0]) {
        strncpy(s->qos_token, qos, sizeof(s->qos_token) - 1);
        s->qos_token[sizeof(s->qos_token) - 1] = 0;
    }

    make_key(key, sizeof(key));
    if (!key[0]) {
        dl_logf("discord: handshake key generation failed");
        return -1;
    }
    if (ws_connect(&s->ws, GW_HOST, GW_PORT, GW_PATH, key) != 0) {
        dl_logf("discord: websocket connect failed");
        return -1;
    }
    s->connected = 1;
    now = orbis_mono_s();
    s->last_heartbeat = now;
    s->last_ack = now;

    nr = rx_frame(s, buf, sizeof(buf), &op, &fin, now + 15);
    if (nr == -4) {
        dl_logf("discord: HELLO timeout");
        ws_close(&s->ws);
        s->connected = 0;
        return -1;
    }
    if (nr <= 0 || op != 1) {
        dl_logf("discord: no HELLO (rc=%d op=%d)", nr, op);
        ws_close(&s->ws);
        s->connected = 0;
        return -1;
    }
    {
        jl_val_t *hello = jl_parse(buf, (size_t)nr);
        if (hello) {
            const jl_val_t *d = jl_obj_get(hello, "d");
            if (d) {
                const jl_val_t *hi = jl_obj_get(d, "heartbeat_interval");
                if (hi && hi->type == JL_NUMBER && hi->num >= 0.0 &&
                    hi->num <= (double)INT_MAX) {
                    s->hb_interval_ms = (int64_t)hi->num;
                }
            }
            jl_free(hello);
        }
    }
    if (s->hb_interval_ms <= 0) {
        s->hb_interval_ms = 45000;
    }
    if (s->hb_interval_ms < 5000) {
        s->hb_interval_ms = 5000;
    }
    {
        long hb_s = (long)(s->hb_interval_ms / 1000);
        long fire = hb_s > 3 ? hb_s - 2 : hb_s;
        long jitter = hb_s > 0 ? (long)(random_u32() % (uint32_t)hb_s) : 0;
        s->last_heartbeat = orbis_mono_s() + jitter - fire;
    }

    if (send_identify(s, s->token, s->qos_token) != 0) {
        dl_logf("discord: identify send failed");
        ws_close(&s->ws);
        s->connected = 0;
        session_clear(s);
        return -1;
    }
    dl_logf("discord: identify sent (heartbeat %llds)",
            (long long)(s->hb_interval_ms / 1000));

    int64_t deadline = orbis_mono_s() + 20;
    for (;;) {
        nr = rx_frame(s, buf, sizeof(buf), &op, &fin, deadline);
        if (nr == -4) {
            dl_logf("discord: READY timeout");
            break;
        }
        if (nr <= 0) {
            dl_logf("discord: READY receive failed (rc=%d)", nr);
            break;
        }
        if (op == 8) {
            unsigned code = 0;
            if (!close_status_payload(buf, nr, &code)) {
                dl_logf("discord: malformed close during auth");
            } else {
                dl_logf("discord: closed during auth (%u)", code);
            }
            ws_close(&s->ws);
            s->connected = 0;
            session_clear(s);
            return code == 4004 ? -2 : -1;
        }
        if (op == 9) {
            if (ws_pong(&s->ws, (const unsigned char *)buf, (size_t)nr) < 0) {
                dl_logf("discord: pong send failed during auth");
                ws_close(&s->ws);
                s->connected = 0;
                return -1;
            }
            continue;
        }
        if (op != 1) {
            continue;
        }
        if (!valid_gateway_json(buf)) {
            dl_logf("discord: malformed JSON during auth");
            break;
        }
        int go = gw_op(buf, (size_t)nr);
        if (go == 1) {
            if (heartbeat_send(s, orbis_mono_s()) < 0) {
                dl_logf("discord: requested heartbeat failed during auth");
                ws_close(&s->ws);
                s->connected = 0;
                return -1;
            }
            continue;
        }
        if (go == 11) {
            s->last_ack = orbis_mono_s();
            continue;
        }
        if (go == 0 && is_ready(buf, (size_t)nr)) {
            gw_seq(s, buf, (size_t)nr);
            session_apply_rotation(s);
            dl_logf("discord: gateway ready");
            return 0;
        }
    }
    ws_close(&s->ws);
    s->connected = 0;
    session_clear(s);
    return -1;
}

static void session_close(dl_session_t *s)
{
    if (!s) {
        return;
    }
    dl_voice_stop();
    ws_close(&s->ws);
    s->connected = 0;
    session_clear(s);
}

static int presence_window_open(const dl_session_t *s, int64_t now)
{
    int recent = 0;

    for (size_t i = 0; i < sizeof(s->presence_sent_at) / sizeof(s->presence_sent_at[0]); i++) {
        int64_t sent = s->presence_sent_at[i];
        if (sent > 0 && (now < sent || now - sent < 20)) {
            recent++;
        }
    }
    return recent < 5;
}

static void presence_mark_sent(dl_session_t *s, int64_t now)
{
    s->presence_sent_at[s->presence_next] = now;
    s->presence_next = (s->presence_next + 1u) %
                       (unsigned)(sizeof(s->presence_sent_at) / sizeof(s->presence_sent_at[0]));
}

static int presence_send(dl_session_t *s, const char *json, size_t len)
{
    if (!s->connected) {
        return -1;
    }
    if (!presence_window_open(s, orbis_mono_s())) {
        if (len + 1 > sizeof(s->pending_presence)) {
            return -1;
        }
        memcpy(s->pending_presence, json, len);
        s->pending_presence[len] = 0;
        s->pending_presence_len = len;
        return 0;
    }
    if (ws_send_text(&s->ws, json, len) < 0) {
        return -1;
    }
    presence_mark_sent(s, orbis_mono_s());
    return 0;
}

static int presence_flush(dl_session_t *s)
{
    if (!s->pending_presence_len) {
        return 0;
    }
    if (!presence_window_open(s, orbis_mono_s())) {
        return 0;
    }
    if (ws_send_text(&s->ws, s->pending_presence, s->pending_presence_len) < 0) {
        return -1;
    }
    presence_mark_sent(s, orbis_mono_s());
    memset(s->pending_presence, 0, s->pending_presence_len);
    s->pending_presence_len = 0;
    return 0;
}

static size_t asset_key(const char *title_id, char *out, size_t cap)
{
    size_t n = 0;

    if (!title_id || !out || cap == 0) {
        return 0;
    }
    for (size_t i = 0; title_id[i] && n < cap - 1; i++) {
        char c = title_id[i];
        if (c >= 'A' && c <= 'Z') {
            c = (char)(c - 'A' + 'a');
        }
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_') {
            out[n++] = c;
        }
    }
    out[n] = 0;
    return n;
}

static jl_val_t *build_activity(const dl_activity_t *a)
{
    jl_val_t *act;
    jl_val_t *assets;
    char key[16];

    if (!a) {
        return NULL;
    }
    act = jl_new_object();
    if (!act) {
        return NULL;
    }
    jl_obj_set(act, "name", jl_new_string(a->name));
    jl_obj_set(act, "type", jl_new_int(0));
    if (a->details[0]) {
        jl_obj_set(act, "details", jl_new_string(a->details));
    }
    if (a->state[0]) {
        jl_obj_set(act, "state", jl_new_string(a->state));
    }
    if (a->started_epoch > 0) {
        jl_val_t *ts = jl_new_object();
        if (ts) {
            jl_obj_set(ts, "start", jl_new_int(a->started_epoch * 1000LL));
            jl_obj_set(act, "timestamps", ts);
        }
    }
    if (a->application_id[0]) {
        jl_obj_set(act, "application_id", jl_new_string(a->application_id));
    }
    assets = jl_new_object();
    if (assets) {
        const char *large = a->large_image;
        if (!large[0] && a->application_id[0] &&
            asset_key(a->title_id, key, sizeof(key)) >= 4) {
            large = key;
        }
        if (large[0] && a->application_id[0]) {
            jl_obj_set(assets, "large_image", jl_new_string(large));
            jl_obj_set(assets, "large_text", jl_new_string(a->name));
        }
        if (a->small_image[0] && a->application_id[0]) {
            jl_obj_set(assets, "small_image", jl_new_string(a->small_image));
            jl_obj_set(assets, "small_text", jl_new_string("PlayStation 4"));
        }
        if (jl_obj_get(assets, "large_image") || jl_obj_get(assets, "small_image")) {
            jl_obj_set(act, "assets", assets);
        } else {
            jl_free(assets);
        }
    }
    return act;
}

static int send_presence(dl_session_t *s, jl_val_t *activity, int clear)
{
    jl_val_t *root;
    jl_val_t *d;
    jl_val_t *acts;
    char *text;
    int rc;

    if (!s->connected) {
        return -1;
    }
    root = jl_new_object();
    d = jl_new_object();
    acts = jl_new_array();
    if (!root || !d || !acts) {
        jl_free(root);
        jl_free(d);
        jl_free(acts);
        jl_free(activity);
        return -1;
    }
    if (activity && !clear) {
        jl_arr_push(acts, activity);
    } else if (activity) {
        jl_free(activity);
    }
    jl_obj_set(root, "op", jl_new_int(3));
    jl_obj_set(d, "activities", acts);
    jl_obj_set(d, "status", jl_new_string("online"));
    jl_obj_set(d, "since", jl_new_null());
    jl_obj_set(d, "afk", jl_new_bool(0));
    jl_obj_set(root, "d", d);
    text = jl_stringify(root);
    jl_free(root);
    if (!text) {
        return -1;
    }
    rc = presence_send(s, text, strlen(text));
    free(text);
    return rc;
}

int dl_discord_set_activity(const dl_activity_t *activity)
{
    jl_val_t *act;

    if (!activity || !g_session.connected) {
        return -1;
    }
    act = build_activity(activity);
    if (!act) {
        return -1;
    }
    return send_presence(&g_session, act, 0);
}

int dl_discord_clear_activity(void)
{
    if (!g_session.connected) {
        return -1;
    }
    return send_presence(&g_session, NULL, 1);
}

static int jl_text(const jl_val_t *v, char *out, size_t cap)
{
    size_t n;

    if (!v || v->type != JL_STRING || !v->str || !out || cap == 0) {
        return -1;
    }
    n = v->strlen < cap - 1 ? v->strlen : cap - 1;
    memcpy(out, v->str, n);
    out[n] = 0;
    return 0;
}

static void voice_join_channel(dl_session_t *s)
{
    jl_val_t *root;
    jl_val_t *d;
    char *text;

    if (!s->connected) {
        return;
    }
    if (!g_cfg.guild_id[0] || !g_cfg.channel_id[0]) {
        dl_logf("voice: guild_id or channel_id empty, voice disabled");
        return;
    }
    root = jl_new_object();
    d = jl_new_object();
    if (!root || !d) {
        jl_free(root);
        jl_free(d);
        return;
    }
    jl_obj_set(root, "op", jl_new_int(4));
    jl_obj_set(d, "guild_id", jl_new_string(g_cfg.guild_id));
    jl_obj_set(d, "channel_id", jl_new_string(g_cfg.channel_id));
    jl_obj_set(d, "self_mute", jl_new_bool(0));
    jl_obj_set(d, "self_deaf", jl_new_bool(0));
    jl_obj_set(root, "d", d);
    text = jl_stringify(root);
    jl_free(root);
    if (!text) {
        return;
    }
    if (ws_send_text(&s->ws, text, strlen(text)) < 0) {
        dl_logf("voice: channel join send failed");
    } else {
        dl_logf("voice: joining channel %s", g_cfg.channel_id);
    }
    free(text);
}

static void gateway_dispatch(const char *buf, size_t len)
{
    jl_val_t *root = jl_parse(buf, len);
    jl_val_t *t;
    jl_val_t *d;

    if (!root || root->type != JL_OBJECT) {
        jl_free(root);
        return;
    }
    t = jl_obj_get(root, "t");
    d = jl_obj_get(root, "d");
    if (t && t->type == JL_STRING && t->str && d && d->type == JL_OBJECT) {
        if (t->strlen == 18 && !memcmp(t->str, "VOICE_STATE_UPDATE", 18)) {
            char user[32] = "";
            char session[128] = "";
            char channel[64] = "";
            char guild[64] = "";

            jl_text(jl_obj_get(d, "user_id"), user, sizeof(user));
            jl_text(jl_obj_get(d, "session_id"), session, sizeof(session));
            jl_text(jl_obj_get(d, "channel_id"), channel, sizeof(channel));
            jl_text(jl_obj_get(d, "guild_id"), guild, sizeof(guild));
            dl_voice_on_state(user, session, channel, guild);
        } else if (t->strlen == 19 &&
                   !memcmp(t->str, "VOICE_SERVER_UPDATE", 19)) {
            char token[512] = "";
            char endpoint[256] = "";

            jl_text(jl_obj_get(d, "token"), token, sizeof(token));
            jl_text(jl_obj_get(d, "endpoint"), endpoint, sizeof(endpoint));
            dl_voice_on_server(token, endpoint);
            memset(token, 0, sizeof(token));
        }
    }
    jl_free(root);
}

static int session_tick(dl_session_t *s)
{
    char buf[2048];
    int op = 0;
    int fin = 0;
    int64_t now;

    if (!s || !s->connected) {
        return -1;
    }
    now = orbis_mono_s();
    long hb_s = (long)(s->hb_interval_ms / 1000);
    if (hb_s < 5) {
        hb_s = 5;
    }
    if (s->sent_hb && now - s->last_ack > hb_s * 2 + 15) {
        dl_logf("discord: heartbeat ack timeout");
        return -1;
    }
    long fire = hb_s > 3 ? hb_s - 2 : hb_s;
    if (now - s->last_heartbeat >= fire) {
        if (heartbeat_send(s, now) < 0) {
            dl_logf("discord: heartbeat send failed");
            return -1;
        }
    }
    if (presence_flush(s) < 0) {
        dl_logf("discord: queued presence failed");
        return -1;
    }
    for (int i = 0; i < 32; i++) {
        op = 0;
        fin = 0;
        int nr = ws_recv_frame(&s->ws, buf, sizeof(buf), &op, &fin);
        if (nr == -3) {
            continue;
        }
        if (nr < 0) {
            dl_logf("discord: websocket receive failed (%d)", nr);
            return -1;
        }
        if (op == 8) {
            unsigned code = 0;
            if (!close_status_payload(buf, nr, &code)) {
                dl_logf("discord: malformed close frame");
            } else {
                dl_logf("discord: gateway closed (%u)", code);
            }
            return code == 4004 ? -2 : -1;
        }
        if (op == 9) {
            if (ws_pong(&s->ws, (const unsigned char *)buf, (size_t)nr) < 0) {
                return -1;
            }
            continue;
        }
        if (nr == 0) {
            break;
        }
        if (op != 1 && op != 0) {
            continue;
        }
        if (!valid_gateway_json(buf)) {
            continue;
        }
        switch (gw_op(buf, (size_t)nr)) {
        case 0:
            gw_seq(s, buf, (size_t)nr);
            gateway_dispatch(buf, (size_t)nr);
            break;
        case 7:
            dl_logf("discord: reconnect requested");
            return -1;
        case 9:
            dl_logf("discord: invalid session");
            return -3;
        case 11:
            s->last_ack = now;
            break;
        case 1:
            if (heartbeat_send(s, now) < 0) {
                return -1;
            }
            break;
        default:
            break;
        }
    }
    return 0;
}

static int update_presence(dl_session_t *s, int force)
{
    char title_id[16];
    int own_process = 0;
    int kind;

    kind = dl_detect_title(title_id, sizeof(title_id), &own_process);
    if (kind == DL_DETECT_GAME) {
        if (force || strcmp(title_id, g_current_tid) != 0 || !g_have_presence) {
            dl_activity_t act;
            char name[128];

            memset(&act, 0, sizeof(act));
            dl_resolve_title_name(title_id, own_process, name, sizeof(name));
            strncpy(act.name, name, sizeof(act.name) - 1);
            strncpy(act.details, g_cfg.details, sizeof(act.details) - 1);
            strncpy(act.state, g_cfg.state, sizeof(act.state) - 1);
            strncpy(act.large_image, g_cfg.large_image, sizeof(act.large_image) - 1);
            strncpy(act.small_image, g_cfg.small_image, sizeof(act.small_image) - 1);
            strncpy(act.application_id, g_cfg.application_id, sizeof(act.application_id) - 1);
            strncpy(act.title_id, title_id, sizeof(act.title_id) - 1);
            if (g_started_epoch <= 0 || strcmp(title_id, g_current_tid) != 0) {
                g_started_epoch = (int64_t)time(NULL);
            }
            act.started_epoch = g_started_epoch;
            if (dl_discord_set_activity(&act) == 0) {
                dl_logf("presence: %s (%s)", act.name, title_id);
                strncpy(g_current_tid, title_id, sizeof(g_current_tid) - 1);
                g_current_tid[sizeof(g_current_tid) - 1] = 0;
                strncpy(g_current_game, act.name, sizeof(g_current_game) - 1);
                g_current_game[sizeof(g_current_game) - 1] = 0;
                g_have_presence = 1;
            }
        }
    } else if (kind == DL_DETECT_NONE) {
        if (g_cfg.show_idle) {
            if (force || g_have_presence || g_current_tid[0]) {
                dl_activity_t act;

                memset(&act, 0, sizeof(act));
                strncpy(act.name, "PlayStation 4", sizeof(act.name) - 1);
                strncpy(act.details, "Idle", sizeof(act.details) - 1);
                strncpy(act.state, g_cfg.state, sizeof(act.state) - 1);
                strncpy(act.application_id, g_cfg.application_id, sizeof(act.application_id) - 1);
                if (dl_discord_set_activity(&act) == 0) {
                    dl_logf("presence: idle");
                    g_current_tid[0] = 0;
                    g_current_game[0] = 0;
                    g_have_presence = 0;
                    g_started_epoch = 0;
                }
            }
        } else if (g_have_presence || force || g_current_tid[0]) {
            if (dl_discord_clear_activity() == 0) {
                dl_logf("presence: cleared");
                g_current_tid[0] = 0;
                g_current_game[0] = 0;
                g_have_presence = 0;
                g_started_epoch = 0;
            }
        }
    }
    return kind;
}

static void worker_sleep_ms(unsigned ms)
{
    while (ms && !g_stop) {
        unsigned chunk = ms > 200 ? 200 : ms;
        usleep(chunk * 1000);
        ms -= chunk;
    }
}

static void *worker_main(void *arg)
{
    char active_token[512] = "";
    char config_token[512] = "";
    char qos_token[512] = "";
    int notified = 0;
    int rejected_notified = 0;
    int backoff = 5;

    (void)arg;
    dl_config_load(&g_cfg);
    dl_log_set_debug(g_cfg.debug);
    dl_logf("worker: started (enabled=%d token=%s)",
            g_cfg.enabled, g_cfg.token[0] ? "set" : "missing");

    while (!g_stop) {
        lock_refresh();
        dl_config_load(&g_cfg);
        dl_log_set_debug(g_cfg.debug);
        if (strcmp(g_cfg.token, config_token) != 0) {
            strncpy(active_token, g_cfg.token, sizeof(active_token) - 1);
            active_token[sizeof(active_token) - 1] = 0;
            strncpy(config_token, g_cfg.token, sizeof(config_token) - 1);
            config_token[sizeof(config_token) - 1] = 0;
            qos_token[0] = 0;
        }
        if (!g_cfg.enabled) {
            dl_dbgf("worker: disabled");
            worker_sleep_ms(10000);
            continue;
        }
        if (!active_token[0]) {
            dl_logf("worker: no Discord token configured (%s)", DL_CONFIG_PATH);
            worker_sleep_ms(10000);
            continue;
        }

        int rc = session_connect(&g_session, active_token, qos_token[0] ? qos_token : NULL);
        if (rc != 0) {
            if (rc == -2) {
                dl_logf("worker: Discord token rejected");
                if (!rejected_notified) {
                    dl_notify("Discord token rejected");
                    rejected_notified = 1;
                }
                worker_sleep_ms(300000);
            } else {
                dl_logf("worker: connect failed, retry in %ds", backoff);
                worker_sleep_ms((unsigned)backoff * 1000);
                backoff = backoff < 60 ? backoff * 2 : 60;
            }
            continue;
        }

        backoff = 5;
        session_apply_rotation(&g_session);
        if (strcmp(g_session.token, active_token) != 0) {
            strncpy(active_token, g_session.token, sizeof(active_token) - 1);
            active_token[sizeof(active_token) - 1] = 0;
        }
        if (g_session.qos_token[0]) {
            strncpy(qos_token, g_session.qos_token, sizeof(qos_token) - 1);
            qos_token[sizeof(qos_token) - 1] = 0;
        }
        g_current_tid[0] = 0;
        g_current_game[0] = 0;
        g_have_presence = 0;
        g_started_epoch = 0;
        dl_logf("worker: connected to Discord gateway");
        if (!notified) {
            dl_notify("Discord Rich Presence connected");
            notified = 1;
            rejected_notified = 0;
        }
        if (g_cfg.voice_enabled && g_cfg.guild_id[0] && g_cfg.channel_id[0]) {
            if (dl_voice_start(active_token, g_cfg.guild_id, g_cfg.channel_id) == 0) {
                voice_join_channel(&g_session);
            }
        } else {
            dl_dbgf("worker: voice not active");
        }
        char joined_guild[64];
        char joined_channel[64];
        int joined_voice;
        strncpy(joined_guild, g_cfg.guild_id, sizeof(joined_guild) - 1);
        joined_guild[sizeof(joined_guild) - 1] = 0;
        strncpy(joined_channel, g_cfg.channel_id, sizeof(joined_channel) - 1);
        joined_channel[sizeof(joined_channel) - 1] = 0;
        joined_voice = g_cfg.voice_enabled;
        update_presence(&g_session, 1);
        int64_t next_detect = orbis_mono_s() + g_cfg.poll_interval_s;
        int64_t next_lock_refresh = orbis_mono_s() + 60;
        int tick_rc = 0;

        while (!g_stop) {
            if (orbis_mono_s() >= next_lock_refresh) {
                lock_refresh();
                next_lock_refresh = orbis_mono_s() + 60;
            }
            if (dl_config_take_dirty()) {
                dl_config_load(&g_cfg);
                dl_log_set_debug(g_cfg.debug);
                if (!g_cfg.enabled ||
                    strcmp(g_cfg.token, active_token) != 0 ||
                    strcmp(g_cfg.guild_id, joined_guild) != 0 ||
                    strcmp(g_cfg.channel_id, joined_channel) != 0 ||
                    g_cfg.voice_enabled != joined_voice) {
                    dl_logf("worker: config changed, reconnecting");
                    break;
                }
                update_presence(&g_session, 1);
            }
            tick_rc = session_tick(&g_session);
            if (tick_rc != 0) {
                session_apply_rotation(&g_session);
                if (strcmp(g_session.token, active_token) != 0) {
                    strncpy(active_token, g_session.token, sizeof(active_token) - 1);
                    active_token[sizeof(active_token) - 1] = 0;
                }
                if (g_session.qos_token[0]) {
                    strncpy(qos_token, g_session.qos_token, sizeof(qos_token) - 1);
                    qos_token[sizeof(qos_token) - 1] = 0;
                }
                dl_logf("worker: session ended (%d)", tick_rc);
                break;
            }
            if (orbis_mono_s() >= next_detect) {
                update_presence(&g_session, 0);
                next_detect = orbis_mono_s() + g_cfg.poll_interval_s;
            }
            usleep(100000);
        }
        session_close(&g_session);
        if (g_stop) {
            break;
        }
        if (tick_rc == -2) {
            if (!rejected_notified) {
                dl_notify("Discord token rejected");
                rejected_notified = 1;
            }
            worker_sleep_ms(300000);
        } else {
            worker_sleep_ms((unsigned)backoff * 1000);
            backoff = backoff < 60 ? backoff * 2 : 60;
        }
    }
    session_close(&g_session);
    dl_logf("worker: stopped");
    g_running = 0;
    return NULL;
}

int dl_stop_requested(void)
{
    return g_stop;
}

int dl_worker_start(void)
{
    OrbisPthreadAttr attr;
    int rc;

    if (g_running) {
        return 0;
    }
    if (lock_acquire() != 0) {
        return 1;
    }
    g_stop = 0;
    g_running = 1;
    if (scePthreadAttrInit(&attr) != 0) {
        g_running = 0;
        lock_release();
        dl_logf("worker: attr init failed");
        return -1;
    }
    scePthreadAttrSetstacksize(&attr, 1024 * 1024);
    rc = scePthreadCreate(&g_thread, &attr, (void *)worker_main, NULL, "discord_lite");
    scePthreadAttrDestroy(&attr);
    if (rc != 0) {
        g_running = 0;
        lock_release();
        dl_logf("worker: thread create failed (%d)", rc);
        return -1;
    }
    return 0;
}

void dl_worker_stop(void)
{
    if (!g_running) {
        return;
    }
    g_stop = 1;
    scePthreadJoin(g_thread, NULL);
    g_running = 0;
    lock_release();
}

void dl_discord_get_status(dl_status_t *st)
{
    if (!st) {
        return;
    }
    memset(st, 0, sizeof(*st));
    st->connected = g_session.connected ? 1 : 0;
    st->presence = g_have_presence ? 1 : 0;
    strncpy(st->game, g_current_game, sizeof(st->game) - 1);
    strncpy(st->title_id, g_current_tid, sizeof(st->title_id) - 1);
    dl_voice_get_status(st->voice_channel, sizeof(st->voice_channel),
                        &st->voice_active);
}
