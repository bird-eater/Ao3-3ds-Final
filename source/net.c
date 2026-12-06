#include "ao3.h"
#include <curl/curl.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#define MAX_BODY (24u * 1024 * 1024)
#define CACHE_CLEAR_THRESHOLD (2u * 1024 * 1024)  /* free the page cache once a body buffer grows past this */
#define SOC_SIZE 0x100000
#define MIN_GAP_MS 2000ULL      /* minimum spacing between live AO3 requests (stays under the burst limiter) */
#define RETRY_WAIT_S 15         /* minimum wait after an HTTP 429 (Retry-After is clamped to [RETRY_WAIT_S, RETRY_MAX_S]) */
#define RETRY_MAX_S 90
#define MAX_429_RETRIES 2

static u32 *soc_buf;
static CURL *g_curl;            /* persistent handle: keeps the TLS connection alive */
static u64 last_ms;             /* osGetTime() when the previous request finished */

/* live download progress hook (set by main.c via net_set_progress; identical typedef redeclaration is harmless if ao3.h has it) */
typedef void (*NetProgressFn)(long dlnow, long dltotal);
static NetProgressFn g_prog_fn;
void net_set_progress(NetProgressFn fn) { g_prog_fn = fn; }

/* human-readable status for the UI (e.g. the 429 countdown); empty when there is nothing to show */
static char g_net_status[96] = "";
const char *net_get_status(void) { return g_net_status; }

typedef struct { char *p; size_t n; size_t cap; } Body;

/* ---------- in-memory GET response cache: 12-slot ring, 256 KB max per entry, 10-minute TTL ---------- */
#define CACHE_N 12
#define CACHE_MAX (256u * 1024)          /* bodies larger than this are never cached */
#define CACHE_TTL_MS 600000ULL           /* 10 minutes */
typedef struct { char key[460]; char *data; size_t len; u64 stored_ms; } CEnt;
static CEnt cache[CACHE_N];
static int cache_head;                   /* next ring slot to overwrite */

static void key_of(const char *url, char *k, size_t c) { snprintf(k, c, "%d|%s", g_mature ? 1 : 0, url); }

static void cache_free_slot(int i) {
    free(cache[i].data);
    cache[i].data = NULL;
    cache[i].len = 0;
    cache[i].stored_ms = 0;
    cache[i].key[0] = 0;
}

/* Returns a heap copy of a fresh cached body (caller frees), or NULL on miss / expired entry. */
static char *cache_get(const char *key) {
    u64 now = osGetTime();
    for (int i = 0; i < CACHE_N; i++) {
        if (!cache[i].data || strcmp(cache[i].key, key)) continue;
        if (now < cache[i].stored_ms || now - cache[i].stored_ms > CACHE_TTL_MS) {   /* stale: evict, go live */
            cache_free_slot(i);
            return NULL;
        }
        char *o = malloc(cache[i].len + 1);
        if (!o) return NULL;
        memcpy(o, cache[i].data, cache[i].len + 1);
        return o;
    }
    return NULL;
}

static void cache_put(const char *key, const char *d, size_t n) {
    if (n > CACHE_MAX) return;
    char *c = malloc(n + 1);
    if (!c) return;
    memcpy(c, d, n);
    c[n] = 0;

    int v = -1;
    for (int i = 0; i < CACHE_N; i++)                  /* same URL already cached: refresh it in place */
        if (cache[i].data && !strcmp(cache[i].key, key)) { v = i; break; }
    if (v < 0) { v = cache_head; cache_head = (cache_head + 1) % CACHE_N; }   /* ring: overwrite the oldest slot */

    free(cache[v].data);
    snprintf(cache[v].key, sizeof cache[v].key, "%s", key);
    cache[v].data = c;
    cache[v].len = n;
    cache[v].stored_ms = osGetTime();
}

/* Frees every cached page (explicit refresh, or to give the heap the most contiguous memory possible). */
void net_cache_clear(void) {
    for (int i = 0; i < CACHE_N; i++) cache_free_slot(i);
    cache_head = 0;
}

/* ---------- helpers ---------- */
static size_t on_data(char *d, size_t sz, size_t cnt, void *u) {
    Body *b = u;
    size_t k = sz * cnt;
    if (b->n + k > MAX_BODY) return 0;

    size_t need = b->n + k + 1;
    if (need > b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 64u * 1024;     /* geometric growth: fewer reallocs */
        if (ncap < need) ncap = need;
        if (ncap > (size_t)MAX_BODY + 1) ncap = (size_t)MAX_BODY + 1;

        /* Huge page incoming: drop the page cache first to free heap for the realloc. */
        if (ncap > CACHE_CLEAR_THRESHOLD) net_cache_clear();

        char *t = realloc(b->p, ncap);
        if (!t) return 0;
        b->p = t;
        b->cap = ncap;
    }
    memcpy(b->p + b->n, d, k);
    b->n += k;
    b->p[b->n] = 0;
    return k;
}

