#include "config.h"
#include "log.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

dl_config_t g_cfg;

static char *trim(char *s)
{
    char *end;

    if (!s) {
        return NULL;
    }
    while (*s && isspace((unsigned char)*s)) {
        s++;
    }
    end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1])) {
        end--;
    }
    *end = 0;
    return s;
}

static int ieq(const char *a, const char *b)
{
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') {
            ca = (unsigned char)(ca - 'A' + 'a');
        }
        if (cb >= 'A' && cb <= 'Z') {
            cb = (unsigned char)(cb - 'A' + 'a');
        }
        if (ca != cb) {
            return 0;
        }
    }
    return *a == 0 && *b == 0;
}

static void copy_value(char *dst, size_t cap, const char *src)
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

static int parse_switch(const char *s)
{
    if (!s) {
        return 0;
    }
    if (ieq(s, "1") || ieq(s, "true") || ieq(s, "yes") || ieq(s, "on")) {
        return 1;
    }
    return 0;
}

void dl_config_defaults(dl_config_t *cfg)
{
    if (!cfg) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    cfg->enabled = 1;
    cfg->show_idle = 0;
    cfg->poll_interval_s = 3;
    copy_value(cfg->details, sizeof(cfg->details), "Playing on PlayStation 4");
    copy_value(cfg->state, sizeof(cfg->state), "PS4 13.52");
}

int dl_config_has_token(const dl_config_t *cfg)
{
    return cfg && cfg->token[0] != 0;
}

int dl_config_load(dl_config_t *cfg)
{
    static const char *const paths[] = {
        DL_CONFIG_PATH,
        DL_CONFIG_PATH_ALT,
        NULL
    };
    FILE *fp = NULL;
    char line[1024];
    const char *loaded = NULL;

    if (!cfg) {
        return -1;
    }
    dl_config_defaults(cfg);

    for (size_t i = 0; paths[i]; i++) {
        fp = fopen(paths[i], "rb");
        if (fp) {
            loaded = paths[i];
            break;
        }
    }
    if (!fp) {
        static int missing_logged;
        if (!missing_logged) {
            missing_logged = 1;
            dl_logf("config: not found (%s or %s)", DL_CONFIG_PATH, DL_CONFIG_PATH_ALT);
        }
        return -1;
    }

    copy_value(cfg->source_path, sizeof(cfg->source_path), loaded);

    while (fgets(line, sizeof(line), fp)) {
        char *key;
        char *value;
        char *eq;
        size_t len = strlen(line);

        while (len && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = 0;
        }
        key = trim(line);
        if (!key[0] || key[0] == '#' || key[0] == ';' || key[0] == '[') {
            continue;
        }
        eq = strchr(key, '=');
        if (!eq) {
            continue;
        }
        *eq = 0;
        key = trim(key);
        value = trim(eq + 1);
        if (value[0] == '"' || value[0] == '\'') {
            size_t vlen = strlen(value);
            if (vlen >= 2 && value[vlen - 1] == value[0]) {
                value[vlen - 1] = 0;
                value++;
            }
        }

        if (ieq(key, "token")) {
            copy_value(cfg->token, sizeof(cfg->token), value);
        } else if (ieq(key, "guild_id")) {
            copy_value(cfg->guild_id, sizeof(cfg->guild_id), value);
        } else if (ieq(key, "channel_id")) {
            copy_value(cfg->channel_id, sizeof(cfg->channel_id), value);
        } else if (ieq(key, "application_id") || ieq(key, "app_id")) {
            copy_value(cfg->application_id, sizeof(cfg->application_id), value);
        } else if (ieq(key, "details")) {
            copy_value(cfg->details, sizeof(cfg->details), value);
        } else if (ieq(key, "state")) {
            copy_value(cfg->state, sizeof(cfg->state), value);
        } else if (ieq(key, "large_image")) {
            copy_value(cfg->large_image, sizeof(cfg->large_image), value);
        } else if (ieq(key, "small_image")) {
            copy_value(cfg->small_image, sizeof(cfg->small_image), value);
        } else if (ieq(key, "name_override") || ieq(key, "game_name")) {
            copy_value(cfg->name_override, sizeof(cfg->name_override), value);
        } else if (ieq(key, "enabled")) {
            cfg->enabled = parse_switch(value);
        } else if (ieq(key, "show_idle")) {
            cfg->show_idle = parse_switch(value);
        } else if (ieq(key, "debug")) {
            cfg->debug = parse_switch(value);
        } else if (ieq(key, "poll_interval") || ieq(key, "poll_interval_s")) {
            int n = atoi(value);
            if (n < 1) {
                n = 1;
            }
            if (n > 60) {
                n = 60;
            }
            cfg->poll_interval_s = n;
        }
    }
    fclose(fp);

    dl_logf("config: loaded %s (token=%s guild=%s channel=%s enabled=%d)",
            cfg->source_path,
            cfg->token[0] ? "set" : "missing",
            cfg->guild_id[0] ? "set" : "empty",
            cfg->channel_id[0] ? "set" : "empty",
            cfg->enabled);
    return 0;
}
