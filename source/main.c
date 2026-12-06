/* AO3 Reader for Nintendo 3DS  -  top screen: content, bottom screen: touch navigation */
#include "ao3.h"
#include <citro2d.h>
#include <3ds/services/nfc.h>
#include <dirent.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#ifndef M_PI_2
#define M_PI_2 1.57079632679489661923
#endif

/* live download progress hook, implemented in net.c (identical redeclaration is harmless if ao3.h has it too) */
typedef void (*NetProgressFn)(long dlnow, long dltotal);
void net_set_progress(NetProgressFn fn);
extern const char *net_get_status(void);          /* 429 countdown etc., implemented in net.c */

#define SH 240
#define ROWS 6
#define ROW_H 30
#define LIST_Y 24
#define FOOT_Y 204
#define CFG_PATH DATA_DIR "/settings.cfg"       /* sdmc:/3ds/ao3/settings.cfg */
#define BTN_R 12.0f                             /* corner radius of rounded buttons */
#define FONT_DIR  "sdmc:/3ds/ao3/fonts"         /* .bcfnt fonts */
#define THEME_DIR "sdmc:/3ds/ao3/themes"        /* .json theme files */
#define HUD_STRIP_H 80                          /* height of the sideways reader HUD strip (Book Mode + Reader Screen: Bottom) */
#define SEEN_PATH "sdmc:/3ds/ao3/seen_tutorial.flag"   /* exists once the Chocko tutorial was finished / skipped */
#define SPRITES_PATH "romfs:/gfx/sprites.t3x"          /* Chocko_0..5.png, built from gfx/sprites.t3s */
#define COL_WHITE 0xFFFFFFFFu
#define COL_BLACK 0xFF000000u

/* UI language: 0 = English, 1 = Español. Saved in settings.cfg as lang= (see theme_load / theme_save). */
static int g_lang;
#define TR(en, es) (g_lang == 1 ? (es) : (en))

/* ================= theme, text metrics, drawing ================= */
static C3D_RenderTarget *rt_top, *rt_bot;
static float dlg_z = 0.0f;                     /* depth offset: 0 normally, raised while the amiibo overlay draws over any screen */
static C2D_TextBuf tb, mtb;
static bool night;
static int dimmer_level;                /* Night Dimmer 0..3 = Off / 25% / 50% / 70%; saved in settings.cfg by theme_save() as dimmer= */
static u32 C_BG, C_FG, C_DIM, C_ACC, C_BTN, C_ONACC;   /* C_ONACC = text drawn on top of C_ACC */
static float LH1 = 30.0f;               /* menu/UI line height at scale 1.0 */
static float LHR = 30.0f;               /* reader (story) line height at scale 1.0 */

/* custom fonts (.bcfnt). NULL = built-in system font.
   The chosen file names ("default" or a file in sdmc:/3ds/ao3/fonts) are kept here and saved in settings.cfg
   by theme_save() as font_menu= / font_reader= (the cfg.menu_font / cfg.reader_font settings). */
static C2D_Font fnt_menu = NULL;
static C2D_Font fnt_reader = NULL;
static char menu_font_name[64] = "default";
static char reader_font_name[64] = "default";
static int wrap_font;                   /* 0 = measure with the menu font, 1 = with the reader font */
static int rd_wrap_vw, rd_wrap_vh;      /* geometry the current wrap was computed for */

/* custom theme (0xRRGGBB), saved in settings.cfg */
static bool th_custom;
static u32 th_bg = 0xFBF7EC, th_fg = 0x222222, th_acc = 0x990000;
static u32 e_bg, e_fg, e_acc;           /* colours actually in use right now */

static u32 rgb32(u32 h) { return C2D_Color32((h >> 16) & 255, (h >> 8) & 255, h & 255, 255); }

static u32 mix_rgb(u32 a, u32 b, int pct) {   /* pct % of b mixed into a */
    u32 o = 0;
    for (int s = 16; s >= 0; s -= 8) {
        int ca = (int)((a >> s) & 255), cb = (int)((b >> s) & 255);
        o |= (u32)(ca + (cb - ca) * pct / 100) << s;
    }
    return o;
}

static void theme(void) {
    if (th_custom) { e_bg = th_bg; e_fg = th_fg; e_acc = th_acc; }
    else if (night) { e_bg = 0x141418; e_fg = 0xD8D8D0; e_acc = 0x990000; }
    else { e_bg = 0xFBF7EC; e_fg = 0x222222; e_acc = 0x990000; }
    C_BG = rgb32(e_bg); C_FG = rgb32(e_fg); C_ACC = rgb32(e_acc);
    if (th_custom) {
        C_DIM = rgb32(mix_rgb(e_bg, e_fg, 55));
        C_BTN = rgb32(mix_rgb(e_bg, e_fg, 14));
    } else if (night) {
        C_DIM = rgb32(0x8A8A8A); C_BTN = rgb32(0x2A2A34);
    } else {
        C_DIM = rgb32(0x777777); C_BTN = rgb32(0xE6DFCC);
    }
    int r = (int)((e_acc >> 16) & 255), g = (int)((e_acc >> 8) & 255), b = (int)(e_acc & 255);
    int lum = (299 * r + 587 * g + 114 * b) / 1000;
    C_ONACC = lum > 140 ? rgb32(0x111111) : rgb32(0xFFFFFF);
}

static bool parse_hex(const char *s, u32 *out) {
    while (*s == ' ') s++;
    if (*s == '#') s++;
    u32 v = 0;
    for (int n = 0; n < 6; n++, s++) {
        char c = *s; int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return false;
        v = (v << 4) | (u32)d;
    }
    while (*s == ' ') s++;
    if (*s) return false;
    *out = v;
    return true;
}

static void theme_load(void) {
    FILE *f = fopen(CFG_PATH, "r");
    if (!f) return;
    char ln[128]; unsigned v; char nm[64];
    while (fgets(ln, sizeof ln, f)) {
        if (sscanf(ln, "font_menu=%63[^\r\n]", nm) == 1) snprintf(menu_font_name, sizeof menu_font_name, "%s", nm);
        else if (sscanf(ln, "font_reader=%63[^\r\n]", nm) == 1) snprintf(reader_font_name, sizeof reader_font_name, "%s", nm);
        else if (sscanf(ln, "theme_custom=%u", &v) == 1) th_custom = v != 0;
        else if (sscanf(ln, "theme_bg=%x", &v) == 1) th_bg = v & 0xFFFFFF;
        else if (sscanf(ln, "theme_fg=%x", &v) == 1) th_fg = v & 0xFFFFFF;
        else if (sscanf(ln, "theme_acc=%x", &v) == 1) th_acc = v & 0xFFFFFF;
        else if (sscanf(ln, "dimmer=%u", &v) == 1) dimmer_level = v > 3 ? 0 : (int)v;
        else if (sscanf(ln, "lang=%u", &v) == 1) g_lang = v == 1 ? 1 : 0;
    }
    fclose(f);
}

/* Rewrites settings.cfg keeping every non-theme/non-font line, then appends the theme and font lines. */
static void theme_save(void) {
    char *old = NULL; size_t on = 0;
    FILE *f = fopen(CFG_PATH, "rb");
    if (f) {
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (n > 0 && n < 65536) {
            old = malloc((size_t)n + 1);
            if (old) { on = fread(old, 1, (size_t)n, f); old[on] = 0; }
        }
        fclose(f);
    }
    f = fopen(CFG_PATH, "wb");
    if (!f) { free(old); return; }
    char last = '\n';
    if (old) {
        char *p = old;
        while (*p) {
            char *nl = strchr(p, '\n');
            size_t ll = nl ? (size_t)(nl - p) + 1 : strlen(p);
            if (strncmp(p, "theme_", 6) && strncmp(p, "font_", 5) && strncmp(p, "dimmer=", 7) && strncmp(p, "lang=", 5)) { fwrite(p, 1, ll, f); last = p[ll - 1]; }
            p += ll;
        }
        free(old);
    }
    if (last != '\n') fputc('\n', f);
    fprintf(f, "theme_custom=%d\ntheme_bg=%06X\ntheme_fg=%06X\ntheme_acc=%06X\n",
            th_custom ? 1 : 0, (unsigned)th_bg, (unsigned)th_fg, (unsigned)th_acc);
    fprintf(f, "font_menu=%s\nfont_reader=%s\n", menu_font_name, reader_font_name);
    fprintf(f, "dimmer=%d\n", dimmer_level);
    fprintf(f, "lang=%d\n", g_lang);
    fclose(f);
}

static int enc(unsigned cp, char *b) {
    if (cp < 0x80) { b[0] = (char)cp; return 1; }
    if (cp < 0x800) { b[0] = 0xC0 | (cp >> 6); b[1] = 0x80 | (cp & 63); return 2; }
    b[0] = 0xE0 | (cp >> 12); b[1] = 0x80 | ((cp >> 6) & 63); b[2] = 0x80 | (cp & 63); return 3;
}

/* width of one code point at scale 1.0, measured through citro2d itself and cached */
static float wcache[2][0x3000];          /* [0] = menu font, [1] = reader font */
static float cpw(unsigned cp) {
    int which = wrap_font ? 1 : 0;
    unsigned idx = cp >= 0x3000 ? 0x2FFF : cp;
    if (wcache[which][idx] > 0) return wcache[which][idx];
    char b[5];
    int l = enc(idx == 0x2FFF ? 0x6F22 : cp, b);
    b[l] = 0;
    C2D_TextBufClear(mtb);
    C2D_Text t;
    C2D_TextFontParse(&t, which ? fnt_reader : fnt_menu, mtb, b);
    float w = 0, h = 0;
    C2D_TextGetDimensions(&t, 1.0f, 1.0f, &w, &h);
    if (w <= 0) w = 1;
    wcache[which][idx] = w;
    return w;
}

static float tw(const char *s, float sc) {
    float w = 0; unsigned cp;
    while (*s) { s += u8dec(s, &cp); w += cpw(cp) * sc; }
    return w;
}

static void T(const char *s, float x, float y, float sc, u32 col) {
    if (!*s) return;
    C2D_Text t;
    C2D_TextFontParse(&t, fnt_menu, tb, s);
    C2D_TextOptimize(&t);
    C2D_DrawText(&t, C2D_WithColor, x, y, 0.5f + dlg_z, sc, sc, col);
}
/* story body text: reader font */
static void Tr(const char *s, size_t n, float x, float y, float sc, u32 col) {
    char b[400];
    if (n >= sizeof b) n = sizeof b - 1;
    memcpy(b, s, n); b[n] = 0;
    if (!b[0]) return;
    C2D_Text t;
    C2D_TextFontParse(&t, fnt_reader, tb, b);
    C2D_TextOptimize(&t);
    C2D_DrawText(&t, C2D_WithColor, x, y, 0.5f, sc, sc, col);
}
static void Tn(const char *s, size_t n, float x, float y, float sc, u32 col) {
    char b[400];
    if (n >= sizeof b) n = sizeof b - 1;
    memcpy(b, s, n); b[n] = 0;
    T(b, x, y, sc, col);
}
static void Tfit(const char *s, float x, float y, float maxw, float sc, u32 col) {
    char b[256]; size_t k = 0; float w = 0; unsigned cp;
    while (*s && k < sizeof b - 4) {
        int l = u8dec(s, &cp); float cw = cpw(cp) * sc;
        if (w + cw > maxw) break;
        memcpy(b + k, s, (size_t)l); k += (size_t)l; s += l; w += cw;
    }
    b[k] = 0;
    T(b, x, y, sc, col);
}
static void Tc(const char *s, float cx, float y, float sc, u32 col) { T(s, cx - tw(s, sc) / 2, y, sc, col); }

static float measure_lh(C2D_Font f, float cur) {
    C2D_Text t; float w = 0, h = 0;
    C2D_TextBufClear(mtb);
    C2D_TextFontParse(&t, f, mtb, "Ag");
    C2D_TextGetDimensions(&t, 1.0f, 1.0f, &w, &h);
    return h > 4 ? h : cur;
}

/* (Re)loads the menu and reader fonts named in menu_font_name / reader_font_name.
   "default" (or a file that fails to load) = built-in system font. */
static void reload_fonts(void) {
    C3D_FrameSync();                                     /* GPU must be done with the old glyph sheets */
    if (fnt_menu)   { C2D_FontFree(fnt_menu);   fnt_menu = NULL; }
    if (fnt_reader) { C2D_FontFree(fnt_reader); fnt_reader = NULL; }
    char p[160];
    if (strcmp(menu_font_name, "default")) {
        snprintf(p, sizeof p, FONT_DIR "/%s", menu_font_name);
        fnt_menu = C2D_FontLoad(p);
    }
    if (strcmp(reader_font_name, "default")) {
        snprintf(p, sizeof p, FONT_DIR "/%s", reader_font_name);
        fnt_reader = C2D_FontLoad(p);
    }
    memset(wcache, 0, sizeof wcache);
    LH1 = measure_lh(fnt_menu, LH1);
    LHR = measure_lh(fnt_reader, LHR);
    rd_wrap_vw = -1;                                     /* make the reader re-wrap with the new metrics */
}

/* ---------- file listing helpers (fonts, themes) ---------- */
#define MAXFILES 64
static int cmp_names(const void *a, const void *b) { return strcasecmp((const char *)a, (const char *)b); }

/* names (without path) of the files in dir ending in ext (case-insensitive), sorted; returns the count */
static int list_ext(const char *dir, const char *ext, char names[][64], int max) {
    int n = 0;
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *e;
    size_t el = strlen(ext);
    while (n < max && (e = readdir(d))) {
        size_t l = strlen(e->d_name);
        if (l <= el || l >= 64 || e->d_name[0] == '.') continue;
        if (strcasecmp(e->d_name + l - el, ext)) continue;
        memcpy(names[n], e->d_name, l + 1);
        n++;
    }
    closedir(d);
    qsort(names, (size_t)n, 64, cmp_names);
    return n;
}

typedef struct { int x, y, w, h; const char *l; } Btn;
static bool hit(const Btn *b, int x, int y) { return x >= b->x && x < b->x + b->w && y >= b->y && y < b->y + b->h; }

/* Rounded rectangle: centre rect + side rects + four circle end caps. */
static void fill_rrect(float x, float y, float w, float h, float z, float r, u32 c) {
    if (r > h / 2) r = h / 2;
    if (r > w / 2) r = w / 2;
    if (r < 1.0f) { C2D_DrawRectSolid(x, y, z, w, h, c); return; }
    C2D_DrawRectSolid(x + r, y, z, w - 2 * r, h, c);
    C2D_DrawRectSolid(x, y + r, z, r, h - 2 * r, c);
    C2D_DrawRectSolid(x + w - r, y + r, z, r, h - 2 * r, c);
    C2D_DrawCircleSolid(x + r, y + r, z, r, c);
    C2D_DrawCircleSolid(x + w - r, y + r, z, r, c);
    C2D_DrawCircleSolid(x + r, y + h - r, z, r, c);
    C2D_DrawCircleSolid(x + w - r, y + h - r, z, r, c);
}

/* Button body in the current corner style (inset shrinks the corner radius for inner outlines). */
static void btn_box(float x, float y, float w, float h, float z, float inset, u32 c) {
    if (cfg.btn_rounded) {
        float r = BTN_R - inset;
        fill_rrect(x, y, w, h, z, r < 1.0f ? 1.0f : r, c);
    } else C2D_DrawRectSolid(x, y, z, w, h, c);
}

/* All buttons share one base style; only the option under the D-pad cursor (sel) is highlighted:
   filled with the accent colour, or (Cursor Style: Outline) kept on the normal fill with a 2 px accent border. */
static void draw_btn(const Btn *b, float sc, bool sel) {
    bool outline = sel && cfg.cursor_outline;
    if (outline) {
        btn_box(b->x, b->y, b->w, b->h, 0.4f, 0.0f, C_ACC);                          /* 2 px border */
        btn_box(b->x + 2, b->y + 2, b->w - 4, b->h - 4, 0.41f, 2.0f, C_BTN);          /* normal fill */
    } else {
        btn_box(b->x, b->y, b->w, b->h, 0.4f, 0.0f, sel ? C_ACC : C_BTN);
    }
    float fw = tw(b->l, sc);                                  /* long (Spanish) labels shrink to fit the button */
    if (fw > (float)b->w - 8.0f && fw > 0.0f) sc *= ((float)b->w - 8.0f) / fw;
    Tc(b->l, b->x + b->w / 2.0f, b->y + (b->h - LH1 * sc) / 2.0f, sc, (sel && !outline) ? C_ONACC : C_FG);
}

/* ---------- Chocko sprite + Undertale-style dialogue box ---------- */
static C2D_SpriteSheet sprites = NULL;      /* NULL if romfs / sprites.t3x is missing: everything still works without him */

/* Chocko's upper torso, 2/3 size (120 px -> 80 px wide), nearest-neighbour, at (x,y) with alpha 0..255 (C2D_ImageTint).
   The part below the dialogue box is hidden by the box (loading cameo) or by a background-coloured mask (tutorial). */
static void draw_chocko_at(int idx, float x, float y, int alpha) {
    if (!sprites || idx < 0 || idx >= (int)C2D_SpriteSheetCount(sprites) || alpha <= 0) return;
    C2D_Image img = C2D_SpriteSheetGetImage(sprites, (size_t)idx);
    C3D_TexSetFilter(img.tex, GPU_NEAREST, GPU_NEAREST);
    float sc = 80.0f / (float)img.subtex->width;
    C2D_ImageTint tint;
    C2D_AlphaImageTint(&tint, (float)(alpha > 255 ? 255 : alpha) / 255.0f);
    C2D_DrawImageAt(img, x, y, 0.3f + dlg_z, &tint, sc, sc);
}

/* Undertale-style box: 2 px white border + black interior, all with the given alpha; text goes on it at z = 0.5 */
static void draw_box_a(float x, float y, float w, float h, int alpha) {
    if (alpha <= 0) return;
    if (alpha > 255) alpha = 255;
    u32 wc = C2D_Color32(255, 255, 255, (u8)alpha), kc = C2D_Color32(0, 0, 0, (u8)alpha);
    C2D_DrawRectSolid(x, y, 0.45f + dlg_z, w, 2, wc);                    /* top    */
    C2D_DrawRectSolid(x, y + h - 2, 0.45f + dlg_z, w, 2, wc);            /* bottom */
    C2D_DrawRectSolid(x, y + 2, 0.45f + dlg_z, 2, h - 4, wc);            /* left   */
    C2D_DrawRectSolid(x + w - 2, y + 2, 0.45f + dlg_z, 2, h - 4, wc);    /* right  */
    C2D_DrawRectSolid(x + 2, y + 2, 0.45f + dlg_z, w - 4, h - 4, kc);    /* fill   */
}

/* ---------- word wrapping ---------- */
typedef struct { size_t off, len; } Line;
typedef struct { Line *a; int n, cap; } Lines;

static void addl(Lines *L, size_t off, size_t len) {
    if (L->n == L->cap) {
        int nc = L->cap ? L->cap * 2 : 256;
        Line *t = realloc(L->a, (size_t)nc * sizeof(Line));
        if (!t) return;
        L->a = t; L->cap = nc;
    }
    L->a[L->n].off = off; L->a[L->n].len = len; L->n++;
}

