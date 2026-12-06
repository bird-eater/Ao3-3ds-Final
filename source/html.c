#include "ao3.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------- entities / text ---------- */
static unsigned entity(const char *s, const char *e, int *adv) {
    const char *p = s + 1;
    size_t room = (size_t)(e - p);
    if (room > 10) room = 10;
    const char *semi = memchr(p, ';', room);
    if (!semi) { *adv = 1; return '&'; }
    size_t n = (size_t)(semi - p);
    *adv = (int)n + 2;
    if (p[0] == '#') {                                /* &#39; &#039; &#x27; */
        unsigned long v = (p[1] == 'x' || p[1] == 'X') ? strtoul(p + 2, NULL, 16) : strtoul(p + 1, NULL, 10);
        return v ? (unsigned)v : '?';
    }
    static const struct { const char *n; unsigned c; } T[] = {
        {"amp", '&'}, {"lt", '<'}, {"gt", '>'}, {"quot", '"'}, {"apos", '\''}, {"nbsp", ' '},
        {"hellip", 0x2026}, {"mdash", 0x2014}, {"ndash", 0x2013},
        {"lsquo", 0x2018}, {"rsquo", 0x2019}, {"ldquo", 0x201C}, {"rdquo", 0x201D}};
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++)
        if (strlen(T[i].n) == n && !strncmp(p, T[i].n, n)) return T[i].c;
    *adv = 1;
    return '&';
}

static void put_cp(char **o, unsigned cp) {          /* caller guarantees >= 4 bytes of room */
    if (cp == 0xA0) cp = ' ';
    if (cp < 32 || (cp >= 0x200B && cp <= 0x200F) || cp == 0xFEFF || cp == 0xFE0F) return;
    if (cp > 0xFFFF) cp = '?';                        /* system font has no astral glyphs */
    char *p = *o;
    if (cp < 0x80) *p++ = (char)cp;
    else if (cp < 0x800) { *p++ = 0xC0 | (cp >> 6); *p++ = 0x80 | (cp & 63); }
    else { *p++ = 0xE0 | (cp >> 12); *p++ = 0x80 | ((cp >> 6) & 63); *p++ = 0x80 | (cp & 63); }
    *o = p;
}

static bool tag_has(const char *s, const char *t, const char *needle) {
    size_t n = strlen(needle);
    for (; s + n <= t; s++) if (!strncmp(s, needle, n)) return true;
    return false;
}

/* HTML -> plain text. para=true keeps paragraph breaks ('\n'); false flattens to one line. */
size_t html_text(const char *s, const char *e, char *out, size_t cap, bool para) {
    char *o = out, *lim = out + cap - 8;
    int nl = 0;
    bool sp = false, started = false;
    while (s < e && *s && o < lim) {
        if (*s == '<') {
            const char *t = memchr(s, '>', (size_t)(e - s));
            if (!t) break;
            const char *n = s + 1;
            bool close = false;
            if (*n == '/') { close = true; n++; }
            char nm[12]; int k = 0;
            while (n < t && k < 11 && isalnum((unsigned char)*n)) nm[k++] = (char)tolower((unsigned char)*n++);
            nm[k] = 0;
            if (!close && (!strcmp(nm, "script") || !strcmp(nm, "style") ||
                           (!strcmp(nm, "h3") && tag_has(s, t, "landmark")))) {
                char cl[16]; snprintf(cl, sizeof cl, "</%s", nm);
                const char *c = strstr(t, cl);
                if (!c || c >= e) break;
                const char *g = memchr(c, '>', (size_t)(e - c));
                s = g ? g + 1 : e;
                continue;
            }
            if (!close && !strcmp(nm, "hr")) {
                if (para) {
                    if (started) { *o++ = '\n'; *o++ = '\n'; }
                    memcpy(o, "* * *", 5); o += 5;
                    started = true; nl = 2; sp = false;
                } else sp = true;
            } else if (!strcmp(nm, "br")) {
                if (para) nl = nl >= 2 ? 2 : nl + 1; else sp = true;
            } else if (close && (!strcmp(nm, "p") || !strcmp(nm, "div") || !strcmp(nm, "li") ||
                                 !strcmp(nm, "blockquote") ||
                                 (nm[0] == 'h' && nm[1] >= '1' && nm[1] <= '6' && !nm[2]))) {
                if (para) nl = 2; else sp = true;
            }
            s = t + 1;
        } else if (isspace((unsigned char)*s)) {
            sp = true; s++;
        } else {
            if (started) {
                if (nl) for (int i = 0; i < nl; i++) *o++ = '\n';
                else if (sp) *o++ = ' ';
            }
            nl = 0; sp = false; started = true;
            unsigned cp;
            if (*s == '&') { int adv; cp = entity(s, e, &adv); s += adv; }
            else { int l = u8dec(s, &cp); s += l; }
            put_cp(&o, cp);
        }
    }
    *o = 0;
    return (size_t)(o - out);
}

