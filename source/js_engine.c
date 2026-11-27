/*
 * js_engine.c — QuickJS with DOM stubs, running in a dedicated thread
 *
 * JS execution happens on a worker thread with a 512 KB stack so that
 * QuickJS's deep recursion can't overflow the main thread's stack.
 * Communication uses a simple shared struct protected by a LightEvent.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <ctype.h>
#include <3ds.h>
#include "js_engine.h"
#include "browser.h"
#include "net.h"
#include "quickjs/quickjs.h"

/* ── Worker thread stack & handles ──────────────────────────────────── */
/* Limits are chosen at init: the New 3DS has twice the RAM and a faster,
 * quad-core CPU. */
static size_t g_thread_stack = 512 * 1024;
static size_t g_heap_limit   = 8  * 1024 * 1024;
static size_t g_stack_limit  = 384 * 1024;
static size_t g_max_script   = 16 * 1024;     /* skip bigger scripts */
#define JS_THREAD_STACK   g_thread_stack
#define JS_HEAP_LIMIT     g_heap_limit
#define JS_STACK_LIMIT    g_stack_limit
#define JS_MAX_SCRIPT_LEN g_max_script
#define JS_MAX_SCRIPTS    16
#define JS_RUN_BUDGET_MS  3000           /* abort runaway scripts after this */

static Thread      g_thread;
static bool        g_thread_created = false;
static LightEvent  g_req_event;   /* main  → worker: "work to do"   */
static LightEvent  g_done_event;  /* worker → main:  "work done"    */
static volatile bool g_thread_running = false;
static volatile bool g_exit_requested = false;

/* ── Shared work descriptor ──────────────────────────────────────────── */
typedef enum { JOB_NONE, JOB_RUN_SCRIPTS, JOB_EVAL } JobType;

static struct {
    volatile JobType type;      /* JOB_NONE again once the worker is done */
    BrowserCtx *browser;
    char        input[512];     /* for JOB_EVAL */
    char        output[2048];
} g_job;

/* ── QuickJS state (lives on worker thread) ──────────────────────────── */
static JSRuntime  *g_rt  = NULL;
static JSContext  *g_ctx = NULL;
static BrowserCtx *g_browser = NULL;
static volatile u64 g_deadline_ms = 0;   /* 0 = no limit */

/* document.write() buffer */
static char   g_doc_buf[8192];
static size_t g_doc_len = 0;

/* console output buffer */
static char   g_log_buf[2048];
static int    g_log_len = 0;

static void log_append(const char *pfx, const char *msg)
{
    char line[256];
    snprintf(line, sizeof(line), "%s%s", pfx ? pfx : "", msg ? msg : "");
    int ll = strlen(line);
    if (g_log_len + ll + 2 < (int)sizeof(g_log_buf)) {
        memcpy(g_log_buf + g_log_len, line, ll);
        g_log_len += ll;
        g_log_buf[g_log_len++] = '\n';
        g_log_buf[g_log_len]   = '\0';
    }
    printf("[JS] %s\n", line);
}

/* =========================================================================
 * JS Bindings
 * ========================================================================= */

static JSValue js_log_impl(JSContext *ctx, JSValueConst tv,
                           int argc, JSValueConst *argv, const char *pfx)
{
    char line[256] = {0}; int pos = 0;
    for (int i = 0; i < argc; i++) {
        const char *s = JS_ToCString(ctx, argv[i]);
        if (s) {
            if (i && pos < 254) line[pos++] = ' ';
            int sl = strlen(s); if (pos+sl > 254) sl = 254-pos;
            memcpy(line+pos, s, sl); pos += sl;
            JS_FreeCString(ctx, s);
        }
    }
    line[pos] = '\0';
    log_append(pfx, line);
    return JS_UNDEFINED;
}
static JSValue js_console_log(JSContext *c,JSValueConst t,int a,JSValueConst *v)
{ return js_log_impl(c,t,a,v,""); }
static JSValue js_console_err(JSContext *c,JSValueConst t,int a,JSValueConst *v)
{ return js_log_impl(c,t,a,v,"[ERR] "); }
static JSValue js_console_warn(JSContext *c,JSValueConst t,int a,JSValueConst *v)
{ return js_log_impl(c,t,a,v,"[WARN] "); }