/* Reports progress to the UI hook; holding B aborts the transfer. */
static int on_progress(void *c, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow) {
    (void)c; (void)ultotal; (void)ulnow;
    if (g_prog_fn) g_prog_fn((long)dlnow, (long)dltotal);
    hidScanInput();
    return (hidKeysHeld() & KEY_B) ? 1 : 0;
}

/* "/works/123/chapters/456" style path, shortened to fit an error box */
static void short_path(const char *url, char *out, size_t cap) {
    const char *p = strstr(url, "://");
    p = p ? strchr(p + 3, '/') : url;
    if (!p) p = url;
    size_t n = strlen(p);
    if (n <= 46 || cap < 48) { snprintf(out, cap, "%s", p); return; }
    snprintf(out, cap, "%.22s...%s", p, p + n - 20);
}

static void set_err(char *err, size_t ec, const char *what, long code, const char *url) {
    char sp[64];
    short_path(url, sp, sizeof sp);
    if (code > 0) snprintf(err, ec, "%s (HTTP %ld) - %s", what, code, sp);
    else snprintf(err, ec, "%s - %s", what, sp);
}

/* Wait until MIN_GAP_MS has passed since the last request finished. */
static void rate_limit_wait(void) {
    if (!last_ms) return;
    u64 now = osGetTime();
    if (now < last_ms) return;
    u64 gap = now - last_ms;
    if (gap < MIN_GAP_MS) svcSleepThread((s64)(MIN_GAP_MS - gap) * 1000000LL);
}

/* Live countdown for an HTTP 429 ("AO3 busy — auto-retrying in Xs (B: cancel)"): updates g_net_status every second, pokes the UI hook, sleeps in 100 ms steps and
   watches for B. Returns true if cancelled. */
static bool rate_countdown(long wait_s) {
    u64 end = osGetTime() + (u64)wait_s * 1000ULL;
    long shown = -1;
    for (;;) {
        u64 now = osGetTime();
        if (now >= end) break;
        long rem = (long)((end - now + 999ULL) / 1000ULL);
        if (rem != shown) {
            shown = rem;
            snprintf(g_net_status, sizeof(g_net_status), "AO3 busy — auto-retrying in %lds (B: cancel)", rem);
            if (g_prog_fn) g_prog_fn(0, 0);
        }
        svcSleepThread(100000000LL);                   /* 100 ms */
        hidScanInput();
        if (hidKeysHeld() & KEY_B) { g_net_status[0] = '\0'; return true; }
    }
    g_net_status[0] = '\0';
    return false;
}

/* copies a URL, turning every apostrophe (0x27) into %27 */
static void norm_url(const char *in, char *out, size_t cap) {
    size_t k = 0;
    for (; *in && k + 4 < cap; in++) {
        if ((unsigned char)*in == 0x27) { out[k++] = '%'; out[k++] = '2'; out[k++] = '7'; }
        else out[k++] = *in;
    }
    out[k] = 0;
}

void net_init(void) {
    soc_buf = memalign(0x1000, SOC_SIZE);
    if (soc_buf) socInit(soc_buf, SOC_SIZE);
    curl_global_init(CURL_GLOBAL_DEFAULT);
    g_curl = curl_easy_init();
}

void net_exit(void) {
    net_cache_clear();
    if (g_curl) curl_easy_cleanup(g_curl);
    g_curl = NULL;
    curl_global_cleanup();
    socExit();
    free(soc_buf);
}

