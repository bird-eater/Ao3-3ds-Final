/* ===== store.c ===== */
#include "ao3.h"
#include <ctype.h>
#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define CPY(d, s) snprintf((d), sizeof(d), "%s", (s))
#define BM_FILE DATA_DIR "/bookmarks.txt"
#define CFG_FILE DATA_DIR "/settings.cfg"
#define LOG_FILE DATA_DIR "/debug.log"
#define FONT_DIR DATA_DIR "/fonts"
#define THEMES_DIR DATA_DIR "/themes"

typedef struct { char id[16]; int ch; long off; char path[64]; } Prog;
bool g_mature = true;
Settings g_cfg = {
    .log_enabled = 0, .reader_bot = 0, .book_mode = 0, .music_autostart = 0,
    .music_vol = 80, .sfx_enabled = 1, .btn_rounded = 0, .cursor_outline = 0,
    .menu_font = "default", .reader_font = "default",
};
static u64 log_t0;                 /* osGetTime() at startup, so log stamps are ms since launch */
static Prog P[512];
static int np;

static void prog_save(void) {
    FILE *f = fopen(DATA_DIR "/progress.txt", "w");
    if (!f) return;
    for (int i = 0; i < np; i++) fprintf(f, "%s\t%d\t%ld\t%s\n", P[i].id, P[i].ch, P[i].off, P[i].path);
    fclose(f);
}

/* Reads the whole settings.cfg (NUL-terminated, malloc'd) or returns NULL if there is none. */
static char *cfg_slurp(void) {
    FILE *f = fopen(CFG_FILE, "rb");
    if (!f) return NULL;
    char *old = NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n > 0 && n < 65536) {
        old = malloc((size_t)n + 1);
        if (old) { size_t on = fread(old, 1, (size_t)n, f); old[on] = 0; }
    }
    fclose(f);
    return old;
}

/* A font name must be a plain file name (no folders); anything else falls back to "default". */
static const char *font_or_default(const char *s) {
    if (!s[0] || strchr(s, '/') || strchr(s, '\\') || strstr(s, "..") || strchr(s, '\n') || strchr(s, '\r'))
        return "default";
    return s;
}

/* Rewrites settings.cfg with every setting, keeping any theme_* lines already in the file. */
void settings_save(void) {
    char *old = cfg_slurp();
    FILE *f = fopen(CFG_FILE, "wb");
    if (!f) { free(old); return; }
    fprintf(f, "mature=%d\n", g_mature ? 1 : 0);
    fprintf(f, "log_enabled=%d\n", g_cfg.log_enabled ? 1 : 0);
    fprintf(f, "reader_bot=%d\n", g_cfg.reader_bot ? 1 : 0);
    fprintf(f, "book_mode=%d\n", g_cfg.book_mode ? 1 : 0);
    fprintf(f, "music_autostart=%d\n", g_cfg.music_autostart ? 1 : 0);
    fprintf(f, "music_vol=%d\n", g_cfg.music_vol);
    fprintf(f, "sfx_enabled=%d\n", g_cfg.sfx_enabled ? 1 : 0);
    fprintf(f, "btn_rounded=%d\n", g_cfg.btn_rounded ? 1 : 0);
    fprintf(f, "cursor_outline=%d\n", g_cfg.cursor_outline ? 1 : 0);
    fprintf(f, "menu_font=%s\n", font_or_default(g_cfg.menu_font));
    fprintf(f, "reader_font=%s\n", font_or_default(g_cfg.reader_font));
    if (old) {
        char *p = old;
        while (*p) {
            char *nl = strchr(p, '\n');
            size_t ll = nl ? (size_t)(nl - p) + 1 : strlen(p);
            if (!strncmp(p, "theme_", 6)) {
                fwrite(p, 1, ll, f);
                if (p[ll - 1] != '\n') fputc('\n', f);
            }
            p += ll;
        }
        free(old);
    }
    fclose(f);
}

void store_save_cfg(void) { settings_save(); }

/* If line l starts with key (e.g. "menu_font="), copies the rest of the line into dst. */
static bool load_str(const char *l, const char *key, char *dst, size_t cap) {
    size_t kl = strlen(key);
    if (strncmp(l, key, kl)) return false;
    char tmp[96];
    snprintf(tmp, sizeof tmp, "%s", l + kl);
    tmp[strcspn(tmp, "\r\n")] = 0;
    snprintf(dst, cap, "%s", font_or_default(tmp));
    return true;
}