/* ---------- small scraping helpers ---------- */
static const char *after_a(const char *p, const char *e, char *out, size_t cap) {
    out[0] = 0;
    const char *a = strstr(p, "<a ");
    if (!a || a >= e) return NULL;
    const char *g = strchr(a, '>');
    if (!g || g >= e) return NULL;
    const char *c = strstr(g, "</a>");
    if (!c || c > e) return NULL;
    html_text(g + 1, c, out, cap, false);
    return c + 4;
}

static bool grab(const char *s, const char *e, const char *mk, const char *end, char *out, size_t cap) {
    out[0] = 0;
    const char *p = strstr(s, mk);
    if (!p || p >= e) return false;
    p += strlen(mk);
    const char *q = strstr(p, end);
    if (!q || q > e) q = e;
    html_text(p, q, out, cap, false);
    return true;
}

static bool href_of(const char *from, const char *e, char *out, size_t cap) {
    const char *p = strstr(from, "href=\"");
    if (!p || p >= e) return false;
    p += 6;
    const char *q = memchr(p, '"', (size_t)(e - p));
    if (!q) return false;
    size_t n = (size_t)(q - p);
    if (n >= cap) n = cap - 1;
    memcpy(out, p, n); out[n] = 0;
    return true;
}

static void author_path(const char *href, char *out, size_t cap) {   /* /users/X/pseuds/Y -> /users/X/works */
    out[0] = 0;
    if (strncmp(href, "/users/", 7)) return;
    const char *e = strchr(href + 7, '/');
    size_t n = e ? (size_t)(e - href) : strlen(href);
    if (n + 8 >= cap) return;
    memcpy(out, href, n);
    strcpy(out + n, "/works");
}

static bool ci_has(const char *hay, const char *needle) {
    size_t n = strlen(needle);
    if (!n) return true;
    for (; *hay; hay++) {
        size_t i = 0;
        while (i < n && hay[i] && tolower((unsigned char)hay[i]) == tolower((unsigned char)needle[i])) i++;
        if (i == n) return true;
    }
    return false;
}

static bool has_in(const char *b, const char *e, const char *k) {
    const char *q = strstr(b, k);
    return q && q < e;
}

/* ---------- tag href cleanup ---------- */
static size_t utf8_put(char *o, unsigned cp) {       /* writes up to 4 bytes, returns count */
    if (cp < 0x80) { o[0] = (char)cp; return 1; }
    if (cp < 0x800) { o[0] = (char)(0xC0 | (cp >> 6)); o[1] = (char)(0x80 | (cp & 63)); return 2; }
    if (cp < 0x10000) {
        o[0] = (char)(0xE0 | (cp >> 12)); o[1] = (char)(0x80 | ((cp >> 6) & 63)); o[2] = (char)(0x80 | (cp & 63));
        return 3;
    }
    o[0] = (char)(0xF0 | (cp >> 18)); o[1] = (char)(0x80 | ((cp >> 12) & 63));
    o[2] = (char)(0x80 | ((cp >> 6) & 63)); o[3] = (char)(0x80 | (cp & 63));
    return 4;
}

/* Turns the raw href attribute of an AO3 tag link into a clean request path:
 *  1. decodes HTML entities (&#39; &apos; &amp; &quot; &lt; &gt; ...) in the href itself,
 *  2. drops any query string and makes sure the path ends in /works,
 *  3. in the tag-name segment, escapes the characters AO3 star-encodes
 *     ('/' -> *s*, '&' -> *a*, '.' -> *d*, '#' -> *h*; '?' is already *q* in AO3 hrefs),
 *     leaving AO3's own *x* sequences and existing %XX escapes untouched,
 *  4. percent-encodes everything else that isn't URL-safe (space, apostrophe -> %27, non-ASCII).
 * AO3 does not star-escape apostrophes, so they're percent-encoded rather than turned into *s*. */
