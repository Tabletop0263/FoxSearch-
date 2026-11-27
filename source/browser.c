#include <3ds.h>
#include <citro2d.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <ctype.h>
#include <stdarg.h>
#include "browser.h"
#include "net.h"
#include "url.h"

/* =========================================================================
 * HTML parser — extracts title, plain body text, and anchor links
 * ========================================================================= */

typedef struct {
    char  title[BROWSER_TITLE_LEN];
    char *text;          /* heap-allocated stripped body text                */
    size_t text_len;

    PageLink *links;     /* heap-allocated array of BROWSER_MAX_LINKS        */
    int       link_count;
} ParseResult;

/* Append the UTF-8 encoding of code point cp (>= 0x20) at *out. */
static char *put_utf8(char *out, unsigned long cp)
{
    if (cp < 0x80)         { *out++ = (char)cp; }
    else if (cp < 0x800)   { *out++ = (char)(0xC0 | (cp >> 6));
                             *out++ = (char)(0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000) { *out++ = (char)(0xE0 | (cp >> 12));
                             *out++ = (char)(0x80 | ((cp >> 6) & 0x3F));
                             *out++ = (char)(0x80 | (cp & 0x3F)); }
    else                   { *out++ = (char)(0xF0 | (cp >> 18));
                             *out++ = (char)(0x80 | ((cp >> 12) & 0x3F));
                             *out++ = (char)(0x80 | ((cp >> 6) & 0x3F));
                             *out++ = (char)(0x80 | (cp & 0x3F)); }
    return out;
}

static const struct { const char *name; unsigned long cp; } k_entities[] = {
    {"lt", '<'}, {"gt", '>'}, {"amp", '&'}, {"quot", '"'}, {"apos", '\''},
    {"nbsp", ' '}, {"copy", 0xA9}, {"reg", 0xAE}, {"middot", 0xB7},
    {"laquo", 0xAB}, {"raquo", 0xBB}, {"ndash", 0x2013}, {"mdash", 0x2014},
    {"lsquo", 0x2018}, {"rsquo", 0x2019}, {"ldquo", 0x201C}, {"rdquo", 0x201D},
    {"bull", 0x2022}, {"hellip", 0x2026}, {"trade", 0x2122},
};

/* Decode HTML entities in-place (output is never longer than input).
 * Returns new length. */
static size_t decode_entities(char *s, size_t len)
{
    char *out = s;
    const char *p = s;
    const char *end = s + len;
    while (p < end) {
        if (*p == '&') {
            size_t win = (size_t)(end - p) < 12 ? (size_t)(end - p) : 12;
            const char *semi = memchr(p, ';', win);
            if (semi) {
                size_t nlen = (size_t)(semi - p - 1);       /* chars between & and ; */
                if (nlen >= 2 && p[1] == '#') {
                    unsigned long cp = 0;
                    bool ok = true;
                    if (p[2] == 'x' || p[2] == 'X') {
                        if (nlen < 3) ok = false;
                        for (size_t i = 3; ok && i < nlen + 1; i++) {
                            if (!isxdigit((unsigned char)p[i])) { ok = false; break; }
                            cp = cp * 16 + (unsigned long)(isdigit((unsigned char)p[i])
                                 ? p[i] - '0' : tolower((unsigned char)p[i]) - 'a' + 10);
                        }
                    } else {
                        for (size_t i = 2; ok && i < nlen + 1; i++) {
                            if (!isdigit((unsigned char)p[i])) { ok = false; break; }
                            cp = cp * 10 + (unsigned long)(p[i] - '0');
                        }
                    }
                    if (ok) {
                        if (cp < 0x20 || cp > 0x10FFFF || (cp >= 0xD800 && cp < 0xE000))
                            cp = ' ';
                        out = put_utf8(out, cp);
                        p = semi + 1;
                        continue;
                    }
                } else if (nlen >= 2) {
                    bool hit = false;
                    for (size_t k = 0; k < sizeof(k_entities)/sizeof(k_entities[0]); k++) {
                        if (strlen(k_entities[k].name) == nlen &&
                            !memcmp(p + 1, k_entities[k].name, nlen)) {
                            out = put_utf8(out, k_entities[k].cp);
                            hit = true;
                            break;
                        }
                    }
                    if (hit) { p = semi + 1; continue; }
                }
            }
        }
        *out++ = *p++;
    }
    *out = '\0';
    return (size_t)(out - s);
}

/* ── Case-insensitive helpers (all bounded by `end`) ─────────────────────── */

/* Find needle in [h, end), case-insensitive. */
static const char *ci_find(const char *h, const char *end, const char *needle)
{
    size_t nl = strlen(needle);
    if (nl == 0 || (size_t)(end - h) < nl) return NULL;
    for (const char *p = h; p + nl <= end; p++) {
        size_t i = 0;
        while (i < nl && tolower((unsigned char)p[i]) == (unsigned char)needle[i]) i++;
        if (i == nl) return p;
    }
    return NULL;
}

/* True if p points at "<name" followed by a tag-name boundary. */
static bool at_tag(const char *p, const char *end, const char *name)
{
    if (p >= end || *p != '<') return false;
    p++;
    size_t n = strlen(name);
    if ((size_t)(end - p) < n) return false;
    for (size_t i = 0; i < n; i++)
        if (tolower((unsigned char)p[i]) != (unsigned char)name[i]) return false;
    if ((size_t)(end - p) == n) return true;
    char c = p[n];
    return c == '>' || c == '/' || isspace((unsigned char)c);
}

/* Skip an element whose close tag is `close` ("</script"). Returns the
 * position just past the closing '>'. */
static const char *skip_element(const char *p, const char *end, const char *close)
{
    const char *c = ci_find(p + 1, end, close);
    if (!c) return end;
    const char *gt = memchr(c, '>', (size_t)(end - c));
    return gt ? gt + 1 : end;
}

/* Copy the text of the <title> element starting at `from` into pr->title. */
static void grab_title(ParseResult *pr, const char *from, const char *end)
{
    if (pr->title[0]) return;
    const char *gt = memchr(from, '>', (size_t)(end - from));
    if (!gt) return;
    gt++;
    const char *te = ci_find(gt, end, "</title");
    if (!te) return;
    size_t tl = (size_t)(te - gt);
    if (tl >= BROWSER_TITLE_LEN) tl = BROWSER_TITLE_LEN - 1;
    memcpy(pr->title, gt, tl);
    pr->title[tl] = '\0';
    size_t n = decode_entities(pr->title, tl);
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)pr->title[i] < 0x20) pr->title[i] = ' ';
    /* trim */
    size_t a = 0;
    while (a < n && pr->title[a] == ' ') a++;
    while (n > a && pr->title[n - 1] == ' ') n--;
    memmove(pr->title, pr->title + a, n - a);
    pr->title[n - a] = '\0';
}