static JSValue js_fetch(JSContext *ctx, JSValueConst tv, int argc, JSValueConst *argv)
{
    if (argc < 1) return JS_ThrowTypeError(ctx, "fetch: need URL");
    const char *url = JS_ToCString(ctx, argv[0]);
    if (!url) return JS_EXCEPTION;
    NetResponse resp = {0};
    NetResult rc = net_fetch(url, &resp);
    JS_FreeCString(ctx, url);
    if (rc != NET_OK) { net_response_free(&resp); return JS_ThrowTypeError(ctx, "fetch failed"); }
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "status", JS_NewInt32(ctx, resp.status));
    JS_SetPropertyStr(ctx, obj, "ok", JS_NewBool(ctx, resp.status < 300));
    JS_SetPropertyStr(ctx, obj, "body",
        resp.body ? JS_NewStringLen(ctx, resp.body, resp.body_len)
                  : JS_NewString(ctx, ""));
    net_response_free(&resp);
    return obj;
}

static JSValue js_doc_write(JSContext *ctx, JSValueConst tv, int argc, JSValueConst *argv)
{
    for (int i = 0; i < argc; i++) {
        const char *s = JS_ToCString(ctx, argv[i]);
        if (s) {
            size_t sl = strlen(s);
            if (g_doc_len + sl < sizeof(g_doc_buf) - 1) {
                memcpy(g_doc_buf + g_doc_len, s, sl);
                g_doc_len += sl;
                g_doc_buf[g_doc_len] = '\0';
            }
            JS_FreeCString(ctx, s);
        }
    }
    return JS_UNDEFINED;
}
static JSValue js_noop(JSContext *ctx, JSValueConst tv, int argc, JSValueConst *argv)
{ return JS_UNDEFINED; }
static JSValue js_noop_null(JSContext *ctx, JSValueConst tv, int argc, JSValueConst *argv)
{ return JS_NULL; }
static JSValue js_noop_false(JSContext *ctx, JSValueConst tv, int argc, JSValueConst *argv)
{ return JS_FALSE; }
static JSValue js_empty_array(JSContext *ctx, JSValueConst tv, int argc, JSValueConst *argv)
{ return JS_NewArray(ctx); }
static JSValue js_perf_now(JSContext *ctx, JSValueConst tv, int argc, JSValueConst *argv)
{ return JS_NewFloat64(ctx, (double)osGetTime()); }
static JSValue js_navigate(JSContext *ctx, JSValueConst tv, int argc, JSValueConst *argv)
{
    if (g_browser && argc > 0) {
        const char *url = JS_ToCString(ctx, argv[0]);
        if (url) { browser_navigate(g_browser, url); JS_FreeCString(ctx, url); }
    }
    return JS_UNDEFINED;
}

/* Minimal element stub — enough to survive feature-detection scripts */
static JSValue make_element(JSContext *ctx)
{
    JSValue el = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, el, "innerHTML",        JS_NewString(ctx, ""));
    JS_SetPropertyStr(ctx, el, "textContent",      JS_NewString(ctx, ""));
    JS_SetPropertyStr(ctx, el, "className",        JS_NewString(ctx, ""));
    JS_SetPropertyStr(ctx, el, "id",               JS_NewString(ctx, ""));
    JS_SetPropertyStr(ctx, el, "style",            JS_NewObject(ctx));
    JS_SetPropertyStr(ctx, el, "classList",        JS_NewObject(ctx));
    JS_SetPropertyStr(ctx, el, "children",         JS_NewArray(ctx));
    JS_SetPropertyStr(ctx, el, "setAttribute",     JS_NewCFunction(ctx, js_noop, "setAttribute", 2));
    JS_SetPropertyStr(ctx, el, "getAttribute",     JS_NewCFunction(ctx, js_noop_null, "getAttribute", 1));
    JS_SetPropertyStr(ctx, el, "addEventListener", JS_NewCFunction(ctx, js_noop, "addEventListener", 2));
    JS_SetPropertyStr(ctx, el, "removeEventListener", JS_NewCFunction(ctx, js_noop, "removeEventListener", 2));
    JS_SetPropertyStr(ctx, el, "appendChild",      JS_NewCFunction(ctx, js_noop_null, "appendChild", 1));
    JS_SetPropertyStr(ctx, el, "removeChild",      JS_NewCFunction(ctx, js_noop_null, "removeChild", 1));
    JS_SetPropertyStr(ctx, el, "querySelector",    JS_NewCFunction(ctx, js_noop_null, "querySelector", 1));
    JS_SetPropertyStr(ctx, el, "querySelectorAll", JS_NewCFunction(ctx, js_empty_array, "querySelectorAll", 1));
    JS_SetPropertyStr(ctx, el, "getBoundingClientRect",
        JS_NewCFunction(ctx, js_noop_null, "getBoundingClientRect", 0));
    return el;
}
static JSValue js_get_element(JSContext *ctx, JSValueConst tv, int argc, JSValueConst *argv)
{ return make_element(ctx); }

