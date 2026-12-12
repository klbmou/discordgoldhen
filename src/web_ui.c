#include "web_ui.h"
#include "compat.h"
#include "config.h"
#include "discord_client.h"
#include "log.h"
#include "qr.h"

#include <orbis/Net.h>
#include <orbis/Sysmodule.h>
#include <orbis/libkernel.h>

#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <mbedtls/bignum.h>
#include <mbedtls/md.h>
#include <mbedtls/rsa.h>

#include "b64.h"
#include "jsonlite.h"
#include "tls.h"
#include "ws.h"
#include "ws_frame.h"

#define WEB_PORT 8090
#define WEB_REQ_MAX 16384
#define REMOTE_HOST "remote-auth-gateway.discord.gg"
#define API_HOST "discord.com"

enum {
    RA_IDLE = 0,
    RA_CONNECTING = 1,
    RA_WAITING = 2,
    RA_SCANNED = 3,
    RA_DONE = 4,
    RA_ERROR = 5,
    RA_CANCELED = 6
};

typedef struct {
    volatile int lock;
    volatile int stop;
    int state;
    int thread_created;
    char fingerprint[64];
    char username[64];
    char error[128];
    OrbisPthread thread;
} remote_t;

static remote_t g_remote;
static volatile int g_web_stop;
static int g_web_running;
static int g_web_listen = -1;
static OrbisPthread g_web_thread;
static volatile int g_net_lock;
static int g_net_ready;
static int g_net_mem = -1;
static volatile int g_cfg_lock;

static void rlock(void)
{
    while (__sync_lock_test_and_set(&g_remote.lock, 1)) {
        usleep(1000);
    }
}

static void runlock(void)
{
    __sync_lock_release(&g_remote.lock);
}

static void cfg_lock(void)
{
    while (__sync_lock_test_and_set(&g_cfg_lock, 1)) {
        usleep(1000);
    }
}

static void cfg_unlock(void)
{
    __sync_lock_release(&g_cfg_lock);
}

static void copy_str(char *dst, size_t cap, const char *src)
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

static void remote_set(int state, const char *error)
{
    rlock();
    g_remote.state = state;
    if (error) {
        copy_str(g_remote.error, sizeof(g_remote.error), error);
    } else {
        g_remote.error[0] = 0;
    }
    runlock();
}

static int web_net_init(void)
{
    while (__sync_lock_test_and_set(&g_net_lock, 1)) {
        usleep(1000);
    }
    if (!g_net_ready) {
        sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_NET);
        sceNetInit();
        g_net_mem = sceNetPoolCreate("discordLiteWeb", 128 * 1024, 0);
        g_net_ready = 1;
    }
    __sync_lock_release(&g_net_lock);
    return 0;
}

static int web_listen_open(void)
{
    struct sockaddr_in sa;
    int on = 1;
    int fd;

    web_net_init();
    fd = sceNetSocket("discordLiteWeb", ORBIS_NET_AF_INET,
                      ORBIS_NET_SOCK_STREAM, 0);
    if (fd < 0) {
        dl_logf("web: socket failed (%d)", fd);
        return -1;
    }
    sceNetSetsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    memset(&sa, 0, sizeof(sa));
    sa.sin_len = (uint8_t)sizeof(sa);
    sa.sin_family = ORBIS_NET_AF_INET;
    sa.sin_port = sceNetHtons(WEB_PORT);
    sa.sin_addr.s_addr = 0;
    if (sceNetBind(fd, (const OrbisNetSockaddr *)&sa, sizeof(sa)) < 0) {
        dl_logf("web: bind %d failed", WEB_PORT);
        sceNetSocketClose(fd);
        return -1;
    }
    if (sceNetListen(fd, 8) < 0) {
        dl_logf("web: listen failed");
        sceNetSocketClose(fd);
        return -1;
    }
    sceNetSetsockopt(fd, SOL_SOCKET, SO_NBIO, &on, sizeof(on));
    dl_logf("web: listening on 0.0.0.0:%d", WEB_PORT);
    return fd;
}

static void send_all(int fd, const char *data, size_t len)
{
    size_t done = 0;
    int64_t deadline = orbis_mono_s() + 10;

    while (done < len && orbis_mono_s() < deadline) {
        int r = sceNetSend(fd, data + done, len - done, 0);
        if (r > 0) {
            done += (size_t)r;
        } else {
            usleep(5000);
        }
    }
}

static void respond_len(int fd, int code, const char *ctype,
                        const char *body, size_t len)
{
    char hdr[256];
    const char *reason = code == 200 ? "OK" :
                         code == 204 ? "No Content" :
                         code == 400 ? "Bad Request" : "Error";
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: %s\r\n"
                     "Content-Length: %u\r\n"
                     "Connection: close\r\n"
                     "Cache-Control: no-store\r\n\r\n",
                     code, reason, ctype, (unsigned)len);

    if (n > 0) {
        send_all(fd, hdr, (size_t)n);
    }
    if (len) {
        send_all(fd, body, len);
    }
}

static void respond_json(int fd, const char *json)
{
    respond_len(fd, 200, "application/json", json, strlen(json));
}

static char *find_ci(char *hay, const char *needle)
{
    size_t nlen = strlen(needle);

    for (char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen) {
            char a = p[i];
            char b = needle[i];
            if (a >= 'A' && a <= 'Z') {
                a = (char)(a - 'A' + 'a');
            }
            if (b >= 'A' && b <= 'Z') {
                b = (char)(b - 'A' + 'a');
            }
            if (!a || a != b) {
                break;
            }
            i++;
        }
        if (i == nlen) {
            return p;
        }
    }
    return NULL;
}

static int read_request(int fd, char *buf, int cap)
{
    int len = 0;
    int64_t deadline = orbis_mono_s() + 5;

    buf[0] = 0;
    for (;;) {
        char *end;
        int need = 0;
        int r;

        if (len < cap - 1) {
            r = sceNetRecv(fd, buf + len, cap - 1 - len, 0);
            if (r > 0) {
                len += r;
                buf[len] = 0;
            }
        }
        end = strstr(buf, "\r\n\r\n");
        if (end) {
            char *cl = find_ci(buf, "content-length:");
            if (cl && cl < end) {
                need = atoi(cl + 15);
                if (need < 0 || need > cap) {
                    return -1;
                }
            }
            if (len >= (int)(end - buf) + 4 + need) {
                return len;
            }
        }
        if (orbis_mono_s() >= deadline) {
            return -1;
        }
        usleep(10000);
    }
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static int query_get(const char *query, const char *key, char *out, size_t cap)
{
    size_t klen;
    const char *p = query;

    if (!out || cap == 0) {
        return -1;
    }
    out[0] = 0;
    if (!query) {
        return -1;
    }
    klen = strlen(key);
    while (*p) {
        const char *amp = strchr(p, '&');
        const char *eq = strchr(p, '=');
        if (!amp) {
            amp = p + strlen(p);
        }
        if (eq && eq < amp && (size_t)(eq - p) == klen &&
            !strncmp(p, key, klen)) {
            const char *v = eq + 1;
            size_t o = 0;
            while (v < amp && o + 1 < cap) {
                if (*v == '%' && v + 2 < amp) {
                    int hi = hexval(v[1]);
                    int lo = hexval(v[2]);
                    if (hi >= 0 && lo >= 0) {
                        out[o++] = (char)((hi << 4) | lo);
                        v += 3;
                        continue;
                    }
                }
                out[o++] = *v == '+' ? ' ' : *v;
                v++;
            }
            out[o] = 0;
            return 0;
        }
        p = *amp ? amp + 1 : amp;
    }
    return -1;
}

static void json_escape(const char *in, char *out, size_t cap)
{
    size_t o = 0;

    if (!out || cap == 0) {
        return;
    }
    for (const unsigned char *p = (const unsigned char *)(in ? in : ""); *p; p++) {
        if (o + 7 >= cap) {
            break;
        }
        if (*p == '"' || *p == '\\') {
            out[o++] = '\\';
            out[o++] = (char)*p;
        } else if (*p < 0x20) {
            o += (size_t)snprintf(out + o, cap - o, "\\u%04x", *p);
        } else {
            out[o++] = (char)*p;
        }
    }
    out[o] = 0;
}

static int json_get_str(const jl_val_t *obj, const char *key,
                        char *out, size_t cap)
{
    const jl_val_t *v = jl_obj_get(obj, key);
    size_t n;

    if (!v || v->type != JL_STRING || !v->str || !out || cap == 0) {
        return -1;
    }
    n = v->strlen < cap - 1 ? v->strlen : cap - 1;
    memcpy(out, v->str, n);
    out[n] = 0;
    return 0;
}

static int b64_decode(const char *in, unsigned char *out, size_t cap)
{
    int val = 0;
    int bits = 0;
    size_t n = 0;

    for (const char *p = in; p && *p; p++) {
        int d;
        char c = *p;

        if (c >= 'A' && c <= 'Z') {
            d = c - 'A';
        } else if (c >= 'a' && c <= 'z') {
            d = c - 'a' + 26;
        } else if (c >= '0' && c <= '9') {
            d = c - '0' + 52;
        } else if (c == '+' || c == '-') {
            d = 62;
        } else if (c == '/' || c == '_') {
            d = 63;
        } else {
            continue;
        }
        val = (val << 6) | d;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n < cap) {
                out[n++] = (unsigned char)((val >> bits) & 0xff);
            }
        }
    }
    return (int)n;
}