static void wrap(const char *t, size_t tl, float maxw, float sc, Lines *L) {
    L->n = 0;
    size_t i = 0;
    while (i <= tl) {
        size_t pe = i;
        while (pe < tl && t[pe] != '\n') pe++;
        if (pe == i) addl(L, i, 0);
        else {
            size_t s = i;
            while (s < pe) {
                float w = 0; size_t j = s, lsp = 0; bool hs = false; unsigned cp;
                while (j < pe) {
                    int l = u8dec(t + j, &cp);
                    float cw = cpw(cp) * sc;
                    if (w + cw > maxw && j > s) break;
                    w += cw;
                    if (cp == ' ') { lsp = j; hs = true; }
                    j += (size_t)l;
                }
                if (j < pe && t[j] == ' ') { addl(L, s, j - s); s = j + 1; }
                else if (j < pe && hs && lsp > s) { addl(L, s, lsp - s); s = lsp + 1; }
                else { addl(L, s, j - s); s = j; }
                while (s < pe && t[s] == ' ') s++;
            }
        }
        i = pe + 1;
    }
}

static Lines sl;   /* scratch for short strings */
static float draw_wrapped(const char *s, float x, float y, float maxw, float sc, u32 col, int maxl) {
    wrap(s, strlen(s), maxw, sc, &sl);
    float lh = LH1 * sc;
    for (int i = 0; i < sl.n && i < maxl; i++) { Tn(s + sl.a[i].off, sl.a[i].len, x, y, sc, col); y += lh; }
    return y;
}

/* ================= frames & input ================= */
static void frame_begin(void) {
    C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
    C2D_TextBufClear(tb);
    C2D_TargetClear(rt_top, C_BG);
    C2D_TargetClear(rt_bot, C_BG);
}
static void on_top(void) { C2D_SceneBegin(rt_top); }
static void on_bot(void) { C2D_SceneBegin(rt_bot); }
static const char *const DIM_NAME[4] = {"Off", "25%", "50%", "70%"};
static const char *dim_name(int i) { return (i & 3) == 0 ? TR("Off", "Apagada") : DIM_NAME[i & 3]; }
static const u8 DIM_ALPHA[4] = {0, 64, 128, 178};
static int dim_toast;                   /* frames left of the "Dimmer: XX%" toast in the reader */
static void dim_cycle(bool toast) {     /* callers save with theme_save() */
    dimmer_level = (dimmer_level + 1) & 3;
    if (toast) dim_toast = 75;
}
static void frame_end(void) {
    if (dimmer_level > 0 && dimmer_level < 4) {          /* Night Dimmer: translucent black over both screens, above everything */
        u32 c = C2D_Color32(0, 0, 0, DIM_ALPHA[dimmer_level]);
        C2D_SceneBegin(rt_top);
        C2D_DrawRectSolid(0, 0, 0.99f, 400, 240, c);
        C2D_SceneBegin(rt_bot);
        C2D_DrawRectSolid(0, 0, 0.99f, 320, 240, c);
    }
    C3D_FrameEnd(0);
}

static u32 kd, kh, ku, kr;
static int sx, sy, lx, ly, tapx, tapy, drag_dy, drag_dx;
static bool moved, tap;

static void poll(void) {
    hidScanInput();
    kd = hidKeysDown(); kh = hidKeysHeld(); ku = hidKeysUp(); kr = hidKeysDownRepeat();
    tap = false; drag_dy = 0; drag_dx = 0;
    touchPosition t;
    if (kd & KEY_TOUCH) { hidTouchRead(&t); sx = lx = t.px; sy = ly = t.py; moved = false; }
    else if (kh & KEY_TOUCH) {
        hidTouchRead(&t);
        if (abs((int)t.px - sx) > 8 || abs((int)t.py - sy) > 8) moved = true;
        if (moved) { drag_dy = (int)t.py - ly; drag_dx = (int)t.px - lx; }
        lx = t.px; ly = t.py;
    }
    if ((ku & KEY_TOUCH) && !moved) { tap = true; tapx = lx; tapy = ly; }
}

static void busy(const char *m) {
    for (int i = 0; i < 2; i++) {
        frame_begin();
        on_top();
        Tc(m, 200, 95, 0.6f, C_FG);
        Tc(TR("Hold B to cancel", "Mantén B para cancelar"), 200, 130, 0.45f, C_DIM);
        on_bot();
        frame_end();
    }
}

/* Loading-screen Chocko cameo: only appears once a download has been running for 30 s.
   net_get() (net.c, declared in ao3.h) is wrapped below so every download start records load_t0 and resets the cameo. */
#define LOAD_CHOCKO_MS   30000ULL
#define LOAD_FADE_FRAMES 25.0f                 /* same fade length as the tutorial (TUT_FADE_FRAMES) */
#define LOAD_MSG         "Sorry for the loading times..."
#define LOAD_MSG_ES      "Perdón por los tiempos de carga..."
static u64   load_t0;                          /* osGetTime() when the current download began */
static float load_chocko_alpha;                /* 0..255 */
static int   load_chocko_chars;                /* non-space characters of LOAD_MSG revealed so far */
static int   load_chocko_tick;                 /* typewriter frame counter */
static u64   load_last_t;                      /* osGetTime() of the previous cameo update (0 = cameo not started yet) */
static float load_frame_acc;                   /* leftover fraction of a 60 fps frame */

static void load_cameo_reset(void) {
    load_t0 = osGetTime();
    load_chocko_alpha = 0.0f;
    load_chocko_chars = 0;
    load_chocko_tick = 0;
    load_last_t = 0;
    load_frame_acc = 0.0f;
}
#define net_get(...) (load_cameo_reset(), net_get(__VA_ARGS__))

/* Live download progress, called from net.c (~every 50 ms) while a page is downloading.
   Draws a bar + spinner on the bottom screen using the current theme colours.
   After 30 s Chocko + his dialogue box appear on the top screen, same style as the tutorial. */
static void on_net_progress(long dlnow, long dltotal) {
    static u64 last_draw = 0;                      /* throttle: a SYNCDRAW frame blocks libcurl, so redraw at most every 50 ms (~20 FPS) */
    u64 now = osGetTime();
    if (now - last_draw < 50ULL) return;
    last_draw = now;

    C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
    C2D_TextBufClear(tb);
    C2D_TargetClear(rt_top, C_BG);
    C2D_TargetClear(rt_bot, C_BG);

    const u64 elapsed = now - load_t0;

    /* top screen: plain title so it doesn't show a stale image */
    on_top();
    Tc(TR("Loading...", "Cargando..."), 200, 95, 0.6f, C_FG);

    if (elapsed >= LOAD_CHOCKO_MS && !cfg.reader_bot) {
        /* progress in 60 fps "frames" (this callback runs ~every 50 ms) so fade + typewriter match the tutorial's speed */
        if (!load_last_t) { load_last_t = now; load_frame_acc = 0.0f; }
        load_frame_acc += (float)(now - load_last_t) / 16.667f;
        load_last_t = now;
        int steps = (int)load_frame_acc;
        load_frame_acc -= (float)steps;
        if (steps > 6) steps = 6;
        const char *lmsg = TR(LOAD_MSG, LOAD_MSG_ES);
        const int total = (int)strlen(lmsg);
        int ncp = 0;                                                         /* non-space code points (Spanish has multi-byte letters) */
        for (int i = 0; i < total; ) { unsigned cp; i += u8dec(lmsg + i, &cp); if (cp != ' ') ncp++; }
        while (steps-- > 0) {
            if (load_chocko_alpha < 255.0f) {                                /* fade in (~25 frames), then start talking */
                load_chocko_alpha += 255.0f / LOAD_FADE_FRAMES;
                if (load_chocko_alpha > 255.0f) load_chocko_alpha = 255.0f;
            } else if (load_chocko_chars < ncp) {                            /* typewriter: one character every 2 frames */
                if (++load_chocko_tick % 2 == 0) {
                    load_chocko_chars++;
                    if (load_chocko_chars % 2 == 0) sfx_play(4);             /* typewriter voice click on every 2nd letter */
                }
            }
        }

        int al = (int)(load_chocko_alpha + 0.5f);
        if (al > 255) al = 255;
        u32 white = C2D_Color32(255, 255, 255, (u8)al);
        draw_chocko_at(5, 12.0f, 76.0f, al);
        C2D_DrawRectSolid(0, 160, 0.4f, 400, 80, C_BG);                      /* hides Chocko below the box (works while fading) */
        draw_box_a(8, 160, 384, 72, al);

        int shown = 0, nb = 0;                                               /* bytes of LOAD_MSG holding the first load_chocko_chars non-space chars */
        while (nb < total && shown < load_chocko_chars) {
            unsigned cp;
            int l = u8dec(lmsg + nb, &cp);
            if (cp != ' ') shown++;
            nb += l;
        }
        if (nb > 0) {
            char b[64];
            if (nb >= (int)sizeof b) nb = (int)sizeof b - 1;
            memcpy(b, lmsg, (size_t)nb); b[nb] = 0;
            T(b, 20.0f, 172.0f, 0.5f, white);
        }
    }

    /* bottom screen: bar frame (w = 240, h = 16), centered */
    on_bot();
    const float bw = 240.0f, bh = 16.0f;
    const float bx = (320.0f - bw) / 2.0f, by = 110.0f;
    C2D_DrawRectSolid(bx - 2, by - 2, 0.3f, bw + 4, bh + 4, C_FG);   /* border */
    C2D_DrawRectSolid(bx, by, 0.35f, bw, bh, C_BTN);                 /* track  */

    char msg[64];
    long kb = dlnow > 0 ? dlnow / 1024 : 0;
    if (dltotal > 0) {
        long long p = ((long long)dlnow * 100) / dltotal;
        int pct = p < 0 ? 0 : p > 100 ? 100 : (int)p;
        C2D_DrawRectSolid(bx, by, 0.4f, bw * pct / 100.0f, bh, C_ACC);
        snprintf(msg, sizeof msg, TR("Loading... %d%% (%ld KB)", "Cargando... %d%% (%ld KB)"), pct, kb);
    } else {
        /* chunked transfer: smooth bouncing indicator + rotating spinner */
        static const char spin[4] = {'|', '/', '-', '\\'};
        float ph = (float)(now % 1600ULL) / 800.0f;                  /* 0..2 */
        float t = ph <= 1.0f ? ph : 2.0f - ph;                       /* 0..1..0 */
        t = t * t * (3.0f - 2.0f * t);                               /* ease in/out */
        const float iw = 60.0f;
        C2D_DrawRectSolid(bx + t * (bw - iw), by, 0.4f, iw, bh, C_ACC);
        snprintf(msg, sizeof msg, TR("%c Loading... %ld KB", "%c Cargando... %ld KB"), spin[(now / 100ULL) % 4], kb);
    }
    Tc(msg, 160, by - 30, 0.5f, C_FG);
    const char *nst = net_get_status();                              /* e.g. "AO3 busy — auto-retrying in 42s (B: cancel)" */
    if (nst && nst[0] != '\0') Tc(nst, 160, by - 15, 0.4f, C_ACC);
    Tc(TR("Hold B to cancel", "Mantén B para cancelar"), 160, by + bh + 12, 0.45f, C_DIM);

    C2D_TextBufClear(tb);
    C3D_FrameEnd(0);
}

static void notice(const char *title, const char *msg) {
    app_log("%s: %s", title, msg);                   /* no-op unless Error Log is ON */
    while (aptMainLoop()) {
        poll();
        frame_begin();
        on_top();
        Tc(title, 200, 40, 0.7f, C_ACC);
        draw_wrapped(msg, 20, 90, 360, 0.5f, C_FG, 7);
        on_bot();
        Tc(TR("Tap or press A", "Toca o pulsa A"), 160, 110, 0.5f, C_DIM);
        frame_end();
        if ((kd & (KEY_A | KEY_B)) || tap) return;
    }
}

static bool ask(const char *hint, char *buf, size_t cap, bool allow_empty) {
    SwkbdState s;
    swkbdInit(&s, SWKBD_TYPE_NORMAL, 2, (int)cap - 1);
    swkbdSetHintText(&s, hint);
    if (!allow_empty) swkbdSetValidation(&s, SWKBD_NOTEMPTY_NOTBLANK, 0, 0);
    buf[0] = 0;
    return swkbdInputText(&s, buf, cap) == SWKBD_BUTTON_CONFIRM;
}

/* Blocking picker: D-pad + A, or tap. Up to 6 options; a "Back" button is added.
   Returns the chosen index, or -1 for Back / B. `extra` can draw on the top screen. */
static int choose(const char *title, const char *hint, const char *const *labels, int n, int sel, void (*extra)(void)) {
    if (n > 6) n = 6;
    Btn b[7];
    int bh = n > 4 ? 30 : 40, step = n > 4 ? 33 : 46;      /* more than 4 options: compact buttons */
    for (int i = 0; i <= n; i++) b[i] = (Btn){8, 8 + i * step, 304, bh, i < n ? labels[i] : TR("Back", "Atrás")};
    int total = n + 1;
    if (sel < 0 || sel >= total) sel = 0;
    while (aptMainLoop()) {
        poll();
        int old = sel;
        if ((kr & KEY_DDOWN) && sel < total - 1) sel++;
        if ((kr & KEY_DUP) && sel > 0) sel--;
        if (sel != old) sfx_play(0);
        frame_begin();
        on_top();
        C2D_DrawRectSolid(0, 0, 0.3f, 400, 22, C_ACC);
        Tfit(title, 8, 2, 384, 0.5f, C_ONACC);
        draw_wrapped(hint, 8, 30, 384, 0.5f, C_FG, 3);
        if (extra) extra();
        on_bot();
        for (int i = 0; i < total; i++) draw_btn(&b[i], 0.5f, i == sel);
        frame_end();
        if (kd & KEY_B) { sfx_play(2); return -1; }
        if (kd & KEY_A) { if (sel == n) sfx_play(2); return sel == n ? -1 : sel; }
        if (tap) for (int i = 0; i < total; i++) if (hit(&b[i], tapx, tapy)) {
            if (i == n) sfx_play(2);
            return i == n ? -1 : i;
        }
    }
    return -1;
}

/* ---------- theme colour customisation ---------- */
static bool ask_hex(const char *hint, const char *init, char *buf, size_t cap) {
    SwkbdState s;
    swkbdInit(&s, SWKBD_TYPE_NORMAL, 2, 7);                 /* "#RRGGBB" */
    swkbdSetHintText(&s, hint);
    swkbdSetInitialText(&s, init);
    swkbdSetValidation(&s, SWKBD_NOTEMPTY_NOTBLANK, 0, 0);
    buf[0] = 0;
    return swkbdInputText(&s, buf, cap) == SWKBD_BUTTON_CONFIRM;
}

static void theme_preview(void) {
    T(TR("Preview", "Vista previa"), 8, 88, 0.45f, C_DIM);
    T(TR("The quick brown fox jumps over the lazy dog.", "El veloz murciélago hindú comía feliz cardillo y kiwi."), 8, 106, 0.5f, C_FG);
    T(TR("Secondary text looks like this.", "El texto secundario se ve así."), 8, 126, 0.45f, C_DIM);
    Btn a = {8, 152, 180, 36, TR("Normal button", "Botón normal")}, c = {204, 152, 188, 36, TR("Selected (cursor)", "Seleccionado (cursor)")};
    draw_btn(&a, 0.45f, false);
    draw_btn(&c, 0.45f, true);
}

static void edit_color(int which) {
    static const char *hints[3] = {"Background color (#RRGGBB)", "Text color (#RRGGBB)", "Cursor / accent color (#RRGGBB)"};
    static const char *hints_es[3] = {"Color de fondo (#RRGGBB)", "Color del texto (#RRGGBB)", "Color del cursor / acento (#RRGGBB)"};
    if (!th_custom) { th_bg = e_bg; th_fg = e_fg; th_acc = e_acc; }   /* start from what is showing now */
    u32 *dst = which == 0 ? &th_bg : which == 1 ? &th_fg : &th_acc;
    char cur[8];
    snprintf(cur, sizeof cur, "#%06X", (unsigned)*dst);
    for (;;) {
        char buf[16]; u32 v;
        if (!ask_hex(TR(hints[which], hints_es[which]), cur, buf, sizeof buf)) return;
        if (parse_hex(buf, &v)) {
            *dst = v;
            th_custom = true;
            theme();
            theme_save();
            return;
        }
        notice(TR("Invalid color", "Color no válido"), TR("Enter exactly 6 hex digits, like #1A2B3C.", "Introduce exactamente 6 dígitos hexadecimales, como #1A2B3C."));
    }
}

/* Saves the colours in use right now as sdmc:/3ds/ao3/themes/theme_NNN.json; fname gets the file name. */
static bool theme_export_json(char *fname, size_t cap) {
    mkdir(THEME_DIR, 0777);
    char path[160];
    bool found = false;
    for (int i = 1; i <= 999 && !found; i++) {
        snprintf(fname, cap, "theme_%03d.json", i);
        snprintf(path, sizeof path, THEME_DIR "/%s", fname);
        FILE *t = fopen(path, "rb");
        if (t) fclose(t); else found = true;
    }
    if (!found) return false;
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    fprintf(f, "{\n  \"name\": \"%.*s\",\n  \"background\": \"#%06X\",\n  \"text\": \"#%06X\",\n  \"accent\": \"#%06X\"\n}\n",
            (int)strlen(fname) - 5, fname, (unsigned)e_bg, (unsigned)e_fg, (unsigned)e_acc);
    fclose(f);
    return true;
}

/* finds "key": "#RRGGBB" in a JSON text (first matching key of the list wins) */
static bool json_hex(const char *js, const char *k1, const char *k2, u32 *out) {
    const char *keys[2] = {k1, k2};
    for (int i = 0; i < 2; i++) {
        char pat[32];
        snprintf(pat, sizeof pat, "\"%s\"", keys[i]);
        const char *p = strstr(js, pat);
        if (!p) continue;
        p += strlen(pat);
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p != ':') continue;
        p++;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (*p != '"') continue;
        p++;
        char tmp[16]; int n = 0;
        while (*p && *p != '"' && n < 15) tmp[n++] = *p++;
        tmp[n] = 0;
        if (parse_hex(tmp, out)) return true;
    }
    return false;
}

/* Lists the .json files in sdmc:/3ds/ao3/themes/ and loads the chosen palette. */
static void theme_import_json(void) {
    static char fl[MAXFILES][64];
    int n = list_ext(THEME_DIR, ".json", fl, MAXFILES);
    if (n <= 0) {
        notice(TR("No themes found", "No hay temas"), TR("Put .json theme files in sdmc:/3ds/ao3/themes/ (or use Export Theme first).", "Pon archivos de tema .json en sdmc:/3ds/ao3/themes/ (o usa primero Exportar tema)."));
        return;
    }
    int start = 0, pick = -1;
    while (pick < 0) {
        int rem = n - start;
        bool more = rem > 4;
        int cnt = more ? 3 : rem;
        char lab[4][40];
        const char *labels[4];
        for (int i = 0; i < cnt; i++) {
            snprintf(lab[i], sizeof lab[i], "%.34s", fl[start + i]);
            labels[i] = lab[i];
        }
        if (more) { labels[3] = TR("More files...", "Más archivos..."); cnt = 4; }
        int c = choose(TR("Import Theme (.json)", "Importar tema (.json)"), TR("Pick a theme file from sdmc:/3ds/ao3/themes/.", "Elige un archivo de tema de sdmc:/3ds/ao3/themes/."), labels, cnt, 0, theme_preview);
        if (c < 0) return;
        if (more && c == 3) { start += 3; continue; }
        pick = start + c;
    }
    char path[160], js[2048];
    snprintf(path, sizeof path, THEME_DIR "/%s", fl[pick]);
    FILE *f = fopen(path, "rb");
    if (!f) { notice(TR("Import failed", "Error al importar"), TR("Couldn't open that file.", "No se pudo abrir ese archivo.")); return; }
    size_t len = fread(js, 1, sizeof js - 1, f);
    fclose(f);
    js[len] = 0;
    u32 bg, fg, ac;
    if (!json_hex(js, "background", "bg", &bg) || !json_hex(js, "text", "fg", &fg) || !json_hex(js, "accent", "acc", &ac)) {
        notice(TR("Import failed", "Error al importar"), TR("The file needs \"background\", \"text\" and \"accent\" values like \"#RRGGBB\".", "El archivo necesita valores \"background\", \"text\" y \"accent\" como \"#RRGGBB\"."));
        return;
    }
    th_bg = bg; th_fg = fg; th_acc = ac;
    th_custom = true;
    theme();
    theme_save();
    notice(TR("Theme imported", "Tema importado"), fl[pick]);
}