/* Split an absolute URL into the pieces window.location exposes. */
static void split_url(const char *url, char *proto, size_t ps,
                      char *host, size_t hs, char *hostname, size_t hns,
                      char *path, size_t pas, char *search, size_t ss)
{
    snprintf(proto, ps, "http:");
    host[0] = hostname[0] = search[0] = '\0';
    snprintf(path, pas, "/");

    const char *sep = strstr(url, "://");
    if (!sep) return;
    size_t pl = (size_t)(sep - url);
    if (pl + 2 > ps) return;
    memcpy(proto, url, pl);
    proto[pl] = ':'; proto[pl + 1] = '\0';

    const char *h = sep + 3;
    const char *he = h + strcspn(h, "/?#");
    size_t hl = (size_t)(he - h);
    if (hl >= hs) hl = hs - 1;
    memcpy(host, h, hl); host[hl] = '\0';
    snprintf(hostname, hns, "%s", host);
    char *colon = strrchr(hostname, ':');
    if (colon) *colon = '\0';

    const char *pp = he;
    if (*pp == '/') {
        size_t n = strcspn(pp, "?#");
        if (n >= pas) n = pas - 1;
        memcpy(path, pp, n); path[n] = '\0';
        pp += n;
    }
    if (*pp == '?') {
        size_t n = strcspn(pp, "#");
        if (n >= ss) n = ss - 1;
        memcpy(search, pp, n); search[n] = '\0';
    }
}