static void settings_load(void) {
    FILE *f = fopen(CFG_FILE, "r");
    if (!f) return;
    char l[160]; int v;
    while (fgets(l, sizeof l, f)) {
        if (sscanf(l, "mature=%d", &v) == 1) g_mature = v != 0;
        else if (sscanf(l, "log_enabled=%d", &v) == 1) g_cfg.log_enabled = v != 0;
        else if (sscanf(l, "reader_bot=%d", &v) == 1) g_cfg.reader_bot = v != 0;
        else if (sscanf(l, "book_mode=%d", &v) == 1) g_cfg.book_mode = v != 0;
        else if (sscanf(l, "music_autostart=%d", &v) == 1) g_cfg.music_autostart = v != 0;
        else if (sscanf(l, "music_vol=%d", &v) == 1) g_cfg.music_vol = v < 0 ? 0 : v > 100 ? 100 : v;
        else if (sscanf(l, "sfx_enabled=%d", &v) == 1) g_cfg.sfx_enabled = v != 0;
        else if (sscanf(l, "btn_rounded=%d", &v) == 1) g_cfg.btn_rounded = v != 0;
        else if (sscanf(l, "cursor_outline=%d", &v) == 1) g_cfg.cursor_outline = v != 0;
        else if (load_str(l, "menu_font=", g_cfg.menu_font, sizeof g_cfg.menu_font)) { }
        else if (load_str(l, "reader_font=", g_cfg.reader_font, sizeof g_cfg.reader_font)) { }
    }
    fclose(f);
}

/* Appends "[<ms since launch> ms] message\n" to sdmc:/3ds/ao3/debug.log when logging is enabled. */
void app_log(const char *fmt, ...) {
    if (!g_cfg.log_enabled) return;
    FILE *f = fopen(LOG_FILE, "a");
    if (!f) return;
    fprintf(f, "[%llu ms] ", (unsigned long long)(osGetTime() - log_t0));
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

/* ---------- JSON theme export / import ---------- */
static unsigned mix_rgb(unsigned a, unsigned b, int pct) {      /* pct % of b mixed into a (same math as main.c) */
    unsigned o = 0;
    for (int s = 16; s >= 0; s -= 8) {
        int ca = (int)((a >> s) & 255), cb = (int)((b >> s) & 255);
        o |= (unsigned)(ca + (cb - ca) * pct / 100) << s;
    }
    return o;
}

/* Current theme_* values from settings.cfg (defaults = the built-in light theme).
   theme_btn / theme_dim are derived from bg and fg when the file doesn't have them. */
static void theme_read_cfg(unsigned *bg, unsigned *fg, unsigned *acc, unsigned *btn, unsigned *dim) {
    *bg = 0xFBF7EC; *fg = 0x222222; *acc = 0x990000;
    bool have_btn = false, have_dim = false;
    unsigned v;
    FILE *f = fopen(CFG_FILE, "r");
    if (f) {
        char l[96];
        while (fgets(l, sizeof l, f)) {
            if (sscanf(l, "theme_bg=%x", &v) == 1) *bg = v & 0xFFFFFF;
            else if (sscanf(l, "theme_fg=%x", &v) == 1) *fg = v & 0xFFFFFF;
            else if (sscanf(l, "theme_acc=%x", &v) == 1) *acc = v & 0xFFFFFF;
            else if (sscanf(l, "theme_btn=%x", &v) == 1) { *btn = v & 0xFFFFFF; have_btn = true; }
            else if (sscanf(l, "theme_dim=%x", &v) == 1) { *dim = v & 0xFFFFFF; have_dim = true; }
        }
        fclose(f);
    }
    bool light_default = (*bg == 0xFBF7EC && *fg == 0x222222);
    if (!have_btn) *btn = light_default ? 0xE6DFCC : mix_rgb(*bg, *fg, 14);
    if (!have_dim) *dim = light_default ? 0x777777 : mix_rgb(*bg, *fg, 55);
}

/* Writes theme_custom=1 and the five theme_* lines into settings.cfg, keeping every other line. */
static bool theme_write_cfg(unsigned bg, unsigned fg, unsigned acc, unsigned btn, unsigned dim) {
    char *old = cfg_slurp();
    FILE *f = fopen(CFG_FILE, "wb");
    if (!f) { free(old); return false; }
    char last = '\n';
    if (old) {
        char *p = old;
        while (*p) {
            char *nl = strchr(p, '\n');
            size_t ll = nl ? (size_t)(nl - p) + 1 : strlen(p);
            if (strncmp(p, "theme_", 6)) { fwrite(p, 1, ll, f); last = p[ll - 1]; }
            p += ll;
        }
        free(old);
    }
    if (last != '\n') fputc('\n', f);
    fprintf(f, "theme_custom=1\ntheme_bg=%06X\ntheme_fg=%06X\ntheme_acc=%06X\ntheme_btn=%06X\ntheme_dim=%06X\n",
            bg, fg, acc, btn, dim);
    fclose(f);
    return true;
}

/* Finds "key" in the JSON text and reads its "#RRGGBB" (or "RRGGBB") string value. */
static bool json_hex(const char *js, const char *key, unsigned *out) {
    char pat[16];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(js, pat);
    if (!p) return false;
    p += strlen(pat);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != ':') return false;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != '"') return false;
    p++;
    if (*p == '#') p++;
    unsigned v = 0;
    for (int i = 0; i < 6; i++, p++) {
        int d;
        if (*p >= '0' && *p <= '9') d = *p - '0';
        else if (*p >= 'a' && *p <= 'f') d = *p - 'a' + 10;
        else if (*p >= 'A' && *p <= 'F') d = *p - 'A' + 10;
        else return false;
        v = (v << 4) | (unsigned)d;
    }
    if (*p != '"') return false;                    /* exactly six hex digits */
    *out = v;
    return true;
}