static void theme_menu(void) {
    int sel = 0;
    for (;;) {
        char l0[40], l1[40], l2[40];
        snprintf(l0, sizeof l0, TR("Background: #%06X", "Fondo: #%06X"), (unsigned)e_bg);
        snprintf(l1, sizeof l1, TR("Text: #%06X", "Texto: #%06X"), (unsigned)e_fg);
        snprintf(l2, sizeof l2, TR("Cursor/Accent: #%06X", "Cursor/Acento: #%06X"), (unsigned)e_acc);
        const char *labels[6] = {l0, l1, l2, TR("Reset to Default", "Restablecer"), TR("Export Theme (.json)", "Exportar tema (.json)"), TR("Import Theme (.json)", "Importar tema (.json)")};
        sel = choose(TR("Customize Theme Colors", "Personalizar colores"), TR("Pick a color to change, then type a #RRGGBB hex code. Or export / import a .json theme.", "Elige un color para cambiarlo y escribe un código hexadecimal #RRGGBB. O exporta / importa un tema .json."),
                     labels, 6, sel, theme_preview);
        if (sel < 0) return;
        if (sel < 3) edit_color(sel);
        else if (sel == 3) {
            th_custom = false;
            th_bg = 0xFBF7EC; th_fg = 0x222222; th_acc = 0x990000;
            theme();
            theme_save();
        } else if (sel == 4) {
            char fn[48], msg[160];
            if (theme_export_json(fn, sizeof fn)) {
                snprintf(msg, sizeof msg, TR("Saved as %s in sdmc:/3ds/ao3/themes/", "Guardado como %s en sdmc:/3ds/ao3/themes/"), fn);
                notice(TR("Theme exported", "Tema exportado"), msg);
            } else notice(TR("Export failed", "Error al exportar"), TR("Couldn't write to sdmc:/3ds/ao3/themes/.", "No se pudo escribir en sdmc:/3ds/ao3/themes/."));
        } else theme_import_json();
    }
}

/* ================= generic list widget ================= */
typedef struct { Item *it; int n, sel, top; } LC;
typedef enum { LA_NONE, LA_OPEN, LA_BACK, LA_PREV, LA_NEXT } LA;

static Btn lf[3] = {{0, FOOT_Y, 104, 36, "Back"}, {108, FOOT_Y, 104, 36, "< Prev"}, {216, FOOT_Y, 104, 36, "Next >"}};
static float lacc;

static void row_sub(const Item *i, char *o, size_t c) {
    if (i->kind == K_WORK) snprintf(o, c, "%s | %s", i->sub, i->info);
    else snprintf(o, c, "%s", i->info);
}

static void list_draw_bottom(LC *l, const char *title, bool paged, int page) {
    lf[0].l = TR("Back", "Atrás"); lf[1].l = TR("< Prev", "< Ant."); lf[2].l = TR("Next >", "Sig. >");
    on_bot();
    C2D_DrawRectSolid(0, 0, 0.3f, 320, LIST_Y, C_ACC);
    char b[96];
    if (!paged) snprintf(b, sizeof b, "%d/%d", l->n ? l->sel + 1 : 0, l->n);
    else snprintf(b, sizeof b, "p.%d  %d/%d", page, l->n ? l->sel + 1 : 0, l->n);
    float bw = tw(b, 0.45f);
    Tfit(title, 6, 4, 308 - bw - 6, 0.5f, C_ONACC);
    T(b, 314 - bw, 5, 0.45f, C_ONACC);
    for (int r = 0; r < ROWS; r++) {
        int i = l->top + r;
        if (i >= l->n) break;
        float y = LIST_Y + r * ROW_H;
        bool s = (i == l->sel);
        if (s) C2D_DrawRectSolid(0, y, 0.3f, 320, ROW_H, C_ACC);
        Tfit(l->it[i].title, 6, y + 1, 308, 0.5f, s ? C_ONACC : C_FG);
        char sub[160]; row_sub(&l->it[i], sub, sizeof sub);
        Tfit(sub, 6, y + 16, 308, 0.4f, s ? C_ONACC : C_DIM);
    }
    for (int i = 0; i < 3; i++) draw_btn(&lf[i], 0.5f, false);
}

static LA list_input(LC *l) {
    int maxtop = l->n > ROWS ? l->n - ROWS : 0;
    if (kd & KEY_TOUCH) lacc = 0;
    if (moved && (kh & KEY_TOUCH) && sy < FOOT_Y) {           /* drag to scroll */
        lacc += drag_dy;
        while (lacc >= ROW_H) { if (l->top > 0) l->top--; lacc -= ROW_H; }
        while (lacc <= -ROW_H) { if (l->top < maxtop) l->top++; lacc += ROW_H; }
    }
    if (kr & (KEY_DDOWN | KEY_DUP)) {
        int old = l->sel;
        if ((kr & KEY_DDOWN) && l->sel < l->n - 1) l->sel++;
        if ((kr & KEY_DUP) && l->sel > 0) l->sel--;
        if (l->sel != old) sfx_play(0);
        if (l->sel < l->top) l->top = l->sel;
        if (l->sel >= l->top + ROWS) l->top = l->sel - ROWS + 1;
    }
    if ((kd & KEY_A) && l->n) return LA_OPEN;
    if (kd & KEY_B) { sfx_play(2); return LA_BACK; }
    if (kd & KEY_L) return LA_PREV;
    if (kd & KEY_R) return LA_NEXT;
    if (tap) {
        for (int i = 0; i < 3; i++) if (hit(&lf[i], tapx, tapy)) {
            if (i == 0) sfx_play(2);
            return i == 0 ? LA_BACK : i == 1 ? LA_PREV : LA_NEXT;
        }
        if (tapy >= LIST_Y && tapy < FOOT_Y) {
            int i = l->top + (tapy - LIST_Y) / ROW_H;
            if (i < l->n) {
                bool second = (i == l->sel);
                l->sel = i;
                if (second || l->it[i].kind != K_WORK) return LA_OPEN;   /* works: 1st tap previews, 2nd opens */
            }
        }
    }
    return LA_NONE;
}

static void draw_top_item(const Item *it, const char *hdr, int idx, int n) {
    on_top();
    C2D_DrawRectSolid(0, 0, 0.3f, 400, 22, C_ACC);
    char b[160];
    if (n > 0) snprintf(b, sizeof b, "%s  (%d/%d)", hdr, idx + 1, n); else snprintf(b, sizeof b, "%s", hdr);
    Tfit(b, 8, 2, 384, 0.5f, C_ONACC);
    if (!it) return;
    float y = draw_wrapped(it->title, 8, 28, 384, 0.55f, C_FG, 2) + 2;
    if (it->kind == K_WORK) {
        char l[160];
        snprintf(l, sizeof l, TR("by %s", "por %s"), it->sub);
        Tfit(l, 8, y, 384, 0.45f, C_ACC); y += LH1 * 0.45f + 1;
        if (it->fandom[0]) { Tfit(it->fandom, 8, y, 384, 0.4f, C_DIM); y += LH1 * 0.4f + 1; }
        Tfit(it->info, 8, y, 384, 0.4f, C_DIM); y += LH1 * 0.4f + 6;
        if (it->summary[0]) draw_wrapped(it->summary, 8, y, 384, 0.42f, C_FG, 9);
    } else if (it->info[0]) Tfit(it->info, 8, y, 384, 0.45f, C_DIM);
}

/* ================= app state ================= */
typedef enum { S_MENU, S_LIST, S_WORK, S_CHAPS, S_READ, S_SET, S_QA, S_SEARCH } Screen;
#define S_HOME S_MENU                  /* the main menu */
typedef enum { P_WORKS, P_PEOPLE, P_TAGS, P_LOCAL } Parser;
typedef struct { LC lc; char title[64]; char base[300]; Parser parser; int page; bool paged, hnext; } View;

static Screen scr = S_MENU, work_ret = S_MENU;
static View cv, stk[8];
static int sp;
static bool cv_valid;

static Item cw;                        /* current work */
static bool cw_marked, cw_off;
static Item *chs; static int nch; static char chs_for[16];
static char rd_path[96], nav_next[96], nav_prev[96];   /* current chapter path + links from its page */
static int wsel;                                       /* selected button on the work screen */
static int msel;                                       /* selected button on the main menu */
static int ssel;                                       /* selected row on the settings screen */
static LC chc;

static Item last_it; static bool has_last;

/* ---------- Quick Filters (session toggles, used by the search screen and every AO3 works URL we build) ---------- */
static int filter_complete;            /* 0 = all works, 1 = Completed Only (&work_search%5Bcomplete%5D=T) */
static int filter_sort;                /* 0 = revised_at, 1 = kudos_count, 2 = word_count, 3 = hits */
static bool search_ret;                /* the current list came from the search screen: Back returns there instead of the main menu */
static const char *const SORT_COL[4]  = {"revised_at", "kudos_count", "word_count", "hits"};
static const char *const SORT_NAME[4] = {"Date Updated", "Kudos", "Word Count", "Hits"};
static const char *const SORT_NAME_ES[4] = {"Actualización", "Kudos", "Palabras", "Visitas"};

/* appends the active Quick Filters to an AO3 works URL / path (uses ? or & as needed) */
static void add_filters(char *url, size_t cap) {
    size_t n = strlen(url);
    if (n >= cap) return;
    if (filter_complete) {
        snprintf(url + n, cap - n, "%swork_search%%5Bcomplete%%5D=T", strchr(url, '?') ? "&" : "?");
        n = strlen(url);
    }
    snprintf(url + n, cap - n, "%swork_search%%5Bsort_column%%5D=%s", strchr(url, '?') ? "&" : "?", SORT_COL[filter_sort & 3]);
}

static char *text; static size_t tlen;
static Lines rl;
static int top_line, rd_ch;
static float fscale = 0.5f, racc;
static bool dirty; static int savetick;

static void set_work(const Item *w) {
    cw = *w;
    wsel = 0;
    cw_marked = bm_has(cw.id);
    cw_off = off_has(cw.id);
    sfx_play(1);                                       /* opening a fanfic */
}

static void go_menu(void) {
    if (cv_valid) free(cv.lc.it);
    while (sp > 0) free(stk[--sp].lc.it);
    cv_valid = false;
    search_ret = false;
    has_last = last_get(&last_it);
    scr = S_MENU;
}

/* ---------- list views ---------- */
static bool build_view(View *nv, const char *title, const char *base, Parser p, bool paged, int page, const char *filter) {
    memset(nv, 0, sizeof *nv);
    char url[420];
    if (page > 1) snprintf(url, sizeof url, "%s%s%spage=%d", AO3_HOST, base, strchr(base, '?') ? "&" : "?", page);
    else snprintf(url, sizeof url, "%s%s", AO3_HOST, base);
    busy(TR("Loading...", "Cargando..."));
    char err[200];
    char *h = net_get(url, err, sizeof err);
    if (!h) { notice(TR("Network error", "Error de red"), err); return false; }
    int cap = p == P_TAGS ? 1200 : 100;
    Item *arr = malloc((size_t)cap * sizeof(Item));
    if (!arr) { free(h); notice(TR("Error", "Error"), TR("Out of memory.", "Memoria insuficiente.")); return false; }
    int n = p == P_WORKS ? parse_works(h, arr, cap) : p == P_PEOPLE ? parse_people(h, arr, cap) : parse_tags(h, arr, cap, filter);
    nv->hnext = paged && page_has_next(h);
    free(h);
    if (!n) { free(arr); notice(TR("Nothing found", "Sin resultados"), TR("No results on that page.", "No hay resultados en esa página.")); return false; }
    nv->lc.it = arr; nv->lc.n = n;
    snprintf(nv->title, sizeof nv->title, "%s", title);
    snprintf(nv->base, sizeof nv->base, "%s", base);
    nv->parser = p; nv->paged = paged; nv->page = page;
    return true;
}

static void install_view(View nv, bool push) {
    if (cv_valid) {
        if (push && sp < 8) stk[sp++] = cv; else free(cv.lc.it);
    }
    cv = nv; cv_valid = true; scr = S_LIST;
}

static void open_view(const char *title, const char *base, Parser p, bool paged, const char *filter, bool push) {
    View nv;
    if (build_view(&nv, title, base, p, paged, 1, filter)) install_view(nv, push);
}

static void open_local(const char *title, Item *arr, int n) {
    if (!n) { free(arr); notice(TR("Empty", "Vacío"), TR("Nothing here yet.", "Todavía no hay nada aquí.")); return; }
    View nv; memset(&nv, 0, sizeof nv);
    nv.lc.it = arr; nv.lc.n = n; nv.parser = P_LOCAL; nv.page = 1;
    snprintf(nv.title, sizeof nv.title, "%s", title);
    install_view(nv, true);
}

static const struct { const char *name, *path, *es; } MEDIA[] = {
    {"Anime & Manga", "/media/Anime%20*a*%20Manga/fandoms", "Anime y manga"},
    {"Books & Literature", "/media/Books%20*a*%20Literature/fandoms", "Libros y literatura"},
    {"Cartoons & Comics & Graphic Novels", "/media/Cartoons%20*a*%20Comics%20*a*%20Graphic%20Novels/fandoms", "Dibujos, cómics y novelas gráficas"},
    {"Celebrities & Real People", "/media/Celebrities%20*a*%20Real%20People/fandoms", "Celebridades y personas reales"},
    {"Movies", "/media/Movies/fandoms", "Películas"},
    {"Music & Bands", "/media/Music%20*a*%20Bands/fandoms", "Música y bandas"},
    {"Other Media", "/media/Other%20Media/fandoms", "Otros medios"},
    {"Theater", "/media/Theater/fandoms", "Teatro"},
    {"TV Shows", "/media/TV%20Shows/fandoms", "Series de TV"},
    {"Video Games", "/media/Video%20Games/fandoms", "Videojuegos"},
    {"Uncategorized Fandoms", "/media/Uncategorized%20Fandoms/fandoms", "Fandoms sin categoría"},
};

static void open_media(void) {
    int n = (int)(sizeof MEDIA / sizeof MEDIA[0]);
    Item *a = calloc((size_t)n, sizeof(Item));
    if (!a) return;
    for (int i = 0; i < n; i++) {
        a[i].kind = K_MEDIA;
        snprintf(a[i].title, sizeof a[i].title, "%s", TR(MEDIA[i].name, MEDIA[i].es));
        snprintf(a[i].path, sizeof a[i].path, "%s", MEDIA[i].path);
        snprintf(a[i].info, sizeof a[i].info, "%s", TR("Browse fandoms", "Explorar fandoms"));
    }
    open_local(TR("Browse fandoms", "Explorar fandoms"), a, n);
}

static void list_back(void) {
    free(cv.lc.it);
    if (sp > 0) cv = stk[--sp];
    else {
        cv_valid = false;
        if (search_ret) { search_ret = false; scr = S_SEARCH; }   /* back to the search screen we came from */
        else go_menu();
    }
}

static void change_page(int d) {
    View nv;
    if (build_view(&nv, cv.title, cv.base, cv.parser, cv.paged, cv.page + d, NULL)) { free(cv.lc.it); cv = nv; }
}

static void open_item(const Item *it) {
    switch (it->kind) {
    case K_WORK: set_work(it); work_ret = S_LIST; scr = S_WORK; break;
    case K_MEDIA: {
        char f[48];
        if (!ask(TR("Filter fandoms by name (blank = first 1200)", "Filtrar fandoms por nombre (vacío = primeros 1200)"), f, sizeof f, true)) return;
        open_view(it->title, it->path, P_TAGS, false, f, true);
        break; }
    case K_TAG: case K_AUTHOR: {
        char b[300];
        snprintf(b, sizeof b, "%s", it->path);
        add_filters(b, sizeof b);
        open_view(it->title, b, P_WORKS, true, NULL, true);
        break; }
    default: break;
    }
}

/* ---------- chapters / reading ---------- */
static bool ensure_chapters(void) {
    if (chs && !strcmp(chs_for, cw.id)) return true;
    free(chs); chs = NULL; nch = 0; chs_for[0] = 0;
    Item *arr = malloc(600 * sizeof(Item));
    if (!arr) { notice(TR("Error", "Error"), TR("Out of memory.", "Memoria insuficiente.")); return false; }
    int n = off_meta_read(cw.id, arr, 600);
    if (n <= 0) {
        busy(TR("Loading chapter list...", "Cargando lista de capítulos..."));
        char url[160], err[200];
        snprintf(url, sizeof url, AO3_HOST "/works/%s/navigate", cw.id);
        char *h = net_get(url, err, sizeof err);
        if (!h) { free(arr); notice(TR("Network error", "Error de red"), err); return false; }
        n = parse_chapters(h, cw.id, arr, 600);
        free(h);
        if (!n) {                                            /* one-shot */
            memset(&arr[0], 0, sizeof(Item));
            arr[0].kind = K_CHAPTER;
            snprintf(arr[0].title, sizeof arr[0].title, "%s", cw.title);
            snprintf(arr[0].path, sizeof arr[0].path, "/works/%s", cw.id);
            n = 1;
        }
    }
    chs = arr; nch = n;
    snprintf(chs_for, sizeof chs_for, "%s", cw.id);
    return true;
}

/* ONE request: the chapter page itself (never view_full_work, never /navigate). */
static char *fetch_page(const char *path, char *np, size_t nc, char *pp, size_t pc) {
    char url[300], err[200];
    snprintf(url, sizeof url, "%s%s", AO3_HOST, path);
    char *h = net_get(url, err, sizeof err);
    if (!h) { notice(TR("Network error", "Error de red"), err); return NULL; }
    const char *pb = page_problem(h);
    if (pb) { notice(TR("Can't open", "No se puede abrir"), pb); free(h); return NULL; }
    if (np) page_nav(h, np, nc, pp, pc);
    char *t = extract_chapter(h);
    free(h);
    if (!t) notice(TR("Error", "Error"), TR("Couldn't find the story text on that page.", "No se encontró el texto de la historia en esa página."));
    return t;
}
static char *fetch_chapter(int ch) { return fetch_page(chs[ch].path, NULL, 0, NULL, 0); }

/* Logical reader size for the current Reader Screen / Book Mode settings.
   Top = 400x240, Bottom = 320x240; Book Mode swaps width and height (sideways). */
static void rd_geom(int *view_w, int *view_h) {
    int scr_w = cfg.reader_bot ? 320 : 400;
    int scr_h = SH;
    *view_w = cfg.book_mode ? scr_h : scr_w;
    *view_h = cfg.book_mode ? scr_w : scr_h;
}

#define RD_FOOT   12                            /* footer under the story text: small "XX%" label above the 2 px progress bar */
#define RD_NEXT_H 26                            /* height of the "Next Chapter ->" button shown at the end of a chapter */
static bool can_step(int d);
static int rd_foot(void) { return (cfg.book_mode && cfg.reader_bot) ? 0 : RD_FOOT; }   /* the sideways HUD strip already shows the % */

