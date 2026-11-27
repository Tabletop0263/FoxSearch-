/*
 * url.c - URL resolution shared by the page renderer and the HTTP layer
 */
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "url.h"

#define URL_WORK 2048

/* Returns length of "scheme:" prefix (including colon) or 0 if none. */
static size_t scheme_len(const char *s)
{
    if (!isalpha((unsigned char)*s)) return 0;
    size_t i = 1;
    while (isalnum((unsigned char)s[i]) || s[i] == '+' || s[i] == '-' || s[i] == '.') i++;
    return s[i] == ':' ? i + 1 : 0;
}

/* Remove "." and ".." segments from a path (must start with '/'). */
static void normalize_path(char *path)
{
    char tmp[URL_WORK];
    size_t o = 0;
    const char *r = path;

    while (*r && o < sizeof(tmp) - 2) {
        r++;                                  /* skip the '/' */
        const char *s = r;
        while (*r && *r != '/') r++;
        size_t sl = (size_t)(r - s);

        if (sl == 1 && s[0] == '.') {
            if (!*r) tmp[o++] = '/';
            continue;
        }
        if (sl == 2 && s[0] == '.' && s[1] == '.') {
            while (o > 0 && tmp[o - 1] != '/') o--;
            if (o > 0) o--;
            if (!*r) tmp[o++] = '/';
            continue;
        }
        if (o + sl + 1 >= sizeof(tmp) - 1) break;
        tmp[o++] = '/';
        memcpy(tmp + o, s, sl);
        o += sl;
    }
    if (o == 0) tmp[o++] = '/';
    tmp[o] = '\0';
    strcpy(path, tmp);
}

int url_resolve(const char *base, const char *href, char *out, size_t out_sz)
{
    if (!out || out_sz == 0) return 0;
    out[0] = '\0';
    if (!href) return 0;

    /* Trim whitespace */
    while (isspace((unsigned char)*href)) href++;
    size_t hl = strlen(href);
    while (hl > 0 && isspace((unsigned char)href[hl - 1])) hl--;
    if (hl == 0 || hl >= URL_WORK / 2) return 0;

    char rel[URL_WORK / 2];
    memcpy(rel, href, hl);
    rel[hl] = '\0';

    /* Drop fragment; a pure fragment link is not navigable */
    char *hash = strchr(rel, '#');
    if (hash) *hash = '\0';
    if (rel[0] == '\0') return 0;

    /* Absolute URL or foreign scheme */
    size_t sl = scheme_len(rel);
    if (sl) {
        if (!strncasecmp(rel, "http:", 5) || !strncasecmp(rel, "https:", 6)) {
            snprintf(out, out_sz, "%s", rel);
            return 1;
        }
        return 0;   /* javascript:, mailto:, tel:, data:, ftp: ... */
    }

    if (!base || !*base) return 0;

    /* Split base into origin + path (query/fragment removed) */
    char b[URL_WORK];
    snprintf(b, sizeof(b), "%s", base);
    char *cut = strpbrk(b, "?#");
    if (cut) *cut = '\0';

    const char *after = strstr(b, "://");
    if (!after) return 0;
    after += 3;
    char *path = strchr(after, '/');

    char origin[URL_WORK];
    size_t olen = path ? (size_t)(path - b) : strlen(b);
    memcpy(origin, b, olen);
    origin[olen] = '\0';

    /* Protocol-relative */
    if (rel[0] == '/' && rel[1] == '/') {
        size_t pl = (size_t)(after - 3 - b);          /* "https" */
        char scheme[16];
        if (pl >= sizeof(scheme)) return 0;
        memcpy(scheme, b, pl);
        scheme[pl] = '\0';
        snprintf(out, out_sz, "%s:%s", scheme, rel);
        return 1;
    }

    char full[URL_WORK];
    const char *base_path = path ? path : "/";

    if (rel[0] == '/') {
        snprintf(full, sizeof(full), "%s", rel);
    } else if (rel[0] == '?') {
        snprintf(full, sizeof(full), "%s%s", base_path, rel);
    } else {
        /* directory of base path + rel */
        const char *ls = strrchr(base_path, '/');
        size_t dl = ls ? (size_t)(ls - base_path + 1) : 1;
        if (dl >= sizeof(full) - 1) return 0;
        memcpy(full, base_path, dl);
        snprintf(full + dl, sizeof(full) - dl, "%s", rel);
    }

    /* Normalise only the path part (before the query) */
    char query[URL_WORK] = "";
    char *q = strchr(full, '?');
    if (q) { snprintf(query, sizeof(query), "%s", q); *q = '\0'; }
    normalize_path(full);

    snprintf(out, out_sz, "%s%s%s", origin, full, query);
    return 1;
}