static void b64url_encode(const unsigned char *in, size_t len,
                          char *out, size_t cap)
{
    char tmp[1024];
    size_t n;
    size_t o = 0;

    if (!out || cap == 0) {
        return;
    }
    if (len * 2 + 8 > sizeof(tmp)) {
        out[0] = 0;
        return;
    }
    n = b64_encode(in, len, tmp);
    for (size_t i = 0; i < n && o + 1 < cap; i++) {
        char c = tmp[i];
        if (c == '=') {
            break;
        }
        if (c == '+') {
            c = '-';
        } else if (c == '/') {
            c = '_';
        }
        out[o++] = c;
    }
    out[o] = 0;
    memset(tmp, 0, sizeof(tmp));
}

static int web_rng(void *ctx, unsigned char *out, size_t len)
{
    (void)ctx;
    return dl_random_bytes(out, len) == 0 ? 0 : -1;
}

static int rsa_keygen(mbedtls_rsa_context *rsa)
{
    mbedtls_rsa_init(rsa);
    if (mbedtls_rsa_gen_key(rsa, web_rng, NULL, 2048, 65537) != 0) {
        mbedtls_rsa_free(rsa);
        return -1;
    }
    if (mbedtls_rsa_set_padding(rsa, MBEDTLS_RSA_PKCS_V21,
                               MBEDTLS_MD_SHA256) != 0) {
        mbedtls_rsa_free(rsa);
        return -1;
    }
    return 0;
}

static int rsa_decrypt(mbedtls_rsa_context *rsa, const unsigned char *in,
                       size_t inlen, unsigned char *out, size_t cap)
{
    size_t olen = 0;

    if (!rsa || !in || inlen == 0) {
        return -1;
    }
    if (mbedtls_rsa_rsaes_oaep_decrypt(rsa, web_rng, NULL, NULL, 0, &olen,
                                      in, out, cap) != 0) {
        return -1;
    }
    return (int)olen;
}

static size_t der_len_size(size_t len)
{
    if (len < 0x80) {
        return 1;
    }
    if (len < 0x100) {
        return 2;
    }
    return 3;
}

static size_t der_tlv_size(size_t content)
{
    return 1 + der_len_size(content) + content;
}

static size_t der_len_write(unsigned char *p, size_t len)
{
    if (len < 0x80) {
        p[0] = (unsigned char)len;
        return 1;
    }
    if (len < 0x100) {
        p[0] = 0x81;
        p[1] = (unsigned char)len;
        return 2;
    }
    p[0] = 0x82;
    p[1] = (unsigned char)(len >> 8);
    p[2] = (unsigned char)len;
    return 3;
}

static int spki_encode(mbedtls_rsa_context *rsa, unsigned char *out,
                       size_t cap, size_t *olen)
{
    static const unsigned char alg[] = {
        0x30, 0x0d, 0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7,
        0x0d, 0x01, 0x01, 0x01, 0x05, 0x00
    };
    mbedtls_mpi n;
    mbedtls_mpi e;
    unsigned char nb[260];
    unsigned char eb[8];
    unsigned char rsa_pub[600];
    unsigned char rsa_seq[620];
    unsigned char bits[640];
    size_t nlen, elen, intn, inte;
    size_t rp = 0;
    size_t sp = 0;
    size_t bp = 0;
    size_t pos = 0;
    size_t content;
    const unsigned char *np;
    int rc = -1;

    mbedtls_mpi_init(&n);
    mbedtls_mpi_init(&e);
    memset(nb, 0, sizeof(nb));
    memset(eb, 0, sizeof(eb));
    if (mbedtls_rsa_export(rsa, &n, NULL, NULL, NULL, &e) != 0) {
        goto done;
    }
    nlen = mbedtls_mpi_size(&n);
    elen = mbedtls_mpi_size(&e);
    if (nlen == 0 || nlen > 256 || elen == 0 || elen > sizeof(eb)) {
        goto done;
    }
    if (mbedtls_mpi_write_binary(&n, nb + 1, nlen) != 0 ||
        mbedtls_mpi_write_binary(&e, eb, elen) != 0) {
        goto done;
    }
    np = nb + 1;
    intn = nlen;
    if (nb[1] & 0x80) {
        np = nb;
        intn = nlen + 1;
    }
    inte = elen;
    rsa_pub[rp++] = 0x02;
    rp += der_len_write(rsa_pub + rp, intn);
    memcpy(rsa_pub + rp, np, intn);
    rp += intn;
    rsa_pub[rp++] = 0x02;
    rp += der_len_write(rsa_pub + rp, inte);
    memcpy(rsa_pub + rp, eb, inte);
    rp += inte;
    rsa_seq[sp++] = 0x30;
    sp += der_len_write(rsa_seq + sp, rp);
    memcpy(rsa_seq + sp, rsa_pub, rp);
    sp += rp;
    bits[bp++] = 0;
    memcpy(bits + bp, rsa_seq, sp);
    bp += sp;
    content = sizeof(alg) + der_tlv_size(bp);
    if (der_tlv_size(content) > cap) {
        goto done;
    }
    out[pos++] = 0x30;
    pos += der_len_write(out + pos, content);
    memcpy(out + pos, alg, sizeof(alg));
    pos += sizeof(alg);
    out[pos++] = 0x03;
    pos += der_len_write(out + pos, bp);
    memcpy(out + pos, bits, bp);
    pos += bp;
    *olen = pos;
    rc = 0;

done:
    memset(nb, 0, sizeof(nb));
    memset(eb, 0, sizeof(eb));
    mbedtls_mpi_free(&n);
    mbedtls_mpi_free(&e);
    return rc;
}