static int rd_rows(void) {
    int vw, vh;
    rd_geom(&vw, &vh);
    int hov = (cfg.book_mode && cfg.reader_bot) ? HUD_STRIP_H : 0;   /* sideways HUD strip sits over the text screen */
    int r = (int)((vh - 10 - hov - rd_foot()) / (LHR * fscale + 1));
    return r < 1 ? 1 : r;
}
/* extra blank rows after the last text line, only when a next chapter exists: room for the "Next Chapter ->" button */
static int rd_tail(void) {
    if (!can_step(1)) return 0;
    return (int)ceilf((float)(RD_NEXT_H + 6) / (LHR * fscale + 1));
}
/* last valid top_line (text end + button room) */
static int rd_span(void) {
    int s = rl.n - rd_rows() + rd_tail();
    return s < 0 ? 0 : s;
}
/* "Next Chapter ->" button in the story screen's logical coordinates (sits just above the footer / sideways HUD strip) */
static Btn rd_next_btn(void) {
    int vw, vh;
    rd_geom(&vw, &vh);
    int hov = (cfg.book_mode && cfg.reader_bot) ? HUD_STRIP_H : 0;
    int w = vw >= 300 ? 180 : 150;
    return (Btn){(vw - w) / 2, vh - 5 - hov - rd_foot() - (RD_NEXT_H + 2), w, RD_NEXT_H,
                 cfg.reader_bot ? TR("Next Chapter ->", "Siguiente capítulo ->") : TR("A: Next Chapter ->", "A: Siguiente capítulo ->")};   /* top screen is not touchable: show the A hint */
}

/* brief "Dimmer: 50%" toast on the reader screen after SELECT */
static void dim_toast_draw(void) {
    if (dim_toast <= 0) return;
    dim_toast--;
    int vw, vh;
    rd_geom(&vw, &vh);
    (void)vh;
    int scr_w = cfg.reader_bot ? 320 : 400;
    char m[48];
    snprintf(m, sizeof m, TR("Dimmer: %s", "Atenuación: %s"), dim_name(dimmer_level));
    C2D_SceneBegin(cfg.reader_bot ? rt_bot : rt_top);
    C3D_Mtx saved;
    if (cfg.book_mode) {
        C2D_ViewSave(&saved);
        C2D_ViewTranslate((float)scr_w, 0.0f);
        C2D_ViewRotate((float)M_PI_2);
    }
    const float bw = 140.0f, bh = 24.0f;
    dlg_z = 0.4f;                                    /* text (0.9) above the box (0.8) */
    btn_box(((float)vw - bw) / 2.0f, 8.0f, bw, bh, 0.8f, 0.0f, C_ACC);
    Tc(m, (float)vw / 2.0f, 8.0f + (bh - LH1 * 0.45f) / 2.0f, 0.45f, C_ONACC);
    dlg_z = 0.0f;
    if (cfg.book_mode) {
        C2D_Flush();
        C2D_ViewRestore(&saved);
    }
}
static long cur_off(void) { return (rl.n && top_line < rl.n) ? (long)rl.a[top_line].off : 0; }
static void clamp_top(void) {
    int mt = rd_span();
    if (top_line > mt) top_line = mt;
    if (top_line < 0) top_line = 0;
}
static void rewrap(long off) {
    int vw, vh;
    rd_geom(&vw, &vh);
    wrap_font = 1;                                       /* story text is measured with the reader font */
    wrap(text, tlen, (float)(vw - 20) * 0.97f, fscale, &rl);
    wrap_font = 0;
    rd_wrap_vw = vw; rd_wrap_vh = vh;
    if (off == LONG_MAX) top_line = rl.n;
    else { top_line = 0; for (int i = 0; i < rl.n; i++) { if ((long)rl.a[i].off <= off) top_line = i; else break; } }
    clamp_top();
}

static bool have_list(void) { return chs && !strcmp(chs_for, cw.id); }

static bool show_text(char *raw, const char *title, int idx, const char *path, long off) {
    size_t hl = strlen(title) + 8;
    char *t = malloc(hl + strlen(raw) + 1);
    if (!t) { free(raw); notice(TR("Error", "Error"), TR("Out of memory.", "Memoria insuficiente.")); return false; }
    int k = snprintf(t, hl, "%s\n\n", title);
    strcpy(t + k, raw);
    free(raw);
    free(text);
    text = t; tlen = strlen(t); rd_ch = idx;
    snprintf(rd_path, sizeof rd_path, "%s", path);
    rewrap(off);
    prog_set(cw.id, rd_ch, cur_off(), rd_path);
    last_set(&cw);
    dirty = false; racc = 0;
    scr = S_READ;
    return true;
}

/* chapter from the full chapter list (list already loaded) */
static bool open_chapter(int ch, long off) {
    char *raw = NULL;
    sfx_play(1);                                          /* opening a fanfic */
    if (!off_chapter_read(cw.id, ch, &raw)) {
        busy(TR("Loading chapter...", "Cargando capítulo..."));
        raw = fetch_page(chs[ch].path, NULL, 0, NULL, 0);
        if (!raw) return false;
        sfx_play(3);                                      /* download finished */
    }
    return show_text(raw, chs[ch].title, ch, chs[ch].path, off);
}

/* chapter without a list: prev/next come from the page's own links */
static bool open_linear(const char *path0, int idx, long off) {
    char path[96], np[96], pp[96], title[128];
    snprintf(path, sizeof path, "%s", path0);
    sfx_play(1);                                          /* opening a fanfic */
    busy(TR("Loading chapter...", "Cargando capítulo..."));
    char *raw = fetch_page(path, np, sizeof np, pp, sizeof pp);
    if (!raw) return false;
    sfx_play(3);                                          /* download finished */
    if (np[0] || pp[0] || idx > 0) snprintf(title, sizeof title, TR("Chapter %d", "Capítulo %d"), idx + 1);
    else snprintf(title, sizeof title, "%s", cw.title);
    if (!show_text(raw, title, idx, path, off)) return false;
    snprintf(nav_next, sizeof nav_next, "%s", np);
    snprintf(nav_prev, sizeof nav_prev, "%s", pp);
    return true;
}

static bool can_step(int d) {
    if (have_list()) { int i = rd_ch + d; return i >= 0 && i < nch; }
    return d > 0 ? nav_next[0] != 0 : nav_prev[0] != 0;
}
static bool step_chapter(int d, long off) {
    if (!can_step(d)) return false;
    if (have_list()) return open_chapter(rd_ch + d, off);
    char path[96];
    snprintf(path, sizeof path, "%s", d > 0 ? nav_next : nav_prev);
    return open_linear(path, rd_ch + d, off);
}

static void open_chapter_list(void) {
    if (!ensure_chapters()) return;
    int ch = 0; long off = 0;
    prog_get(cw.id, &ch, &off);
    chc.it = chs; chc.n = nch; chc.sel = (ch >= 0 && ch < nch) ? ch : 0;
    chc.top = chc.sel > ROWS - 1 ? chc.sel - ROWS + 1 : 0;
    scr = S_CHAPS;
}

/* "Continue Reading" from the main menu. Never requests /works/<id> (AO3 redirects it and rate-limits). */
static void do_read(void) {
    int ch = 0; long off = 0; char path[96] = "";
    bool has = prog_get(cw.id, &ch, &off);
    if (cw_off && !ensure_chapters()) return;
    if (has && have_list() && ch >= 0 && ch < nch) { open_chapter(ch, off); return; }
    if (has && prog_path(cw.id, path, sizeof path) && strstr(path, "/chapters/")) { open_linear(path, ch, off); return; }
    open_chapter_list();
}

static void save_offline(void) {
    if (!ensure_chapters()) return;
    for (int i = 0; i < nch; i++) {
        char m[64];
        snprintf(m, sizeof m, TR("Saving chapter %d of %d", "Guardando capítulo %d de %d"), i + 1, nch);
        busy(m);
        char *t = NULL;
        if (off_chapter_read(cw.id, i, &t)) { free(t); continue; }
        t = fetch_chapter(i);
        if (!t) return;
        off_chapter_write(cw.id, i, t);
        free(t);
        if (i + 1 < nch) {
            svcSleepThread(1500000000LL);                    /* be polite to AO3 */
            hidScanInput();
            if (hidKeysHeld() & KEY_B) { notice(TR("Stopped", "Detenido"), TR("Save cancelled. Partial chapters are kept.", "Guardado cancelado. Se conservan los capítulos parciales.")); return; }
        }
    }
    off_meta_write(&cw, chs, nch);
    cw_off = true;
    notice(TR("Saved", "Guardado"), TR("This work is now available offline.", "Esta obra ya está disponible sin conexión."));
}

/* ================= screens ================= */
static Btn mb[8] = {
    {8, 8, 148, 50, "Search Works"}, {164, 8, 148, 50, "Search Authors"},
    {8, 66, 148, 50, "Browse Fandoms"}, {164, 66, 148, 50, "Search Tags"},
    {8, 124, 148, 50, "Bookmarks"}, {164, 124, 148, 50, "Offline Library"},
    {8, 182, 148, 50, "Continue Reading"}, {164, 182, 148, 50, "Settings"}};

static void menu_labels(void) {
    static const char *const en[8] = {"Search Works", "Search Authors", "Browse Fandoms", "Search Tags", "Bookmarks", "Offline Library", "Continue Reading", "Settings"};
    static const char *const es[8] = {"Buscar por nombre", "Buscar por autor", "Explorar fandoms", "Buscar por etiquetas", "Marcadores", "Biblioteca sin conexión", "Seguir leyendo", "Ajustes"};
    for (int i = 0; i < 8; i++) mb[i].l = TR(en[i], es[i]);
}

static void draw_menu(void) {
    menu_labels();
    on_top();
    C2D_DrawRectSolid(0, 0, 0.3f, 400, 70, C_ACC);
    Tc("Archive of Our Own", 200, 8, 0.8f, C_ONACC);
    Tc(TR("for Nintendo 3DS", "para Nintendo 3DS"), 200, 40, 0.5f, C_ONACC);
    if (has_last) {
        Tc(TR("Continue where you left off:", "Sigue donde lo dejaste:"), 200, 92, 0.45f, C_DIM);
        Tfit(last_it.title, 20, 112, 360, 0.55f, C_FG);
        char b[120]; snprintf(b, sizeof b, TR("by %s", "por %s"), last_it.sub);
        Tfit(b, 20, 134, 360, 0.45f, C_ACC);
    }
    Tc(TR("D-pad + A: select    SELECT: night mode    START: quit", "Cruz + A: elegir    SELECT: modo noche    START: salir"), 200, 214, 0.4f, C_DIM);
    on_bot();
    for (int i = 0; i < 8; i++) draw_btn(&mb[i], 0.5f, i == msel);
}

/* ================= Search screen (S_SEARCH): Quick Filters + Recent Searches ================= */
#define HIST_PATH "sdmc:/3ds/ao3/history.txt"
#define HIST_MAX  8
typedef struct { char type[20]; char q[64]; } Hist;   /* type: "Name", "Author", "Tag:Fandom", "Tag:Character", "Tag:Relationship", "Tag:Freeform" */
static Hist hist[HIST_MAX];
static int nhist;

static const char *const TAG_TYPES[4]  = {"Fandom", "Character", "Relationship", "Freeform"};
static const char *const TAG_LABELS[4] = {"Fandoms", "Characters", "Relationships", "Tropes / Freeform Tags"};
static const char *const TAG_LABELS_ES[4] = {"Fandoms", "Personajes", "Relaciones", "Tropos / Etiquetas libres"};
static const char *const TAG_KIND_ES[4] = {"Fandom", "Personaje", "Relación", "Libre"};

static void hist_load(void) {
    nhist = 0;
    FILE *f = fopen(HIST_PATH, "r");
    if (!f) return;
    char ln[160];
    while (nhist < HIST_MAX && fgets(ln, sizeof ln, f)) {
        ln[strcspn(ln, "\r\n")] = 0;
        char *bar = strchr(ln, '|');
        if (!bar || bar == ln || !bar[1]) continue;
        *bar = 0;
        snprintf(hist[nhist].type, sizeof hist[nhist].type, "%s", ln);
        snprintf(hist[nhist].q, sizeof hist[nhist].q, "%s", bar + 1);
        nhist++;
    }
    fclose(f);
}

static void hist_save(void) {
    FILE *f = fopen(HIST_PATH, "w");
    if (!f) return;
    for (int i = 0; i < nhist; i++) fprintf(f, "%s|%s\n", hist[i].type, hist[i].q);
    fclose(f);
}

/* prepends "<type>|<query>" (deduplicated, newest first, capped at HIST_MAX) and writes history.txt */
static void hist_add(const char *type, const char *q) {
    hist_load();
    int at = -1;
    for (int i = 0; i < nhist; i++)
        if (!strcmp(hist[i].type, type) && !strcasecmp(hist[i].q, q)) { at = i; break; }
    int last = at >= 0 ? at : (nhist < HIST_MAX ? nhist : HIST_MAX - 1);   /* slot that the shift below overwrites */
    if (at < 0 && nhist < HIST_MAX) nhist++;
    for (int i = last; i > 0; i--) hist[i] = hist[i - 1];
    snprintf(hist[0].type, sizeof hist[0].type, "%s", type);
    snprintf(hist[0].q, sizeof hist[0].q, "%s", q);
    hist_save();
}

static void hist_clear(void) {
    nhist = 0;
    hist_save();                                         /* leaves an empty history.txt */
}

static const char *hist_kind(const char *type) {
    if (!strcmp(type, "Name")) return TR("Works", "Obras");
    if (!strcmp(type, "Author")) return TR("Author", "Autor");
    if (!strncmp(type, "Tag:", 4)) {
        for (int i = 0; i < 4; i++) if (!strcmp(type + 4, TAG_TYPES[i])) return TR(TAG_TYPES[i], TAG_KIND_ES[i]);
        return type + 4;
    }
    return type;
}

/* runs one search (new or from history): records it, opens the results with the active Quick Filters */
static void run_search(const char *type, const char *q) {
    char e[200], base[300], t[64];
    hist_add(type, q);
    urlenc(q, e, sizeof e);
    if (!strcmp(type, "Name")) {
        snprintf(base, sizeof base, "/works/search?work_search%%5Bquery%%5D=%s&commit=Search", e);
        add_filters(base, sizeof base);
        snprintf(t, sizeof t, TR("Works: %s", "Obras: %s"), q);
        open_view(t, base, P_WORKS, true, NULL, true);
    } else if (!strcmp(type, "Author")) {
        snprintf(base, sizeof base, "/people/search?people_search%%5Bquery%%5D=%s&commit=Search", e);
        snprintf(t, sizeof t, TR("Authors: %s", "Autores: %s"), q);
        open_view(t, base, P_PEOPLE, true, NULL, true);     /* filters apply when you open the author's works */
    } else if (!strncmp(type, "Tag:", 4)) {
        int k = 0;
        for (int i = 0; i < 4; i++) if (!strcmp(type + 4, TAG_TYPES[i])) k = i;
        snprintf(base, sizeof base, "/tags/search?tag_search%%5Bname%%5D=%s&tag_search%%5Btype%%5D=%s&commit=Search", e, TAG_TYPES[k]);
        snprintf(t, sizeof t, "%s: %s", TR(TAG_LABELS[k], TAG_LABELS_ES[k]), q);
        open_view(t, base, P_TAGS, true, NULL, true);       /* filters apply when you open a tag's works */
    } else return;
    if (scr == S_LIST) search_ret = true;
}

#define SR_ROWS  6                    /* rows visible at once */
#define SR_Y0    4
#define SR_STEP  33
static int search_mode;               /* 0 = works (name), 1 = authors, 2 = tags */
static int srsel, srtop;              /* selected row (sr_n() = Back), first visible row */
static float sracc;
static char srlab[3 + HIST_MAX][48];
static Btn sr_back = {8, 206, 304, 30, "Back"};
static const char *const SR_TITLE[3] = {"Search Works", "Search Authors", "Search Tags"};
static const char *const SR_TITLE_ES[3] = {"Buscar por nombre", "Buscar por autor", "Buscar por etiquetas"};

/* rows: 0 Completed toggle, 1 Sort toggle, 2 New Search..., 3.. Recent Searches */
static int sr_n(void) { return 3 + nhist; }
static Btn sr_btn(int i) { return (Btn){8, SR_Y0 + (i - srtop) * SR_STEP, 292, 30, srlab[i]}; }

static void open_search(int mode) {
    search_mode = mode;
    hist_load();
    srsel = 2; srtop = 0; sracc = 0;
    scr = S_SEARCH;
}

static void sr_labels(void) {
    snprintf(srlab[0], sizeof srlab[0], TR("Completed: %s", "Completados: %s"), filter_complete ? TR("Completed Only", "Solo completados") : TR("All", "Todos"));
    snprintf(srlab[1], sizeof srlab[1], TR("Sort: %s", "Ordenar: %s"), TR(SORT_NAME[filter_sort & 3], SORT_NAME_ES[filter_sort & 3]));
    snprintf(srlab[2], sizeof srlab[2], "%s", TR("New Search...", "Nueva búsqueda..."));
    for (int i = 0; i < nhist; i++)
        snprintf(srlab[3 + i], sizeof srlab[3 + i], "%s: %.28s", hist_kind(hist[i].type), hist[i].q);
}

static void draw_search(void) {
    sr_labels();
    sr_back.l = TR("Back", "Atrás");
    on_top();
    C2D_DrawRectSolid(0, 0, 0.3f, 400, 22, C_ACC);
    Tfit(TR(SR_TITLE[search_mode], SR_TITLE_ES[search_mode]), 8, 2, 384, 0.5f, C_ONACC);
    T(TR("Quick Filters (used for works lists):", "Filtros rápidos (para listas de obras):"), 8, 30, 0.45f, C_DIM);
    T(srlab[0], 8, 30 + LH1 * 0.45f + 2, 0.5f, C_FG);
    T(srlab[1], 8, 30 + LH1 * 0.45f + 2 + LH1 * 0.5f, 0.5f, C_FG);
    const char *help = srsel == 0 ? TR("Completed: toggle between All works and Completed Only.", "Completados: alterna entre Todos y Solo completados.")
                     : srsel == 1 ? TR("Sort: Date Updated, Kudos, Word Count or Hits.", "Ordenar: Actualización, Kudos, Palabras o Visitas.")
                     : srsel == 2 ? TR("New Search: type a new search. It is saved to your Recent Searches.", "Nueva búsqueda: escribe una búsqueda nueva. Se guarda en tus Búsquedas recientes.")
                     : srsel < sr_n() ? TR("Recent Search: runs again right away with the Quick Filters above.", "Búsqueda reciente: se repite al instante con los Filtros rápidos de arriba.")
                     : TR("Back to the main menu.", "Volver al menú principal.");
    draw_wrapped(help, 8, 120, 384, 0.45f, C_FG, 4);
    Tc(TR("A: select    X: clear recent searches    B: back", "A: elegir    X: borrar búsquedas recientes    B: atrás"), 200, 214, 0.4f, C_DIM);

    on_bot();
    int n = sr_n();
    for (int i = srtop; i < srtop + SR_ROWS && i < n; i++) {
        Btn b = sr_btn(i);
        draw_btn(&b, 0.5f, i == srsel);
    }
    draw_btn(&sr_back, 0.5f, srsel == n);
    if (n > SR_ROWS) {                                   /* scroll bar */
        const float th_y = SR_Y0, th_h = SR_ROWS * SR_STEP - 3;
        C2D_DrawRectSolid(308, th_y, 0.3f, 6, th_h, C_BTN);
        float bh = th_h * SR_ROWS / n;
        float by = th_y + (th_h - bh) * (float)srtop / (float)(n - SR_ROWS);
        C2D_DrawRectSolid(308, by, 0.4f, 6, bh, C_ACC);
    }
}