bool theme_export_json(char *out_path, size_t cap) {
    mkdir(DATA_DIR, 0777);
    mkdir(THEMES_DIR, 0777);
    unsigned bg, fg, acc, btn, dim;
    theme_read_cfg(&bg, &fg, &acc, &btn, &dim);

    char path[96];
    int n;
    for (n = 1; n <= 99; n++) {                     /* first unused theme_XX.json */
        snprintf(path, sizeof path, THEMES_DIR "/theme_%02d.json", n);
        FILE *t = fopen(path, "r");
        if (!t) break;
        fclose(t);
    }
    if (n > 99) snprintf(path, sizeof path, THEMES_DIR "/theme_99.json");   /* all taken: overwrite the last */

    FILE *f = fopen(path, "w");
    if (!f) return false;
    fprintf(f, "{\n  \"bg\": \"#%06X\",\n  \"fg\": \"#%06X\",\n  \"acc\": \"#%06X\",\n"
               "  \"btn\": \"#%06X\",\n  \"dim\": \"#%06X\"\n}\n", bg, fg, acc, btn, dim);
    fclose(f);
    if (out_path && cap) snprintf(out_path, cap, "%s", path);
    return true;
}

static int cmp_names(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }

int theme_list_json(char names[][64], int max) {
    mkdir(DATA_DIR, 0777);
    mkdir(THEMES_DIR, 0777);
    DIR *d = opendir(THEMES_DIR);
    if (!d) return 0;
    struct dirent *e;
    int n = 0;
    while (n < max && (e = readdir(d))) {
        size_t l = strlen(e->d_name);
        if (l < 6 || l >= 64 || e->d_name[0] == '.') continue;
        const char *x = e->d_name + l - 5;          /* ".json", any case */
        if (x[0] != '.' || tolower((unsigned char)x[1]) != 'j' || tolower((unsigned char)x[2]) != 's' ||
            tolower((unsigned char)x[3]) != 'o' || tolower((unsigned char)x[4]) != 'n') continue;
        snprintf(names[n], 64, "%s", e->d_name);
        n++;
    }
    closedir(d);
    if (n > 1) qsort(names, (size_t)n, 64, cmp_names);
    return n;
}