static void parse_free(ParseResult *pr)
{
    free(pr->text);  pr->text  = NULL;
    free(pr->links); pr->links = NULL;
}

static void html_parse(const char *html, size_t html_len, ParseResult *pr)
{
    memset(pr, 0, sizeof(*pr));
    /* Output can be slightly larger than input (inserted newlines/markers) */
    size_t cap = html_len * 2 + 16;
    pr->text = (char *)malloc(cap);
    pr->links = (PageLink *)calloc(BROWSER_MAX_LINKS, sizeof(PageLink));
    char *anchor_href = (char *)calloc(1, BROWSER_URL_LEN);
    char *tag_buf = (char *)malloc(512);
    if (!pr->text || !pr->links || !anchor_href || !tag_buf) {
        parse_free(pr);
        free(anchor_href);
        free(tag_buf);
        return;
    }

    size_t out_len = 0;
    bool   in_tag  = false;
    int    tag_len = 0;
    bool   in_anchor = false;
    int    anchor_text_start = 0;

    const char *p   = html;
    const char *end = html + html_len;

    while (p < end) {
        if (!in_tag && *p == '<') {
            /* ── Comments ────────────────────────────────────────────── */
            if ((size_t)(end - p) >= 4 && !memcmp(p, "<!--", 4)) {
                const char *c = ci_find(p + 4, end, "-->");
                p = c ? c + 3 : end;
                continue;
            }
            /* ── Elements whose content is never shown ───────────────── */
            if (at_tag(p, end, "script"))   { p = skip_element(p, end, "</script");   continue; }
            if (at_tag(p, end, "style"))    { p = skip_element(p, end, "</style");    continue; }
            if (at_tag(p, end, "noscript")) { p = skip_element(p, end, "</noscript"); continue; }
            if (at_tag(p, end, "title"))    { grab_title(pr, p, end); p = skip_element(p, end, "</title"); continue; }
            /* ── <head>: grab title, skip the rest ───────────────────── */
            if (at_tag(p, end, "head")) {
                const char *head_end = ci_find(p + 5, end, "</head");
                const char *resume;
                if (head_end) {
                    const char *gt = memchr(head_end, '>', (size_t)(end - head_end));
                    resume = gt ? gt + 1 : end;
                } else {
                    /* Unclosed <head>: resume at <body> if present */
                    head_end = ci_find(p + 5, end, "<body");
                    if (!head_end) { p += 5; continue; }   /* treat as ordinary tag */
                    resume = head_end;
                }
                const char *ts = ci_find(p, head_end, "<title");
                if (ts) grab_title(pr, ts, head_end);
                p = resume;
                continue;
            }
        }

        char c = *p;

        if (in_tag) {
            if (c == '>') {
                tag_buf[tag_len] = '\0';
                in_tag = false;

                const char *t = tag_buf;
                bool is_close = (*t == '/');
                if (is_close) t++;
                while (*t == ' ') t++;
                char tname[32] = {0};
                for (int k = 0; k < 31 && *t && *t != ' ' && *t != '/'; k++, t++)
                    tname[k] = (char)tolower((unsigned char)*t);

                if (!strcmp(tname, "a")) {
                    if (!is_close && pr->link_count < BROWSER_MAX_LINKS) {
                        memset(anchor_href, 0, BROWSER_URL_LEN);
                        const char *hp = ci_find(tag_buf, tag_buf + tag_len, " href");
                        if (hp) {
                            hp += 5;
                            while (*hp == ' ') hp++;
                            if (*hp == '=') {
                                hp++;
                                while (*hp == ' ') hp++;
                                char q = (*hp == '"' || *hp == '\'') ? *hp++ : 0;
                                int hi = 0;
                                while (*hp && hi < BROWSER_URL_LEN - 1) {
                                    if (q && *hp == q) break;
                                    if (!q && *hp == ' ') break;
                                    anchor_href[hi++] = *hp++;
                                }
                                anchor_href[hi] = '\0';
                            }
                        }
                        in_anchor = (anchor_href[0] != '\0');
                        if (in_anchor) {
                            /* Ensure link starts on its own logical segment */
                            if (out_len > 0 && pr->text[out_len-1] != '\n')
                                pr->text[out_len++] = '\n';
                            pr->text[out_len++] = '\x04'; /* link marker */
                        }
                        anchor_text_start = (int)out_len;
                    } else if (is_close && in_anchor) {
                        int raw_len = (int)out_len - anchor_text_start;
                        int text_start = anchor_text_start;
                        while (text_start < (int)out_len &&
                               (unsigned char)pr->text[text_start] <= 0x20)
                            text_start++;
                        int tl2 = (int)out_len - text_start;
                        while (tl2 > 0 && (unsigned char)pr->text[text_start + tl2 - 1] <= 0x20)
                            tl2--;
                        PageLink *lk = &pr->links[pr->link_count];
                        if (tl2 > 0 && tl2 < 128) {
                            int wl = 0;
                            for (int k = 0; k < tl2; k++) {
                                char lc = pr->text[text_start + k];
                                if ((unsigned char)lc < 0x20) lc = ' ';
                                if (lc == ' ' && wl > 0 && lk->text[wl - 1] == ' ') continue;
                                lk->text[wl++] = lc;
                            }
                            lk->text[wl] = '\0';
                        } else {
                            snprintf(lk->text, 128, "%s", anchor_href);
                        }
                        snprintf(lk->href, BROWSER_URL_LEN, "%s", anchor_href);
                        /* Truncate link text in output to avoid huge link lines */
                        if (raw_len > 80) out_len = (size_t)(anchor_text_start + 80);
                        pr->link_count++;
                        in_anchor = false;
                        /* Emit newline after link so next text starts fresh */
                        pr->text[out_len++] = '\n';
                        memset(anchor_href, 0, BROWSER_URL_LEN);
                    }
                } else {
                    /* Heading open tags: emit style marker byte + newline  */
                    if (!is_close) {
                        char hmark = 0;
                        if      (!strcmp(tname,"h1")) hmark = '\x01';
                        else if (!strcmp(tname,"h2")) hmark = '\x02';
                        else if (!strcmp(tname,"h3") || !strcmp(tname,"h4")) hmark = '\x03';
                        if (hmark) {
                            if (out_len > 0 && pr->text[out_len-1] != '\n')
                                pr->text[out_len++] = '\n';
                            pr->text[out_len++] = hmark;
                        }
                    }
                    /* Heading close / block-level → newline */
                    if (!strcmp(tname,"h1")||!strcmp(tname,"h2")||
                        !strcmp(tname,"h3")||!strcmp(tname,"h4")||
                        !strcmp(tname,"h5")||!strcmp(tname,"h6")||
                        !strcmp(tname,"br")||!strcmp(tname,"p")  ||
                        !strcmp(tname,"div")||!strcmp(tname,"li")||
                        !strcmp(tname,"tr")||!strcmp(tname,"dt")||
                        !strcmp(tname,"dd")||!strcmp(tname,"article")||
                        !strcmp(tname,"section")||!strcmp(tname,"header")||
                        !strcmp(tname,"footer")||!strcmp(tname,"nav")||
                        !strcmp(tname,"main")||!strcmp(tname,"ul")||
                        !strcmp(tname,"ol")||!strcmp(tname,"table")||
                        !strcmp(tname,"blockquote")||!strcmp(tname,"pre")) {
                        if (out_len > 0 && pr->text[out_len-1] != '\n')
                            pr->text[out_len++] = '\n';
                    } else if (!strcmp(tname,"td") || !strcmp(tname,"th")) {
                        pr->text[out_len++] = ' ';   /* keep cells apart */
                    }
                }
                tag_len = 0;
            } else {
                /* Treat tabs/newlines inside a tag as plain spaces so that
                 * tag-name and attribute parsing only has to know ' '. */
                if (tag_len < 511) tag_buf[tag_len++] = ((unsigned char)c <= ' ') ? ' ' : c;
            }
        } else if (c == '<') {
            in_tag  = true;
            tag_len = 0;
        } else {
            /* Newlines in HTML source are just whitespace; real line breaks
             * come from block-level tags. */
            pr->text[out_len++] = (c == '\n' || c == '\r' || c == '\t') ? ' ' : c;
        }
        p++;
    }

    free(tag_buf);
    free(anchor_href);

    pr->text[out_len] = '\0';
    pr->text_len = decode_entities(pr->text, out_len);

    /* Collapse whitespace */
    size_t wr = 0;
    bool   last_nl = true;
    bool   last_sp = true;
    for (size_t i = 0; i < pr->text_len; i++) {
        char ch = pr->text[i];
        if (ch == '\r') continue;
        if (ch == ' ' || ch == '\t') {
            if (!last_nl && !last_sp) { pr->text[wr++] = ' '; last_sp = true; }
        } else if (ch == '\n') {
            if (!last_nl) { pr->text[wr++] = '\n'; last_nl = true; last_sp = true; }
        } else if ((unsigned char)ch < 0x20) {
            /* Style marker byte: preserve but do not reset last_nl.
             * Heading markers after newline must not eat the following newline. */
            pr->text[wr++] = ch;
        } else {
            pr->text[wr++] = ch;
            last_nl = false;
            last_sp = false;
        }
    }
    pr->text[wr] = '\0';
    pr->text_len = wr;

    /* Trim leading whitespace */
    size_t trim = 0;
    while (trim < pr->text_len && (pr->text[trim] == '\n' || pr->text[trim] == ' '))
        trim++;
    if (trim > 0) {
        memmove(pr->text, pr->text + trim, pr->text_len - trim + 1);
        pr->text_len -= trim;
    }
}