/* "New Search...": asks for the text (and the tag category for tags), then runs it */
static void search_new(void) {
    char q[64], hint[64], type[20];
    if (search_mode == 0) {
        if (!ask(TR("Search works (title, tag, author...)", "Buscar obras (título, etiqueta, autor...)"), q, sizeof q, false)) return;
        snprintf(type, sizeof type, "Name");
    } else if (search_mode == 1) {
        if (!ask(TR("Search authors", "Buscar autores"), q, sizeof q, false)) return;
        snprintf(type, sizeof type, "Author");
    } else {
        const char *tl[4];
        for (int i = 0; i < 4; i++) tl[i] = TR(TAG_LABELS[i], TAG_LABELS_ES[i]);
        int c = choose(TR("Search Tags", "Buscar etiquetas"), TR("Pick which kind of tag to search for.", "Elige qué tipo de etiqueta buscar."), tl, 4, 0, NULL);
        if (c < 0) return;
        snprintf(hint, sizeof hint, TR("Search %s", "Buscar %s"), tl[c]);
        if (!ask(hint, q, sizeof q, false)) return;
        snprintf(type, sizeof type, "Tag:%s", TAG_TYPES[c]);
    }
    run_search(type, q);
}

static void search_activate(int i) {
    if (i == 0) filter_complete = !filter_complete;
    else if (i == 1) filter_sort = (filter_sort + 1) & 3;
    else if (i == 2) search_new();
    else if (i - 3 < nhist) {
        Hist h = hist[i - 3];                            /* copy: run_search() reorders the history */
        run_search(h.type, h.q);
    }
    if (scr == S_SEARCH && i >= 2) { srsel = 2; srtop = 0; }   /* the search just run is now first in the history */
}

static void search_input(void) {
    int n = sr_n();
    if (srsel > n) srsel = n;
    int old = srsel;
    if ((kr & KEY_DUP) && srsel > 0) srsel--;
    if ((kr & KEY_DDOWN) && srsel < n) srsel++;
    if (srsel != old) sfx_play(0);
    if (srsel < n) {
        if (srsel < srtop) srtop = srsel;
        if (srsel >= srtop + SR_ROWS) srtop = srsel - SR_ROWS + 1;
    }
    if (kd & KEY_TOUCH) sracc = 0;
    if (moved && (kh & KEY_TOUCH) && sy < sr_back.y) {   /* drag to scroll */
        int maxtop = n > SR_ROWS ? n - SR_ROWS : 0;
        sracc += drag_dy;
        while (sracc >= SR_STEP) { if (srtop > 0) srtop--; sracc -= SR_STEP; }
        while (sracc <= -SR_STEP) { if (srtop < maxtop) srtop++; sracc += SR_STEP; }
    }
    int h = -1;
    if (tap) {
        for (int i = srtop; i < srtop + SR_ROWS && i < n; i++) {
            Btn b = sr_btn(i);
            if (hit(&b, tapx, tapy)) { h = i; srsel = i; }
        }
        if (hit(&sr_back, tapx, tapy)) { h = n; srsel = n; }
    }
    if (kd & KEY_A) h = srsel;
    if (kd & KEY_B) h = n;
    if (kd & KEY_X) {                                    /* clear Recent Searches (history.txt) */
        hist_clear();
        sfx_play(2);
        n = sr_n();
        srsel = 2; srtop = 0;
        return;
    }
    if (h < 0) return;
    if (h == n) { sfx_play(2); go_menu(); return; }
    search_activate(h);
}

static void menu_action(int i) {
    switch (i) {
    case 0: open_search(0); break;
    case 1: open_search(1); break;
    case 2: open_media(); break;
    case 3: open_search(2); break;
    case 4: { Item *a = malloc(500 * sizeof(Item)); if (a) open_local(TR("Bookmarks", "Marcadores"), a, bm_load(a, 500)); break; }
    case 5: { Item *a = malloc(200 * sizeof(Item)); if (a) open_local(TR("Offline library", "Biblioteca sin conexión"), a, off_list(a, 200)); break; }
    case 6:
        if (!has_last) { notice(TR("Nothing yet", "Aún nada"), TR("Open a story first.", "Abre una historia primero.")); break; }
        set_work(&last_it); work_ret = S_MENU; scr = S_WORK;
        do_read();
        break;
    case 7: scr = S_SET; break;
    }
}

static void menu_input(void) {
    int old = msel;
    if ((kr & KEY_DUP) && msel >= 2) msel -= 2;
    if ((kr & KEY_DDOWN) && msel < 6) msel += 2;
    if ((kr & KEY_DLEFT) && (msel & 1)) msel--;
    if ((kr & KEY_DRIGHT) && !(msel & 1)) msel++;
    if (msel != old) sfx_play(0);
    if (kd & KEY_A) { menu_action(msel); return; }
    if (tap) for (int i = 0; i < 8; i++) if (hit(&mb[i], tapx, tapy)) { msel = i; menu_action(i); break; }
}

/* ---------- Chocko tutorial ---------- */
typedef struct {
    int spr;                       /* Chocko_N sprite index */
    const char *a, *b;             /* normal text (0.50) + optional whispered text (0.36) */
    int hl;                        /* main-menu button highlighted on the bottom screen, -1 = none */
    int next;                      /* next step, or TS_END (writes the flag and fades out) */
    int choice;                    /* 0 = none, 1 = "new here?" choices, 2 = "show me the tutorial?" choices */
    const char *a_es, *b_es;       /* Spanish versions of a / b */
} TStep;

enum { TS_WELCOME, TS_USED, TS_HUH, TS_SKIP, TS_FINE, TS_REALLY, TS_SET, TS_OFF, TS_TAGS, TS_TAGS2, TS_TAGS3,
       TS_AUTH, TS_CONT, TS_BOOK, TS_NAME, TS_FAND, TS_FAND2, TS_BYE };
#define TS_END (-2)

/* main-menu button indices (mb[]): 0 Works/name, 1 Authors, 2 Fandoms, 3 Tags, 4 Bookmarks, 5 Offline, 6 Continue, 7 Settings */
static const TStep TSTEPS[] = {
    [TS_WELCOME] = {0, "Welcome to the A03 port for the 3ds!\nYou're new to this, arent you?\nSomeone ought to teach you how things work around here!", NULL, -1, -1, 1,
                    "¡Bienvenido al port de AO3 para la 3DS!\n¿Eres nuevo por aquí, verdad?\n¡Alguien tiene que enseñarte cómo funcionan las cosas!", NULL},
    [TS_USED]    = {1, "Huh?\nYou've been here before?", NULL, -1, TS_HUH, 0,
                    "¿Eh?\n¿Ya habías estado aquí antes?", NULL},
    [TS_HUH]     = {2, "Well...\nI already had an introduction made for this...", NULL, -1, -1, 2,
                    "Bueno...\nYo ya tenía una introducción preparada para esto...", NULL},
    [TS_SKIP]    = {3, "Alrigth Alrigth,\nGo read your yaoi smuts you freak", NULL, -1, TS_END, 0,
                    "Vale, vale,\nve a leer tus smuts de yaoi, bicho raro", NULL},
    [TS_FINE]    = {4, "Alrrrigth then,\nThats great!", NULL, -1, TS_REALLY, 0,
                    "¡Muuuy bien entonces!\n¡Eso es genial!", NULL},
    [TS_REALLY]  = {4, "I really didnt want you to ignore the super duper cool tutorial I had made!", NULL, -1, TS_SET, 0,
                    "¡Es que no quería que ignoraras el súper mega genial tutorial que preparé!", NULL},
    [TS_SET]     = {0, "Uhm,\nSo over here we have the settings!\nHere you can change things like the background colors, background music, sound effects and other useful toggles!", NULL, 7, TS_OFF, 0,
                    "Ehm,\n¡Aquí tenemos los ajustes!\nAquí puedes cambiar cosas como los colores de fondo, la música, los efectos de sonido y otras opciones útiles.", NULL},
    [TS_OFF]     = {0, "Over here is the offline library!\nFanfics that you downloaded will appear here,\nAs the name suggests, you will be able to read them without internet connection!", NULL, 5, TS_TAGS, 0,
                    "¡Aquí está la biblioteca sin conexión!\nLos fanfics que descargues aparecerán aquí,\n¡y, como su nombre indica, podrás leerlos sin conexión a internet!", NULL},
    [TS_TAGS]    = {0, "This is where you search fanfics by tags!", NULL, 3, TS_TAGS2, 0,
                    "¡Aquí es donde buscas fanfics por etiquetas!", NULL},
    [TS_TAGS2]   = {1, "What are tags? ", "(do you really not know what tags are?...)", 3, TS_TAGS3, 0,
                    "¿Que qué son las etiquetas? ", "(¿de verdad no sabes qué son las etiquetas?...)"},
    [TS_TAGS3]   = {0, "They describe things like tropes, characters, relationships etc!", NULL, 3, TS_AUTH, 0,
                    "¡Describen cosas como tropos, personajes, relaciones, etc.!", NULL},
    [TS_AUTH]    = {0, "Here is where you can search by author", NULL, 1, TS_CONT, 0,
                    "Aquí es donde puedes buscar por autor", NULL},
    [TS_CONT]    = {0, "here is where you can continue reading your last fanfiction rigth where you left it !", NULL, 6, TS_BOOK, 0,
                    "¡Aquí puedes seguir leyendo tu último fanfic justo donde lo dejaste!", NULL},
    [TS_BOOK]    = {0, "These are the bookmarks you have placed in the fanfics you've read!\nRigth now it is empty since you havent read any fics here yet...", NULL, 4, TS_NAME, 0,
                    "¡Estos son los marcadores que has puesto en los fanfics que has leído!\nAhora mismo está vacío porque todavía no has leído ningún fic aquí...", NULL},
    [TS_NAME]    = {0, "This is where you can search fanfics by name!", NULL, 0, TS_FAND, 0,
                    "¡Aquí puedes buscar fanfics por nombre!", NULL},
    [TS_FAND]    = {0, "And this is where you can browse fandoms by categories!\nSuch as tv shows, videogames, books etc!", NULL, 2, TS_FAND2, 0,
                    "¡Y aquí puedes explorar fandoms por categorías!\n¡Como series de TV, videojuegos, libros, etc.!", NULL},
    [TS_FAND2]   = {0, "It also lets you search by specific fandom once youre in the rigth category!", NULL, 2, TS_BYE, 0,
                    "¡También te deja buscar un fandom concreto cuando estás en la categoría correcta!", NULL},
    [TS_BYE]     = {4, "Thats all for now! Have fun reading!", NULL, -1, TS_END, 0,   /* overjoyed */
                    "¡Eso es todo por ahora! ¡Que disfrutes leyendo!", NULL},
};
static const char *const TCH_LABEL[2][2] = {{"Yes, I am new here", "I've used this before"},
                                            {"Fine, show me the tutorial", "Skip tutorial"}};
static const char *const TCH_LABEL_ES[2][2] = {{"Sí, soy nuevo aquí", "Ya lo he usado antes"},
                                               {"Vale, muéstrame el tutorial", "Saltar tutorial"}};
static const int TCH_GOTO[2][2] = {{TS_SET, TS_USED}, {TS_FINE, TS_SKIP}};
/* choice buttons: right side of the TOP screen, above the dialogue box (D-pad Up/Down + A) */
static Btn tch_btn[2] = {{204, 74, 184, 34, ""}, {204, 116, 184, 34, ""}};

typedef struct { const char *p; int len, ncp; float x; int line; float sc; } Run;
static Run runs[200];
static int nruns, nlines, tut_ml = 3;      /* word runs, laid-out lines, lines per dialogue page */
static bool tut_on;
static int tut_step, tut_page, tut_tn, tut_tick, tut_csel;
static float chocko_alpha;                 /* 0..255: fades Chocko + the dialogue box in on start and out on finish */
static int tut_fade;                       /* +1 fading in, -1 fading out, 0 steady */
#define TUT_FADE_FRAMES 25.0f
#define TUT_WRAP 364.0f                    /* dialogue text wraps at 364 px (box is 384 wide) */
static int top_highlight_idx = -1;         /* main-menu button (bottom screen) highlighted while the tutorial runs */

static bool tut_seen(void) {
    FILE *f = fopen(SEEN_PATH, "rb");
    if (!f) return false;
    fclose(f);
    return true;
}
static void tut_write_flag(void) {
    FILE *f = fopen(SEEN_PATH, "wb");
    if (f) { fputs("1\n", f); fclose(f); }
}

/* word-wraps dialogue text into runs; normal + whispered segments share lines (used by the tutorial and the Q&A screen) */
static void dlg_layout(const char *a, const char *b) {
    const char *seg[2] = {a, b};
    const float scs[2] = {0.50f, 0.36f};
    float x = 0; int line = 0;
    nruns = 0;
    for (int g = 0; g < 2; g++) {
        const char *p = seg[g];
        if (!p) continue;
        while (*p) {
            if (*p == '\n') { line++; x = 0; p++; continue; }
            if (*p == ' ') { x += cpw(' ') * scs[g]; p++; continue; }
            const char *w = p; float ww = 0; int ncp = 0; unsigned cp;
            while (*p && *p != ' ' && *p != '\n') { int l = u8dec(p, &cp); ww += cpw(cp) * scs[g]; p += l; ncp++; }
            if (x > 0 && x + ww > TUT_WRAP) { line++; x = 0; }
            if (nruns < 200) runs[nruns++] = (Run){w, (int)(p - w), ncp, x, line, scs[g]};
            x += ww;
        }
    }
    nlines = line + 1;
    tut_ml = (int)(56.0f / (LH1 * 0.5f));
    if (tut_ml < 1) tut_ml = 1;
}
static void tut_layout(const TStep *st) { dlg_layout(TR(st->a, st->a_es), TR(st->b, st->b_es)); }
static int tut_pages(void) { return (nlines + tut_ml - 1) / tut_ml; }
static int tut_page_cps(void) {
    int n = 0;
    for (int i = 0; i < nruns; i++) if (runs[i].line / tut_ml == tut_page) n += runs[i].ncp;
    return n;
}

static void tut_goto(int step) {
    tut_step = step; tut_page = 0; tut_tn = 0; tut_tick = 0; tut_csel = 0;
    top_highlight_idx = TSTEPS[step].hl;
    tut_layout(&TSTEPS[step]);
}
static void tut_start(void) {
    tut_on = true;
    chocko_alpha = 0.0f;                                 /* fade Chocko in, then he starts talking */
    tut_fade = 1;
    tut_goto(TS_WELCOME);
}
static void tut_finish(void) {
    tut_write_flag();
    tut_fade = -1;                                       /* fade Chocko out; tut_input clears the overlay at alpha 0 */
}

static int bytes_of_cps(const char *p, int n) {
    int b = 0; unsigned cp;
    while (n-- > 0 && p[b]) b += u8dec(p + b, &cp);
    return b;
}

/* draws the typed-so-far part of the current dialogue page inside the box (typewriter reveal by tut_tn) */
static void dlg_draw_text(u32 white) {
    const float lh = LH1 * 0.5f;
    int cum = 0;
    for (int i = 0; i < nruns; i++) {
        const Run *r = &runs[i];
        if (r->line / tut_ml != tut_page) continue;
        int k = tut_tn - cum;
        cum += r->ncp;
        if (k <= 0) continue;
        if (k > r->ncp) k = r->ncp;
        char b[200];
        int nb = bytes_of_cps(r->p, k);
        if (nb >= (int)sizeof b) nb = (int)sizeof b - 1;
        memcpy(b, r->p, (size_t)nb); b[nb] = 0;
        T(b, 20.0f + r->x, 172.0f + (float)(r->line % tut_ml) * lh + (0.5f - r->sc) * LH1 * 0.8f, r->sc, white);
    }
}

static void tut_draw(void) {
    menu_labels();
    const TStep *st = &TSTEPS[tut_step];
    int al = (int)(chocko_alpha + 0.5f);
    if (al > 255) al = 255;
    u32 white = C2D_Color32(255, 255, 255, (u8)al);

    /* top screen: title banner, Chocko bottom-left resting on the dialogue box, choices on the right above the box */
    on_top();
    C2D_DrawRectSolid(0, 0, 0.3f, 400, 70, C_ACC);
    Tc("Archive of Our Own", 200, 8, 0.8f, C_ONACC);
    Tc(TR("for Nintendo 3DS", "para Nintendo 3DS"), 200, 40, 0.5f, C_ONACC);
    draw_chocko_at(st->spr, 12.0f, 76.0f, al);
    C2D_DrawRectSolid(0, 160, 0.4f, 400, 80, C_BG);          /* hides Chocko below the box (works while fading) */
    draw_box_a(8, 160, 384, 72, al);

    dlg_draw_text(white);
    int pcps = tut_page_cps();
    bool done = tut_tn >= pcps, last = tut_page >= tut_pages() - 1;
    if (st->choice && done && last && !tut_fade) {
        for (int i = 0; i < 2; i++) {
            Btn b = tch_btn[i];
            b.l = TR(TCH_LABEL[st->choice - 1][i], TCH_LABEL_ES[st->choice - 1][i]);
            draw_btn(&b, 0.5f, i == tut_csel);
        }
    } else if (done && !tut_fade && ((osGetTime() / 400ULL) & 1ULL)) {   /* blinking "more" arrow */
        C2D_DrawTriangle(374, 216, white, 384, 216, white, 379, 223, white, 0.5f);
    }

    /* bottom screen: the normal main-menu buttons; the one Chocko is talking about is highlighted */
    on_bot();
    for (int i = 0; i < 8; i++) draw_btn(&mb[i], 0.5f, i == top_highlight_idx);
}

static void tut_input(void) {
    const TStep *st = &TSTEPS[tut_step];

    if (tut_fade) {                                            /* fade in / out (~25 frames), input is ignored meanwhile */
        chocko_alpha += (float)tut_fade * (255.0f / TUT_FADE_FRAMES);
        if (tut_fade > 0 && chocko_alpha >= 255.0f) { chocko_alpha = 255.0f; tut_fade = 0; }
        else if (tut_fade < 0 && chocko_alpha <= 0.0f) {
            chocko_alpha = 0.0f;
            tut_fade = 0;
            tut_on = false;                                    /* overlay gone: back to the normal main menu */
            top_highlight_idx = -1;
        }
        return;
    }

    int pcps = tut_page_cps();
    if (tut_tn < pcps) {                                       /* typewriter: one character every 2 frames */
        if (++tut_tick % 2 == 0) {
            tut_tn++;                                          /* runs hold only non-space characters */
            if (tut_tn % 2 == 0) sfx_play(4);                  /* typewriter voice click on every 2nd letter */
        }
    }
    bool done = tut_tn >= pcps, last = tut_page >= tut_pages() - 1;
    if (st->choice && done && last) {
        int old = tut_csel;
        if ((kr & KEY_DUP) && tut_csel > 0) tut_csel--;
        if ((kr & KEY_DDOWN) && tut_csel < 1) tut_csel++;
        if (tut_csel != old) sfx_play(0);
        int pick = -1;
        if (kd & KEY_A) pick = tut_csel;                       /* the choices are on the top screen: D-pad + A */
        if (pick >= 0) tut_goto(TCH_GOTO[st->choice - 1][pick]);
        return;
    }
    if ((kd & KEY_A) || tap) {                                 /* A / tap: finish typing, next page, next step */
        if (!done) tut_tn = pcps;
        else if (!last) { tut_page++; tut_tn = 0; tut_tick = 0; }
        else if (st->next == TS_END) tut_finish();
        else tut_goto(st->next);
    }
}

/* ---------- Q&A with Chocko (S_QA) ---------- */
/* Top screen: the same Chocko + dialogue box as the tutorial (fade, typewriter, sfx_play(4) voice).
   Bottom screen: scrollable list of questions. Each answer is one or more pages, each with its own Chocko sprite. */
typedef struct { int spr; const char *t, *e; } QAPage;                 /* t = English, e = Español */
typedef struct { const char *q, *qe; const QAPage *pg; int n; } QAEntry;

static const QAPage QA_INTRO = {0, "Got any questions? Pick one below!", "¿Tienes preguntas? ¡Elige una abajo!"};   /* normal */