char *net_get(const char *url0, char *err, size_t ec) {
    g_net_status[0] = '\0';
    char nurl[512];
    norm_url(url0, nurl, sizeof nurl);                 /* apostrophe (0x27) -> %27 */
    const char *url = nurl;
    char key[460];
    key_of(url, key, sizeof key);
    char *cached = cache_get(key);
    if (cached) return cached;                         /* instant: no Wi-Fi, no delay */

    if (!g_curl) g_curl = curl_easy_init();
    CURL *c = g_curl;
    if (!c) { snprintf(err, ec, "curl init failed"); return NULL; }

    rate_limit_wait();

    Body b = {0};
    CURLcode rc = CURLE_OK;
    long code = 0;
    char *eff = NULL;
    int retries429 = 0;
    bool retried503 = false;

    for (;;) {
        curl_easy_reset(c);                            /* clears options, keeps the live connection */
        curl_easy_setopt(c, CURLOPT_URL, url);
        curl_easy_setopt(c, CURLOPT_USERAGENT, "Mozilla/5.0 (Windows NT 10.0; Win64; x64; rv:128.0) Gecko/20100101 Firefox/128.0");
        curl_easy_setopt(c, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
        curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(c, CURLOPT_MAXREDIRS, 5L);
        curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
        curl_easy_setopt(c, CURLOPT_TCP_KEEPALIVE, 1L);
        curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
        curl_easy_setopt(c, CURLOPT_TIMEOUT, 120L);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, on_data);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &b);
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, on_progress);
        if (g_mature) curl_easy_setopt(c, CURLOPT_COOKIE, "view_adult=true");

        /* The 3DS has no CA store. Drop a cacert.pem in sdmc:/3ds/ao3/ to verify TLS. */
        FILE *t = fopen(DATA_DIR "/cacert.pem", "rb");
        if (t) {
            fclose(t);
            curl_easy_setopt(c, CURLOPT_CAINFO, DATA_DIR "/cacert.pem");
        } else {
            curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);
            curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L);
        }

        rc = curl_easy_perform(c);
        code = 0; eff = NULL;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
        curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &eff);

        if (rc == CURLE_OK && code == 429 && retries429 < MAX_429_RETRIES) {   /* honour Retry-After (clamped 15..90 s), auto-retry */
            curl_off_t wait_s = 0;
#if LIBCURL_VERSION_NUM >= 0x074200                    /* CURLINFO_RETRY_AFTER needs libcurl 7.66.0 */
            curl_easy_getinfo(c, CURLINFO_RETRY_AFTER, &wait_s);
#endif
            if (wait_s < RETRY_WAIT_S) wait_s = RETRY_WAIT_S;
            if (wait_s > RETRY_MAX_S) wait_s = RETRY_MAX_S;
            retries429++;
            free(b.p); b.p = NULL; b.n = 0; b.cap = 0;
            if (rate_countdown((long)wait_s)) { last_ms = osGetTime(); snprintf(err, ec, "Cancelled."); return NULL; }
            continue;
        }
        if (rc == CURLE_OK && code == 503 && !retried503) { /* wait 3 s, retry once */
            retried503 = true;
            free(b.p); b.p = NULL; b.n = 0; b.cap = 0;
            svcSleepThread(3000000000ULL);
            continue;
        }
        break;
    }
    last_ms = osGetTime();

    if (rc != CURLE_OK) {
        const char *what = rc == CURLE_ABORTED_BY_CALLBACK ? "Cancelled"
                         : rc == CURLE_WRITE_ERROR ? "Page too large or out of memory"
                         : curl_easy_strerror(rc);
        set_err(err, ec, what, code, url);
        free(b.p);
        return NULL;
    }
    if (eff && strstr(eff, "/users/login")) {
        snprintf(err, ec, "Locked work (requires AO3 login)");
        free(b.p);
        return NULL;
    }
    if (code != 200) {
        const char *what = code == 429 ? (retries429 ? "Rate limited by AO3, retry also failed" : "Rate limited by AO3")
                         : code == 503 ? (retried503 ? "AO3 unavailable, retry also failed" : "AO3 unavailable")
                         : code == 403 ? "Blocked by AO3/Cloudflare"
                         : code == 404 ? "Not found"
                         : "Server error";
        set_err(err, ec, what, code, url);
        free(b.p);
        return NULL;
    }
    if (!b.p) b.p = calloc(1, 1);
    if (b.p && b.cap > b.n + 1) {                      /* give back the unused growth slack */
        char *s = realloc(b.p, b.n + 1);
        if (s) b.p = s;
    }
    if (b.p) cache_put(key, b.p, b.n);
    return b.p;
}

void urlenc(const char *s, char *out, size_t cap) {
    static const char *hex = "0123456789ABCDEF";
    size_t k = 0;
    for (; *s && k + 4 < cap; s++) {
        unsigned char c = (unsigned char)*s;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out[k++] = c;
        else if (c == ' ') out[k++] = '+';
        else { out[k++] = '%'; out[k++] = hex[c >> 4]; out[k++] = hex[c & 15]; }
    }
    out[k] = 0;
}