bool theme_import_json(const char *filename) {
    if (!filename || !filename[0]) return false;
    const char *base = filename;
    if (!strncmp(base, THEMES_DIR "/", sizeof THEMES_DIR)) base += sizeof THEMES_DIR;   /* accept a full path too */
    if (strchr(base, '/') || strchr(base, '\\') || strstr(base, "..")) return false;

    char path[160];
    snprintf(path, sizeof path, THEMES_DIR "/%s", base);
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    char js[2048];
    size_t n = fread(js, 1, sizeof js - 1, f);
    fclose(f);
    js[n] = 0;

    unsigned bg, fg, acc, btn, dim;
    if (!json_hex(js, "bg", &bg) || !json_hex(js, "fg", &fg) || !json_hex(js, "acc", &acc)) return false;
    if (!json_hex(js, "btn", &btn)) btn = mix_rgb(bg, fg, 14);      /* optional keys are derived */
    if (!json_hex(js, "dim", &dim)) dim = mix_rgb(bg, fg, 55);
    return theme_write_cfg(bg, fg, acc, btn, dim);
}

void store_init(void) {
    log_t0 = osGetTime();
    mkdir(DATA_DIR, 0777);
    mkdir(DATA_DIR "/saved", 0777);
    mkdir(FONT_DIR, 0777);
    mkdir(THEMES_DIR, 0777);
    settings_load();
    np = 0;
    FILE *f = fopen(DATA_DIR "/progress.txt", "r");
    if (!f) return;
    char l[200];
    while (np < 512 && fgets(l, sizeof l, f)) {
        char id[16], path[64] = ""; int ch; long off;
        int r = sscanf(l, "%15[^\t]\t%d\t%ld\t%63[^\n]", id, &ch, &off, path);
        if (r >= 3) { CPY(P[np].id, id); P[np].ch = ch; P[np].off = off; CPY(P[np].path, path); np++; }
    }
    fclose(f);
}

bool prog_get(const char *id, int *ch, long *off) {
    for (int i = 0; i < np; i++) if (!strcmp(P[i].id, id)) { *ch = P[i].ch; *off = P[i].off; return true; }
    return false;
}

bool prog_path(const char *id, char *out, size_t cap) {
    for (int i = 0; i < np; i++) if (!strcmp(P[i].id, id) && P[i].path[0]) { snprintf(out, cap, "%s", P[i].path); return true; }
    return false;
}

void prog_set(const char *id, int ch, long off, const char *path) {
    int k = -1;
    for (int i = 0; i < np; i++) if (!strcmp(P[i].id, id)) k = i;
    if (k < 0) {
        if (np == 512) { memmove(&P[0], &P[1], 511 * sizeof(Prog)); np = 511; }
        k = np++;
        CPY(P[k].id, id);
    }
    P[k].ch = ch; P[k].off = off;
    CPY(P[k].path, (path && strlen(path) < sizeof P[k].path) ? path : "");
    prog_save();
}

/* ---------- item <-> line ---------- */
static void item_line(FILE *f, const Item *w) {
    fprintf(f, "%s\t%s\t%s\t%s\t%s\t%s\n", w->id, w->title, w->sub, w->fandom, w->info, w->path);
}

static bool item_parse(char *line, Item *w) {
    line[strcspn(line, "\r\n")] = 0;
    memset(w, 0, sizeof *w);
    w->kind = K_WORK;
    char *f[6]; int n = 0;
    char *p = line;
    f[n++] = p;
    for (; *p && n < 6; p++) if (*p == '\t') { *p = 0; f[n++] = p + 1; }
    if (n < 6) return false;
    CPY(w->id, f[0]); CPY(w->title, f[1]); CPY(w->sub, f[2]);
    CPY(w->fandom, f[3]); CPY(w->info, f[4]); CPY(w->path, f[5]);
    return w->id[0] != 0;
}

/* ---------- bookmarks ---------- */
int bm_load(Item *out, int max) {
    FILE *f = fopen(BM_FILE, "r");
    if (!f) return 0;
    char l[800]; int n = 0;
    while (n < max && fgets(l, sizeof l, f)) if (item_parse(l, &out[n])) n++;
    fclose(f);
    return n;
}

bool bm_has(const char *id) {
    FILE *f = fopen(BM_FILE, "r");
    if (!f) return false;
    char l[800]; size_t k = strlen(id); bool r = false;
    while (fgets(l, sizeof l, f)) if (!strncmp(l, id, k) && l[k] == '\t') { r = true; break; }
    fclose(f);
    return r;
}