/* Non-HTML text (text/plain, json, ...): show as-is. */
static void plain_parse(const char *body, size_t len, ParseResult *pr)
{
    memset(pr, 0, sizeof(*pr));
    pr->text  = (char *)malloc(len + 1);
    pr->links = (PageLink *)calloc(BROWSER_MAX_LINKS, sizeof(PageLink));
    if (!pr->text || !pr->links) { parse_free(pr); return; }
    size_t w = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char ch = (unsigned char)body[i];
        if (ch == '\r') continue;
        if (ch == '\t') ch = ' ';
        if (ch < 0x20 && ch != '\n') ch = ' ';   /* never leak style markers */
        pr->text[w++] = (char)ch;
    }
    pr->text[w] = '\0';
    pr->text_len = w;
}

/* =========================================================================
 * Internal page load
 * ========================================================================= */

static void page_free(BrowserCtx *b)
{
    if (b->page_text) { free(b->page_text); b->page_text = NULL; }
    if (b->raw_html)  { free(b->raw_html);  b->raw_html  = NULL; }
    b->link_count      = 0;
    b->selected_link   = 0;
    b->rendered_height = 0;
    b->scroll_y        = 0;
}

static void history_push(BrowserCtx *b, const char *url)
{
    /* Navigating away from a non-tail position drops the forward entries */
    if (b->history_pos < b->history_count - 1)
        b->history_count = b->history_pos + 1;

    /* Don't stack the same URL twice in a row */
    if (b->history_count > 0 &&
        !strcmp(b->history[b->history_count - 1], url)) {
        b->history_pos = b->history_count - 1;
        return;
    }

    if (b->history_count < BROWSER_MAX_HISTORY) {
        snprintf(b->history[b->history_count], BROWSER_URL_LEN, "%s", url);
        b->history_pos = b->history_count;
        b->history_count++;
    } else {
        /* Full: drop the oldest entry */
        memmove(b->history[0], b->history[1],
                (BROWSER_MAX_HISTORY - 1) * BROWSER_URL_LEN);
        snprintf(b->history[BROWSER_MAX_HISTORY - 1], BROWSER_URL_LEN, "%s", url);
        b->history_pos = BROWSER_MAX_HISTORY - 1;
    }
}