static int web_connect(const char *host, int port)
{
    OrbisNetInAddr in;
    OrbisNetSockaddr sa;
    struct timeval tv;
    unsigned char ipb[4];
    int rid;
    int rr;
    int fd;
    int on = 1;

    web_net_init();
    memset(&in, 0, sizeof(in));
    if (g_net_mem < 0) {
        dl_logf("web: net pool unavailable");
        return -1;
    }
    rid = sceNetResolverCreate("discordLiteWebR", g_net_mem, 0);
    if (rid < 0) {
        dl_logf("web: resolver create failed (%d)", rid);
        return -1;
    }
    rr = sceNetResolverStartNtoa(rid, host, &in, 5000000, 3, 0);
    sceNetResolverDestroy(rid);
    if (rr < 0) {
        dl_logf("web: resolve %s failed (%d)", host, rr);
        return -1;
    }
    fd = sceNetSocket("discordLiteWebC", ORBIS_NET_AF_INET,
                      ORBIS_NET_SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }
    memset(&sa, 0, sizeof(sa));
    sa.len = (uint8_t)sizeof(sa);
    sa.sa_family = (OrbisNetSaFamily_t)ORBIS_NET_AF_INET;
    sa.sa_data[0] = (char)((port >> 8) & 0xff);
    sa.sa_data[1] = (char)(port & 0xff);
    memcpy(ipb, &in.s_addr, 4);
    memcpy(sa.sa_data + 2, ipb, 4);
    tv.tv_sec = 10;
    tv.tv_usec = 0;
    sceNetSetsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (sceNetConnect(fd, &sa, sizeof(sa)) < 0) {
        dl_logf("web: connect %s:%d failed", host, port);
        sceNetSocketClose(fd);
        return -1;
    }
    tv.tv_sec = 0;
    tv.tv_usec = 0;
    sceNetSetsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    sceNetSetsockopt(fd, SOL_SOCKET, SO_NBIO, &on, sizeof(on));
    return fd;
}

static size_t chunked_decode(const char *in, size_t len, char *out, size_t cap)
{
    size_t o = 0;

    while (len) {
        char *end = NULL;
        unsigned long sz = strtoul(in, &end, 16);
        size_t skip;

        if (!end || end == in || sz == 0) {
            break;
        }
        skip = (size_t)(end - in);
        while (skip < len && (in[skip] == '\r' || in[skip] == '\n')) {
            skip++;
        }
        in += skip;
        len -= skip;
        if (sz > len) {
            sz = len;
        }
        if (o + sz > cap) {
            break;
        }
        memcpy(out + o, in, sz);
        o += sz;
        in += sz;
        len -= sz;
        while (len && (*in == '\r' || *in == '\n')) {
            in++;
            len--;
        }
    }
    return o;
}

static int http_request(const char *host, const char *method, const char *path,
                        const char *auth, const char *body,
                        char *out, size_t cap)
{
    int fd;
    tls_ctx_t *tls;
    char req[1024];
    char *resp;
    size_t rcap = cap + 8192;
    size_t rlen = 0;
    int64_t deadline;
    int code = -1;
    int n;

    if (!out || cap == 0) {
        return -1;
    }
    out[0] = 0;
    resp = malloc(rcap);
    if (!resp) {
        return -1;
    }
    fd = web_connect(host, 443);
    if (fd < 0) {
        free(resp);
        return -1;
    }
    tls = tls_start(fd, host);
    if (!tls) {
        sceNetSocketClose(fd);
        free(resp);
        return -1;
    }
    n = snprintf(req, sizeof(req),
                 "%s %s HTTP/1.1\r\nHost: %s\r\n"
                 "User-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
                 "AppleWebKit/537.36 (KHTML, like Gecko) discord/1.0.9175 "
                 "Chrome/122.0.6261.112 Electron/30.0.8 Safari/537.36\r\n"
                 "Accept: */*\r\nAccept-Language: en-US,en;q=0.9\r\n"
                 "Connection: close\r\n",
                 method, path, host);
    if (auth && auth[0]) {
        n += snprintf(req + n, sizeof(req) - (size_t)n,
                      "Authorization: %s\r\n", auth);
    }
    if (body) {
        n += snprintf(req + n, sizeof(req) - (size_t)n,
                      "Content-Type: application/json\r\nContent-Length: %u\r\n",
                      (unsigned)strlen(body));
    }
    n += snprintf(req + n, sizeof(req) - (size_t)n, "\r\n%s", body ? body : "");
    if (n <= 0 || (size_t)n >= sizeof(req)) {
        tls_free(tls);
        sceNetSocketClose(fd);
        free(resp);
        return -1;
    }
    if (tls_write(tls, req, (size_t)n) < 0) {
        tls_free(tls);
        sceNetSocketClose(fd);
        free(resp);
        return -1;
    }
    deadline = orbis_mono_s() + 20;
    while (rlen < rcap - 1 && orbis_mono_s() < deadline) {
        int r = tls_read(tls, resp + rlen, rcap - 1 - rlen);
        if (r > 0) {
            rlen += (size_t)r;
        } else if (r == 0) {
            usleep(10000);
        } else {
            break;
        }
    }
    tls_free(tls);
    sceNetSocketClose(fd);
    resp[rlen] = 0;
    if (rlen > 8 && !strncmp(resp, "HTTP/1.", 7)) {
        const char *sp = strchr(resp, ' ');
        char *hdr_end = strstr(resp, "\r\n\r\n");
        if (sp) {
            code = atoi(sp + 1);
        }
        if (hdr_end) {
            char *b = hdr_end + 4;
            size_t blen = rlen - (size_t)(b - resp);
            if (find_ci(resp, "transfer-encoding: chunked") &&
                find_ci(resp, "transfer-encoding: chunked") < hdr_end) {
                chunked_decode(b, blen, out, cap - 1);
            } else if (blen >= cap) {
                memcpy(out, b, cap - 1);
                out[cap - 1] = 0;
            } else {
                memcpy(out, b, blen);
                out[blen] = 0;
            }
        }
    }
    memset(resp, 0, rcap);
    free(resp);
    return code;
}

static void remote_stop(void)
{
    int created;

    rlock();
    g_remote.stop = 1;
    created = g_remote.thread_created;
    g_remote.thread_created = 0;
    runlock();
    if (created) {
        scePthreadJoin(g_remote.thread, NULL);
    }
    rlock();
    g_remote.stop = 0;
    runlock();
}

static int token_store(const char *token)
{
    dl_config_t cfg;
    int rc;

    cfg_lock();
    dl_config_load_silent(&cfg);
    copy_str(cfg.token, sizeof(cfg.token), token);
    rc = dl_config_save(&cfg);
    cfg_unlock();
    memset(&cfg, 0, sizeof(cfg));
    return rc;
}

static int remote_exchange_ticket(const char *ticket, mbedtls_rsa_context *rsa,
                                  char *token, size_t cap)
{
    char body[768];
    char esc[640];
    char *resp;
    char tb64[1024];
    unsigned char enc[1024];
    unsigned char dec[512];
    jl_val_t *root;
    int code;
    int n;
    int dlen;
    int rc = -1;

    resp = malloc(16384);
    if (!resp) {
        return -1;
    }
    json_escape(ticket, esc, sizeof(esc));
    snprintf(body, sizeof(body), "{\"ticket\":\"%s\"}", esc);
    memset(esc, 0, sizeof(esc));
    code = http_request(API_HOST, "POST", "/api/v9/users/@me/remote-auth/login",
                        NULL, body, resp, 16384);
    memset(body, 0, sizeof(body));
    if (code == 200) {
        root = jl_parse(resp, strlen(resp));
        if (root && json_get_str(root, "encrypted_token", tb64,
                                 sizeof(tb64)) == 0) {
            n = b64_decode(tb64, enc, sizeof(enc));
            dlen = rsa_decrypt(rsa, enc, (size_t)n, dec, sizeof(dec) - 1);
            if (dlen > 0) {
                dec[dlen] = 0;
                copy_str(token, cap, (char *)dec);
                rc = 0;
            }
        }
        jl_free(root);
    } else {
        dl_logf("web: remote login http %d", code);
    }
    memset(dec, 0, sizeof(dec));
    memset(enc, 0, sizeof(enc));
    memset(tb64, 0, sizeof(tb64));
    memset(resp, 0, 16384);
    free(resp);
    return rc;
}