static const QAPage QA_A0[] = {
    {4, "Im Chocko! Im here to help you use this homebrew correctly and to answer any question you have!",
        "¡Soy Chocko! ¡Estoy aquí para ayudarte a usar este homebrew correctamente y responder cualquier pregunta que tengas!"},
};
static const QAPage QA_A1[] = {
    {2, "About that....\nThis was planned as a single release homebrew, so there migth be no further updates...",
        "Sobre eso....\nEsto estaba planeado como un homebrew de lanzamiento único, así que quizá no haya más actualizaciones..."},   /* sad */
    {0, "Buuut! Since we still havent had any feedback yet",
        "¡Peeero! Como todavía no hemos recibido ningún comentario"},                                                                 /* normal */
    {4, "we migth still have to update it anyways",
        "quizá tengamos que actualizarlo de todos modos"},                                                                            /* overjoyed */
    {2, "Wether that'd be bugs", "Ya sean errores"},
    {4, "Or simple design choices", "O simples decisiones de diseño"},
};
static const QAPage QA_A2[] = {
    {4, "AO3 temporarily limits fast requests or has heavy traffic! Wait 15-30 seconds and press A to retry.",
        "¡AO3 limita temporalmente las peticiones rápidas o tiene mucho tráfico! Espera 15-30 segundos y pulsa A para reintentar."},
};
static const QAPage QA_A3[] = {
    {4, "Drop any .mp3 files into sdmc:/3ds/ao3/music/ on your SD card, then enable Music in Settings!",
        "¡Mete tus archivos .mp3 en sdmc:/3ds/ao3/music/ de tu tarjeta SD y luego activa la Música en Ajustes!"},
};
static const QAPage QA_A4[] = {
    {4, "Put .bcfnt font files in sdmc:/3ds/ao3/fonts/, then pick Menu Font or Reader Font in Settings!",
        "¡Pon archivos de fuente .bcfnt en sdmc:/3ds/ao3/fonts/ y luego elige Fuente del menú o Fuente de lectura en Ajustes!"},
};
static const QAPage QA_A5[] = {
    {4, "Use Export Theme (.json) in Theme Colors to save to sdmc:/3ds/ao3/themes/, or Import any .json there!",
        "¡Usa Exportar tema (.json) en Personalizar colores para guardarlo en sdmc:/3ds/ao3/themes/, o importa cualquier .json de ahí!"},
};
static const QAPage QA_A6[] = {
    {4, "Everything lives in sdmc:/3ds/ao3/ (saved/, bookmarks.txt, progress.txt), so updates keep your library safe!",
        "¡Todo vive en sdmc:/3ds/ao3/ (saved/, bookmarks.txt, progress.txt), así que las actualizaciones no tocan tu biblioteca!"},
};
static const QAPage QA_A7[] = {
    {4, "Turn on Book Mode (Sideways) in Settings! Hold your 3DS vertically and use Left/Right to scroll.",
        "¡Activa el Modo libro (horizontal) en Ajustes! Sostén tu 3DS en vertical y usa Izquierda/Derecha para desplazarte."},
};
static const QAPage QA_A8[] = {
    {4, "Mega-categories have 20,000+ fandoms! Use Search by Tags or Search by Name for instant results.",
        "¡Las megacategorías tienen más de 20.000 fandoms! Usa Buscar por etiquetas o Buscar por nombre para resultados al instante."},
};
static const QAPage QA_A9[] = {
    {4, "Turn on Error Log in Settings, try again, and check sdmc:/3ds/ao3/debug.log on your SD card!",
        "¡Activa el Registro de errores en Ajustes, inténtalo de nuevo y revisa sdmc:/3ds/ao3/debug.log en tu tarjeta SD!"},
};

#define QA_E(q, qe, a) {q, qe, a, (int)(sizeof(a) / sizeof((a)[0]))}
#define QA_N 10                                   /* number of questions; index QA_N = Back */
static const QAEntry QAS[QA_N] = {
    QA_E("Who are you?", "¿Quién eres?", QA_A0),
    QA_E("When is the next update going to release?", "¿Cuándo saldrá la próxima actualización?", QA_A1),
    QA_E("Why do I get HTTP 429 or 503?", "¿Por qué me sale HTTP 429 o 503?", QA_A2),
    QA_E("Where do I put custom MP3 music?", "¿Dónde pongo mi música MP3?", QA_A3),
    QA_E("How do I add custom fonts?", "¿Cómo añado fuentes personalizadas?", QA_A4),
    QA_E("How do I share color themes?", "¿Cómo comparto temas de color?", QA_A5),
    QA_E("Where are offline fics saved?", "¿Dónde se guardan los fics sin conexión?", QA_A6),
    QA_E("How do I read like a book?", "¿Cómo leo como si fuera un libro?", QA_A7),
    QA_E("Why did a huge category fail?", "¿Por qué falló una categoría enorme?", QA_A8),
    QA_E("How do I check error logs?", "¿Cómo reviso los registros de errores?", QA_A9),
};

#define QA_ROWS 6                                 /* questions visible at once */
#define QA_Y0   4
#define QA_STEP 33
static int qa_sel, qa_top;                        /* highlighted row (QA_N = Back), first visible row */
static int qa_fade;                               /* +1 fading Chocko in, -1 fading out, 0 steady (chocko_alpha 0..255) */
static int qa_entry = -1, qa_pg;                  /* current question (-1 = intro line) and page of its answer */
static float qa_acc;
static int chocko_expr;                           /* Chocko's active sprite in Q&A: the page's own while an answer is shown, 0 (normal) otherwise */
static Btn qa_back = {8, 206, 304, 30, "Back"};

static const QAPage *qa_cur(void) { return qa_entry < 0 ? &QA_INTRO : &QAS[qa_entry].pg[qa_pg]; }
static bool qa_more_pages(void) { return qa_entry >= 0 && qa_pg < QAS[qa_entry].n - 1; }

static void qa_load_page(void) {                  /* lay out the current answer page and restart the typewriter */
    tut_page = 0; tut_tn = 0; tut_tick = 0;
    chocko_expr = qa_cur()->spr;
    dlg_layout(TR(qa_cur()->t, qa_cur()->e), NULL);
}
static void qa_ask(int i) { qa_entry = i; qa_pg = 0; qa_load_page(); }
static void qa_start(void) {                      /* from Settings: fade Chocko in, he greets you */
    scr = S_QA;
    chocko_alpha = 0.0f;
    qa_fade = 1;
    qa_sel = 0; qa_top = 0; qa_acc = 0;
    qa_entry = -1; qa_pg = 0;
    qa_load_page();
}

static Btn qa_btn(int i) { return (Btn){8, QA_Y0 + (i - qa_top) * QA_STEP, 292, 30, TR(QAS[i].q, QAS[i].qe)}; }

static void qa_draw(void) {
    int al = (int)(chocko_alpha + 0.5f);
    if (al > 255) al = 255;
    u32 white = C2D_Color32(255, 255, 255, (u8)al);

    /* top screen: Chocko bottom-left resting on the dialogue box, exactly like the tutorial */
    on_top();
    C2D_DrawRectSolid(0, 0, 0.3f, 400, 22, C_ACC);
    qa_back.l = TR("Back", "Atrás");
    Tfit(TR("Q&A with Chocko", "Preguntas a Chocko"), 8, 2, 384, 0.5f, C_ONACC);
    draw_chocko_at(chocko_expr, 12.0f, 76.0f, al);
    C2D_DrawRectSolid(0, 160, 0.4f, 400, 80, C_BG);          /* hides Chocko below the box (works while fading) */
    draw_box_a(8, 160, 384, 72, al);
    dlg_draw_text(white);
    bool done = tut_tn >= tut_page_cps(), last = tut_page >= tut_pages() - 1;
    if (done && !qa_fade && (!last || qa_more_pages()) && ((osGetTime() / 400ULL) & 1ULL))   /* blinking "more" arrow */
        C2D_DrawTriangle(374, 216, white, 384, 216, white, 379, 223, white, 0.5f);

    /* bottom screen: scrollable question list + fixed Back button */
    on_bot();
    for (int i = qa_top; i < qa_top + QA_ROWS && i < QA_N; i++) {
        Btn b = qa_btn(i);
        draw_btn(&b, 0.45f, i == qa_sel);
    }
    draw_btn(&qa_back, 0.5f, qa_sel == QA_N);
    const float th_y = QA_Y0, th_h = QA_ROWS * QA_STEP - 3;   /* scroll bar */
    C2D_DrawRectSolid(308, th_y, 0.3f, 6, th_h, C_BTN);
    float bh = th_h * QA_ROWS / QA_N;
    float by = th_y + (th_h - bh) * (float)qa_top / (float)(QA_N - QA_ROWS);
    C2D_DrawRectSolid(308, by, 0.4f, 6, bh, C_ACC);
}

static void qa_input(void) {
    if (qa_fade) {                                             /* fade in / out (~25 frames), input is ignored meanwhile */
        chocko_alpha += (float)qa_fade * (255.0f / TUT_FADE_FRAMES);
        if (qa_fade > 0 && chocko_alpha >= 255.0f) { chocko_alpha = 255.0f; qa_fade = 0; }
        else if (qa_fade < 0 && chocko_alpha <= 0.0f) {
            chocko_alpha = 0.0f;
            qa_fade = 0;
            scr = S_SET;                                       /* Chocko is gone: back to Settings */
        }
        return;
    }

    int pcps = tut_page_cps();
    if (tut_tn < pcps) {                                       /* typewriter: one character every 2 frames */
        if (++tut_tick % 2 == 0) {
            tut_tn++;                                          /* runs hold only non-space characters */
            if (tut_tn % 2 == 0) sfx_play(4);                  /* typewriter voice click on every 2nd letter */
        }
    }
    bool done = tut_tn >= pcps, last = tut_page >= tut_pages() - 1;

    /* list navigation: D-pad Up/Down, drag to scroll, tap to ask */
    int old = qa_sel;
    if ((kr & KEY_DUP) && qa_sel > 0) qa_sel--;
    if ((kr & KEY_DDOWN) && qa_sel < QA_N) qa_sel++;
    if (qa_sel != old) { sfx_play(0); chocko_expr = 0; }        /* highlighting another row: Chocko back to normal */
    if (qa_sel < QA_N) {
        if (qa_sel < qa_top) qa_top = qa_sel;
        if (qa_sel >= qa_top + QA_ROWS) qa_top = qa_sel - QA_ROWS + 1;
    }
    if (kd & KEY_TOUCH) qa_acc = 0;
    if (moved && (kh & KEY_TOUCH) && sy < qa_back.y) {         /* drag to scroll */
        const int maxtop = QA_N - QA_ROWS;
        const int top0 = qa_top;
        qa_acc += drag_dy;
        while (qa_acc >= QA_STEP) { if (qa_top > 0) qa_top--; qa_acc -= QA_STEP; }
        while (qa_acc <= -QA_STEP) { if (qa_top < maxtop) qa_top++; qa_acc += QA_STEP; }
        if (qa_top != top0) chocko_expr = 0;                   /* browsing the question list again: Chocko back to normal */
    }

    int pick = -1;
    bool leave = (kd & KEY_B) != 0;
    if (tap) {
        for (int i = qa_top; i < qa_top + QA_ROWS && i < QA_N; i++) {
            Btn b = qa_btn(i);
            if (hit(&b, tapx, tapy)) { pick = i; qa_sel = i; }
        }
        if (hit(&qa_back, tapx, tapy)) { leave = true; qa_sel = QA_N; }
    }
    if ((kd & KEY_A) && pick < 0 && !leave) {
        if (!done) tut_tn = pcps;                              /* A: finish typing ... */
        else if (!last) { tut_page++; tut_tn = 0; tut_tick = 0; }   /* ... then next dialogue page ... */
        else if (qa_more_pages()) { qa_pg++; qa_load_page(); }      /* ... then next page of the answer (own sprite) */
        else if (qa_sel == QA_N) leave = true;                 /* answer finished: A picks the highlighted row */
        else pick = qa_sel;
    }
    if (leave) { sfx_play(2); qa_fade = -1; }                  /* fade Chocko out; qa_input returns to Settings at alpha 0 */
    else if (pick >= 0) qa_ask(pick);
}

static Btn wb[5] = {{8, 30, 304, 50, "Chapters"}, {8, 90, 148, 48, ""}, {164, 90, 148, 48, ""},
                    {8, 148, 148, 48, "Author's works"}, {164, 148, 148, 48, "Back"}};
static const int w_up[5] = {0, 0, 0, 1, 2}, w_dn[5] = {1, 3, 4, 3, 4};
static const int w_lf[5] = {0, 1, 1, 3, 3}, w_rt[5] = {0, 2, 2, 4, 4};

static void draw_work(void) {
    draw_top_item(&cw, TR("Work", "Obra"), 0, 0);
    int ch; long off;
    if (prog_get(cw.id, &ch, &off)) {
        char b[96]; snprintf(b, sizeof b, TR("Last read: chapter %d", "Último leído: capítulo %d"), ch + 1);
        T(b, 8, 218, 0.42f, C_ACC);
    }
    if (cw_off) T(TR("Saved offline", "Guardado sin conexión"), 270, 218, 0.42f, C_DIM);
    on_bot();
    wb[0].l = TR("Chapters", "Capítulos");
    wb[1].l = cw_marked ? TR("Unbookmark", "Quitar marcador") : TR("Bookmark", "Marcar");
    wb[2].l = cw_off ? TR("Re-save offline", "Guardar de nuevo") : TR("Save offline", "Guardar sin conexión");
    wb[3].l = TR("Author's works", "Obras del autor");
    wb[4].l = TR("Back", "Atrás");
    for (int i = 0; i < 5; i++) draw_btn(&wb[i], 0.5f, i == wsel);
}

static void work_input(void) {
    int hitb = -1;
    int old = wsel;
    if (kr & KEY_DUP) wsel = w_up[wsel];
    if (kr & KEY_DDOWN) wsel = w_dn[wsel];
    if (kr & KEY_DLEFT) wsel = w_lf[wsel];
    if (kr & KEY_DRIGHT) wsel = w_rt[wsel];
    if (wsel != old) sfx_play(0);
    if (tap) for (int i = 0; i < 5; i++) if (hit(&wb[i], tapx, tapy)) { hitb = i; wsel = i; }
    if (kd & KEY_A) hitb = wsel;
    if (kd & KEY_B) hitb = 4;
    switch (hitb) {
    case 0: open_chapter_list(); break;
    case 1: cw_marked = bm_toggle(&cw); break;
    case 2: save_offline(); break;
    case 3:
        if (cw.path[0]) open_view(cw.sub, cw.path, P_WORKS, true, NULL, true);
        else notice(TR("No author", "Sin autor"), TR("This work is anonymous.", "Esta obra es anónima."));
        break;
    case 4:
        sfx_play(2);
        if (work_ret == S_LIST && cv_valid) scr = S_LIST; else go_menu();
        break;
    }
}

/* ---------- settings (scrolling list of toggles + fixed Back button) ---------- */
#define NSET        18                  /* scrolling rows; index NSET = Back */
#define SET_BACK    NSET
#define SET_ROWS    6                   /* rows visible at once */
#define SET_Y0      4
#define SET_STEP    33
#define SET_VOL     5                   /* index of the Music Volume row */

static int  stop;                       /* first visible settings row */
static float sacc;
static char slab[NSET][56];
static Btn  sback = {8, 206, 304, 30, "Back"};   /* label set in draw_settings */

static const char *const SET_DESC[NSET + 1] = {
    "Allow Mature/Explicit (18+) lets AO3 show adult works (sends the view_adult cookie). "
    "When OFF, Mature and Explicit works are hidden from search results and adult works won't open.",
    "Customize Theme Colors: set the background, text and cursor colors with #RRGGBB hex codes, "
    "or export / import a .json theme.",
    "Music: plays the .mp3 files in sdmc:/3ds/ao3/music in a loop. Turns the music on or off right now.",
    "Skip Track: jumps to the next song in the music folder.",
    "Music Auto-Start: when ON, music starts playing as soon as the app launches. When OFF it starts paused.",
    "Music Volume: press Left/Right on the D-pad to change it in steps of 10% (tap to step up).",
    "Sound Effects: short blips for moving the cursor, opening and leaving screens, and finished downloads.",
    "Button Corners: Square or Rounded buttons.",
    "Cursor Style: the selected button is either Filled with the accent color or drawn with a red Outline.",
    "Error Log: when ON, errors and notices are appended to sdmc:/3ds/ao3/debug.log.",
    "Reader Screen: read stories on the Top or Bottom screen. Bottom hides the touch controls "
    "(use L/R, D-pad, X, Y and B).",
    "Book Mode (Sideways): rotates the reader and its buttons. D-pad Left/Right scroll the lines, Up/Down switch chapters.",
    "Menu Font: font for menus and buttons. A cycles through default and the .bcfnt files in sdmc:/3ds/ao3/fonts/.",
    "Reader Font: font for the story text. A cycles through default and the .bcfnt files in sdmc:/3ds/ao3/fonts/.",
    "Replay Chocko Tutorial: Chocko walks you through the main menu again.",
    "Q&A with Chocko: pick a question and Chocko answers it (music, fonts, themes, offline files, error logs and more).",
    "Night Dimmer: darkens both screens (Off / 25% / 50% / 70%) for reading in the dark. "
    "A cycles it here; SELECT cycles it while reading.",
    "Language / Idioma: switches the whole app between English and Español right away.",
    "Return to the main menu.",
};
static const char *const SET_DESC_ES[NSET + 1] = {
    "Permitir contenido adulto (18+) deja que AO3 muestre obras para adultos (envía la cookie view_adult). "
    "Si está en NO, las obras Maduras y Explícitas se ocultan de los resultados y no se abrirán.",
    "Personalizar colores: cambia los colores de fondo, texto y cursor con códigos hexadecimales #RRGGBB, "
    "o exporta / importa un tema .json.",
    "Música: reproduce en bucle los archivos .mp3 de sdmc:/3ds/ao3/music. Activa o desactiva la música ahora mismo.",
    "Siguiente canción: salta a la siguiente canción de la carpeta de música.",
    "Inicio auto. de música: si está en SÍ, la música empieza en cuanto se abre la app. Si está en NO, empieza en pausa.",
    "Volumen de música: pulsa Izquierda/Derecha en la cruz para cambiarlo de 10 en 10 % (toca para subir un paso).",
    "Efectos de sonido: pequeños pitidos al mover el cursor, abrir y salir de pantallas, y al terminar descargas.",
    "Esquinas de botones: botones Cuadrados o Redondeados.",
    "Estilo del cursor: el botón seleccionado se muestra Relleno con el color de acento o con un Contorno rojo.",
    "Registro de errores: si está en SÍ, los errores y avisos se añaden a sdmc:/3ds/ao3/debug.log.",
    "Pantalla de lectura: lee las historias en la pantalla Superior o Inferior. Inferior oculta los controles táctiles "
    "(usa L/R, la cruz, X, Y y B).",
    "Modo libro (horizontal): gira el lector y sus botones. Izquierda/Derecha desplazan las líneas, Arriba/Abajo cambian de capítulo.",
    "Fuente del menú: fuente de menús y botones. A recorre «predeterminada» y los archivos .bcfnt de sdmc:/3ds/ao3/fonts/.",
    "Fuente de lectura: fuente del texto de las historias. A recorre «predeterminada» y los archivos .bcfnt de sdmc:/3ds/ao3/fonts/.",
    "Repetir tutorial de Chocko: Chocko te guía de nuevo por el menú principal.",
    "Preguntas a Chocko: elige una pregunta y Chocko la responde (música, fuentes, temas, archivos sin conexión, registros de errores y más).",
    "Atenuación nocturna: oscurece ambas pantallas (Apagada / 25% / 50% / 70%) para leer a oscuras. "
    "A la cambia aquí; SELECT la cambia mientras lees.",
    "Idioma / Language: cambia toda la app entre English y Español al instante.",
    "Volver al menú principal.",
};