static bool content_is_text(const char *ct)
{
    if (!ct[0]) return true;   /* unknown: assume text */
    return strstr(ct, "text/") || strstr(ct, "xml") ||
           strstr(ct, "json")  || strstr(ct, "javascript");
}

static void do_load(BrowserCtx *b, const char *url_in, int land_pos)
{
    char url[BROWSER_URL_LEN];
    snprintf(url, sizeof(url), "%s", url_in);   /* url_in may alias b fields */

    page_free(b);
    snprintf(b->current_url, BROWSER_URL_LEN, "%s", url);
    b->load_status   = BLOAD_PENDING;
    b->load_progress = 0.1f;
    b->page_title[0] = '\0';
    b->error_msg[0]  = '\0';
    b->raw_preview[0] = '\0';
    b->raw_status  = 0;
    b->raw_bytes   = 0;
    browser_debug(b, "do_load start: %.60s", url);

    /* Fetch — net_fetch handles redirects internally */
    NetResponse resp = {0};
    NetResult   rc = net_fetch(url, &resp);

    if (rc != NET_OK) {
        /* TLS failure (0xD8A0A03C) on https:// — retry with http://.
         * We do this here at browser level so the failed httpc context
         * is fully closed before we open a new one.                     */
        if (strncmp(url, "https://", 8) == 0 &&
            strstr(resp.final_url, "0xD8A0A03C") != NULL) {
            char http_url[BROWSER_URL_LEN];
            snprintf(http_url, BROWSER_URL_LEN, "http://%s", url + 8);
            browser_debug(b, "TLS fail, retrying as http://");
            net_response_free(&resp);
            rc = net_fetch(http_url, &resp);
            if (rc == NET_OK) {
                snprintf(b->current_url, BROWSER_URL_LEN, "%s", http_url);
                goto fetch_ok;
            }
        }
        snprintf(b->error_msg, sizeof(b->error_msg),
                 "Network error: %s", net_error_str(rc));
        snprintf(b->raw_preview, sizeof(b->raw_preview),
                 "%.195s", resp.final_url[0] ? resp.final_url : net_error_str(rc));
        browser_debug(b, "NET ERR: %s | %.40s", net_error_str(rc), resp.final_url);
        net_response_free(&resp);
        b->load_status = BLOAD_ERROR;
        return;
    }
    fetch_ok:;

    /* Update URL to final destination (after any redirects) */
    if (resp.final_url[0])
        snprintf(b->current_url, BROWSER_URL_LEN, "%s", resp.final_url);

    b->load_progress = 0.5f;
    /* Store raw preview for debug screen */
    b->raw_status = resp.status;
    b->raw_bytes  = resp.body_len;
    if (resp.body && resp.body_len > 0) {
        size_t plen = resp.body_len < 199 ? resp.body_len : 199;
        memcpy(b->raw_preview, resp.body, plen);
        b->raw_preview[plen] = '\0';
        /* Replace control chars with space for display */
        for (size_t _i = 0; _i < plen; _i++)
            if ((unsigned char)b->raw_preview[_i] < 32)
                b->raw_preview[_i] = ' ';
    }
    browser_debug(b, "Fetch OK status=%d bytes=%zu", resp.status, resp.body_len);

    if (resp.status >= 400) {
        snprintf(b->error_msg, sizeof(b->error_msg),
                 "HTTP %d", resp.status);
        browser_debug(b, "HTTP ERR %d", resp.status);
        net_response_free(&resp);
        b->load_status = BLOAD_ERROR;
        return;
    }

    if (!content_is_text(resp.content_type)) {
        snprintf(b->error_msg, sizeof(b->error_msg),
                 "Unsupported content type: %.100s", resp.content_type);
        browser_debug(b, "Bad type: %.50s", resp.content_type);
        net_response_free(&resp);
        b->load_status = BLOAD_ERROR;
        return;
    }

    bool is_html = !resp.content_type[0] || strstr(resp.content_type, "html") != NULL;

    /* Store a copy of raw HTML for JS script extraction */
    if (is_html && resp.body && resp.body_len > 0) {
        b->raw_html = (char *)malloc(resp.body_len + 1);
        if (b->raw_html) {
            memcpy(b->raw_html, resp.body, resp.body_len);
            b->raw_html[resp.body_len] = '\0';
        }
    }

    /* Parse — use heap for ParseResult; parsers also heap-alloc links */
    ParseResult *pr = (ParseResult *)calloc(1, sizeof(ParseResult));
    if (!pr) {
        net_response_free(&resp);
        snprintf(b->error_msg, sizeof(b->error_msg), "Out of memory");
        b->load_status = BLOAD_ERROR;
        return;
    }
    const char *body = resp.body ? resp.body : "";
    if (is_html) html_parse(body, resp.body_len, pr);
    else         plain_parse(body, resp.body_len, pr);
    int http_status = resp.status;
    net_response_free(&resp);

    if (!pr->text) {
        free(pr);
        snprintf(b->error_msg, sizeof(b->error_msg), "Out of memory");
        b->load_status = BLOAD_ERROR;
        return;
    }

    b->load_progress = 0.8f;
    browser_debug(b, "Parsed text=%zu links=%d", pr->text_len, pr->link_count);

    /* Title */
    if (pr->title[0])
        snprintf(b->page_title, BROWSER_TITLE_LEN, "%s", pr->title);
    else
        snprintf(b->page_title, BROWSER_TITLE_LEN, "%s", b->current_url);

    /* Text */
    b->page_text = pr->text;   /* ownership transfer — do NOT free pr->text */

    /* Links — resolve relative hrefs against the FINAL url; drop the
     * ones that can't be navigated to (#frag, javascript:, mailto:, ...) */
    b->link_count = 0;
    for (int i = 0; i < pr->link_count && b->link_count < BROWSER_MAX_LINKS; i++) {
        char resolved[BROWSER_URL_LEN];
        if (!url_resolve(b->current_url, pr->links[i].href, resolved, sizeof(resolved)))
            continue;
        PageLink *dst = &b->links[b->link_count++];
        snprintf(dst->href, BROWSER_URL_LEN, "%s", resolved);
        snprintf(dst->text, sizeof(dst->text), "%s", pr->links[i].text);
        dst->line = 0;
    }

    /* Free the heap-allocated links array (text ownership was transferred) */
    free(pr->links);
    free(pr);

    /* History: either land on an existing entry (back/forward/reload) or
     * push a new one. */
    if (land_pos >= 0 && land_pos < b->history_count)
        b->history_pos = land_pos;
    else
        history_push(b, b->current_url);

    b->load_progress = 1.0f;
    b->load_status   = BLOAD_DONE;
    browser_debug(b, "Done %d title='%.30s' textlen=%zu", http_status, b->page_title,
                  strlen(b->page_text));
}