static void register_globals(JSContext *ctx)
{
    JSValue g = JS_GetGlobalObject(ctx);

    /* console */
    JSValue con = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, con, "log",   JS_NewCFunction(ctx, js_console_log,  "log",   1));
    JS_SetPropertyStr(ctx, con, "error", JS_NewCFunction(ctx, js_console_err,  "error", 1));
    JS_SetPropertyStr(ctx, con, "warn",  JS_NewCFunction(ctx, js_console_warn, "warn",  1));
    JS_SetPropertyStr(ctx, con, "info",  JS_NewCFunction(ctx, js_console_log,  "info",  1));
    JS_SetPropertyStr(ctx, con, "debug", JS_NewCFunction(ctx, js_console_log,  "debug", 1));
    JS_SetPropertyStr(ctx, g, "console", con);

    /* timers — no-ops */
    JS_SetPropertyStr(ctx, g, "setTimeout",           JS_NewCFunction(ctx, js_noop_null, "setTimeout",           2));
    JS_SetPropertyStr(ctx, g, "setInterval",          JS_NewCFunction(ctx, js_noop_null, "setInterval",          2));
    JS_SetPropertyStr(ctx, g, "clearTimeout",         JS_NewCFunction(ctx, js_noop,      "clearTimeout",         1));
    JS_SetPropertyStr(ctx, g, "clearInterval",        JS_NewCFunction(ctx, js_noop,      "clearInterval",        1));
    JS_SetPropertyStr(ctx, g, "requestAnimationFrame",JS_NewCFunction(ctx, js_noop_null, "requestAnimationFrame",1));
    JS_SetPropertyStr(ctx, g, "cancelAnimationFrame", JS_NewCFunction(ctx, js_noop,      "cancelAnimationFrame", 1));
    JS_SetPropertyStr(ctx, g, "queueMicrotask",       JS_NewCFunction(ctx, js_noop,      "queueMicrotask",       1));

    /* fetch */
    JS_SetPropertyStr(ctx, g, "__fetchSync", JS_NewCFunction(ctx, js_fetch, "__fetchSync", 1));

    /* navigator */
    JSValue nav = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, nav, "userAgent",      JS_NewString(ctx, "Mozilla/5.0 (Nintendo 3DS) FoxSearch/0.1"));
    JS_SetPropertyStr(ctx, nav, "language",       JS_NewString(ctx, "en-US"));
    JS_SetPropertyStr(ctx, nav, "cookieEnabled",  JS_NewBool(ctx, 0));
    JS_SetPropertyStr(ctx, nav, "onLine",         JS_NewBool(ctx, 1));
    JS_SetPropertyStr(ctx, nav, "platform",       JS_NewString(ctx, "Nintendo 3DS"));
    JS_SetPropertyStr(ctx, nav, "maxTouchPoints", JS_NewInt32(ctx, 1));
    JS_SetPropertyStr(ctx, nav, "hardwareConcurrency", JS_NewInt32(ctx, 1));
    JS_SetPropertyStr(ctx, nav, "geolocation",    JS_NULL);
    JS_SetPropertyStr(ctx, nav, "serviceWorker",  JS_UNDEFINED);
    JS_SetPropertyStr(ctx, g, "navigator", nav);

    /* location */
    JSValue loc = JS_NewObject(ctx);
    const char *cur_url = (g_browser && g_browser->current_url[0])
                          ? g_browser->current_url : "http://localhost/";
    char u_proto[16], u_host[256], u_hostname[256], u_path[BROWSER_URL_LEN],
         u_search[BROWSER_URL_LEN], u_origin[300];
    split_url(cur_url, u_proto, sizeof(u_proto), u_host, sizeof(u_host),
              u_hostname, sizeof(u_hostname), u_path, sizeof(u_path),
              u_search, sizeof(u_search));
    snprintf(u_origin, sizeof(u_origin), "%s//%s", u_proto, u_host);
    JS_SetPropertyStr(ctx, loc, "href",     JS_NewString(ctx, cur_url));
    JS_SetPropertyStr(ctx, loc, "origin",   JS_NewString(ctx, u_origin));
    JS_SetPropertyStr(ctx, loc, "host",     JS_NewString(ctx, u_host));
    JS_SetPropertyStr(ctx, loc, "hostname", JS_NewString(ctx, u_hostname));
    JS_SetPropertyStr(ctx, loc, "pathname", JS_NewString(ctx, u_path));
    JS_SetPropertyStr(ctx, loc, "protocol", JS_NewString(ctx, u_proto));
    JS_SetPropertyStr(ctx, loc, "search",   JS_NewString(ctx, u_search));
    JS_SetPropertyStr(ctx, loc, "hash",     JS_NewString(ctx, ""));
    JS_SetPropertyStr(ctx, loc, "assign",   JS_NewCFunction(ctx, js_navigate, "assign",  1));
    JS_SetPropertyStr(ctx, loc, "replace",  JS_NewCFunction(ctx, js_navigate, "replace", 1));
    JS_SetPropertyStr(ctx, g, "location", loc);

    /* history stub */
    JSValue hist = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, hist, "pushState",    JS_NewCFunction(ctx, js_noop, "pushState",    3));
    JS_SetPropertyStr(ctx, hist, "replaceState", JS_NewCFunction(ctx, js_noop, "replaceState", 3));
    JS_SetPropertyStr(ctx, hist, "back",         JS_NewCFunction(ctx, js_noop, "back",         0));
    JS_SetPropertyStr(ctx, hist, "length",       JS_NewInt32(ctx, 1));
    JS_SetPropertyStr(ctx, g, "history", hist);

    /* screen */
    JSValue scr = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, scr, "width",       JS_NewInt32(ctx, 400));
    JS_SetPropertyStr(ctx, scr, "height",      JS_NewInt32(ctx, 240));
    JS_SetPropertyStr(ctx, scr, "colorDepth",  JS_NewInt32(ctx, 16));
    JS_SetPropertyStr(ctx, g, "screen", scr);

    /* window */
    JS_SetPropertyStr(ctx, g, "window",         JS_DupValue(ctx, g));
    JS_SetPropertyStr(ctx, g, "self",           JS_DupValue(ctx, g));
    JS_SetPropertyStr(ctx, g, "top",            JS_DupValue(ctx, g));
    JS_SetPropertyStr(ctx, g, "frames",         JS_DupValue(ctx, g));
    JS_SetPropertyStr(ctx, g, "innerWidth",     JS_NewInt32(ctx, 400));
    JS_SetPropertyStr(ctx, g, "innerHeight",    JS_NewInt32(ctx, 240));
    JS_SetPropertyStr(ctx, g, "devicePixelRatio", JS_NewFloat64(ctx, 1.0));
    JS_SetPropertyStr(ctx, g, "scrollX",        JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, g, "scrollY",        JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, g, "addEventListener",    JS_NewCFunction(ctx, js_noop, "addEventListener", 2));
    JS_SetPropertyStr(ctx, g, "removeEventListener", JS_NewCFunction(ctx, js_noop, "removeEventListener", 2));
    JS_SetPropertyStr(ctx, g, "dispatchEvent",       JS_NewCFunction(ctx, js_noop, "dispatchEvent", 1));
    JS_SetPropertyStr(ctx, g, "getComputedStyle",    JS_NewCFunction(ctx, js_get_element, "getComputedStyle", 1));
    JS_SetPropertyStr(ctx, g, "matchMedia",          JS_NewCFunction(ctx, js_get_element, "matchMedia", 1));
    JS_SetPropertyStr(ctx, g, "scrollTo",            JS_NewCFunction(ctx, js_noop, "scrollTo", 2));
    JS_SetPropertyStr(ctx, g, "scrollBy",            JS_NewCFunction(ctx, js_noop, "scrollBy", 2));
    JS_SetPropertyStr(ctx, g, "alert",               JS_NewCFunction(ctx, js_console_log, "alert", 1));
    JS_SetPropertyStr(ctx, g, "confirm",             JS_NewCFunction(ctx, js_noop_false, "confirm", 1));
    JS_SetPropertyStr(ctx, g, "prompt",              JS_NewCFunction(ctx, js_noop_null, "prompt", 1));
    JS_SetPropertyStr(ctx, g, "localStorage",        JS_NULL);
    JS_SetPropertyStr(ctx, g, "sessionStorage",      JS_NULL);
    JS_SetPropertyStr(ctx, g, "crypto",              JS_NewObject(ctx));
    JSValue perf = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, perf, "now", JS_NewCFunction(ctx, js_perf_now, "now", 0));
    JS_SetPropertyStr(ctx, g, "performance",         perf);

    /* document */
    JSValue doc = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, doc, "readyState",   JS_NewString(ctx, "complete"));
    JS_SetPropertyStr(ctx, doc, "title",        JS_NewString(ctx, g_browser ? g_browser->page_title : ""));
    JS_SetPropertyStr(ctx, doc, "URL",          JS_NewString(ctx, cur_url));
    JS_SetPropertyStr(ctx, doc, "domain",       JS_NewString(ctx, u_hostname));
    JS_SetPropertyStr(ctx, doc, "cookie",       JS_NewString(ctx, ""));
    JS_SetPropertyStr(ctx, doc, "referrer",     JS_NewString(ctx, ""));
    JS_SetPropertyStr(ctx, doc, "charset",      JS_NewString(ctx, "UTF-8"));
    JS_SetPropertyStr(ctx, doc, "write",        JS_NewCFunction(ctx, js_doc_write, "write",   1));
    JS_SetPropertyStr(ctx, doc, "writeln",      JS_NewCFunction(ctx, js_doc_write, "writeln", 1));
    JS_SetPropertyStr(ctx, doc, "getElementById",
        JS_NewCFunction(ctx, js_get_element,   "getElementById",    1));
    JS_SetPropertyStr(ctx, doc, "querySelector",
        JS_NewCFunction(ctx, js_get_element,   "querySelector",     1));
    JS_SetPropertyStr(ctx, doc, "querySelectorAll",
        JS_NewCFunction(ctx, js_empty_array,    "querySelectorAll",  1));
    JS_SetPropertyStr(ctx, doc, "createElement",
        JS_NewCFunction(ctx, js_get_element,   "createElement",     1));
    JS_SetPropertyStr(ctx, doc, "createTextNode",
        JS_NewCFunction(ctx, js_get_element,   "createTextNode",    1));
    JS_SetPropertyStr(ctx, doc, "createDocumentFragment",
        JS_NewCFunction(ctx, js_get_element,   "createDocumentFragment", 0));
    JS_SetPropertyStr(ctx, doc, "addEventListener",
        JS_NewCFunction(ctx, js_noop,          "addEventListener",  2));
    JS_SetPropertyStr(ctx, doc, "removeEventListener",
        JS_NewCFunction(ctx, js_noop,          "removeEventListener", 2));
    JS_SetPropertyStr(ctx, doc, "dispatchEvent",
        JS_NewCFunction(ctx, js_noop,          "dispatchEvent",     1));
    JS_SetPropertyStr(ctx, doc, "body",            make_element(ctx));
    JS_SetPropertyStr(ctx, doc, "head",            make_element(ctx));
    JS_SetPropertyStr(ctx, doc, "documentElement", make_element(ctx));
    JS_SetPropertyStr(ctx, g, "document", doc);

    /* browser (custom API) */
    JSValue bobj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, bobj, "navigate",  JS_NewCFunction(ctx, js_navigate, "navigate", 1));
    JS_SetPropertyStr(ctx, g, "browser", bobj);

    JS_FreeValue(ctx, g);
}