static int remote_handle(ws_t *ws, mbedtls_rsa_context *rsa,
                         const char *buf, int len, int *hb_ms,
                         int64_t *deadline)
{
    jl_val_t *root = jl_parse(buf, (size_t)len);
    char op[32];
    char txt[1024];
    char msg[1200];
    char proof[256];
    unsigned char enc[1024];
    unsigned char dec[512];
    int n;
    int dlen;
    int done = 0;

    if (!root || root->type != JL_OBJECT) {
        jl_free(root);
        return 0;
    }
    if (json_get_str(root, "op", op, sizeof(op)) != 0) {
        jl_free(root);
        return 0;
    }
    if (!strcmp(op, "hello")) {
        const jl_val_t *v = jl_obj_get(root, "heartbeat_interval");
        if (v && v->type == JL_NUMBER && v->num >= 1000 && v->num <= 600000) {
            *hb_ms = (int)v->num;
        }
        v = jl_obj_get(root, "timeout_ms");
        if (v && v->type == JL_NUMBER && v->num > 0 && v->num < 900000) {
            *deadline = orbis_mono_s() + (int64_t)(v->num / 1000);
        }
    } else if (!strcmp(op, "nonce_proof")) {
        if (json_get_str(root, "encrypted_nonce", txt, sizeof(txt)) == 0) {
            n = b64_decode(txt, enc, sizeof(enc));
            dlen = rsa_decrypt(rsa, enc, (size_t)n, dec, sizeof(dec) - 1);
            if (dlen <= 0) {
                remote_set(RA_ERROR, "nonce decryption failed");
                done = 1;
            } else {
                b64url_encode(dec, (size_t)dlen, proof, sizeof(proof));
                snprintf(msg, sizeof(msg),
                         "{\"op\":\"nonce_proof\",\"nonce\":\"%s\"}", proof);
                ws_send_text(ws, msg, strlen(msg));
            }
            memset(dec, 0, sizeof(dec));
            memset(txt, 0, sizeof(txt));
        }
    } else if (!strcmp(op, "pending_remote_init")) {
        if (json_get_str(root, "fingerprint", txt, sizeof(txt)) == 0) {
            rlock();
            copy_str(g_remote.fingerprint, sizeof(g_remote.fingerprint), txt);
            runlock();
            remote_set(RA_WAITING, NULL);
            dl_logf("web: QR code ready for scan");
        }
    } else if (!strcmp(op, "pending_ticket")) {
        if (json_get_str(root, "encrypted_user_payload", txt,
                         sizeof(txt)) == 0) {
            n = b64_decode(txt, enc, sizeof(enc));
            dlen = rsa_decrypt(rsa, enc, (size_t)n, dec, sizeof(dec) - 1);
            if (dlen > 0) {
                char *colon;
                dec[dlen] = 0;
                colon = strrchr((char *)dec, ':');
                rlock();
                copy_str(g_remote.username, sizeof(g_remote.username),
                         colon ? colon + 1 : "unknown");
                runlock();
                remote_set(RA_SCANNED, NULL);
                dl_logf("web: QR scanned by user");
            }
            memset(dec, 0, sizeof(dec));
            memset(txt, 0, sizeof(txt));
        }
    } else if (!strcmp(op, "pending_login")) {
        if (json_get_str(root, "ticket", txt, sizeof(txt)) == 0) {
            char token[512];
            memset(token, 0, sizeof(token));
            if (remote_exchange_ticket(txt, rsa, token, sizeof(token)) == 0) {
                token_store(token);
                remote_set(RA_DONE, NULL);
                dl_logf("web: Discord QR login succeeded");
            } else {
                remote_set(RA_ERROR, "token exchange failed");
            }
            memset(token, 0, sizeof(token));
            memset(txt, 0, sizeof(txt));
        }
        done = 1;
    } else if (!strcmp(op, "cancel")) {
        remote_set(RA_CANCELED, NULL);
        done = 1;
    }
    jl_free(root);
    return done;
}

static void *remote_main(void *arg)
{
    mbedtls_rsa_context rsa;
    ws_t ws;
    unsigned char der[512];
    size_t derlen = 0;
    char pub[512];
    char wsp[64];
    char msg[640];
    int have_key = 0;
    int hb_ms = 41250;
    int64_t last_hb;
    int64_t deadline;
    int done = 0;

    (void)arg;
    memset(&ws, 0, sizeof(ws));
    ws.fd = -1;
    ws.sock = -1;
    memset(pub, 0, sizeof(pub));
    memset(wsp, 0, sizeof(wsp));
    if (rsa_keygen(&rsa) != 0) {
        remote_set(RA_ERROR, "RSA key generation failed");
        goto out;
    }
    have_key = 1;
    if (spki_encode(&rsa, der, sizeof(der), &derlen) != 0) {
        remote_set(RA_ERROR, "public key encoding failed");
        goto out;
    }
    b64_encode(der, derlen, pub);
    memset(der, 0, sizeof(der));
    {
        unsigned char rnd[16];
        if (dl_random_bytes(rnd, sizeof(rnd)) != 0) {
            remote_set(RA_ERROR, "random generation failed");
            goto out;
        }
        b64_encode(rnd, sizeof(rnd), wsp);
        memset(rnd, 0, sizeof(rnd));
    }
    if (g_remote.stop) {
        goto out;
    }
    if (ws_connect_ex(&ws, REMOTE_HOST, 443, "/?v=2", wsp,
                      "Origin: https://discord.com\r\n") != 0) {
        remote_set(RA_ERROR, "gateway connection failed");
        goto out;
    }
    memset(wsp, 0, sizeof(wsp));
    snprintf(msg, sizeof(msg),
             "{\"op\":\"init\",\"encoded_public_key\":\"%s\"}", pub);
    memset(pub, 0, sizeof(pub));
    ws_send_text(&ws, msg, strlen(msg));
    last_hb = orbis_mono_s();
    deadline = orbis_mono_s() + 300;
    while (!done && !g_remote.stop && orbis_mono_s() < deadline) {
        char buf[4096];
        int op = 0;
        int fin = 0;
        int nr = ws_recv_frame(&ws, buf, sizeof(buf), &op, &fin);

        if (nr == -3) {
            continue;
        }
        if (nr < 0) {
            break;
        }
        if (nr > 0) {
            if (op == 8) {
                break;
            }
            if (op == 9) {
                if (ws_pong(&ws, (const unsigned char *)buf, (size_t)nr) < 0) {
                    break;
                }
                continue;
            }
            if (op == 1 || op == 0) {
                done = remote_handle(&ws, &rsa, buf, nr, &hb_ms, &deadline);
            }
        }
        if (orbis_mono_s() - last_hb >= hb_ms / 1000) {
            ws_send_text(&ws, "{\"op\":\"heartbeat\"}", 18);
            last_hb = orbis_mono_s();
        }
        usleep(20000);
    }
    if (!done) {
        int st;
        rlock();
        st = g_remote.state;
        runlock();
        if (st == RA_CONNECTING || st == RA_WAITING || st == RA_SCANNED) {
            remote_set(RA_ERROR, g_remote.stop ? "cancelled" :
                       "remote auth timed out");
        }
    }

out:
    memset(pub, 0, sizeof(pub));
    ws_close(&ws);
    if (have_key) {
        mbedtls_rsa_free(&rsa);
    }
    dl_logf("web: remote auth session closed");
    return NULL;
}

static int remote_start(void)
{
    OrbisPthreadAttr attr;
    int rc;

    remote_stop();
    rlock();
    g_remote.state = RA_CONNECTING;
    g_remote.fingerprint[0] = 0;
    g_remote.username[0] = 0;
    g_remote.error[0] = 0;
    runlock();
    if (scePthreadAttrInit(&attr) != 0) {
        remote_set(RA_ERROR, "thread attr failed");
        return -1;
    }
    scePthreadAttrSetstacksize(&attr, 512 * 1024);
    rc = scePthreadCreate(&g_remote.thread, &attr, (void *)remote_main, NULL,
                          "discord_qr");
    scePthreadAttrDestroy(&attr);
    if (rc != 0) {
        remote_set(RA_ERROR, "thread create failed");
        return -1;
    }
    rlock();
    g_remote.thread_created = 1;
    runlock();
    return 0;
}