/* =========================================================================
 * Public API — lifecycle
 * ========================================================================= */

void browser_debug(BrowserCtx *b, const char *fmt, ...)
{
    if (!b) return;
    int slot = b->debug_count % BROWSER_DEBUG_LINES;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b->debug_log[slot], BROWSER_DEBUG_LINE_LEN, fmt, ap);
    va_end(ap);
    b->debug_count++;
    printf("[DBG] %s\n", b->debug_log[slot]);
}

void browser_init(BrowserCtx *b)
{
    memset(b, 0, sizeof(*b));
    b->load_status = BLOAD_IDLE;
}

void browser_exit(BrowserCtx *b)
{
    page_free(b);
}

/* =========================================================================
 * Public API — navigation
 * ========================================================================= */

void browser_navigate(BrowserCtx *b, const char *url)
{
    snprintf(b->pending_url, BROWSER_URL_LEN, "%s", url);
    b->pending_pos   = -1;                 /* push a new history entry */
    b->load_status   = BLOAD_PENDING;
    b->load_progress = 0.0f;
}

void browser_cancel(BrowserCtx *b)
{
    /* The previous page (if any) is still intact: do_load() hasn't run. */
    b->load_status = b->page_text ? BLOAD_DONE : BLOAD_IDLE;
}

/*
 * browser_poll — called every frame while in STATE_LOADING.
 * The first call only draws one frame (so the user sees "Loading..."),
 * the next one performs the blocking fetch.
 */