/* =========================================================================
 * Worker thread
 * ========================================================================= */

/* Pure-JS glue: fetch() must return a Promise (page code uses .then/await). */
static const char JS_PRELUDE[] =
"(function(g){"
"var raw=g.__fetchSync;delete g.__fetchSync;"
"g.fetch=function(u){try{var r=raw(String(u));"
"return Promise.resolve({status:r.status,ok:r.ok,url:String(u),"
"text:function(){return Promise.resolve(r.body);},"
"json:function(){try{return Promise.resolve(JSON.parse(r.body));}"
"catch(e){return Promise.reject(e);}}});}"
"catch(e){return Promise.reject(e);}};"
"})(globalThis);";

/* Lets the engine abort scripts that run too long (while(true){} etc.) */
static int js_interrupt(JSRuntime *rt, void *opaque)
{
    return g_deadline_ms != 0 && osGetTime() > g_deadline_ms;
}

static void arm_deadline(void)  { g_deadline_ms = osGetTime() + JS_RUN_BUDGET_MS; }
static void clear_deadline(void){ g_deadline_ms = 0; }

/* Run promise callbacks queued by the last evaluation. */
static void drain_jobs(void)
{
    JSContext *c1;
    for (int n = 0; n < 10000; n++) {
        int r = JS_ExecutePendingJob(g_rt, &c1);
        if (r > 0) continue;
        if (r < 0 && c1) JS_FreeValue(c1, JS_GetException(c1));
        break;
    }
}

