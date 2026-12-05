/* ===== ao3.h ===== */
#pragma once
#include <3ds.h>
#include <stdbool.h>
#include <stddef.h>

#define AO3_HOST "https://archiveofourown.org"
#define DATA_DIR "sdmc:/3ds/ao3"

typedef enum { K_WORK, K_AUTHOR, K_TAG, K_MEDIA, K_CHAPTER } Kind;

typedef struct {
    Kind kind;
    char id[16];
    char title[120];
    char sub[64];       /* author */
    char fandom[80];
    char info[40];      /* "12,345 words | ch 3/10" or "123 works" */
    char path[192];     /* works: author's works path; others: target path */
    char summary[360];
} Item;

static inline int u8dec(const char *s, unsigned *cp) {
    unsigned char c = (unsigned char)s[0];
    if (c < 0x80) { *cp = c; return 1; }
    if ((c & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) { *cp = ((c & 0x1F) << 6) | (s[1] & 0x3F); return 2; }
    if ((c & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        *cp = ((c & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F); return 3; }
    if ((c & 0xF8) == 0xF0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) {
        *cp = 0x10000; return 4; }
    *cp = '?'; return 1;
}

/* net.c */
void  net_init(void);
void  net_exit(void);
char *net_get(const char *url, char *err, size_t errcap);   /* malloc'd, NUL-terminated */
void  urlenc(const char *s, char *out, size_t cap);

/* html.c */
size_t      html_text(const char *s, const char *e, char *out, size_t cap, bool para);
int         parse_works(const char *h, Item *it, int max);
int         parse_people(const char *h, Item *it, int max);
int         parse_tags(const char *h, Item *it, int max, const char *filter);
int         parse_chapters(const char *h, const char *wid, Item *it, int max);
char       *extract_chapter(const char *h);
bool        page_has_next(const char *h);
void        page_nav(const char *h, char *next, size_t nc, char *prev, size_t pc);
const char *page_problem(const char *h);

/* persistent settings, saved in sdmc:/3ds/ao3/settings.cfg (all flags are 0 or 1) */
typedef struct {
    int log_enabled;      /* write app_log() lines to debug.log        (default 0)  */
    int reader_bot;       /* 0 = story on Top screen, 1 = Bottom screen (default 0)  */
    int book_mode;        /* sideways (rotated) reader                  (default 0)  */
    int music_autostart;  /* start music playing when the app launches  (default 0)  */
    int music_vol;        /* music volume, 0..100                       (default 80) */
    int sfx_enabled;      /* UI sound effects                           (default 1)  */
    int btn_rounded;      /* rounded button style                       (default 0)  */
    int cursor_outline;   /* outline-style selection cursor             (default 0)  */
    char menu_font[64];   /* .bcfnt file name in sdmc:/3ds/ao3/fonts, or "default" */
    char reader_font[64]; /* .bcfnt file name in sdmc:/3ds/ao3/fonts, or "default" */
} Settings;

/* store.c */
extern Settings g_cfg;
#define cfg g_cfg                      /* short alias used by main.c: cfg.book_mode, cfg.reader_bot, ... */
extern bool g_mature;          /* Allow Mature/Explicit (18+) */
void settings_save(void);      /* writes every setting (and keeps the theme_* lines) to settings.cfg */
void store_save_cfg(void);     /* same as settings_save(); name used by the Settings screen */
void store_init(void);         /* also creates sdmc:/3ds/ao3/fonts and sdmc:/3ds/ao3/themes */
void app_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));   /* no-op unless g_cfg.log_enabled */

/* JSON theme files in sdmc:/3ds/ao3/themes: {"bg":"#RRGGBB","fg":...,"acc":...,"btn":...,"dim":...} */
bool theme_export_json(char *out_path, size_t cap);     /* writes theme_XX.json, returns its full path in out_path */
int  theme_list_json(char names[][64], int max);        /* file names of the *.json files, sorted; returns count */
bool theme_import_json(const char *filename);           /* file name from the list; updates theme_* lines in settings.cfg */

int  bm_load(Item *out, int max);
bool bm_has(const char *id);
bool bm_toggle(const Item *w);                 /* true = now bookmarked */
bool prog_get(const char *id, int *ch, long *off);
void prog_set(const char *id, int ch, long off, const char *path);
bool prog_path(const char *id, char *out, size_t cap);
void last_set(const Item *w);
bool last_get(Item *w);
bool off_has(const char *id);
bool off_chapter_read(const char *wid, int idx, char **txt);
bool off_chapter_write(const char *wid, int idx, const char *txt);
bool off_meta_write(const Item *w, const Item *chs, int n);
int  off_meta_read(const char *wid, Item *chs, int max);   /* -1 if none */
int  off_list(Item *out, int max);

/* music.c */
void music_init(void);
void music_toggle(void);
bool music_is_enabled(void);
void music_next(void);
void music_exit(void);
void music_set_volume(int vol);                /* 0..100 */
void sfx_play(int id);                         /* 0 = move, 1 = select/enter, 2 = back, 3 = done loading */