BrowserLoadStatus browser_poll(BrowserCtx *b)
{
    if (b->load_status == BLOAD_PENDING) {
        if (b->load_progress < 0.05f) {
            b->load_progress = 0.05f;
            return BLOAD_PENDING;
        }
        do_load(b, b->pending_url, b->pending_pos);
    }
    return b->load_status;
}

static void start_history_load(BrowserCtx *b, int pos)
{
    snprintf(b->pending_url, BROWSER_URL_LEN, "%s", b->history[pos]);
    b->pending_pos   = pos;
    b->load_status   = BLOAD_PENDING;
    b->load_progress = 0.0f;
}

bool browser_back(BrowserCtx *b)
{
    if (b->history_count <= 0) return false;
    /* From an error page the "current" entry never loaded, so Back goes to
     * the last page that did (history_pos), not the one before it. */
    int target = (b->load_status == BLOAD_ERROR) ? b->history_pos
                                                 : b->history_pos - 1;
    if (target < 0 || target >= b->history_count) return false;
    start_history_load(b, target);
    return true;
}

bool browser_forward(BrowserCtx *b)
{
    int target = b->history_pos + 1;
    if (target >= b->history_count) return false;
    start_history_load(b, target);
    return true;
}

void browser_reload(BrowserCtx *b)
{
    if (!b->current_url[0]) return;
    snprintf(b->pending_url, BROWSER_URL_LEN, "%s", b->current_url);
    /* Reloading a failed page isn't a history entry yet */
    b->pending_pos   = (b->load_status == BLOAD_DONE && b->history_count > 0)
                       ? b->history_pos : -1;
    b->load_status   = BLOAD_PENDING;
    b->load_progress = 0.0f;
}

/* =========================================================================
 * Public API — scrolling
 * ========================================================================= */

void browser_scroll(BrowserCtx *b, int delta)
{
    b->scroll_y += delta;
    if (b->scroll_y < 0) b->scroll_y = 0;
}

int browser_max_scroll(BrowserCtx *b, int viewport_h)
{
    int ms = b->rendered_height - viewport_h;
    return ms > 0 ? ms : 0;
}