/* A fresh global environment: scripts of one page must not see (or clash
 * with, e.g. `let x` redeclaration) the globals of the previous page. */
static bool make_context(void)
{
    if (g_ctx) { JS_FreeContext(g_ctx); g_ctx = NULL; }
    g_ctx = JS_NewContext(g_rt);
    if (!g_ctx) return false;
    register_globals(g_ctx);
    JSValue v = JS_Eval(g_ctx, JS_PRELUDE, sizeof(JS_PRELUDE) - 1,
                        "<prelude>", JS_EVAL_TYPE_GLOBAL);
    JS_FreeValue(g_ctx, v);
    return true;
}

/* Case-insensitive strstr for NUL-terminated text. */
static const char *ci_strstr(const char *h, const char *n)
{
    size_t nl = strlen(n);
    for (; *h; h++) {
        size_t i = 0;
        while (i < nl && h[i] && tolower((unsigned char)h[i]) == (unsigned char)n[i]) i++;
        if (i == nl) return h;
    }
    return NULL;
}

static void eval_and_report(const char *src, size_t len, const char *name,
                            BrowserCtx *b, int idx)
{
    JSValue val = JS_Eval(g_ctx, src, len, name, JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(val)) {
        JSValue exc = JS_GetException(g_ctx);
        const char *msg = JS_ToCString(g_ctx, exc);
        browser_debug(b, "JS[%d] %.50s", idx, msg ? msg : "?");
        if (msg) JS_FreeCString(g_ctx, msg);
        JS_FreeValue(g_ctx, exc);
    }
    JS_FreeValue(g_ctx, val);
    drain_jobs();
}