static Btn set_btn(int i) {
    return (Btn){8, SET_Y0 + (i - stop) * SET_STEP, 292, 30, slab[i]};
}

static void draw_settings(void) {
    on_top();
    C2D_DrawRectSolid(0, 0, 0.3f, 400, 22, C_ACC);
    Tfit(TR("Settings", "Ajustes"), 8, 2, 384, 0.5f, C_ONACC);
    draw_wrapped(TR(SET_DESC[ssel], SET_DESC_ES[ssel]), 8, 32, 384, 0.5f, C_FG, 9);
    Tc(TR("D-pad: choose   A: change   B: back", "Cruz: elegir   A: cambiar   B: atrás"), 200, 214, 0.4f, C_DIM);

    on_bot();
    sback.l = TR("Back", "Atrás");
#define ONOFF(x) ((x) ? TR("ON", "SÍ") : TR("OFF", "NO"))
    snprintf(slab[0], sizeof slab[0], TR("Allow Mature/Explicit (18+): %s", "Permitir adulto/explícito (18+): %s"), ONOFF(g_mature));
    snprintf(slab[1], sizeof slab[1], "%s", TR("Customize Theme Colors", "Personalizar colores"));
    snprintf(slab[2], sizeof slab[2], TR("Music: %s", "Música: %s"), ONOFF(music_is_enabled()));
    snprintf(slab[3], sizeof slab[3], "%s", TR("Skip Track", "Siguiente canción"));
    snprintf(slab[4], sizeof slab[4], TR("Music Auto-Start: %s", "Inicio auto. de música: %s"), ONOFF(cfg.music_autostart));
    snprintf(slab[5], sizeof slab[5], TR("Music Volume: %d%%", "Volumen de música: %d%%"), cfg.music_vol);
    snprintf(slab[6], sizeof slab[6], TR("Sound Effects: %s", "Efectos de sonido: %s"), ONOFF(cfg.sfx_enabled));
    snprintf(slab[7], sizeof slab[7], TR("Button Corners: %s", "Esquinas de botones: %s"), cfg.btn_rounded ? TR("Rounded", "Redondeadas") : TR("Square", "Cuadradas"));
    snprintf(slab[8], sizeof slab[8], TR("Cursor Style: %s", "Estilo del cursor: %s"), cfg.cursor_outline ? TR("Outline", "Contorno") : TR("Filled", "Relleno"));
    snprintf(slab[9], sizeof slab[9], TR("Error Log: %s", "Registro de errores: %s"), ONOFF(cfg.log_enabled));
    snprintf(slab[10], sizeof slab[10], TR("Reader Screen: %s", "Pantalla de lectura: %s"), cfg.reader_bot ? TR("Bottom", "Inferior") : TR("Top", "Superior"));
    snprintf(slab[11], sizeof slab[11], TR("Book Mode (Sideways): %s", "Modo libro (horizontal): %s"), ONOFF(cfg.book_mode));
    snprintf(slab[12], sizeof slab[12], TR("Menu Font: %.28s", "Fuente del menú: %.24s"), strcmp(menu_font_name, "default") ? menu_font_name : TR("default", "predeterminada"));
    snprintf(slab[13], sizeof slab[13], TR("Reader Font: %.26s", "Fuente de lectura: %.20s"), strcmp(reader_font_name, "default") ? reader_font_name : TR("default", "predeterminada"));
    snprintf(slab[14], sizeof slab[14], "%s", TR("Replay Chocko Tutorial", "Repetir tutorial de Chocko"));
    snprintf(slab[15], sizeof slab[15], "%s", TR("Q&A with Chocko", "Preguntas a Chocko"));
    snprintf(slab[16], sizeof slab[16], TR("Night Dimmer: %s", "Atenuación nocturna: %s"), dim_name(dimmer_level));
    snprintf(slab[17], sizeof slab[17], "%s", g_lang == 1 ? "Idioma / Language: Español" : "Language / Idioma: English");
#undef ONOFF

    for (int i = stop; i < stop + SET_ROWS && i < NSET; i++) {
        Btn b = set_btn(i);
        draw_btn(&b, 0.5f, i == ssel);
    }
    draw_btn(&sback, 0.5f, ssel == SET_BACK);

    /* scroll bar */
    const float th_y = SET_Y0, th_h = SET_ROWS * SET_STEP - 3;
    C2D_DrawRectSolid(308, th_y, 0.3f, 6, th_h, C_BTN);
    float bh = th_h * SET_ROWS / NSET;
    float by = th_y + (th_h - bh) * (float)stop / (float)(NSET - SET_ROWS);
    C2D_DrawRectSolid(308, by, 0.4f, 6, bh, C_ACC);
}

static void vol_step(int d) {            /* d = +10 / -10 (clamped), wraps to 0 only when d == 0 handled by caller */
    int v = cfg.music_vol + d;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    if (v == cfg.music_vol) return;
    cfg.music_vol = v;
    music_set_volume(cfg.music_vol);
    store_save_cfg();
    theme_save();                        /* keeps theme / font / dimmer lines in settings.cfg */
}

/* A on a font row: next of "default" + the .bcfnt files found in sdmc:/3ds/ao3/fonts/. Returns true if changed. */
static bool font_cycle(char *cur, size_t cap) {
    static char fl[MAXFILES][64];
    int n = list_ext(FONT_DIR, ".bcfnt", fl, MAXFILES);
    if (n <= 0) {
        notice(TR("No fonts found", "No hay fuentes"), TR("Put .bcfnt font files in sdmc:/3ds/ao3/fonts/ first.", "Primero pon archivos de fuente .bcfnt en sdmc:/3ds/ao3/fonts/."));
        return false;
    }
    int idx = 0;                                         /* 0 = default, i + 1 = fl[i] */
    for (int i = 0; i < n; i++) if (!strcmp(fl[i], cur)) idx = i + 1;
    idx = (idx + 1) % (n + 1);
    snprintf(cur, cap, "%s", idx ? fl[idx - 1] : "default");
    return true;
}

static void settings_input(void) {
    int h = -1;
    int maxstop = NSET - SET_ROWS;
    int old = ssel;
    if ((kr & KEY_DUP) && ssel > 0) ssel--;
    if ((kr & KEY_DDOWN) && ssel < SET_BACK) ssel++;
    if (ssel != old) sfx_play(0);
    if (ssel < NSET) {
        if (ssel < stop) stop = ssel;
        if (ssel >= stop + SET_ROWS) stop = ssel - SET_ROWS + 1;
    }

    if (ssel == SET_VOL) {               /* Left/Right adjust the volume by 10% */
        if (kr & KEY_DLEFT) vol_step(-10);
        if (kr & KEY_DRIGHT) vol_step(10);
    }

    if (kd & KEY_TOUCH) sacc = 0;
    if (moved && (kh & KEY_TOUCH) && sy < sback.y) {          /* drag to scroll */
        sacc += drag_dy;
        while (sacc >= SET_STEP) { if (stop > 0) stop--; sacc -= SET_STEP; }
        while (sacc <= -SET_STEP) { if (stop < maxstop) stop++; sacc += SET_STEP; }
    }
    if (tap) {
        for (int i = stop; i < stop + SET_ROWS && i < NSET; i++) {
            Btn b = set_btn(i);
            if (hit(&b, tapx, tapy)) { h = i; ssel = i; }
        }
        if (hit(&sback, tapx, tapy)) { h = SET_BACK; ssel = SET_BACK; }
    }
    if (kd & KEY_A) h = ssel;
    if (kd & KEY_B) h = SET_BACK;
    switch (h) {
    case 0: g_mature = !g_mature; settings_save(); theme_save(); break;   /* theme_save keeps theme lines in settings.cfg */
    case 1: theme_menu(); break;
    case 2: music_toggle(); break;
    case 3: music_next(); break;
    case 4: cfg.music_autostart = !cfg.music_autostart; store_save_cfg(); break;
    case SET_VOL:                                                          /* A / tap: +10%, wraps 100 -> 0 */
        cfg.music_vol = cfg.music_vol >= 100 ? 0 : cfg.music_vol + 10;
        music_set_volume(cfg.music_vol);
        store_save_cfg();
        break;
    case 6: cfg.sfx_enabled = !cfg.sfx_enabled; store_save_cfg(); break;
    case 7: cfg.btn_rounded = !cfg.btn_rounded; store_save_cfg(); break;
    case 8: cfg.cursor_outline = !cfg.cursor_outline; store_save_cfg(); break;
    case 9: cfg.log_enabled = !cfg.log_enabled; store_save_cfg(); break;
    case 10: cfg.reader_bot = !cfg.reader_bot; store_save_cfg(); break;
    case 11: cfg.book_mode = !cfg.book_mode; store_save_cfg(); break;
    case 12: if (font_cycle(menu_font_name, sizeof menu_font_name)) { theme_save(); reload_fonts(); } break;
    case 13: if (font_cycle(reader_font_name, sizeof reader_font_name)) { theme_save(); reload_fonts(); } break;
    case 14: go_menu(); tut_start(); break;                                /* back to the main menu with Chocko */
    case 16: dim_cycle(false); break;                                      /* Night Dimmer (saved by the theme_save() below) */
    case 15: qa_start(); break;                                            /* Q&A with Chocko: fades him in on the top screen */
    case 17: g_lang = (g_lang == 1) ? 0 : 1; break;                         /* Language / Idioma: switches immediately (saved by theme_save() below) */
    case SET_BACK: sfx_play(2); go_menu(); break;
    }
    if (h >= 0 && h < NSET) theme_save();                /* keeps theme + font lines in settings.cfg after any change */
}

/* ---------- reader ---------- */
/* One set of reader controls. Coordinates are in "HUD space": the physical bottom screen (320x240), or, in Book Mode,
   the same screen rotated 90 degrees (logical 240x320, see to_hud). */
typedef struct {
    Btn prev, next, b[6];           /* page up / page down, then: Ch-, Ch+, A-, A+, Mark, Back */
    int hdr;                        /* header bar height (0 = none) */
    int tx, tw, ty0, ty1, sm;       /* slider/indicator: x, width, y range, extra x tolerance for touches */
    int drag_y;                     /* touches starting at or below this y don't scroll the text */
    bool strip;                     /* compact strip drawn over the story screen */
} HudL;

/* normal: reader on Top, controls on the unrotated bottom screen */
static HudL HL_N = {
    {4, 30, 154, 110, "< PAGE"}, {162, 30, 154, 110, "PAGE >"},
    {{4, 190, 50, 44, "Ch -"}, {57, 190, 50, 44, "Ch +"}, {110, 190, 50, 44, "A -"},
     {163, 190, 50, 44, "A +"}, {216, 190, 50, 44, ""}, {269, 190, 47, 44, "Back"}},
    24, 16, 288, 144, 178, 16, 186, false };
/* Book Mode, reader on Top: full control layout on the rotated bottom screen */
static HudL HL_BF = {
    {4, 30, 114, 110, "< PAGE"}, {122, 30, 114, 110, "PAGE >"},
    {{4, 190, 74, 44, "Ch -"}, {83, 190, 74, 44, "Ch +"}, {162, 190, 74, 44, "A -"},
     {4, 242, 74, 44, "A +"}, {83, 242, 74, 44, ""}, {162, 242, 74, 44, "Back"}},
    24, 16, 208, 144, 178, 16, 186, false };
/* Book Mode, reader on Bottom: compact strip along the bottom of the rotated story screen (rows = HUD_STRIP_H) */
static HudL HL_BS = {
    {2, 282, 40, 34, "<"}, {198, 282, 40, 34, ">"},
    {{2, 242, 38, 36, "Ch -"}, {41, 242, 38, 36, "Ch +"}, {80, 242, 38, 36, "A -"},
     {119, 242, 38, 36, "A +"}, {158, 242, 38, 36, ""}, {197, 242, 41, 36, "Back"}},
    0, 46, 148, 282, 316, 0, 240, true };

static HudL *hud_layout(void) {
    if (cfg.book_mode) return cfg.reader_bot ? &HL_BS : &HL_BF;
    return cfg.reader_bot ? NULL : &HL_N;
}

/* physical bottom-screen touch (px,py) -> HUD space. Sideways: logical (x,y) is drawn at screen (320 - y, x),
   so the inverse is (py, 320 - px). */
static void to_hud(int px, int py, bool rot, int *hx, int *hy) {
    if (rot) { *hx = py; *hy = 320 - px; }
    else { *hx = px; *hy = py; }
}

static void draw_hud(HudL *L, int vw, float fr, int pct) {
    char b[120], h[140];
    snprintf(b, sizeof b, "%d%%", pct);
    if (L->hdr) {
        C2D_DrawRectSolid(0, 0, 0.3f, (float)vw, (float)L->hdr, C_ACC);
        float bw = tw(b, 0.5f);
        if (have_list()) snprintf(h, sizeof h, TR("Ch %d/%d  %s", "Cap %d/%d  %s"), rd_ch + 1, nch, cw.title);
        else snprintf(h, sizeof h, TR("Ch %d  %s", "Cap %d  %s"), rd_ch + 1, cw.title);
        Tfit(h, 6, 3, (float)vw - 20 - bw, 0.45f, C_ONACC);
        T(b, (float)vw - 6 - bw, 3, 0.5f, C_ONACC);
    }
    L->b[0].l = TR("Ch -", "Cap -"); L->b[1].l = TR("Ch +", "Cap +"); L->b[5].l = TR("Back", "Atrás");
    if (!L->strip) { L->prev.l = TR("< PAGE", "< PÁG."); L->next.l = TR("PAGE >", "PÁG. >"); }
    L->b[4].l = cw_marked ? TR("Marked", "Marcado") : TR("Mark", "Marcar");
    if (!L->strip) {
        draw_btn(&L->prev, 0.55f, false);
        draw_btn(&L->next, 0.55f, false);
        C2D_DrawRectSolid((float)L->tx, 154, 0.3f, (float)L->tw, 12, C_BTN);
        C2D_DrawRectSolid((float)L->tx + fr * (float)(L->tw - 10), 150, 0.4f, 10, 20, C_ACC);
    } else {
        float th = (float)(L->ty1 - L->ty0);
        draw_btn(&L->prev, 0.5f, false);
        draw_btn(&L->next, 0.5f, false);
        btn_box((float)L->tx, (float)L->ty0, (float)L->tw, th, 0.4f, 0.0f, C_BTN);
        C2D_DrawRectSolid((float)L->tx + 4 + fr * (float)(L->tw - 14), (float)L->ty0 + 4, 0.45f, 6, th - 8, C_ACC);
        char ind[64];
        if (have_list()) snprintf(ind, sizeof ind, TR("Ch %d/%d  %s", "Cap %d/%d  %s"), rd_ch + 1, nch, b);
        else snprintf(ind, sizeof ind, TR("Ch %d  %s", "Cap %d  %s"), rd_ch + 1, b);
        Tc(ind, (float)L->tx + L->tw / 2.0f, (float)L->ty0 + (th - LH1 * 0.42f) / 2.0f, 0.42f, C_FG);
    }
    float sc = L->strip ? 0.36f : 0.42f;
    for (int i = 0; i < 6; i++) draw_btn(&L->b[i], sc, false);
}

static void draw_reader(void) {
    /* which physical screen shows the story, and its logical size */
    C3D_RenderTarget *target = cfg.reader_bot ? rt_bot : rt_top;
    C3D_RenderTarget *other  = cfg.reader_bot ? rt_top : rt_bot;
    int scr_w = cfg.reader_bot ? 320 : 400;
    int scr_h = 240;
    int view_w = cfg.book_mode ? scr_h : scr_w;      /* 240 px wrap width when sideways */
    int view_h = cfg.book_mode ? scr_w : scr_h;      /* 400 px tall on Top, 320 on Bottom when sideways */

    float lh = LHR * fscale + 1;
    int rows = rd_rows();
    int span = rd_span();
    int pct = span > 0 ? top_line * 100 / span : 100;
    if (pct > 100) pct = 100;
    float fr = span > 0 ? (float)top_line / (float)span : 1.0f;

    /* ---- story text on the active screen ---- */
    C2D_SceneBegin(target);
    C3D_Mtx saved;
    if (cfg.book_mode) {
        C2D_ViewSave(&saved);
        C2D_ViewTranslate((float)scr_w, 0.0f);       /* logical (x,y) -> screen (scr_w - y, x) */
        C2D_ViewRotate((float)M_PI_2);
    }
    for (int r = 0; r < rows; r++) {
        int i = top_line + r;
        if (i >= rl.n) break;
        Tr(text + rl.a[i].off, rl.a[i].len, 10, 5 + r * lh, fscale, C_FG);
    }
    if (can_step(1) && top_line >= span) {           /* end of chapter: quick "Next Chapter ->" prompt (A, or tap when touchable) */
        Btn nb = rd_next_btn();
        draw_btn(&nb, 0.45f, true);
    }
    if (rd_foot()) {                                 /* small chapter progress label in the footer */
        char pb[8];
        snprintf(pb, sizeof pb, "%d%%", pct);
        T(pb, (float)view_w - 6 - tw(pb, 0.34f), (float)view_h - 3.0f - LH1 * 0.34f, 0.34f, C_DIM);
    }
    C2D_DrawRectSolid(0, (float)view_h - 2, 0.45f, (float)view_w, 2, C_BTN);                       /* subtle 2 px track ... */
    C2D_DrawRectSolid(0, (float)view_h - 2, 0.46f, (float)view_w * pct / 100.0f, 2, C_ACC);         /* ... with the accent progress bar */
    if (cfg.reader_bot && cfg.book_mode) {           /* sideways HUD strip: same rotated block as the text */
        C2D_DrawRectSolid(0, (float)(view_h - HUD_STRIP_H), 0.35f, (float)view_w, (float)HUD_STRIP_H, C_BG);
        draw_hud(&HL_BS, view_w, fr, pct);
    }
    if (cfg.book_mode) {
        C2D_Flush();                                 /* draw with the rotated view before restoring it */
        C2D_ViewRestore(&saved);
    }

    if (cfg.reader_bot) {
        /* inactive (top) screen: clean solid background frame */
        C2D_SceneBegin(other);
        C2D_DrawRectSolid(0, 0, 0.0f, 400, 240, C_BG);
        return;
    }

    /* ---- reader on top: touch controls stay on the bottom screen (rotated together in Book Mode) ---- */
    on_bot();
    if (cfg.book_mode) {
        C2D_ViewSave(&saved);
        C2D_ViewTranslate(320.0f, 0.0f);
        C2D_ViewRotate((float)M_PI_2);
        draw_hud(&HL_BF, 240, fr, pct);
        C2D_Flush();
        C2D_ViewRestore(&saved);
    } else {
        draw_hud(&HL_N, 320, fr, pct);
    }
}

static void change_font(float d) {
    float ns = fscale + d;
    if (ns < 0.34f || ns > 0.81f) return;
    long keep = cur_off();
    fscale = ns;
    rewrap(keep);
}