static void api_remote_status(int fd)
{
    char out[8192];
    char fp[64];
    char user[64];
    char err[128];
    char username[160];
    char error[256];
    int state;
    int o;

    rlock();
    state = g_remote.state;
    copy_str(fp, sizeof(fp), g_remote.fingerprint);
    copy_str(user, sizeof(user), g_remote.username);
    copy_str(err, sizeof(err), g_remote.error);
    runlock();
    json_escape(user, username, sizeof(username));
    json_escape(err, error, sizeof(error));
    o = snprintf(out, sizeof(out),
                 "{\"state\":%d,\"fingerprint\":\"%s\",\"username\":\"%s\","
                 "\"error\":\"%s\"", state, fp, username, error);
    if (fp[0] && o > 0 && o < (int)sizeof(out) - 4100) {
        char url[128];
        unsigned char mods[QR_MAX_SIZE * QR_MAX_SIZE];
        int size = 0;

        snprintf(url, sizeof(url), "https://discord.com/ra/%s", fp);
        if (qr_generate(url, mods, &size) == 0) {
            o += snprintf(out + o, sizeof(out) - (size_t)o,
                          ",\"qr\":{\"size\":%d,\"modules\":\"", size);
            for (int y = 0; y < size; y++) {
                for (int x = 0; x < size; x++) {
                    out[o++] = mods[y * QR_MAX_SIZE + x] ? '1' : '0';
                }
            }
            o += snprintf(out + o, sizeof(out) - (size_t)o, "\"}");
        }
    }
    snprintf(out + o, sizeof(out) - (size_t)o, "}");
    respond_json(fd, out);
}

static void api_status(int fd)
{
    dl_status_t st;
    dl_config_t cfg;
    char out[4096];
    char game[256];
    char tid[64];
    char vch[128];
    char guild[80];
    char channel[80];
    char details[256];
    char state[256];

    memset(&st, 0, sizeof(st));
    memset(&cfg, 0, sizeof(cfg));
    dl_discord_get_status(&st);
    dl_config_load_silent(&cfg);
    json_escape(st.game, game, sizeof(game));
    json_escape(st.title_id, tid, sizeof(tid));
    json_escape(st.voice_channel, vch, sizeof(vch));
    json_escape(cfg.guild_id, guild, sizeof(guild));
    json_escape(cfg.channel_id, channel, sizeof(channel));
    json_escape(cfg.details, details, sizeof(details));
    json_escape(cfg.state, state, sizeof(state));
    snprintf(out, sizeof(out),
             "{\"connected\":%d,\"presence\":%d,\"game\":\"%s\","
             "\"title_id\":\"%s\",\"voice_active\":%d,"
             "\"voice_channel\":\"%s\",\"config\":{\"token_set\":%d,"
             "\"guild_id\":\"%s\",\"channel_id\":\"%s\",\"enabled\":%d,"
             "\"show_idle\":%d,\"voice_enabled\":%d,\"details\":\"%s\","
             "\"state\":\"%s\",\"poll_interval_s\":%d}}",
             st.connected, st.presence, game, tid, st.voice_active, vch,
             cfg.token[0] ? 1 : 0, guild, channel, cfg.enabled ? 1 : 0,
             cfg.show_idle ? 1 : 0, cfg.voice_enabled ? 1 : 0, details,
             state, cfg.poll_interval_s);
    memset(&cfg, 0, sizeof(cfg));
    respond_json(fd, out);
}

static void cfg_json_str(const jl_val_t *root, const char *key,
                         char *dst, size_t cap)
{
    const jl_val_t *v = jl_obj_get(root, key);

    if (v && v->type == JL_STRING && v->str) {
        size_t n = v->strlen < cap - 1 ? v->strlen : cap - 1;
        memcpy(dst, v->str, n);
        dst[n] = 0;
    }
}

static void cfg_json_int(const jl_val_t *root, const char *key, int *dst)
{
    const jl_val_t *v = jl_obj_get(root, key);

    if (v && v->type == JL_NUMBER) {
        *dst = (int)v->num;
    }
}

static void api_config_post(int fd, const char *body, int len)
{
    jl_val_t *root = jl_parse(body, (size_t)len);
    dl_config_t cfg;
    int ok = 0;

    if (root && root->type == JL_OBJECT) {
        cfg_lock();
        dl_config_load_silent(&cfg);
        cfg_json_str(root, "guild_id", cfg.guild_id, sizeof(cfg.guild_id));
        cfg_json_str(root, "channel_id", cfg.channel_id, sizeof(cfg.channel_id));
        cfg_json_str(root, "details", cfg.details, sizeof(cfg.details));
        cfg_json_str(root, "state", cfg.state, sizeof(cfg.state));
        cfg_json_int(root, "enabled", &cfg.enabled);
        cfg_json_int(root, "show_idle", &cfg.show_idle);
        cfg_json_int(root, "voice_enabled", &cfg.voice_enabled);
        cfg_json_int(root, "poll_interval_s", &cfg.poll_interval_s);
        if (cfg.poll_interval_s < 1) {
            cfg.poll_interval_s = 1;
        }
        if (cfg.poll_interval_s > 60) {
            cfg.poll_interval_s = 60;
        }
        ok = dl_config_save(&cfg) == 0;
        cfg_unlock();
        memset(&cfg, 0, sizeof(cfg));
    }
    jl_free(root);
    respond_json(fd, ok ? "{\"ok\":true}" : "{\"ok\":false}");
}

static void api_token_post(int fd, const char *body, int len)
{
    jl_val_t *root = jl_parse(body, (size_t)len);
    char token[DL_TOKEN_MAX];
    int ok = 0;

    memset(token, 0, sizeof(token));
    if (root && root->type == JL_OBJECT) {
        cfg_json_str(root, "token", token, sizeof(token));
    }
    if (token[0]) {
        ok = token_store(token) == 0;
    }
    memset(token, 0, sizeof(token));
    jl_free(root);
    respond_json(fd, ok ? "{\"ok\":true}" : "{\"ok\":false}");
}

static int valid_snowflake(const char *s)
{
    size_t n = 0;

    if (!s || !s[0]) {
        return 0;
    }
    for (; *s; s++, n++) {
        if (*s < '0' || *s > '9') {
            return 0;
        }
    }
    return n <= 32;
}

static void api_guilds(int fd)
{
    dl_config_t cfg;
    char *resp;
    char out[8192];
    size_t o = 0;
    int code;

    resp = malloc(32768);
    if (!resp) {
        respond_json(fd, "{\"error\":\"out of memory\"}");
        return;
    }
    cfg_lock();
    dl_config_load_silent(&cfg);
    cfg_unlock();
    if (!cfg.token[0]) {
        memset(&cfg, 0, sizeof(cfg));
        free(resp);
        respond_json(fd, "{\"error\":\"no token configured\"}");
        return;
    }
    code = http_request(API_HOST, "GET", "/api/v9/users/@me/guilds",
                        cfg.token, NULL, resp, 32768);
    memset(&cfg, 0, sizeof(cfg));
    o += (size_t)snprintf(out + o, sizeof(out) - o, "{\"guilds\":[");
    if (code == 200) {
        jl_val_t *root = jl_parse(resp, strlen(resp));
        if (root && root->type == JL_ARRAY) {
            int first = 1;
            for (size_t i = 0; i < (size_t)root->count; i++) {
                const jl_val_t *g = jl_arr_at(root, i);
                char id[64];
                char name[256];
                char esc[512];
                if (!g || g->type != JL_OBJECT) {
                    continue;
                }
                if (json_get_str(g, "id", id, sizeof(id)) != 0 ||
                    json_get_str(g, "name", name, sizeof(name)) != 0) {
                    continue;
                }
                json_escape(name, esc, sizeof(esc));
                o += (size_t)snprintf(out + o, sizeof(out) - o,
                                     "%s{\"id\":\"%s\",\"name\":\"%s\"}",
                                     first ? "" : ",", id, esc);
                first = 0;
            }
        }
        jl_free(root);
        o += (size_t)snprintf(out + o, sizeof(out) - o, "]}");
    } else {
        o += (size_t)snprintf(out + o, sizeof(out) - o,
                             "],\"error\":\"discord http %d\"}", code);
    }
    memset(resp, 0, 32768);
    free(resp);
    respond_json(fd, out);
}