/* =========================================================================
 * Public API — links
 * ========================================================================= */

int browser_link_count(BrowserCtx *b)
{
    return b->link_count;
}

const char *browser_link_text(BrowserCtx *b, int idx)
{
    if (idx < 0 || idx >= b->link_count) return "";
    return b->links[idx].text;
}

const char *browser_selected_href(BrowserCtx *b)
{
    if (b->selected_link < 0 || b->selected_link >= b->link_count) return NULL;
    return b->links[b->selected_link].href;
}

/* =========================================================================
 * Public API — bookmarks
 * ========================================================================= */

void browser_add_bookmark(BrowserCtx *b, const char *title, const char *url)
{
    /* Deduplicate */
    for (int i = 0; i < b->bookmark_count; i++)
        if (!strcmp(b->bookmarks[i].url, url)) return;

    if (b->bookmark_count >= BROWSER_MAX_BOOKMARKS) return;
    Bookmark *bk = &b->bookmarks[b->bookmark_count++];
    snprintf(bk->title, BROWSER_TITLE_LEN, "%s", title && title[0] ? title : url);
    snprintf(bk->url,   BROWSER_URL_LEN,   "%s", url);
}

void browser_delete_bookmark(BrowserCtx *b, int idx)
{
    if (idx < 0 || idx >= b->bookmark_count) return;
    memmove(&b->bookmarks[idx], &b->bookmarks[idx + 1],
            (b->bookmark_count - idx - 1) * sizeof(Bookmark));
    b->bookmark_count--;
}

/* =========================================================================
 * Public API — history
 * ========================================================================= */

void browser_clear_history(BrowserCtx *b)
{
    b->history_count = 0;
    b->history_pos   = 0;
}

/* =========================================================================
 * Public API — citro2d rendering
 *
 * Styled renderer
 *
 * Marker bytes from html_parse:
 *   \x01 = <h1>   \x02 = <h2>   \x03 = <h3/h4>   \x04 = <a href>
 * ========================================================================= */
#define MARK_H1   '\x01'
#define MARK_H2   '\x02'
#define MARK_H3   '\x03'
#define MARK_LINK '\x04'

typedef struct {
    float scale;
    float line_h;
    u32   color;
    float indent;
    float pre_gap;
} LineStyle;

static int marker_pri(char m)
{
    if (m == MARK_H1)   return 4;
    if (m == MARK_H2)   return 3;
    if (m == MARK_H3)   return 2;
    if (m == MARK_LINK) return 1;
    return 0;
}

static LineStyle get_lstyle(char marker, float bs, float blh)
{
    LineStyle s;
    switch (marker) {
    case MARK_H1:
        s.scale   = bs * 2.2f;  s.line_h = blh * 2.4f;
        s.color   = C2D_Color32(0xFF,0xFF,0xFF,0xFF); s.indent = 0; s.pre_gap = blh * 0.8f; break;
    case MARK_H2:
        s.scale   = bs * 1.6f;  s.line_h = blh * 1.8f;
        s.color   = C2D_Color32(0x66,0xCC,0xFF,0xFF); s.indent = 0; s.pre_gap = blh * 0.6f; break;
    case MARK_H3:
        s.scale   = bs * 1.3f;  s.line_h = blh * 1.45f;
        s.color   = C2D_Color32(0x88,0xFF,0xBB,0xFF); s.indent = 0; s.pre_gap = blh * 0.3f; break;
    case MARK_LINK:
        s.scale   = bs * 0.95f; s.line_h = blh * 1.1f;
        s.color   = C2D_Color32(0xFF,0x99,0x33,0xFF); s.indent = 10; s.pre_gap = 0; break;
    default:
        s.scale   = bs;         s.line_h = blh;
        s.color   = C2D_Color32(0xCC,0xCC,0xCC,0xFF); s.indent = 0; s.pre_gap = 0; break;
    }
    return s;
}

/* Average glyph width of the system font at scale 1.0, measured once.
 * (A hard-coded constant made lines overflow the screen.) */
static float char_w1(C2D_Font font, C2D_TextBuf buf)
{
    static float cw = 0.0f;
    if (cw > 0.0f) return cw;
    static const char sample[] =
        "The quick brown fox jumps over the lazy dog 0123456789 etaoin shrdlu";
    C2D_Text t;
    float tw = 0, th = 0;
    C2D_TextFontParse(&t, font, buf, sample);
    C2D_TextGetDimensions(&t, 1.0f, 1.0f, &tw, &th);
    cw = (tw > 0.0f) ? tw / (float)(sizeof(sample) - 1) : 14.0f;
    return cw;
}