static void reader_input(void) {
    int vw, vh;
    rd_geom(&vw, &vh);
    if (vw != rd_wrap_vw || vh != rd_wrap_vh) rewrap(cur_off());   /* layout setting changed */

    int rows = rd_rows();
    int span = rd_span();
    int before = top_line;
    float lh = LHR * fscale + 1;
    HudL *L = hud_layout();                      /* NULL = no touch controls (Reader Screen: Bottom, upright) */
    bool ctrl = L != NULL;
    bool book = cfg.book_mode;

    /* touch points in the HUD's own (possibly rotated) coordinates */
    int htx = 0, hty = 0, hsx = 0, hsy = 0, hlx = 0, hly = 0;
    if (ctrl) {
        to_hud(tapx, tapy, book, &htx, &hty);
        to_hud(sx, sy, book, &hsx, &hsy);
        to_hud(lx, ly, book, &hlx, &hly);
    }
    (void)hly;

    bool nbtn = false;                           /* tap on the end-of-chapter "Next Chapter ->" button (story on the touch screen) */
    if (tap && cfg.reader_bot && top_line >= span && can_step(1)) {
        int nx, ny;
        to_hud(tapx, tapy, book, &nx, &ny);      /* same rotation as the story view in Book Mode */
        Btn nb = rd_next_btn();
        nbtn = hit(&nb, nx, ny);
    }
    bool pgdn = (kd & (KEY_R | KEY_A)) || nbtn || (ctrl && tap && hit(&L->next, htx, hty));
    bool pgup = (kd & KEY_L) || (ctrl && tap && hit(&L->prev, htx, hty));
    if (book) {
        /* device turned sideways: D-pad Left/Right scroll lines, Up/Down switch chapters */
        if (kr & KEY_DLEFT) top_line++;
        if (kr & KEY_DRIGHT) top_line--;
        if ((kd & KEY_DUP) && can_step(-1)) { step_chapter(-1, 0); return; }
        if ((kd & KEY_DDOWN) && can_step(1)) { step_chapter(1, 0); return; }
    } else {
        if (kr & KEY_DDOWN) top_line++;
        if (kr & KEY_DUP) top_line--;
    }
    if (kd & KEY_TOUCH) racc = 0;
    bool slider = ctrl && (kh & KEY_TOUCH) && hsy >= L->ty0 && hsy <= L->ty1 &&
                  hsx >= L->tx - L->sm && hsx <= L->tx + L->tw + L->sm;
    if (moved && (kh & KEY_TOUCH) && !slider && (!ctrl || hsy < L->drag_y)) {   /* drag text */
        racc += book ? -drag_dx : drag_dy;        /* sideways: horizontal drag scrolls */
        while (racc >= lh) { top_line--; racc -= lh; }
        while (racc <= -lh) { top_line++; racc += lh; }
    }
    if (slider && span > 0) {
        float f = (float)(hlx - L->tx) / (float)L->tw;
        if (f < 0) f = 0;
        if (f > 1) f = 1;
        top_line = (int)(f * span + 0.5f);
    }
    if (pgdn) {
        if (top_line >= span) { if (can_step(1)) { step_chapter(1, 0); return; } }
        else top_line += rows - 1;
    }
    if (pgup) {
        if (top_line <= 0) { if (can_step(-1)) { step_chapter(-1, LONG_MAX); return; } }
        else top_line -= rows - 1;
    }
    if (tap && ctrl) {
        if (hit(&L->b[0], htx, hty) && can_step(-1)) { step_chapter(-1, 0); return; }
        if (hit(&L->b[1], htx, hty) && can_step(1)) { step_chapter(1, 0); return; }
        if (hit(&L->b[2], htx, hty)) { change_font(-0.05f); return; }
        if (hit(&L->b[3], htx, hty)) { change_font(0.05f); return; }
        if (hit(&L->b[4], htx, hty)) cw_marked = bm_toggle(&cw);
    }
    if ((kd & KEY_X) && can_step(1)) { step_chapter(1, 0); return; }
    if ((kd & KEY_Y)) cw_marked = bm_toggle(&cw);
    clamp_top();
    if (top_line != before) dirty = true;
    if (dirty && ++savetick > 90) { prog_set(cw.id, rd_ch, cur_off(), rd_path); dirty = false; savetick = 0; }
    if ((kd & KEY_B) || (ctrl && tap && hit(&L->b[5], htx, hty))) {
        sfx_play(2);
        prog_set(cw.id, rd_ch, cur_off(), rd_path);
        scr = S_WORK;
    }
}

/* ---------- 3DS amiibo easter egg (NFC) ---------- */
/* Scanning an amiibo (anywhere, unless the tutorial / Q&A is open) makes Chocko pop up on the TOP screen: same fade, typewriter,
   sfx_play(4) voice and A-to-advance as the tutorial. The two scripts alternate (amiibo_count % 2). */
typedef struct { int spr; const char *t, *e; } AmiPage;   /* t = English, e = Español */
static const AmiPage AMI_S0[] = {
    {1, "Why are you using an amiibo here?\nIf you're looking for any easter eggs I can assure you that we have none",
        "¿Por qué usas un amiibo aquí?\nSi buscas huevos de pascua, te aseguro que no tenemos ninguno"},   /* confused */
    {0, "Ohhhhh wait a second,", "Ohhhhh espera un segundo,"},                                              /* normal */
    {4, "This IS an easter egg", "Esto SÍ es un huevo de pascua"},                                          /* overjoyed */
};
static const AmiPage AMI_S1[] = {
    {1, "Are you doing this on porpuse?\nOr did your amiibo conviniently fell on the scanner/bottom screen?",
        "¿Lo haces a propósito?\n¿O tu amiibo se te cayó convenientemente sobre el escáner/pantalla inferior?"},   /* confused */
};
static bool ami_on, ami_prev_in;
static int  ami_fade;                                   /* +1 fading in, -1 fading out, 0 steady (chocko_alpha 0..255) */
static int  ami_script, ami_pg, ami_npg, amiibo_count;
static const AmiPage *ami_pages;

static void ami_start_normal(void);

/* ---------- Mii Fighter amiibo: two-stage special sequence (sprites: 6 = Chocko annoyed, 7 = chocko_bpicture) ---------- */
#define MII_SPR_ANNOYED   6
#define MII_SPR_PICTURE   7
#define MII_PIC_X         120.0f                        /* chocko_bpicture, centered on the top screen */
#define MII_PIC_Y         30.0f
#define MII_CHOCKO_X      160.0f                        /* Chocko stands right in front of the picture */
#define MII_JUMP_FRAMES   14                            /* startled jump: 140 -> 52 (7 frames), then settles to 76 (7 frames) */
#define MII_MSG           "Hey!\nWhere the hell did you get that from!!"
#define MII_MSG_ES        "¡Oye!\n¡¡¿De dónde demonios sacaste eso?!!"
static bool ami_mii;                                    /* the Mii Fighter sequence is running instead of the normal egg */
static int  mii_stage;                                  /* 1 = picture reveal, 2 = startled Chocko + dialogue */
static int  mii_jump;                                   /* frames of the jump animation played so far */

/* sprite at its native size with an explicit depth (draw_chocko_at always scales to 80 px) */
static void draw_sprite_native(int idx, float x, float y, float z, int alpha) {
    if (!sprites || idx < 0 || idx >= (int)C2D_SpriteSheetCount(sprites) || alpha <= 0) return;
    C2D_Image img = C2D_SpriteSheetGetImage(sprites, (size_t)idx);
    C3D_TexSetFilter(img.tex, GPU_NEAREST, GPU_NEAREST);
    C2D_ImageTint tint;
    C2D_AlphaImageTint(&tint, (float)(alpha > 255 ? 255 : alpha) / 255.0f);
    C2D_DrawImageAt(img, x, y, z, &tint, 1.0f, 1.0f);
}

/* true if the tag in range is a Mii Fighter amiibo (character id bytes 0x07 0xC0) */
static bool ami_is_mii_fighter(void) {
    NFC_AmiiboConfig acfg;
    bool is_mii_fighter = false;
    memset(&acfg, 0, sizeof acfg);
    if (R_SUCCEEDED(nfcLoadAmiiboData(&acfg))) {
        is_mii_fighter = (acfg.char_id[0] == 0x07 && acfg.char_id[1] == 0xC0);
    }
    return is_mii_fighter;
}

static void mii_load_text(void) {                       /* lay out the dialogue and restart the typewriter */
    tut_page = 0; tut_tn = 0; tut_tick = 0;
    dlg_layout(TR(MII_MSG, MII_MSG_ES), NULL);
}
static void mii_start(void) {
    ami_mii = true;
    mii_stage = 1;
    mii_jump = 0;
    ami_on = true;
    chocko_alpha = 0.0f;                                /* stage 1: the picture fades in */
    ami_fade = 1;
}
static float mii_chocko_y(void) {
    int f = mii_jump > MII_JUMP_FRAMES ? MII_JUMP_FRAMES : mii_jump;
    if (f <= 7) { float u = (float)f / 7.0f; float e = 1.0f - (1.0f - u) * (1.0f - u); return 140.0f + (52.0f - 140.0f) * e; }   /* up */
    float u = (float)(f - 7) / 7.0f; float e = u * u * (3.0f - 2.0f * u);                                                       /* settle */
    return 52.0f + (76.0f - 52.0f) * e;
}
static void mii_draw(int al) {
    u32 white = C2D_Color32(255, 255, 255, (u8)al);
    u32 bg = (C_BG & 0x00FFFFFFu) | ((u32)al << 24);
    dlg_z = 0.4f;
    on_top();
    C2D_DrawRectSolid(0, 0, 0.6f, 400, 240, bg);                          /* backdrop over the current top screen */
    draw_sprite_native(MII_SPR_PICTURE, MII_PIC_X, MII_PIC_Y, 0.65f, al); /* behind Chocko (z 0.7) */
    if (mii_stage == 2) {
        draw_chocko_at(MII_SPR_ANNOYED, MII_CHOCKO_X, mii_chocko_y(), al);   /* no fade-in: appears instantly, jumps */
        C2D_DrawRectSolid(0, 160, 0.8f, 400, 80, bg);                     /* hides Chocko below the box */
        draw_box_a(8, 160, 384, 72, al);
        if (mii_jump >= MII_JUMP_FRAMES) {                                /* he talks once he has landed */
            dlg_draw_text(white);
            bool done = tut_tn >= tut_page_cps();
            if (done && !ami_fade && ((osGetTime() / 400ULL) & 1ULL))
                C2D_DrawTriangle(374, 216, white, 384, 216, white, 379, 223, white, 0.95f);
        }
    }
    dlg_z = 0.0f;
}
static void mii_input(void) {
    if (mii_stage == 1) {                               /* picture is up: ANY button (hidKeysDown() != 0) starts stage 2 */
        if (kd) { mii_stage = 2; mii_jump = 0; mii_load_text(); }
        return;
    }
    if (mii_jump < MII_JUMP_FRAMES) { mii_jump++; return; }   /* startled jump first */
    int pcps = tut_page_cps();
    if (tut_tn < pcps) {                                /* typewriter: one character every 2 frames */
        if (++tut_tick % 2 == 0) {
            tut_tn++;
            if (tut_tn % 2 == 0) sfx_play(4);           /* typewriter voice tick on every 2nd letter */
        }
    }
    bool done = tut_tn >= pcps, last = tut_page >= tut_pages() - 1;
    if (kd & KEY_A) {                                   /* A: finish typing, next page, then fade everything out */
        if (!done) tut_tn = pcps;
        else if (!last) { tut_page++; tut_tn = 0; tut_tick = 0; }
        else ami_fade = -1;                             /* chocko_alpha 255 -> 0; ami_input then closes and calls nfcStartScanning(0) */
    }
}

/* a tag just entered range: Mii Fighter -> special sequence, anything else -> the normal alternating egg */
static void ami_trigger(void) {
    if (ami_is_mii_fighter()) mii_start();
    else ami_start_normal();
}

static void ami_load_page(void) {                       /* lay out the current script page and restart the typewriter */
    tut_page = 0; tut_tn = 0; tut_tick = 0;
    dlg_layout(TR(ami_pages[ami_pg].t, ami_pages[ami_pg].e), NULL);
}
static void ami_start_normal(void) {
    ami_script = amiibo_count % 2;
    amiibo_count++;
    if (ami_script == 0) { ami_pages = AMI_S0; ami_npg = (int)(sizeof AMI_S0 / sizeof AMI_S0[0]); }
    else                 { ami_pages = AMI_S1; ami_npg = (int)(sizeof AMI_S1 / sizeof AMI_S1[0]); }
    ami_pg = 0;
    ami_on = true;
    chocko_alpha = 0.0f;                                /* fade Chocko in, then he starts talking */
    ami_fade = 1;
    ami_load_page();
}

static void ami_draw(void) {
    int al = (int)(chocko_alpha + 0.5f);
    if (al > 255) al = 255;
    if (al <= 0) return;
    if (ami_mii) { mii_draw(al); return; }
    u32 white = C2D_Color32(255, 255, 255, (u8)al);
    u32 bg = (C_BG & 0x00FFFFFFu) | ((u32)al << 24);

    dlg_z = 0.4f;                                       /* everything below sits above whatever the current screen drew */
    on_top();
    C2D_DrawRectSolid(0, 0, 0.6f, 400, 240, bg);         /* backdrop fades in over the current top screen */
    draw_chocko_at(ami_pages[ami_pg].spr, 12.0f, 76.0f, al);          /* z 0.7 */
    C2D_DrawRectSolid(0, 160, 0.8f, 400, 80, bg);        /* hides Chocko below the box (works while fading) */
    draw_box_a(8, 160, 384, 72, al);                     /* z 0.85 */
    dlg_draw_text(white);                                /* z 0.9 */
    bool done = tut_tn >= tut_page_cps(), last = tut_page >= tut_pages() - 1;
    (void)last;
    if (done && !ami_fade && ((osGetTime() / 400ULL) & 1ULL))        /* blinking "more" arrow (also on the last page: A closes) */
        C2D_DrawTriangle(374, 216, white, 384, 216, white, 379, 223, white, 0.95f);
    dlg_z = 0.0f;
}

static void ami_input(void) {
    if (ami_fade) {                                     /* fade in / out (~25 frames), input is ignored meanwhile */
        chocko_alpha += (float)ami_fade * (255.0f / TUT_FADE_FRAMES);
        if (ami_fade > 0 && chocko_alpha >= 255.0f) { chocko_alpha = 255.0f; ami_fade = 0; }
        else if (ami_fade < 0 && chocko_alpha <= 0.0f) {
            chocko_alpha = 0.0f;
            ami_fade = 0;
            ami_on = false;                             /* overlay gone: back to the current screen */
            ami_mii = false;
            ami_prev_in = false;
            nfcStartScanning(0);                        /* so the next amiibo can trigger again */
        }
        return;
    }
    if (ami_mii) { mii_input(); return; }

    int pcps = tut_page_cps();
    if (tut_tn < pcps) {                                /* typewriter: one character every 2 frames */
        if (++tut_tick % 2 == 0) {
            tut_tn++;                                   /* runs hold only non-space characters */
            if (tut_tn % 2 == 0) sfx_play(4);           /* typewriter voice click on every 2nd letter */
        }
    }
    bool done = tut_tn >= pcps, last = tut_page >= tut_pages() - 1;
    if (kd & KEY_A) {                                   /* A: finish typing, next dialogue page, next script page, close */
        if (!done) tut_tn = pcps;
        else if (!last) { tut_page++; tut_tn = 0; tut_tick = 0; }
        else if (ami_pg < ami_npg - 1) { ami_pg++; ami_load_page(); }
        else ami_fade = -1;                             /* fade Chocko out; at alpha 0 the overlay closes and scanning restarts */
    }
}

/* ================= main ================= */
int main(void) {
    gfxInitDefault();
    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE);
    C2D_Init(C2D_DEFAULT_MAX_OBJECTS);
    C2D_Prepare();
    if (R_SUCCEEDED(romfsInit())) sprites = C2D_SpriteSheetLoad(SPRITES_PATH);   /* NULL if missing: no Chocko, box only */
    rt_top = C2D_CreateScreenTarget(GFX_TOP, GFX_LEFT);
    rt_bot = C2D_CreateScreenTarget(GFX_BOTTOM, GFX_LEFT);
    tb = C2D_TextBufNew(8192);
    mtb = C2D_TextBufNew(64);
    theme();
    {
        C2D_Text t; float w, h = 30;
        C2D_TextParse(&t, mtb, "Ag");
        C2D_TextGetDimensions(&t, 1.0f, 1.0f, &w, &h);
        if (h > 4) LH1 = h;
    }
    store_init();
    theme_load();
    theme();
    reload_fonts();                                      /* load the saved menu/reader fonts (if any) */
    net_init();
    net_set_progress(on_net_progress);
    music_init();
    bool nfc_ok = R_SUCCEEDED(nfcInit(NFC_OpType_NFCTag));   /* amiibo easter egg; the app works fine without NFC */
    if (nfc_ok) nfcStartScanning(0);
    has_last = last_get(&last_it);
    if (!tut_seen()) tut_start();                        /* first launch: Chocko's tutorial */

    while (aptMainLoop()) {
        poll();
        if (kd & KEY_SELECT) {
            if (scr == S_READ) { dim_cycle(true); theme_save(); }   /* reader: SELECT cycles the Night Dimmer (toast) */
            else { night = !night; theme(); }
        }
        if (scr == S_MENU && !tut_on && !ami_on && (kd & KEY_START)) break;

        static int nfc_tick = 0;
        if (nfc_ok && !ami_on && !tut_on && scr != S_QA && ++nfc_tick >= 15) {   /* a tag newly entering range launches Chocko's amiibo overlay; polled every 15 frames (~4x/s) */
            nfc_tick = 0;
            NFC_TagState state;
            if (R_SUCCEEDED(nfcGetTagState(&state))) {
                bool in = state == NFC_TagState_InRange;
                if (in && !ami_prev_in) ami_trigger();
                ami_prev_in = in;
            }
        }

        frame_begin();
        switch (scr) {
        case S_MENU: if (tut_on) tut_draw(); else draw_menu(); break;
        case S_LIST: {
            LC *l = &cv.lc;
            draw_top_item(l->n ? &l->it[l->sel] : NULL, cv.title, l->sel, l->n);
            list_draw_bottom(l, cv.title, cv.paged, cv.page);
            break; }
        case S_WORK: draw_work(); break;
        case S_CHAPS:
            draw_top_item(&chs[chc.sel], cw.title, chc.sel, chc.n);
            list_draw_bottom(&chc, TR("Chapters", "Capítulos"), false, 1);
            break;
        case S_READ: draw_reader(); dim_toast_draw(); break;
        case S_SET: draw_settings(); break;
        case S_QA: qa_draw(); break;
        case S_SEARCH: draw_search(); break;
        }
        if (ami_on) ami_draw();
        frame_end();

        if (ami_on) { ami_input(); continue; }               /* the overlay owns the input while it is open */
        switch (scr) {
        case S_MENU: if (tut_on) tut_input(); else menu_input(); break;
        case S_LIST: {
            LA a = list_input(&cv.lc);
            if (a == LA_OPEN && cv.lc.n) open_item(&cv.lc.it[cv.lc.sel]);
            else if (a == LA_BACK) list_back();
            else if (a == LA_PREV && cv.paged && cv.page > 1) change_page(-1);
            else if (a == LA_NEXT && cv.paged && cv.hnext) change_page(1);
            break; }
        case S_WORK: work_input(); break;
        case S_CHAPS: {
            LA a = list_input(&chc);
            if (a == LA_OPEN) open_chapter(chc.sel, 0);
            else if (a == LA_BACK) scr = S_WORK;
            break; }
        case S_READ: reader_input(); break;
        case S_SET: settings_input(); break;
        case S_QA: qa_input(); break;
        case S_SEARCH: search_input(); break;
        }
    }

    if (scr == S_READ) prog_set(cw.id, rd_ch, cur_off(), rd_path);
    if (nfc_ok) { nfcStopScanning(); nfcExit(); }
    music_exit();
    net_exit();
    C3D_FrameSync();
    if (sprites) C2D_SpriteSheetFree(sprites);
    romfsExit();
    if (fnt_menu) C2D_FontFree(fnt_menu);
    if (fnt_reader) C2D_FontFree(fnt_reader);
    C2D_TextBufDelete(tb);
    C2D_TextBufDelete(mtb);
    C2D_Fini();
    C3D_Fini();
    gfxExit();
    return 0;
}