static bool fix_tag_path(const char *raw, size_t rl, char *out, size_t cap) {
    static const char hex[] = "0123456789ABCDEF";
    char tmp[512];
    size_t k = 0;
    const char *s = raw, *e = raw + rl;
    while (s < e && k + 5 < sizeof tmp) {
        if (*s == '&') {
            int adv;
            unsigned cp = entity(s, e, &adv);
            k += utf8_put(tmp + k, cp);
            s += adv;
        } else tmp[k++] = *s++;
    }
    tmp[k] = 0;

    char *qm = strchr(tmp, '?');
    if (qm) *qm = 0;
    if (strncmp(tmp, "/tags/", 6)) return false;

    size_t len = strlen(tmp);
    size_t end = (len >= 12 && !strcmp(tmp + len - 6, "/works")) ? len - 6 : len;
    while (end > 6 && tmp[end - 1] == '/') end--;     /* tolerate a trailing slash */

    size_t o = 0;
    #define EMIT(str) do { const char *z_ = (str); size_t zl_ = strlen(z_); \
        if (o + zl_ + 1 >= cap) return false; memcpy(out + o, z_, zl_); o += zl_; } while (0)

    EMIT("/tags/");
    for (size_t i = 6; i < end; i++) {
        unsigned char c = (unsigned char)tmp[i];
        if (c == '&') EMIT("*a*");
        else if (c == '.') EMIT("*d*");
        else if (c == '#') EMIT("*h*");
        else if (c == '/') EMIT("*s*");
        else if (isalnum(c) || strchr("-_~*()!,;:@$+%", c)) {
            if (o + 2 >= cap) return false;
            out[o++] = (char)c;
        } else {
            char b[4] = { '%', hex[c >> 4], hex[c & 15], 0 };
            EMIT(b);
        }
    }
    EMIT("/works");
    #undef EMIT
    out[o] = 0;
    return o > 12;                                    /* "/tags/" + name + "/works" */
}

/* ---------- list parsers ---------- */
int parse_works(const char *h, Item *it, int max) {
    int n = 0;
    const char *p = h, *hend = h + strlen(h);
    while (n < max && (p = strstr(p, "<li id=\"work_"))) {
        const char *b = p;
        p += 13;
        const char *e = strstr(p, "<li id=\"work_");
        if (!e) { e = strstr(p, "</ol>"); if (!e) e = hend; }
        if (!g_mature && (has_in(b, e, "rating-mature") || has_in(b, e, "rating-explicit"))) { p = e; continue; }
        Item *w = &it[n];
        memset(w, 0, sizeof *w);
        w->kind = K_WORK;
        int i = 0;
        while (i < 15 && isdigit((unsigned char)p[i])) { w->id[i] = p[i]; i++; }
        if (!i) { p = e; continue; }

        const char *h4 = strstr(b, "<h4 class=\"heading\">");
        if (h4 && h4 < e) after_a(h4, e, w->title, sizeof w->title);
        const char *au = strstr(b, "rel=\"author\"");
        if (au && au < e) {
            char href[160];
            if (href_of(au, e, href, sizeof href)) author_path(href, w->path, sizeof w->path);
            const char *g = strchr(au, '>');
            const char *c = g ? strstr(g, "</a>") : NULL;
            if (c && c < e) html_text(g + 1, c, w->sub, sizeof w->sub, false);
        }
        if (!w->sub[0]) snprintf(w->sub, sizeof w->sub, "Anonymous");
        const char *f = strstr(b, "class=\"fandoms heading\"");
        if (f && f < e) after_a(f, e, w->fandom, sizeof w->fandom);

        char words[16], chap[12];
        grab(b, e, "<dd class=\"words\">", "</dd>", words, sizeof words);
        grab(b, e, "<dd class=\"chapters\">", "</dd>", chap, sizeof chap);
        snprintf(w->info, sizeof w->info, "%s words | ch %s", words[0] ? words : "0", chap[0] ? chap : "1");
        grab(b, e, "<blockquote class=\"userstuff summary\">", "</blockquote>", w->summary, sizeof w->summary);
        n++;
        p = e;
    }
    return n;
}

int parse_people(const char *h, Item *it, int max) {
    int n = 0;
    const char *p = h;
    while (n < max && (p = strstr(p, "href=\"/users/"))) {
        const char *hs = p + 6;
        const char *q = strchr(hs, '"');
        if (!q) break;
        size_t l = (size_t)(q - hs);
        char href[200];
        p = q;
        if (l >= sizeof href) continue;
        memcpy(href, hs, l); href[l] = 0;
        if (!strstr(href, "/pseuds/")) continue;
        const char *g = strchr(q, '>');
        const char *c = g ? strstr(g, "</a>") : NULL;
        if (!c) break;
        Item *a = &it[n];
        memset(a, 0, sizeof *a);
        a->kind = K_AUTHOR;
        author_path(href, a->path, sizeof a->path);
        html_text(g + 1, c, a->title, sizeof a->title, false);
        p = c;
        bool dup = !a->path[0];
        for (int i = 0; i < n; i++) if (!strcmp(it[i].path, a->path)) dup = true;
        if (dup) continue;
        snprintf(a->sub, sizeof a->sub, "Author");
        n++;
    }
    return n;
}