static void run_page_scripts(BrowserCtx *b)
{
    g_browser = b;
    g_doc_len = 0;
    g_doc_buf[0] = '\0';
    if (!make_context()) { browser_debug(b, "JS ctx alloc failed"); return; }
    if (!b->raw_html) return;

    arm_deadline();
    const char *p = b->raw_html;
    int scripts_run = 0;

    while ((p = ci_strstr(p, "<script")) != NULL && scripts_run < JS_MAX_SCRIPTS) {
        const char *tag_end = strchr(p, '>');
        if (!tag_end) break;

        /* Look at the opening tag: skip external and non-JS scripts */
        char tag[256];
        size_t tl = (size_t)(tag_end - p);
        if (tl >= sizeof(tag)) tl = sizeof(tag) - 1;
        for (size_t k = 0; k < tl; k++) {
            unsigned char ch = (unsigned char)p[k];
            tag[k] = ch <= ' ' ? ' ' : (char)tolower(ch);
        }
        tag[tl] = '\0';
        bool has_src = strstr(tag, " src") != NULL;
        const char *ty = strstr(tag, " type");
        bool is_js = !ty || strstr(ty, "javascript") != NULL;

        p = tag_end + 1;
        const char *close = ci_strstr(p, "</script");
        if (!close) break;
        size_t slen = (size_t)(close - p);
        const char *next = strchr(close, '>');
        next = next ? next + 1 : close + 8;

        if (has_src || !is_js || slen == 0 || slen > JS_MAX_SCRIPT_LEN) { p = next; continue; }

        char *script = (char *)malloc(slen + 1);
        if (!script) { p = next; continue; }
        memcpy(script, p, slen);
        script[slen] = '\0';

        char sname[32];
        snprintf(sname, sizeof(sname), "<script[%d]>", scripts_run);
        eval_and_report(script, slen, sname, b, scripts_run);
        free(script);
        scripts_run++;
        p = next;
    }
    clear_deadline();

    browser_debug(b, "Ran %d scripts doc.write=%zu", scripts_run, g_doc_len);

    /* Append document.write() output to page_text */
    if (g_doc_len > 0 && b->page_text) {
        size_t orig = strlen(b->page_text);
        char *nt = (char *)realloc(b->page_text, orig + g_doc_len + 3);
        if (nt) {
            b->page_text = nt;
            nt[orig++] = '\n';
            bool in_t = false;
            for (size_t i = 0; i < g_doc_len; i++) {
                char ch = g_doc_buf[i];
                if (ch == '<') { in_t = true; continue; }
                if (ch == '>') { in_t = false; nt[orig++] = ' '; continue; }
                if (!in_t && (unsigned char)ch >= 0x20) nt[orig++] = ch;
                else if (!in_t && ch == '\n') nt[orig++] = '\n';
            }
            nt[orig] = '\0';
        }
    }
}

static void js_worker(void *arg)
{
    (void)arg;

    g_rt = JS_NewRuntime();
    if (!g_rt) { g_thread_running = false; return; }
    JS_SetMemoryLimit(g_rt, JS_HEAP_LIMIT);
    JS_SetMaxStackSize(g_rt, JS_STACK_LIMIT);
    JS_SetInterruptHandler(g_rt, js_interrupt, NULL);

    if (!make_context()) {
        JS_FreeRuntime(g_rt); g_rt = NULL;
        g_thread_running = false;
        return;
    }

    printf("[js] worker ready\n");

    while (!g_exit_requested) {
        LightEvent_Wait(&g_req_event);
        if (g_exit_requested) break;

        if (g_job.type == JOB_RUN_SCRIPTS) {
            run_page_scripts(g_job.browser);
            g_job.output[0] = '\0';

        } else if (g_job.type == JOB_EVAL) {
            /* ── REPL eval ─────────────────────────────────────────────── */
            g_log_len = 0; g_log_buf[0] = '\0';
            arm_deadline();
            JSValue val = JS_Eval(g_ctx, g_job.input, strlen(g_job.input),
                                  "<console>", JS_EVAL_TYPE_GLOBAL);
            if (JS_IsException(val)) {
                JSValue exc = JS_GetException(g_ctx);
                const char *msg = JS_ToCString(g_ctx, exc);
                log_append("[exception] ", msg ? msg : "?");
                if (msg) JS_FreeCString(g_ctx, msg);
                JS_FreeValue(g_ctx, exc);
            } else if (!JS_IsUndefined(val)) {
                const char *res = JS_ToCString(g_ctx, val);
                if (res) { log_append("= ", res); JS_FreeCString(g_ctx, res); }
            }
            JS_FreeValue(g_ctx, val);
            drain_jobs();
            clear_deadline();
            snprintf(g_job.output, sizeof(g_job.output), "%s",
                     g_log_len > 0 ? g_log_buf : "(no output)\n");
            g_log_len = 0; g_log_buf[0] = '\0';
        }

        g_job.type = JOB_NONE;          /* tell the main thread we're done */
        LightEvent_Signal(&g_done_event);
    }

    if (g_ctx) { JS_FreeContext(g_ctx); g_ctx = NULL; }
    JS_FreeRuntime(g_rt);  g_rt  = NULL;
    g_thread_running = false;
}