static void api_channels(int fd, const char *query)
{
    dl_config_t cfg;
    char guild[64];
    char path[128];
    char *resp;
    char out[8192];
    size_t o = 0;
    int code;

    if (query_get(query, "guild", guild, sizeof(guild)) != 0 ||
        !valid_snowflake(guild)) {
        respond_json(fd, "{\"error\":\"invalid guild id\"}");
        return;
    }
    resp = malloc(32768);
    if (!resp) {
        respond_json(fd, "{\"error\":\"out of memory\"}");
        return;
    }
    cfg_lock();
    dl_config_load_silent(&cfg);
    cfg_unlock();
    if (!cfg.token[0]) {
        memset(&cfg, 0, sizeof(cfg));
        free(resp);
        respond_json(fd, "{\"error\":\"no token configured\"}");
        return;
    }
    snprintf(path, sizeof(path), "/api/v9/guilds/%s/channels", guild);
    code = http_request(API_HOST, "GET", path, cfg.token, NULL, resp, 32768);
    memset(&cfg, 0, sizeof(cfg));
    o += (size_t)snprintf(out + o, sizeof(out) - o, "{\"channels\":[");
    if (code == 200) {
        jl_val_t *root = jl_parse(resp, strlen(resp));
        if (root && root->type == JL_ARRAY) {
            int first = 1;
            for (size_t i = 0; i < (size_t)root->count; i++) {
                const jl_val_t *c = jl_arr_at(root, i);
                char id[64];
                char name[256];
                char esc[512];
                int type = 0;
                if (!c || c->type != JL_OBJECT) {
                    continue;
                }
                if (json_get_str(c, "id", id, sizeof(id)) != 0 ||
                    json_get_str(c, "name", name, sizeof(name)) != 0) {
                    continue;
                }
                cfg_json_int(c, "type", &type);
                if (type != 0 && type != 2 && type != 5 && type != 13) {
                    continue;
                }
                json_escape(name, esc, sizeof(esc));
                o += (size_t)snprintf(out + o, sizeof(out) - o,
                                     "%s{\"id\":\"%s\",\"name\":\"%s\","
                                     "\"type\":%d}",
                                     first ? "" : ",", id, esc, type);
                first = 0;
            }
        }
        jl_free(root);
        o += (size_t)snprintf(out + o, sizeof(out) - o, "]}");
    } else {
        o += (size_t)snprintf(out + o, sizeof(out) - o,
                             "],\"error\":\"discord http %d\"}", code);
    }
    memset(resp, 0, 32768);
    free(resp);
    respond_json(fd, out);
}