void browser_draw(BrowserCtx *b, C2D_Font font, C2D_TextBuf buf,
                  float x, float y, float w, float h,
                  int scroll_y, float bs, float blh)
{
    if (!b->page_text) return;

    const char *p     = b->page_text;
    float cur_y = y;
    float bot_y = y + h;
    int   pix_y = 0;
    int   max_h = 0;
    char  line_buf[128];
    float cw1 = char_w1(font, buf);

    while (*p) {
        /* Consume all leading marker bytes (0x01-0x04); keep highest priority */
        char marker = 0;
        while (*p && (unsigned char)*p <= 0x04) {
            if (marker_pri(*p) > marker_pri(marker)) marker = *p;
            p++;
        }
        if (!*p) break;

        LineStyle ls = get_lstyle(marker, bs, blh);

        /* Pre-gap before headings */
        if (ls.pre_gap > 0 && pix_y > 0) {
            if (pix_y >= scroll_y) cur_y += ls.pre_gap;
            pix_y += (int)ls.pre_gap;
        }

        /* Logical line */
        const char *nl   = strchr(p, '\n');
        size_t      span = nl ? (size_t)(nl - p) : strlen(p);

        /* Skip blank lines (render as small gap) */
        bool all_sp = true;
        for (size_t si = 0; si < span; si++)
            if (p[si] != ' ') { all_sp = false; break; }
        if (all_sp && span > 0) {
            float gap = ls.line_h * 0.4f;
            if (pix_y >= scroll_y) cur_y += gap;
            pix_y += (int)gap;
            p += span + (nl ? 1 : 0);
            if (!nl) break;
            continue;
        }

        /* Word-wrap (width calibrated from the real font, see char_w1) */
        int max_ch = (int)(((w - ls.indent) * 0.94f) / (cw1 * ls.scale));
        if (max_ch < 8)   max_ch = 8;
        if (max_ch > 120) max_ch = 120;

        size_t done = 0;
        bool first_chunk = true;
        while (done < span) {
            size_t chunk = span - done;
            if (chunk > (size_t)max_ch) {
                chunk = (size_t)max_ch;
                size_t brk = chunk;
                while (brk > 1 && p[done+brk] != ' ') brk--;
                /* No space to break at (long URL, ...): hard-wrap instead of
                 * degrading to one character per line */
                if (brk > 1) chunk = brk;
            }

            if (pix_y >= scroll_y && cur_y < bot_y) {
                int clen = (chunk < 127) ? (int)chunk : 127;
                memcpy(line_buf, p + done, clen);
                line_buf[clen] = '\0';
                const char *dp = line_buf;
                if (!first_chunk && *dp == ' ') dp++;

                if (*dp) {
                    /* Link bullet */
                    if (marker == MARK_LINK && first_chunk) {
                        C2D_Text bt;
                        C2D_TextFontParse(&bt, font, buf, ">");
                        C2D_TextOptimize(&bt);
                        C2D_DrawText(&bt, C2D_WithColor, x+1, cur_y, 0.6f,
                                     ls.scale*0.8f, ls.scale*0.8f, C2D_Color32(0xFF,0x66,0x00,0xFF));
                    }

                    C2D_Text t;
                    C2D_TextFontParse(&t, font, buf, dp);
                    C2D_TextOptimize(&t);
                    float tx = x + ls.indent;
                    C2D_DrawText(&t, C2D_WithColor, tx, cur_y, 0.6f,
                                 ls.scale, ls.scale, ls.color);

                    /* H1: thick underline */
                    if (marker == MARK_H1 && first_chunk) {
                        float tw=0,th=0;
                        C2D_TextGetDimensions(&t, ls.scale, ls.scale, &tw, &th);
                        C2D_DrawRectSolid(tx, cur_y+th+1, 0.6f, w-ls.indent, 2, C2D_Color32(0x44,0x88,0xFF,0xFF));
                    }
                    /* H2: thin accent */
                    else if (marker == MARK_H2 && first_chunk) {
                        float tw=0,th=0;
                        C2D_TextGetDimensions(&t, ls.scale, ls.scale, &tw, &th);
                        C2D_DrawRectSolid(tx, cur_y+th+1, 0.6f, tw*0.6f, 1, C2D_Color32(0x44,0x99,0xFF,0xFF));
                    }
                    /* Link underline */
                    else if (marker == MARK_LINK) {
                        float tw=0,th=0;
                        C2D_TextGetDimensions(&t, ls.scale, ls.scale, &tw, &th);
                        C2D_DrawRectSolid(tx, cur_y+th, 0.6f, tw, 1, C2D_Color32(0xFF,0x88,0x00,0xAA));
                    }
                }
            }

            if (pix_y >= scroll_y) cur_y += ls.line_h;
            pix_y += (int)ls.line_h;
            if (pix_y > max_h) max_h = pix_y;
            done += chunk;
            first_chunk = false;
        }

        p += span + (nl ? 1 : 0);
        if (!nl) break;
    }

    b->rendered_height = max_h;
    int ms = browser_max_scroll(b, (int)h);
    if (b->scroll_y > ms) b->scroll_y = ms;
}
