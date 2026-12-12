#include "cconfig.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_KEY 192
#define MAX_VAL 256
#define MAX_LEVELS 4

typedef struct { char key[MAX_KEY]; char val[MAX_VAL]; } cconfig_kv;

struct cconfig { cconfig_kv *kv; int n, cap; };

static void push(cconfig_t *c, const char *key, const char *val) {
    if (c->n == c->cap) {
        c->cap = c->cap ? c->cap * 2 : 16;
        c->kv = (cconfig_kv *)realloc(c->kv, (size_t)c->cap * sizeof(cconfig_kv));
        if (!c->kv) { fprintf(stderr, "cconfig: OOM\n"); exit(1); }
    }
    snprintf(c->kv[c->n].key, sizeof c->kv[0].key, "%s", key);
    snprintf(c->kv[c->n].val, sizeof c->kv[0].val, "%s", val);
    c->n++;
}

static char *rtrim(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n-1] == ' ' || s[n-1] == '\t' || s[n-1] == '\n' || s[n-1] == '\r')) s[--n] = 0;
    return s;
}

static char *ltrim(char *s) {
    while (*s == ' ' || *s == '\t') s++;
    return s;
}

cconfig_t *cconfig_load(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "cconfig: cannot open %s\n", path); return NULL; }

    cconfig_t *c = (cconfig_t *)calloc(1, sizeof *c);
    char line[512];
    char levels[MAX_LEVELS][128];
    int nlv = 0;

    while (fgets(line, sizeof line, f)) {
        char *p = line;
        int indent = 0;
        while (*p == ' ') { indent++; p++; }
        if (*p == '#' || *p == '\n' || *p == '\0') continue;

        char *colon = strchr(p, ':');
        if (!colon) continue;
        *colon = 0;
        char *key = ltrim(rtrim(p));
        char *val = ltrim(colon + 1);
        /* 行尾注释：只切 " #"（值中不含空格+# 组合，约定） */
        char *hash = strstr(val, " #");
        if (hash) *hash = 0;
        rtrim(val);

        if (strlen(key) == 0) continue;

        nlv = indent / 2;
        if (nlv >= MAX_LEVELS) nlv = MAX_LEVELS - 1;
        if (nlv == 0) { levels[0][0] = 0; }
        snprintf(levels[nlv], sizeof levels[0], "%s", key);
        for (int i = nlv + 1; i < MAX_LEVELS; i++) levels[i][0] = 0;

        if (val[0] == 0) continue;          /* 中间节点，无值 */

        char full[MAX_KEY];
        full[0] = 0;
        for (int i = 0; i <= nlv; i++) {
            if (i > 0) strncat(full, ".", sizeof full - strlen(full) - 1);
            strncat(full, levels[i], sizeof full - strlen(full) - 1);
        }
        push(c, full, val);
    }
    fclose(f);
    return c;
}

void cconfig_free(cconfig_t *c) {
    if (c) { free(c->kv); free(c); }
}

const char *cconfig_get(const cconfig_t *c, const char *key, const char *def) {
    if (!c) return def;
    for (int i = 0; i < c->n; i++)
        if (strcmp(c->kv[i].key, key) == 0) return c->kv[i].val;
    return def;
}

long cconfig_geti(const cconfig_t *c, const char *key, long def) {
    const char *v = cconfig_get(c, key, NULL);
    if (!v || !*v) return def;
    /* base 0：自动识别 0x 十六进制（如 box_color_word: 0xff2c9615）/ 十进制。
     * 旧版用 base 10，"0xff2c9615" 被解析成 0 —— 曾导致绿框自检读回全 0。 */
    return strtol(v, NULL, 0);
}

double cconfig_getd(const cconfig_t *c, const char *key, double def) {
    const char *v = cconfig_get(c, key, NULL);
    if (!v || !*v) return def;
    return strtod(v, NULL);
}

int cconfig_foreach_prefix(const cconfig_t *c, const char *prefix,
                           void (*cb)(const char *subkey, const char *val, void *user),
                           void *user) {
    if (!c || !cb) return 0;
    size_t plen = strlen(prefix);
    int n = 0;
    for (int i = 0; i < c->n; i++) {
        if (strncmp(c->kv[i].key, prefix, plen) == 0 && c->kv[i].key[plen] == '.') {
            cb(c->kv[i].key + plen + 1, c->kv[i].val, user);
            n++;
        }
    }
    return n;
}