int parse_tags(const char *h, Item *it, int max, const char *filter) {
    int n = 0;
    const char *p = h;
    static const char key[] = "<a class=\"tag\" href=\"/tags/";
    while (n < max && (p = strstr(p, key))) {
        const char *hs = p + sizeof "<a class=\"tag\" href=\"" - 1;
        const char *q = strchr(hs, '"');
        if (!q) break;
        const char *g = strchr(q, '>');
        const char *c = g ? strstr(g, "</a>") : NULL;
        if (!c) break;
        size_t l = (size_t)(q - hs);
        Item *t = &it[n];
        memset(t, 0, sizeof *t);
        t->kind = K_TAG;
        p = c;
        if (l > 400) continue;
        /* use AO3's own href (entity-decoded, safely encoded), never a path rebuilt from the title text */
        if (!fix_tag_path(hs, l, t->path, sizeof t->path)) continue;
        html_text(g + 1, c, t->title, sizeof t->title, false);   /* decodes &#39; &amp; etc. */
        if (filter && filter[0] && !ci_has(t->title, filter)) continue;
        const char *r = c + 4;
        while (*r == ' ') r++;
        if (*r == '(') {
            r++;
            size_t k = 0;
            while (*r && *r != ')' && k < 20) { if (isdigit((unsigned char)*r) || *r == ',') t->info[k++] = *r; r++; }
            t->info[k] = 0;
            strcat(t->info, " works");
        }
        n++;
    }
    return n;
}

int parse_chapters(const char *h, const char *wid, Item *it, int max) {
    char key[48];
    snprintf(key, sizeof key, "href=\"/works/%s/chapters/", wid);
    int n = 0;
    const char *p = h;
    while (n < max && (p = strstr(p, key))) {
        const char *hs = p + 6;
        const char *q = strchr(hs, '"');
        if (!q) break;
        size_t l = (size_t)(q - hs);
        Item *c = &it[n];
        memset(c, 0, sizeof *c);
        c->kind = K_CHAPTER;
        p = q;
        if (l >= sizeof c->path) continue;
        memcpy(c->path, hs, l); c->path[l] = 0;
        bool dup = false;
        for (int i = 0; i < n; i++) if (!strcmp(it[i].path, c->path)) dup = true;
        if (dup) continue;
        const char *ci = strrchr(c->path, '/') + 1;
        for (int i = 0; i < 15 && isdigit((unsigned char)ci[i]); i++) c->id[i] = ci[i];
        const char *g = strchr(q, '>');
        const char *e = g ? strstr(g, "</a>") : NULL;
        if (!e) break;
        html_text(g + 1, e, c->title, sizeof c->title, false);
        p = e;
        n++;
    }
    return n;
}

/* ---------- chapter body ---------- */
static const char *div_end(const char *s) {
    int d = 1;
    for (const char *p = s; *p; p++) {
        if (p[0] != '<') continue;
        if (!strncmp(p, "<div", 4) && (p[4] == ' ' || p[4] == '>')) d++;
        else if (!strncmp(p, "</div>", 6) && --d == 0) return p;
    }
    return s + strlen(s);
}

char *extract_chapter(const char *h) {
    const char *p = strstr(h, "<div class=\"userstuff module\"");
    if (!p) p = strstr(h, "<div id=\"chapters\" class=\"userstuff\"");
    if (!p) return NULL;
    const char *s = strchr(p, '>');
    if (!s) return NULL;
    s++;
    const char *e = div_end(s);
    size_t cap = (size_t)(e - s) * 2 + 64;
    char *o = malloc(cap);
    if (!o) return NULL;
    html_text(s, e, o, cap, true);
    return o;
}

bool page_has_next(const char *h) { return strstr(h, "rel=\"next\"") != NULL; }

const char *page_problem(const char *h) {
    if (strstr(h, "This work could have adult content"))
        return "Mature/Explicit work. Turn on 'Allow Mature/Explicit (18+)' in Settings.";
    if (strstr(h, "only available to registered users"))
        return "This work is restricted to logged-in AO3 users. Login isn't supported.";
    return NULL;
}

/* prev/next chapter links on a chapter page, so reading needs no /navigate request */
void page_nav(const char *h, char *next, size_t nc, char *prev, size_t pc) {
    next[0] = prev[0] = 0;
    const char *hend = h + strlen(h);
    const char *p = strstr(h, "chapter next");
    if (p) href_of(p, hend, next, nc);
    p = strstr(h, "chapter previous");
    if (p) href_of(p, hend, prev, pc);
    if (strncmp(next, "/works/", 7)) next[0] = 0;
    if (strncmp(prev, "/works/", 7)) prev[0] = 0;
}