bool bm_toggle(const Item *w) {
    Item *a = malloc(501 * sizeof(Item));
    if (!a) return bm_has(w->id);
    int n = bm_load(a, 500), k = -1;
    for (int i = 0; i < n; i++) if (!strcmp(a[i].id, w->id)) k = i;
    bool now;
    if (k >= 0) { memmove(&a[k], &a[k + 1], (size_t)(n - k - 1) * sizeof(Item)); n--; now = false; }
    else {
        if (n >= 500) n = 499;
        memmove(&a[1], &a[0], (size_t)n * sizeof(Item));
        a[0] = *w; a[0].summary[0] = 0; n++; now = true;
    }
    FILE *f = fopen(BM_FILE, "w");
    if (f) { for (int i = 0; i < n; i++) item_line(f, &a[i]); fclose(f); }
    free(a);
    return now;
}

/* ---------- last read ---------- */
void last_set(const Item *w) {
    FILE *f = fopen(DATA_DIR "/last.txt", "w");
    if (f) { item_line(f, w); fclose(f); }
}

bool last_get(Item *w) {
    FILE *f = fopen(DATA_DIR "/last.txt", "r");
    if (!f) return false;
    char l[800];
    bool ok = fgets(l, sizeof l, f) && item_parse(l, w);
    fclose(f);
    return ok;
}

/* ---------- offline copies ---------- */
bool off_has(const char *id) {
    char p[96];
    snprintf(p, sizeof p, DATA_DIR "/saved/%s/meta.txt", id);
    FILE *f = fopen(p, "r");
    if (f) { fclose(f); return true; }
    return false;
}

bool off_chapter_read(const char *wid, int idx, char **txt) {
    char p[96];
    snprintf(p, sizeof p, DATA_DIR "/saved/%s/c%d.txt", wid, idx);
    FILE *f = fopen(p, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) { fclose(f); return false; }
    char *b = malloc((size_t)n + 1);
    if (!b) { fclose(f); return false; }
    size_t r = fread(b, 1, (size_t)n, f);
    fclose(f);
    b[r] = 0;
    *txt = b;
    return true;
}

bool off_chapter_write(const char *wid, int idx, const char *txt) {
    char d[96], p[112];
    snprintf(d, sizeof d, DATA_DIR "/saved/%s", wid);
    mkdir(d, 0777);
    snprintf(p, sizeof p, "%s/c%d.txt", d, idx);
    FILE *f = fopen(p, "wb");
    if (!f) return false;
    fputs(txt, f);
    fclose(f);
    return true;
}

bool off_meta_write(const Item *w, const Item *chs, int n) {
    char d[96], p[112];
    snprintf(d, sizeof d, DATA_DIR "/saved/%s", w->id);
    mkdir(d, 0777);
    snprintf(p, sizeof p, "%s/meta.txt", d);
    FILE *f = fopen(p, "w");
    if (!f) return false;
    item_line(f, w);
    fprintf(f, "%d\n", n);
    for (int i = 0; i < n; i++) fprintf(f, "%s\t%s\t%s\n", chs[i].path, chs[i].id, chs[i].title);
    fclose(f);
    return true;
}

int off_meta_read(const char *wid, Item *chs, int max) {
    char p[96], l[800];
    snprintf(p, sizeof p, DATA_DIR "/saved/%s/meta.txt", wid);
    FILE *f = fopen(p, "r");
    if (!f) return -1;
    int n = 0, total = 0;
    if (!fgets(l, sizeof l, f) || !fgets(l, sizeof l, f)) { fclose(f); return -1; }
    total = atoi(l);
    while (n < total && n < max && fgets(l, sizeof l, f)) {
        l[strcspn(l, "\r\n")] = 0;
        char *t1 = strchr(l, '\t');
        if (!t1) continue;
        *t1++ = 0;
        char *t2 = strchr(t1, '\t');
        if (!t2) continue;
        *t2++ = 0;
        Item *c = &chs[n];
        memset(c, 0, sizeof *c);
        c->kind = K_CHAPTER;
        CPY(c->path, l); CPY(c->id, t1); CPY(c->title, t2);
        n++;
    }
    fclose(f);
    return n;
}

int off_list(Item *out, int max) {
    DIR *d = opendir(DATA_DIR "/saved");
    if (!d) return 0;
    struct dirent *e;
    int n = 0;
    while (n < max && (e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char p[128], l[800];
        snprintf(p, sizeof p, DATA_DIR "/saved/%s/meta.txt", e->d_name);
        FILE *f = fopen(p, "r");
        if (!f) continue;
        if (fgets(l, sizeof l, f) && item_parse(l, &out[n])) n++;
        fclose(f);
    }
    closedir(d);
    return n;
}