static const char WEB_PAGE[] =
"<!DOCTYPE html>\n"
"<html lang='en'>\n"
"<head>\n"
"<meta charset='utf-8'>\n"
"<meta name='viewport' content='width=device-width, initial-scale=1'>\n"
"<title>Discord Lite</title>\n"
"<style>\n"
":root{--bg:#1e1f22;--card:#2b2d31;--card2:#313338;--text:#f2f3f5;--muted:#b5bac1;--blurple:#5865f2;--green:#23a55a;--red:#f23f43;--yellow:#f0b232;--border:#3f4147}\n"
"*{box-sizing:border-box}\n"
"body{margin:0;background:var(--bg);color:var(--text);font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,Helvetica,Arial,sans-serif;font-size:15px;line-height:1.45}\n"
"header{display:flex;align-items:center;justify-content:space-between;gap:12px;padding:14px 18px;background:var(--card);border-bottom:1px solid var(--border);position:sticky;top:0;z-index:5;flex-wrap:wrap}\n"
"h1{font-size:18px;margin:0;display:flex;align-items:center;gap:8px}\n"
"h1 span.dot{width:10px;height:10px;border-radius:50%;background:var(--red);display:inline-block}\n"
"h1 span.dot.on{background:var(--green)}\n"
".pill{font-size:12px;padding:3px 10px;border-radius:999px;background:var(--card2);color:var(--muted)}\n"
"main{max-width:980px;margin:0 auto;padding:16px;display:grid;gap:16px;grid-template-columns:1fr}\n"
"@media(min-width:760px){main{grid-template-columns:1fr 1fr}}\n"
".card{background:var(--card);border:1px solid var(--border);border-radius:12px;padding:16px}\n"
".card h2{font-size:14px;text-transform:uppercase;letter-spacing:.06em;color:var(--muted);margin:0 0 12px}\n"
".row{display:flex;justify-content:space-between;gap:10px;padding:6px 0;border-bottom:1px dashed var(--border)}\n"
".row:last-child{border-bottom:0}\n"
".row .k{color:var(--muted)}\n"
".row .v{text-align:right;word-break:break-all}\n"
".ok{color:var(--green)}.bad{color:var(--red)}.warn{color:var(--yellow)}\n"
"label{display:block;margin:10px 0 4px;font-size:13px;color:var(--muted)}\n"
"input,select,button{font:inherit;color:var(--text)}\n"
"input[type=text],input[type=password],input[type=number],select{width:100%;background:var(--card2);border:1px solid var(--border);border-radius:8px;padding:9px 10px;outline:none}\n"
"input:focus,select:focus{border-color:var(--blurple)}\n"
"button{background:var(--blurple);border:0;border-radius:8px;padding:9px 14px;font-weight:600;cursor:pointer}\n"
"button.secondary{background:var(--card2);border:1px solid var(--border);font-weight:500}\n"
"button:disabled{opacity:.5;cursor:default}\n"
".btns{display:flex;gap:8px;flex-wrap:wrap;margin-top:12px}\n"
".qrwrap{display:flex;justify-content:center;margin:12px 0;background:#fff;border-radius:12px;padding:10px}\n"
"#qr{image-rendering:pixelated;display:block;max-width:100%}\n"
".muted{color:var(--muted);font-size:13px;text-align:center}\n"
".toggle{display:flex;align-items:center;justify-content:space-between;gap:10px;padding:8px 0}\n"
".toggle input{width:auto;accent-color:var(--blurple);transform:scale(1.2)}\n"
"#toast{position:fixed;left:50%;bottom:22px;transform:translateX(-50%) translateY(80px);background:var(--card2);border:1px solid var(--border);padding:10px 16px;border-radius:10px;transition:transform .25s ease;max-width:90vw;z-index:9}\n"
"#toast.show{transform:translateX(-50%) translateY(0)}\n"
".divider{display:flex;align-items:center;gap:10px;color:var(--muted);font-size:12px;margin:14px 0}\n"
".divider:before,.divider:after{content:'';height:1px;background:var(--border);flex:1}\n"
"</style>\n"
"</head>\n"
"<body>\n"
"<header>\n"
"<h1><span class='dot' id='dot'></span>Discord Lite</h1>\n"
"<span class='pill' id='connpill'>offline</span>\n"
"</header>\n"
"<main>\n"
"<section class='card'>\n"
"<h2>Status</h2>\n"
"<div class='row'><span class='k'>Gateway</span><span class='v' id='st-gateway'>-</span></div>\n"
"<div class='row'><span class='k'>Rich Presence</span><span class='v' id='st-presence'>-</span></div>\n"
"<div class='row'><span class='k'>Active game</span><span class='v' id='st-game'>-</span></div>\n"
"<div class='row'><span class='k'>Title ID</span><span class='v' id='st-tid'>-</span></div>\n"
"<div class='row'><span class='k'>Voice</span><span class='v' id='st-voice'>-</span></div>\n"
"<div class='row'><span class='k'>Voice channel</span><span class='v' id='st-vchan'>-</span></div>\n"
"</section>\n"
"<section class='card'>\n"
"<h2>Sign in with Discord</h2>\n"
"<div class='qrwrap'><canvas id='qr' width='240' height='240'></canvas></div>\n"
"<div class='muted' id='qrtext'>Start QR login and scan with the Discord app.</div>\n"
"<div class='btns'>\n"
"<button id='btn-start' onclick='startLogin()'>Start QR login</button>\n"
"<button class='secondary' id='btn-cancel' onclick='cancelLogin()'>Cancel</button>\n"
"</div>\n"
"<div class='divider'>or paste a token</div>\n"
"<input type='password' id='token' placeholder='Discord token' autocomplete='off'>\n"
"<div class='btns'><button onclick='saveToken()'>Save token</button></div>\n"
"</section>\n"
"<section class='card'>\n"
"<h2>Voice &amp; Presence</h2>\n"
"<label>Guild</label>\n"
"<select id='guild' onchange='loadChannels()'></select>\n"
"<label>Voice channel</label>\n"
"<select id='channel'></select>\n"
"<div class='btns'><button class='secondary' onclick='loadGuilds()'>Refresh guilds</button></div>\n"
"<label>Guild ID</label>\n"
"<input type='text' id='guild_id' inputmode='numeric'>\n"
"<label>Channel ID</label>\n"
"<input type='text' id='channel_id' inputmode='numeric'>\n"
"<div class='toggle'><span>Rich Presence</span><input type='checkbox' id='enabled'></div>\n"
"<div class='toggle'><span>Show idle status</span><input type='checkbox' id='show_idle'></div>\n"
"<div class='toggle'><span>Voice</span><input type='checkbox' id='voice_enabled'></div>\n"
"<label>Details text</label>\n"
"<input type='text' id='details'>\n"
"<label>State text</label>\n"
"<input type='text' id='state'>\n"
"<label>Poll interval (seconds)</label>\n"
"<input type='number' id='poll' min='1' max='60'>\n"
"<div class='btns'><button onclick='saveConfig()'>Save settings</button></div>\n"
"</section>\n"
"</main>\n"
"<div id='toast'></div>\n"
"<script>\n"
"const $ = function(id){ return document.getElementById(id); };\n"
"let lastRemoteState = -1;\n"
"function toast(msg){\n"
"  const t = $('toast');\n"
"  t.textContent = msg;\n"
"  t.classList.add('show');\n"
"  clearTimeout(toast.tm);\n"
"  toast.tm = setTimeout(function(){ t.classList.remove('show'); }, 2600);\n"
"}\n"
"async function getj(url){\n"
"  const r = await fetch(url, {cache:'no-store'});\n"
"  return r.json();\n"
"}\n"
"async function postj(url, obj){\n"
"  const r = await fetch(url, {method:'POST', headers:{'Content-Type':'application/json'}, body: JSON.stringify(obj||{})});\n"
"  return r.json();\n"
"}\n"
"function drawQR(mods, size){\n"
"  const q = 4;\n"
"  const scale = Math.max(2, Math.floor(260 / (size + q * 2)));\n"
"  const dim = (size + q * 2) * scale;\n"
"  const c = $('qr');\n"
"  c.width = dim; c.height = dim;\n"
"  c.style.width = 'min(100%, ' + dim + 'px)';\n"
"  const ctx = c.getContext('2d');\n"
"  ctx.fillStyle = '#fff'; ctx.fillRect(0, 0, dim, dim);\n"
"  ctx.fillStyle = '#111';\n"
"  for (let y = 0; y < size; y++){\n"
"    for (let x = 0; x < size; x++){\n"
"      if (mods.charCodeAt(y * size + x) === 49){\n"
"        ctx.fillRect((x + q) * scale, (y + q) * scale, scale, scale);\n"
"      }\n"
"    }\n"
"  }\n"
"}\n"
"function clearQR(){\n"
"  const c = $('qr');\n"
"  const ctx = c.getContext('2d');\n"
"  c.width = 240; c.height = 240;\n"
"  ctx.fillStyle = '#fff'; ctx.fillRect(0, 0, 240, 240);\n"
"  ctx.fillStyle = '#888'; ctx.font = '14px sans-serif'; ctx.textAlign = 'center';\n"
"  ctx.fillText('QR code appears here', 120, 124);\n"
"}\n"
"function fillConfig(c){\n"
"  $('guild_id').value = c.guild_id || '';\n"
"  $('channel_id').value = c.channel_id || '';\n"
"  $('enabled').checked = !!c.enabled;\n"
"  $('show_idle').checked = !!c.show_idle;\n"
"  $('voice_enabled').checked = !!c.voice_enabled;\n"
"  $('details').value = c.details || '';\n"
"  $('state').value = c.state || '';\n"
"  $('poll').value = c.poll_interval_s || 3;\n"
"}\n"
"async function pollStatus(){\n"
"  try{\n"
"    const s = await getj('/api/status');\n"
"    $('dot').className = 'dot' + (s.connected ? ' on' : '');\n"
"    $('connpill').textContent = s.connected ? 'connected' : 'offline';\n"
"    $('st-gateway').textContent = s.connected ? 'connected' : 'offline';\n"
"    $('st-gateway').className = 'v ' + (s.connected ? 'ok' : 'bad');\n"
"    $('st-presence').textContent = s.presence ? 'active' : 'idle';\n"
"    $('st-presence').className = 'v ' + (s.presence ? 'ok' : 'warn');\n"
"    $('st-game').textContent = s.game || '-';\n"
"    $('st-tid').textContent = s.title_id || '-';\n"
"    $('st-voice').textContent = s.voice_active ? 'active' : 'inactive';\n"
"    $('st-voice').className = 'v ' + (s.voice_active ? 'ok' : 'warn');\n"
"    $('st-vchan').textContent = s.voice_channel || '-';\n"
"    if (s.config && !pollStatus.filled){\n"
"      fillConfig(s.config);\n"
"      pollStatus.filled = true;\n"
"    }\n"
"  }catch(e){}\n"
"}\n"
"async function pollRemote(){\n"
"  try{\n"
"    const r = await getj('/api/remote/status');\n"
"    const states = ['idle', 'connecting...', 'waiting for scan', 'scanned', 'logged in', 'error', 'cancelled'];\n"
"    let txt = states[r.state] || 'unknown';\n"
"    if (r.state === 2 && r.fingerprint) txt = 'Scan the QR code with the Discord app.';\n"
"    if (r.state === 3) txt = 'Scanned' + (r.username ? ' as ' + r.username : '') + ' - confirm on your phone.';\n"
"    if (r.state === 4) txt = 'Logged in' + (r.username ? ' as ' + r.username : '') + '.';\n"
"    if (r.state === 5) txt = 'Error: ' + (r.error || 'unknown');\n"
"    $('qrtext').textContent = txt;\n"
"    $('btn-start').disabled = r.state === 1 || r.state === 2 || r.state === 3;\n"
"    if (r.qr && r.qr.size && r.qr.modules){\n"
"      drawQR(r.qr.modules, r.qr.size);\n"
"    } else if (r.state === 0 || r.state >= 4){\n"
"      clearQR();\n"
"    }\n"
"    if (r.state === 4 && lastRemoteState !== 4){\n"
"      lastRemoteState = 4;\n"
"      pollStatus.filled = false;\n"
"      toast('Discord login complete');\n"
"    }\n"
"  }catch(e){}\n"
"}\n"
"async function startLogin(){\n"
"  $('btn-start').disabled = true;\n"
"  await postj('/api/remote/start', {});\n"
"  pollRemote();\n"
"}\n"
"async function cancelLogin(){\n"
"  await postj('/api/remote/cancel', {});\n"
"  pollRemote();\n"
"}\n"
"async function saveToken(){\n"
"  const t = $('token').value.trim();\n"
"  if (!t){ toast('Enter a token first'); return; }\n"
"  const r = await postj('/api/token', {token: t});\n"
"  $('token').value = '';\n"
"  toast(r.ok ? 'Token saved' : 'Token save failed');\n"
"  pollStatus.filled = false;\n"
"  loadGuilds();\n"
"}\n"
"async function saveConfig(){\n"
"  const body = {\n"
"    guild_id: $('guild_id').value.trim(),\n"
"    channel_id: $('channel_id').value.trim(),\n"
"    enabled: $('enabled').checked ? 1 : 0,\n"
"    show_idle: $('show_idle').checked ? 1 : 0,\n"
"    voice_enabled: $('voice_enabled').checked ? 1 : 0,\n"
"    details: $('details').value,\n"
"    state: $('state').value,\n"
"    poll_interval_s: parseInt($('poll').value, 10) || 3\n"
"  };\n"
"  const r = await postj('/api/config', body);\n"
"  toast(r.ok ? 'Settings saved' : 'Save failed');\n"
"}\n"
"async function loadGuilds(){\n"
"  const sel = $('guild');\n"
"  try{\n"
"    const r = await getj('/api/guilds');\n"
"    if (r.error){ toast(r.error); return; }\n"
"    sel.options.length = 0;\n"
"    sel.options.add(new Option('- select guild -', ''));\n"
"    (r.guilds || []).forEach(function(g){\n"
"      sel.options.add(new Option(g.name, g.id));\n"
"    });\n"
"    if ($('guild_id').value){\n"
"      sel.value = $('guild_id').value;\n"
"      loadChannels();\n"
"    }\n"
"  }catch(e){ toast('Guild load failed'); }\n"
"}\n"
"async function loadChannels(){\n"
"  const gid = $('guild').value;\n"
"  const sel = $('channel');\n"
"  sel.options.length = 0;\n"
"  if (!gid) return;\n"
"  $('guild_id').value = gid;\n"
"  try{\n"
"    const r = await getj('/api/channels?guild=' + encodeURIComponent(gid));\n"
"    if (r.error){ toast(r.error); return; }\n"
"    sel.options.add(new Option('- select channel -', ''));\n"
"    (r.channels || []).forEach(function(c){\n"
"      const kind = c.type === 2 ? ' (voice)' : c.type === 13 ? ' (stage)' : c.type === 5 ? ' (news)' : '';\n"
"      sel.options.add(new Option(c.name + kind, c.id));\n"
"    });\n"
"    if ($('channel_id').value) sel.value = $('channel_id').value;\n"
"    sel.onchange = function(){ if (sel.value) $('channel_id').value = sel.value; };\n"
"  }catch(e){ toast('Channel load failed'); }\n"
"}\n"
"clearQR();\n"
"pollStatus();\n"
"pollRemote();\n"
"loadGuilds();\n"
"setInterval(pollStatus, 2000);\n"
"setInterval(pollRemote, 1500);\n"
"</script>\n"
"</body>\n"
"</html>\n";