/* =========================================================================
 * Public API
 * ========================================================================= */

void js_init(bool new3ds)
{
    int cpu = -1;
    if (new3ds) {
        g_thread_stack = 1024 * 1024;
        g_heap_limit   = 32 * 1024 * 1024;
        g_stack_limit  = 896 * 1024;
        g_max_script   = 64 * 1024;
        cpu = 2;            /* extra core, keeps the UI thread free */
    }
    LightEvent_Init(&g_req_event,  RESET_ONESHOT);
    LightEvent_Init(&g_done_event, RESET_ONESHOT);
    g_job.type = JOB_NONE;
    g_thread_running = true;
    g_exit_requested = false;

    /* libctru signature: Thread threadCreate(entrypoint, arg, stack, prio, cpu, detached) */
    g_thread = threadCreate(js_worker, NULL, JS_THREAD_STACK, 0x30, cpu, false);
    if (g_thread == NULL) {
        printf("[js] threadCreate failed\n");
        g_thread_running = false;
        return;
    }
    g_thread_created = true;

    /* Wait (bounded) for the worker to bring QuickJS up */
    for (int i = 0; i < 50 && g_thread_running && !g_ctx; i++)
        svcSleepThread(10000000LL); /* 10 ms */
    printf("[js] thread started\n");
}

void js_exit(void)
{
    if (!g_thread_created) return;
    g_exit_requested = true;
    clear_deadline();
    LightEvent_Signal(&g_req_event);
    threadJoin(g_thread, U64_MAX);
    threadFree(g_thread);
    g_thread_created = false;
    g_thread_running = false;
}

bool js_is_ready(void) { return g_thread_running && g_ctx != NULL; }

/* Hand a job to the worker and wait (bounded) for it to finish.
 * Returns false if the worker is busy or didn't finish in time. */
static bool run_job(JobType type)
{
    if (g_job.type != JOB_NONE) return false;     /* still busy with an old job */
    LightEvent_Clear(&g_done_event);
    g_job.type = type;
    LightEvent_Signal(&g_req_event);
    LightEvent_WaitTimeout(&g_done_event, 5000000000LL);
    return g_job.type == JOB_NONE;
}

void js_run_page_scripts(BrowserCtx *b)
{
    if (!g_thread_running || !b || !b->raw_html) return;
    if (g_job.type != JOB_NONE) return;
    g_job.browser = b;
    run_job(JOB_RUN_SCRIPTS);
}

void js_eval_in_page(BrowserCtx *b, const char *input,
                     char *out_buf, int out_sz)
{
    if (!out_buf || out_sz <= 0) return;
    if (!g_thread_running) {
        snprintf(out_buf, out_sz, "JS engine not ready.\n");
        return;
    }
    if (g_job.type != JOB_NONE) {
        snprintf(out_buf, out_sz, "JS engine busy.\n");
        return;
    }

    g_browser = b;
    snprintf(g_job.input, sizeof(g_job.input), "%s", input);
    g_job.output[0] = '\0';

    if (!run_job(JOB_EVAL)) {
        snprintf(out_buf, out_sz, "Timed out.\n");
        return;
    }
    snprintf(out_buf, out_sz, "%s", g_job.output[0] ? g_job.output : "(no output)\n");
}