static void route(int fd, const char *method, const char *path,
                  const char *query, const char *body, int body_len)
{
    if (!strcmp(method, "GET") && !strcmp(path, "/")) {
        respond_len(fd, 200, "text/html; charset=utf-8",
                    WEB_PAGE, sizeof(WEB_PAGE) - 1);
    } else if (!strcmp(method, "GET") && !strcmp(path, "/api/status")) {
        api_status(fd);
    } else if (!strcmp(method, "GET") && !strcmp(path, "/api/remote/status")) {
        api_remote_status(fd);
    } else if (!strcmp(method, "POST") && !strcmp(path, "/api/remote/start")) {
        remote_start();
        respond_json(fd, "{\"ok\":true}");
    } else if (!strcmp(method, "POST") && !strcmp(path, "/api/remote/cancel")) {
        remote_stop();
        remote_set(RA_CANCELED, NULL);
        respond_json(fd, "{\"ok\":true}");
    } else if (!strcmp(method, "POST") && !strcmp(path, "/api/config")) {
        api_config_post(fd, body, body_len);
    } else if (!strcmp(method, "POST") && !strcmp(path, "/api/token")) {
        api_token_post(fd, body, body_len);
    } else if (!strcmp(method, "GET") && !strcmp(path, "/api/guilds")) {
        api_guilds(fd);
    } else if (!strcmp(method, "GET") && !strcmp(path, "/api/channels")) {
        api_channels(fd, query);
    } else if (!strcmp(method, "GET") && !strcmp(path, "/favicon.ico")) {
        respond_len(fd, 204, "text/plain", NULL, 0);
    } else {
        respond_json(fd, "{\"error\":\"not found\"}");
    }
}

static void handle_client(int fd)
{
    char buf[WEB_REQ_MAX];
    char method[8];
    char target[512];
    char path[256];
    char query[256];
    char *hdr_end;
    int len = read_request(fd, buf, sizeof(buf));

    if (len <= 0) {
        return;
    }
    method[0] = 0;
    target[0] = 0;
    if (sscanf(buf, "%7s %511s", method, target) != 2) {
        return;
    }
    hdr_end = strstr(buf, "\r\n\r\n");
    if (!hdr_end) {
        return;
    }
    {
        char *q = strchr(target, '?');
        if (q) {
            *q = 0;
            copy_str(query, sizeof(query), q + 1);
        } else {
            query[0] = 0;
        }
        copy_str(path, sizeof(path), target);
    }
    route(fd, method, path, query, hdr_end + 4,
          len - (int)(hdr_end + 4 - buf));
}

static void *web_main(void *arg)
{
    (void)arg;
    while (!g_web_stop) {
        OrbisNetSockaddr sa;
        OrbisNetSocklen_t salen = sizeof(sa);
        int c = sceNetAccept(g_web_listen, &sa, &salen);

        if (c < 0) {
            usleep(20000);
            continue;
        }
        {
            int on = 1;
            sceNetSetsockopt(c, SOL_SOCKET, SO_NBIO, &on, sizeof(on));
            handle_client(c);
            sceNetSocketClose(c);
        }
    }
    return NULL;
}

int web_ui_start(void)
{
    OrbisPthreadAttr attr;
    int rc;

    if (g_web_running) {
        return 0;
    }
    g_web_listen = web_listen_open();
    if (g_web_listen < 0) {
        return -1;
    }
    g_web_stop = 0;
    if (scePthreadAttrInit(&attr) != 0) {
        sceNetSocketClose(g_web_listen);
        g_web_listen = -1;
        return -1;
    }
    scePthreadAttrSetstacksize(&attr, 512 * 1024);
    rc = scePthreadCreate(&g_web_thread, &attr, (void *)web_main, NULL,
                          "discord_web");
    scePthreadAttrDestroy(&attr);
    if (rc != 0) {
        dl_logf("web: thread create failed (%d)", rc);
        sceNetSocketClose(g_web_listen);
        g_web_listen = -1;
        return -1;
    }
    g_web_running = 1;
    return 0;
}

void web_ui_stop(void)
{
    if (!g_web_running) {
        return;
    }
    g_web_stop = 1;
    scePthreadJoin(g_web_thread, NULL);
    g_web_running = 0;
    if (g_web_listen >= 0) {
        sceNetSocketClose(g_web_listen);
        g_web_listen = -1;
    }
    remote_stop();
}
