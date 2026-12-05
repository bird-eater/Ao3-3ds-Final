// music.c - background MP3 playlist player + UI sound effects for 3DS (libctru + mpg123 + ndsp)
#include "ao3.h"
#include <3ds.h>
#include <mpg123.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <sys/stat.h>

#define MUSIC_DIR        "sdmc:/3ds/ao3/music"
#define MAX_TRACKS       64
#define PATH_LEN         320
#define NUM_BUFS         6
#define FRAMES_PER_BUF   16384         /* ~0.37 s @ 44.1 kHz; 6 bufs = ~2.2 s cushion */
#define BYTES_PER_FRAME  4             /* 16-bit stereo */
#define THREAD_STACK     (0x20000)

#define SFX_RATE         22050         /* 16-bit mono, ndsp channel 1 */
#define SFX_COUNT        5
#define SFX_MAX          2560          /* samples reserved per effect (longest is ~2425) */
#define SFX_MS(ms)       ((int)((SFX_RATE * (ms)) / 1000))
#define SFX_TWO_PI       6.28318530718f

static char              s_tracks[MAX_TRACKS][PATH_LEN];
static int               s_count    = 0;
static int               s_cur      = 0;

static mpg123_handle    *s_mh       = NULL;
static bool              s_mpg_init = false;
static ndspWaveBuf       s_bufs[NUM_BUFS];
static s16              *s_pcm      = NULL;   /* linear memory: NUM_BUFS * FRAMES * stereo */

static Thread            s_thread   = NULL;
static bool              s_inited   = false;  /* ndsp is up (sound effects usable) */
static bool              s_have_music = false;/* mp3 decoder thread is running */
static volatile bool     s_quit     = false;
static volatile bool     s_enabled  = false;  /* paused on boot unless music_autostart is set */
static volatile bool     s_skip     = false;
static volatile int      s_volume   = 80;     /* 0..100 */
static volatile bool     s_vol_dirty = false; /* audio thread re-applies the channel mix */

static s16              *s_sfx_pcm  = NULL;   /* linear memory: SFX_COUNT * SFX_MAX mono samples */
static int               s_sfx_len[SFX_COUNT];
static ndspWaveBuf       s_sfx_wb[SFX_COUNT];

static int cmp_paths(const void *a, const void *b)
{
    return strcasecmp((const char *)a, (const char *)b);
}

static void scan_tracks(void)
{
    s_count = 0;
    DIR *d = opendir(MUSIC_DIR);
    if (!d) return;

    struct dirent *e;
    while ((e = readdir(d)) != NULL && s_count < MAX_TRACKS) {
        size_t n = strlen(e->d_name);
        if (n < 5 || strcasecmp(e->d_name + n - 4, ".mp3") != 0) continue;
        if (n + sizeof(MUSIC_DIR) + 1 >= PATH_LEN) continue;
        snprintf(s_tracks[s_count], PATH_LEN, "%s/%s", MUSIC_DIR, e->d_name);
        s_count++;
    }
    closedir(d);

    if (s_count > 1)
        qsort(s_tracks, s_count, PATH_LEN, cmp_paths);
}

/* Restrict mpg123 output to signed 16-bit stereo at the file's native rate.
 * MPG123_FORCE_STEREO makes mono MP3s decode to dual-channel stereo, so no
 * resampling is ever needed on our side. */
static bool setup_mpg123_handle(void)
{
    int err = MPG123_OK;
    s_mh = mpg123_new(NULL, &err);
    if (!s_mh) return false;

    mpg123_param(s_mh, MPG123_ADD_FLAGS, MPG123_FORCE_STEREO, 0);
    mpg123_param(s_mh, MPG123_ADD_FLAGS, MPG123_QUIET, 0);

    mpg123_format_none(s_mh);
    const long *rates = NULL;
    size_t nrates = 0;
    mpg123_rates(&rates, &nrates);
    for (size_t i = 0; i < nrates; i++)
        mpg123_format(s_mh, rates[i], MPG123_STEREO, MPG123_ENC_SIGNED_16);

    return true;
}

static void release_mpg123(void)
{
    if (s_mh) {
        mpg123_delete(s_mh);
        s_mh = NULL;
    }
    if (s_mpg_init) {
        mpg123_exit();
        s_mpg_init = false;
    }
}

/* Applies the current music volume to channel 0 (call only from the audio thread / channel setup). */
static void apply_volume(void)
{
    float mix[12];
    memset(mix, 0, sizeof(mix));
    mix[0] = mix[1] = (float)s_volume / 100.0f;
    ndspChnSetMix(0, mix);
}

static void configure_channel(long rate)
{
    ndspChnReset(0);
    ndspChnSetInterp(0, NDSP_INTERP_LINEAR);
    ndspChnSetRate(0, (float)rate);
    ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);
    s_vol_dirty = false;
    apply_volume();
    ndspChnSetPaused(0, true);                   /* stay paused until buffers are pre-filled */

    memset(s_bufs, 0, sizeof(s_bufs));
    for (int i = 0; i < NUM_BUFS; i++)
        s_bufs[i].data_vaddr = s_pcm + (size_t)i * FRAMES_PER_BUF * 2;
}

static bool buf_is_free(const ndspWaveBuf *wb)
{
    return wb->status == NDSP_WBUF_FREE || wb->status == NDSP_WBUF_DONE;
}

static bool any_buf_free(void)
{
    for (int i = 0; i < NUM_BUFS; i++)
        if (buf_is_free(&s_bufs[i])) return true;
    return false;
}

static bool all_bufs_free(void)
{
    for (int i = 0; i < NUM_BUFS; i++)
        if (!buf_is_free(&s_bufs[i])) return false;
    return true;
}

static void advance_track(void)
{
    if (s_count > 0) s_cur = (s_cur + 1) % s_count;
}

/* Opens s_tracks[s_cur]; returns the sample rate, or 0 on failure. */
static long open_track(void)
{
    if (mpg123_open(s_mh, s_tracks[s_cur]) != MPG123_OK) return 0;

    long rate = 0;
    int channels = 0, enc = 0;
    if (mpg123_getformat(s_mh, &rate, &channels, &enc) != MPG123_OK || rate <= 0) {
        mpg123_close(s_mh);
        return 0;
    }
    return rate;
}

static void audio_thread(void *arg)
{
    (void)arg;
    bool open = false, eof = false, applied_paused = false, primed = false;
    int  cursor = 0, fails = 0, queued = 0;

    while (!s_quit) {
        /* ---- open next track if needed ---- */
        if (!open) {
            long rate = open_track();
            if (rate == 0) {
                advance_track();
                if (++fails >= s_count) break;   /* nothing playable */
                continue;
            }
            fails = 0;
            configure_channel(rate);             /* leaves channel paused */
            open = true;
            eof = false;
            primed = false;
            cursor = 0;
            queued = 0;
            applied_paused = true;
        }

        /* ---- skip request ---- */
        if (s_skip) {
            s_skip = false;
            ndspChnReset(0);
            mpg123_close(s_mh);
            open = false;
            advance_track();
            continue;
        }

        /* ---- volume change requested ---- */
        if (s_vol_dirty) {
            s_vol_dirty = false;
            apply_volume();
        }

        /* ---- pre-fill complete? (all buffers queued, or track ended early) ---- */
        if (!primed && (queued >= NUM_BUFS || eof))
            primed = true;

        /* ---- pause / resume (stay paused until pre-fill is done) ---- */
        bool user_pause = !s_enabled;
        bool want_pause = user_pause || !primed;
        if (want_pause != applied_paused) {
            ndspChnSetPaused(0, want_pause);
            applied_paused = want_pause;
        }

        /* ---- refill (always allowed while priming, even if user paused) ---- */
        if (!eof && (!user_pause || !primed) && buf_is_free(&s_bufs[cursor])) {
            s16   *dst  = (s16 *)s_bufs[cursor].data_vaddr;
            size_t done = 0;
            int    ret  = mpg123_read(s_mh, (unsigned char *)dst,
                                      FRAMES_PER_BUF * BYTES_PER_FRAME, &done);
            size_t frames = done / BYTES_PER_FRAME;

            if (ret == MPG123_DONE ||
                (ret != MPG123_OK && ret != MPG123_NEW_FORMAT))
                eof = true;                      /* end of file or fatal decode error */

            if (frames > 0) {
                s_bufs[cursor].nsamples = (u32)frames;
                DSP_FlushDataCache(dst, (u32)(frames * BYTES_PER_FRAME));
                ndspChnWaveBufAdd(0, &s_bufs[cursor]);
                cursor = (cursor + 1) % NUM_BUFS;
                if (queued < NUM_BUFS) queued++;
                if (!eof) continue;              /* keep filling right away */
            } else if (!eof) {
                continue;                        /* no data yet, keep reading */
            }
        }

        /* ---- end of track: wait for queue to drain, then move on ---- */
        if (eof && all_bufs_free()) {
            mpg123_close(s_mh);
            open = false;
            advance_track();
            continue;
        }

        /* Poll quickly while any buffer is free so it gets refilled promptly. */
        if (any_buf_free())
            svcSleepThread(2000000LL);           /* 2 ms */
        else
            svcSleepThread(10 * 1000 * 1000LL);  /* 10 ms: all buffers queued */
    }

    if (open) {
        ndspChnReset(0);
        mpg123_close(s_mh);
    }
}

/* ---------- procedural sound effects ---------- */

/* Renders n samples gliding from f0 to f1 Hz (sine or triangle) with a 2 ms attack and a
 * linear decay to silence, so every effect starts and ends without a click. `phase` carries
 * over between segments for a continuous waveform. */
static void sfx_segment(s16 *dst, int n, float f0, float f1, float amp, bool tri, float *phase)
{
    const int atk = SFX_RATE / 500;              /* 2 ms */
    for (int i = 0; i < n; i++) {
        float t = (float)i / (float)n;
        float f = f0 + (f1 - f0) * t;
        *phase += SFX_TWO_PI * f / (float)SFX_RATE;
        if (*phase >= SFX_TWO_PI) *phase -= SFX_TWO_PI;

        float v;
        if (tri) {
            float u = *phase / SFX_TWO_PI;       /* 0..1 */
            v = 2.0f * fabsf(2.0f * (u - floorf(u + 0.5f))) - 1.0f;
        } else {
            v = sinf(*phase);
        }
        float env = (1.0f - t) * (i < atk ? (float)i / (float)atk : 1.0f);
        dst[i] = (s16)(v * env * amp * 32767.0f);
    }
}

/* Mechanical typewriter tick: a short band-limited noise burst (the key strike) layered with a
 * 1350 Hz sine click (the bar hitting the paper). 0.5 ms attack, fast exponential decay and a
 * linear fade to exactly zero at the end, so rapid repeats stay soft, clean and click-free. */
static void sfx_tick(s16 *dst, int n, float freq, float amp)
{
    const int atk = SFX_RATE / 2000;             /* 0.5 ms */
    unsigned  seed = 0x1234ABCDu;                /* fixed seed: every tick sounds identical */
    float     lp_fast = 0.0f, lp_slow = 0.0f;    /* two one-pole low-passes -> band-pass noise */
    float     phase = 0.0f;

    for (int i = 0; i < n; i++) {
        float t = (float)i / (float)n;

        seed = seed * 1664525u + 1013904223u;    /* LCG white noise, -1..1 */
        float noise = (float)((int)(seed >> 16) - 32768) / 32768.0f;
        lp_fast += 0.55f * (noise - lp_fast);    /* strips the harshest highs */
        lp_slow += 0.08f * (noise - lp_slow);    /* strips the low thump */
        float band = lp_fast - lp_slow;

        phase += SFX_TWO_PI * freq / (float)SFX_RATE;
        if (phase >= SFX_TWO_PI) phase -= SFX_TWO_PI;
        float click = sinf(phase);

        float a    = i < atk ? (float)i / (float)atk : 1.0f;
        float tail = 1.0f - t;                   /* reaches 0 on the last sample */
        float v = (0.80f * band * expf(-4.5f * t) + 0.45f * click * expf(-9.0f * t)) * a * tail * amp;

        if (v > 1.0f) v = 1.0f;                  /* never clip */
        if (v < -1.0f) v = -1.0f;
        dst[i] = (s16)(v * 32767.0f);
    }
}

static bool sfx_init(void)
{
    size_t bytes = (size_t)SFX_COUNT * SFX_MAX * sizeof(s16);
    s_sfx_pcm = (s16 *)linearAlloc(bytes);
    if (!s_sfx_pcm) return false;
    memset(s_sfx_pcm, 0, bytes);

    float ph;

    /* 0: cursor move - crisp 35 ms 880 Hz triangle blip */
    ph = 0.0f;
    s_sfx_len[0] = SFX_MS(35);
    sfx_segment(s_sfx_pcm + 0 * SFX_MAX, s_sfx_len[0], 880.0f, 880.0f, 0.25f, true, &ph);

    /* 1: enter / confirm - upbeat 60 ms 660 -> 990 Hz chirp */
    ph = 0.0f;
    s_sfx_len[1] = SFX_MS(60);
    sfx_segment(s_sfx_pcm + 1 * SFX_MAX, s_sfx_len[1], 660.0f, 990.0f, 0.35f, false, &ph);

    /* 2: back out - soft 55 ms 520 -> 340 Hz drop */
    ph = 0.0f;
    s_sfx_len[2] = SFX_MS(55);
    sfx_segment(s_sfx_pcm + 2 * SFX_MAX, s_sfx_len[2], 520.0f, 340.0f, 0.30f, false, &ph);

    /* 3: done loading - pleasant 110 ms two-tone chime, 784 Hz then 1046 Hz */
    ph = 0.0f;
    s_sfx_len[3] = SFX_MS(110);
    int half = s_sfx_len[3] / 2;
    s16 *c = s_sfx_pcm + 3 * SFX_MAX;
    sfx_segment(c, half, 784.0f, 784.0f, 0.33f, false, &ph);
    sfx_segment(c + half, s_sfx_len[3] - half, 1046.0f, 1046.0f, 0.33f, false, &ph);

    /* 4: Chocko's typewriter letter click - crisp 12 ms mechanical tick (filtered noise + 1350 Hz click) */
    s_sfx_len[4] = SFX_MS(12);
    sfx_tick(s_sfx_pcm + 4 * SFX_MAX, s_sfx_len[4], 1350.0f, 0.70f);

    DSP_FlushDataCache(s_sfx_pcm, (u32)bytes);
    memset(s_sfx_wb, 0, sizeof(s_sfx_wb));
    return true;
}

static bool music_start(void)
{
    if (s_count == 0) return false;              /* no .mp3 files: sound effects still work */

    if (mpg123_init() != MPG123_OK) return false;
    s_mpg_init = true;

    if (!setup_mpg123_handle()) {
        release_mpg123();
        return false;
    }

    s_pcm = (s16 *)linearAlloc((size_t)NUM_BUFS * FRAMES_PER_BUF * BYTES_PER_FRAME);
    if (!s_pcm) {
        release_mpg123();
        return false;
    }

    s_quit = false;
    s_skip = false;
    s_cur  = 0;

    /* Allow the app to use some time on the syscore (core 1) on Old 3DS. */
    APT_SetAppCpuTimeLimit(30);

    s32 prio = 0x30;
    svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    prio += 1;                                   /* lower priority than the main thread */
    if (prio > 0x3F) prio = 0x3F;

    s_thread = threadCreate(audio_thread, NULL, THREAD_STACK, prio, 1, false);
    if (!s_thread)
        s_thread = threadCreate(audio_thread, NULL, THREAD_STACK, prio, 0, false);

    if (!s_thread) {
        linearFree(s_pcm);
        s_pcm = NULL;
        release_mpg123();
        return false;
    }
    return true;
}

void music_init(void)
{
    if (s_inited) return;

    mkdir("sdmc:/3ds", 0777);
    mkdir("sdmc:/3ds/ao3", 0777);
    mkdir(MUSIC_DIR, 0777);

    scan_tracks();

    if (R_FAILED(ndspInit())) return;            /* e.g. dspfirm.cdc missing */
    ndspSetOutputMode(NDSP_OUTPUT_STEREO);

    if (!sfx_init()) s_sfx_pcm = NULL;           /* no effects, music can still work */

    s_enabled = (g_cfg.music_autostart == 1);    /* paused on boot unless autostart is on */
    music_set_volume(g_cfg.music_vol);

    s_inited = true;
    s_have_music = music_start();
}

void music_toggle(void)
{
    s_enabled = !s_enabled;
}

bool music_is_enabled(void)
{
    return s_have_music && s_enabled;
}

void music_next(void)
{
    if (s_have_music) s_skip = true;
}

void music_set_volume(int vol)
{
    if (vol < 0) vol = 0;
    if (vol > 100) vol = 100;
    s_volume = vol;
    s_vol_dirty = true;                          /* audio thread sets ndspChnSetMix(0, vol / 100.0f) */
}

void music_exit(void)
{
    if (!s_inited) return;

    if (s_thread) {
        s_quit = true;
        threadJoin(s_thread, U64_MAX);           /* thread closes the open file on exit */
        threadFree(s_thread);
        s_thread = NULL;
    }

    ndspChnReset(0);
    ndspChnReset(1);
    ndspExit();

    release_mpg123();

    if (s_pcm) { linearFree(s_pcm); s_pcm = NULL; }
    if (s_sfx_pcm) { linearFree(s_sfx_pcm); s_sfx_pcm = NULL; }
    s_have_music = false;
    s_inited = false;
}

/* id: 0 = cursor move, 1 = select/enter, 2 = back, 3 = done loading, 4 = typewriter letter click */
void sfx_play(int id)
{
    if (!g_cfg.sfx_enabled || !s_inited) return;
    if (!s_sfx_pcm || id < 0 || id >= SFX_COUNT) return;

    /* the typewriter tick fires many times a second, so it plays at ~45% to stay soft */
    const float vol = (id == 4) ? 0.45f : 0.8f;

    float mix[12];
    memset(mix, 0, sizeof(mix));
    mix[0] = mix[1] = vol;

    ndspChnReset(1);                             /* cut any effect still playing */
    ndspChnSetInterp(1, NDSP_INTERP_LINEAR);
    ndspChnSetRate(1, (float)SFX_RATE);
    ndspChnSetFormat(1, NDSP_FORMAT_MONO_PCM16);
    ndspChnSetMix(1, mix);

    memset(&s_sfx_wb[id], 0, sizeof(ndspWaveBuf));
    s_sfx_wb[id].data_vaddr = s_sfx_pcm + (size_t)id * SFX_MAX;
    s_sfx_wb[id].nsamples   = (u32)s_sfx_len[id];
    s_sfx_wb[id].looping    = false;
    ndspChnWaveBufAdd(1, &s_sfx_wb[id]);
}K : i == 1 ? LA_PREV : LA_NEXT;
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
        snprintf(l, sizeof l, "by %s", it->sub);
        Tfit(l, 8, y, 384, 0.45f, C_ACC); y += LH1 * 0.45f + 1;
        if (it->fandom[0]) { Tfit(it->fandom, 8, y, 384, 0.4f, C_DIM); y += LH1 * 0.4f + 1; }
        Tfit(it->info, 8, y, 384, 0.4f, C_DIM); y += LH1 * 0.4f + 6;
        if (it->summary[0]) draw_wrapped(it->summary, 8, y, 384, 0.42f, C_FG, 9);
    } else if (it->info[0]) Tfit(it->info, 8, y, 384, 0.45f, C_DIM);
}

/* ================= app state ================= */
typedef enum { S_MENU, S_LIST, S_WORK, S_CHAPS, S_READ, S_SET } Screen;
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
static int ssel;                                       /* selected button on the settings screen */
static LC chc;

static Item last_it; static bool has_last;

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
}

static void go_menu(void) {
    if (cv_valid) free(cv.lc.it);
    while (sp > 0) free(stk[--sp].lc.it);
    cv_valid = false;
    has_last = last_get(&last_it);
    scr = S_MENU;
}

/* ---------- list views ---------- */
static bool build_view(View *nv, const char *title, const char *base, Parser p, bool paged, int page, const char *filter) {
    memset(nv, 0, sizeof *nv);
    char url[420];
    if (page > 1) snprintf(url, sizeof url, "%s%s%spage=%d", AO3_HOST, base, strchr(base, '?') ? "&" : "?", page);
    else snprintf(url, sizeof url, "%s%s", AO3_HOST, base);
    busy("Loading...");
    char err[200];
    char *h = net_get(url, err, sizeof err);
    if (!h) { notice("Network error", err); return false; }
    int cap = p == P_TAGS ? 1200 : 100;
    Item *arr = malloc((size_t)cap * sizeof(Item));
    if (!arr) { free(h); notice("Error", "Out of memory."); return false; }
    int n = p == P_WORKS ? parse_works(h, arr, cap) : p == P_PEOPLE ? parse_people(h, arr, cap) : parse_tags(h, arr, cap, filter);
    nv->hnext = paged && page_has_next(h);
    free(h);
    if (!n) { free(arr); notice("Nothing found", "No results on that page."); return false; }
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
    if (!n) { free(arr); notice("Empty", "Nothing here yet."); return; }
    View nv; memset(&nv, 0, sizeof nv);
    nv.lc.it = arr; nv.lc.n = n; nv.parser = P_LOCAL; nv.page = 1;
    snprintf(nv.title, sizeof nv.title, "%s", title);
    install_view(nv, true);
}

static const struct { const char *name, *path; } MEDIA[] = {
    {"Anime & Manga", "/media/Anime%20*a*%20Manga/fandoms"},
    {"Books & Literature", "/media/Books%20*a*%20Literature/fandoms"},
    {"Cartoons & Comics & Graphic Novels", "/media/Cartoons%20*a*%20Comics%20*a*%20Graphic%20Novels/fandoms"},
    {"Celebrities & Real People", "/media/Celebrities%20*a*%20Real%20People/fandoms"},
    {"Movies", "/media/Movies/fandoms"},
    {"Music & Bands", "/media/Music%20*a*%20Bands/fandoms"},
    {"Other Media", "/media/Other%20Media/fandoms"},
    {"Theater", "/media/Theater/fandoms"},
    {"TV Shows", "/media/TV%20Shows/fandoms"},
    {"Video Games", "/media/Video%20Games/fandoms"},
    {"Uncategorized Fandoms", "/media/Uncategorized%20Fandoms/fandoms"},
};

static void open_media(void) {
    int n = (int)(sizeof MEDIA / sizeof MEDIA[0]);
    Item *a = calloc((size_t)n, sizeof(Item));
    if (!a) return;
    for (int i = 0; i < n; i++) {
        a[i].kind = K_MEDIA;
        snprintf(a[i].title, sizeof a[i].title, "%s", MEDIA[i].name);
        snprintf(a[i].path, sizeof a[i].path, "%s", MEDIA[i].path);
        snprintf(a[i].info, sizeof a[i].info, "Browse fandoms");
    }
    open_local("Browse fandoms", a, n);
}

static void list_back(void) {
    free(cv.lc.it);
    if (sp > 0) cv = stk[--sp];
    else { cv_valid = false; go_menu(); }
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
        if (!ask("Filter fandoms by name (blank = first 1200)", f, sizeof f, true)) return;
        open_view(it->title, it->path, P_TAGS, false, f, true);
        break; }
    case K_TAG: case K_AUTHOR:
        open_view(it->title, it->path, P_WORKS, true, NULL, true);
        break;
    default: break;
    }
}

/* ---------- chapters / reading ---------- */
static bool ensure_chapters(void) {
    if (chs && !strcmp(chs_for, cw.id)) return true;
    free(chs); chs = NULL; nch = 0; chs_for[0] = 0;
    Item *arr = malloc(600 * sizeof(Item));
    if (!arr) { notice("Error", "Out of memory."); return false; }
    int n = off_meta_read(cw.id, arr, 600);
    if (n <= 0) {
        busy("Loading chapter list...");
        char url[160], err[200];
        snprintf(url, sizeof url, AO3_HOST "/works/%s/navigate", cw.id);
        char *h = net_get(url, err, sizeof err);
        if (!h) { free(arr); notice("Network error", err); return false; }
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
    if (!h) { notice("Network error", err); return NULL; }
    const char *pb = page_problem(h);
    if (pb) { notice("Can't open", pb); free(h); return NULL; }
    if (np) page_nav(h, np, nc, pp, pc);
    char *t = extract_chapter(h);
    free(h);
    if (!t) notice("Error", "Couldn't find the story text on that page.");
    return t;
}
static char *fetch_chapter(int ch) { return fetch_page(chs[ch].path, NULL, 0, NULL, 0); }

static int rd_rows(void) { int r = (int)((SH - 10) / (LH1 * fscale + 1)); return r < 1 ? 1 : r; }
static long cur_off(void) { return (rl.n && top_line < rl.n) ? (long)rl.a[top_line].off : 0; }
static void clamp_top(void) {
    int mt = rl.n - rd_rows(); if (mt < 0) mt = 0;
    if (top_line > mt) top_line = mt;
    if (top_line < 0) top_line = 0;
}
static void rewrap(long off) {
    wrap(text, tlen, 380 * 0.97f, fscale, &rl);
    if (off == LONG_MAX) top_line = rl.n;
    else { top_line = 0; for (int i = 0; i < rl.n; i++) { if ((long)rl.a[i].off <= off) top_line = i; else break; } }
    clamp_top();
}

static bool have_list(void) { return chs && !strcmp(chs_for, cw.id); }

static bool show_text(char *raw, const char *title, int idx, const char *path, long off) {
    size_t hl = strlen(title) + 8;
    char *t = malloc(hl + strlen(raw) + 1);
    if (!t) { free(raw); notice("Error", "Out of memory."); return false; }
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
    if (!off_chapter_read(cw.id, ch, &raw)) {
        busy("Loading chapter...");
        raw = fetch_page(chs[ch].path, NULL, 0, NULL, 0);
        if (!raw) return false;
    }
    return show_text(raw, chs[ch].title, ch, chs[ch].path, off);
}

/* chapter without a list: prev/next come from the page's own links */
static bool open_linear(const char *path0, int idx, long off) {
    char path[96], np[96], pp[96], title[128];
    snprintf(path, sizeof path, "%s", path0);
    busy("Loading chapter...");
    char *raw = fetch_page(path, np, sizeof np, pp, sizeof pp);
    if (!raw) return false;
    if (np[0] || pp[0] || idx > 0) snprintf(title, sizeof title, "Chapter %d", idx + 1);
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
        snprintf(m, sizeof m, "Saving chapter %d of %d", i + 1, nch);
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
            if (hidKeysHeld() & KEY_B) { notice("Stopped", "Save cancelled. Partial chapters are kept."); return; }
        }
    }
    off_meta_write(&cw, chs, nch);
    cw_off = true;
    notice("Saved", "This work is now available offline.");
}

/* ================= screens ================= */
static Btn mb[8] = {
    {8, 8, 148, 50, "Search Works"}, {164, 8, 148, 50, "Search Authors"},
    {8, 66, 148, 50, "Browse Fandoms"}, {164, 66, 148, 50, "Search Tags"},
    {8, 124, 148, 50, "Bookmarks"}, {164, 124, 148, 50, "Offline Library"},
    {8, 182, 148, 50, "Continue Reading"}, {164, 182, 148, 50, "Settings"}};

static void draw_menu(void) {
    on_top();
    C2D_DrawRectSolid(0, 0, 0.3f, 400, 70, C_ACC);
    Tc("Archive of Our Own", 200, 8, 0.8f, C_ONACC);
    Tc("for Nintendo 3DS", 200, 40, 0.5f, C_ONACC);
    if (has_last) {
        Tc("Continue where you left off:", 200, 92, 0.45f, C_DIM);
        Tfit(last_it.title, 20, 112, 360, 0.55f, C_FG);
        char b[120]; snprintf(b, sizeof b, "by %s", last_it.sub);
        Tfit(b, 20, 134, 360, 0.45f, C_ACC);
    }
    Tc("D-pad + A: select    SELECT: night mode    START: quit", 200, 214, 0.4f, C_DIM);
    on_bot();
    for (int i = 0; i < 8; i++) draw_btn(&mb[i], 0.5f, i == msel);
}

static void do_search(const char *hint, const char *fmt, Parser p, const char *title) {
    char q[64], e[200], base[300];
    if (!ask(hint, q, sizeof q, false)) return;
    urlenc(q, e, sizeof e);
    snprintf(base, sizeof base, fmt, e);
    char t[64]; snprintf(t, sizeof t, "%s: %s", title, q);
    open_view(t, base, p, true, NULL, true);
}

/* Tag search with an AO3 category: tag_search[type]=Fandom / Character / Relationship / Freeform */
static void do_tag_search(void) {
    static const char *const labels[4] = {"Fandoms", "Characters", "Relationships", "Tropes / Freeform Tags"};
    static const char *const types[4] = {"Fandom", "Character", "Relationship", "Freeform"};
    int c = choose("Search Tags", "Pick which kind of tag to search for.", labels, 4, 0, NULL);
    if (c < 0) return;
    char hint[64], q[64], e[200], base[300], t[64];
    snprintf(hint, sizeof hint, "Search %s", labels[c]);
    if (!ask(hint, q, sizeof q, false)) return;
    urlenc(q, e, sizeof e);
    snprintf(base, sizeof base, "/tags/search?tag_search%%5Bname%%5D=%s&tag_search%%5Btype%%5D=%s&commit=Search", e, types[c]);
    snprintf(t, sizeof t, "%s: %s", labels[c], q);
    open_view(t, base, P_TAGS, true, NULL, true);
}

static void menu_action(int i) {
    switch (i) {
    case 0: do_search("Search works (title, tag, author...)", "/works/search?work_search%%5Bquery%%5D=%s&commit=Search", P_WORKS, "Works"); break;
    case 1: do_search("Search authors", "/people/search?people_search%%5Bquery%%5D=%s&commit=Search", P_PEOPLE, "Authors"); break;
    case 2: open_media(); break;
    case 3: do_tag_search(); break;
    case 4: { Item *a = malloc(500 * sizeof(Item)); if (a) open_local("Bookmarks", a, bm_load(a, 500)); break; }
    case 5: { Item *a = malloc(200 * sizeof(Item)); if (a) open_local("Offline library", a, off_list(a, 200)); break; }
    case 6:
        if (!has_last) { notice("Nothing yet", "Open a story first."); break; }
        set_work(&last_it); work_ret = S_MENU; scr = S_WORK;
        do_read();
        break;
    case 7: scr = S_SET; break;
    }
}

static void menu_input(void) {
    if ((kr & KEY_DUP) && msel >= 2) msel -= 2;
    if ((kr & KEY_DDOWN) && msel < 6) msel += 2;
    if ((kr & KEY_DLEFT) && (msel & 1)) msel--;
    if ((kr & KEY_DRIGHT) && !(msel & 1)) msel++;
    if (kd & KEY_A) { menu_action(msel); return; }
    if (tap) for (int i = 0; i < 8; i++) if (hit(&mb[i], tapx, tapy)) { msel = i; menu_action(i); break; }
}

static Btn wb[5] = {{8, 30, 304, 50, "Chapters"}, {8, 90, 148, 48, ""}, {164, 90, 148, 48, ""},
                    {8, 148, 148, 48, "Author's works"}, {164, 148, 148, 48, "Back"}};
static const int w_up[5] = {0, 0, 0, 1, 2}, w_dn[5] = {1, 3, 4, 3, 4};
static const int w_lf[5] = {0, 1, 1, 3, 3}, w_rt[5] = {0, 2, 2, 4, 4};

static void draw_work(void) {
    draw_top_item(&cw, "Work", 0, 0);
    int ch; long off;
    if (prog_get(cw.id, &ch, &off)) {
        char b[96]; snprintf(b, sizeof b, "Last read: chapter %d", ch + 1);
        T(b, 8, 218, 0.42f, C_ACC);
    }
    if (cw_off) T("Saved offline", 300, 218, 0.42f, C_DIM);
    on_bot();
    wb[1].l = cw_marked ? "Unbookmark" : "Bookmark";
    wb[2].l = cw_off ? "Re-save offline" : "Save offline";
    for (int i = 0; i < 5; i++) draw_btn(&wb[i], 0.5f, i == wsel);
}

static void work_input(void) {
    int hitb = -1;
    if (kr & KEY_DUP) wsel = w_up[wsel];
    if (kr & KEY_DDOWN) wsel = w_dn[wsel];
    if (kr & KEY_DLEFT) wsel = w_lf[wsel];
    if (kr & KEY_DRIGHT) wsel = w_rt[wsel];
    if (tap) for (int i = 0; i < 5; i++) if (hit(&wb[i], tapx, tapy)) { hitb = i; wsel = i; }
    if (kd & KEY_A) hitb = wsel;
    if (kd & KEY_B) hitb = 4;
    switch (hitb) {
    case 0: open_chapter_list(); break;
    case 1: cw_marked = bm_toggle(&cw); break;
    case 2: save_offline(); break;
    case 3:
        if (cw.path[0]) open_view(cw.sub, cw.path, P_WORKS, true, NULL, true);
        else notice("No author", "This work is anonymous.");
        break;
    case 4:
        if (work_ret == S_LIST && cv_valid) scr = S_LIST; else go_menu();
        break;
    }
}

/* ---------- settings ---------- */
static Btn sb[3] = {{8, 40, 304, 50, ""}, {8, 100, 304, 50, "Customize Theme Colors"}, {8, 182, 304, 50, "Back"}};

static void draw_settings(void) {
    on_top();
    C2D_DrawRectSolid(0, 0, 0.3f, 400, 22, C_ACC);
    Tfit("Settings", 8, 2, 384, 0.5f, C_ONACC);
    float y = draw_wrapped("Allow Mature/Explicit (18+) lets AO3 show adult works (sends the view_adult cookie). "
                           "When OFF, Mature and Explicit works are hidden from search results and adult works won't open.",
                           8, 32, 384, 0.5f, C_FG, 9);
    draw_wrapped("Customize Theme Colors: set the background, text and cursor colors with #RRGGBB hex codes.",
                 8, y + 8, 384, 0.5f, C_DIM, 4);
    on_bot();
    static char lab[64];
    snprintf(lab, sizeof lab, "Allow Mature/Explicit (18+): %s", g_mature ? "ON" : "OFF");
    sb[0].l = lab;
    for (int i = 0; i < 3; i++) draw_btn(&sb[i], 0.5f, i == ssel);
}

static void settings_input(void) {
    int h = -1;
    if ((kr & KEY_DUP) && ssel > 0) ssel--;
    if ((kr & KEY_DDOWN) && ssel < 2) ssel++;
    if (tap) for (int i = 0; i < 3; i++) if (hit(&sb[i], tapx, tapy)) { h = i; ssel = i; }
    if (kd & KEY_A) h = ssel;
    if (kd & KEY_B) h = 2;
    switch (h) {
    case 0: g_mature = !g_mature; settings_save(); theme_save(); break;   /* theme_save keeps theme lines in settings.cfg */
    case 1: theme_menu(); break;
    case 2: go_menu(); break;
    }
}

/* ---------- reader ---------- */
static Btn rb_prev = {4, 30, 154, 110, "< PAGE"}, rb_next = {162, 30, 154, 110, "PAGE >"};
static Btn rb[6] = {{4, 190, 50, 44, "Ch -"}, {57, 190, 50, 44, "Ch +"}, {110, 190, 50, 44, "A -"},
                    {163, 190, 50, 44, "A +"}, {216, 190, 50, 44, ""}, {269, 190, 47, 44, "Back"}};

static void draw_reader(void) {
    on_top();
    float lh = LH1 * fscale + 1;
    int rows = rd_rows();
    for (int r = 0; r < rows; r++) {
        int i = top_line + r;
        if (i >= rl.n) break;
        Tn(text + rl.a[i].off, rl.a[i].len, 10, 5 + r * lh, fscale, C_FG);
    }
    on_bot();
    C2D_DrawRectSolid(0, 0, 0.3f, 320, 24, C_ACC);
    char b[120];
    int span = rl.n - rows;
    int pct = span > 0 ? top_line * 100 / span : 100;
    if (pct > 100) pct = 100;
    snprintf(b, sizeof b, "%d%%", pct);
    float bw = tw(b, 0.5f);
    char h[140];
    if (have_list()) snprintf(h, sizeof h, "Ch %d/%d  %s", rd_ch + 1, nch, cw.title);
    else snprintf(h, sizeof h, "Ch %d  %s", rd_ch + 1, cw.title);
    Tfit(h, 6, 3, 300 - bw, 0.45f, C_ONACC);
    T(b, 314 - bw, 3, 0.5f, C_ONACC);
    draw_btn(&rb_prev, 0.55f, false);
    draw_btn(&rb_next, 0.55f, false);
    C2D_DrawRectSolid(16, 154, 0.3f, 288, 12, C_BTN);
    float fr = span > 0 ? (float)top_line / span : 1.0f;
    C2D_DrawRectSolid(16 + fr * 278, 150, 0.4f, 10, 20, C_ACC);
    rb[4].l = cw_marked ? "Marked" : "Mark";
    for (int i = 0; i < 6; i++) draw_btn(&rb[i], 0.42f, false);
}

static void change_font(float d) {
    float ns = fscale + d;
    if (ns < 0.34f || ns > 0.81f) return;
    long keep = cur_off();
    fscale = ns;
    rewrap(keep);
}

static void reader_input(void) {
    int rows = rd_rows();
    int span = rl.n - rows; if (span < 0) span = 0;
    int before = top_line;
    float lh = LH1 * fscale + 1;

    bool pgdn = (kd & (KEY_R | KEY_A)) || (tap && hit(&rb_next, tapx, tapy));
    bool pgup = (kd & KEY_L) || (tap && hit(&rb_prev, tapx, tapy));
    if (kr & KEY_DDOWN) top_line++;
    if (kr & KEY_DUP) top_line--;
    if (kd & KEY_TOUCH) racc = 0;
    bool slider = (kh & KEY_TOUCH) && sy >= 144 && sy <= 178;
    if (moved && (kh & KEY_TOUCH) && !slider && sy < 186) {        /* drag text */
        racc += drag_dy;
        while (racc >= lh) { top_line--; racc -= lh; }
        while (racc <= -lh) { top_line++; racc += lh; }
    }
    if (slider && span > 0) {
        float f = (lx - 16) / 288.0f;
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
    if (tap) {
        if (hit(&rb[0], tapx, tapy) && can_step(-1)) { step_chapter(-1, 0); return; }
        if (hit(&rb[1], tapx, tapy) && can_step(1)) { step_chapter(1, 0); return; }
        if (hit(&rb[2], tapx, tapy)) { change_font(-0.05f); return; }
        if (hit(&rb[3], tapx, tapy)) { change_font(0.05f); return; }
        if (hit(&rb[4], tapx, tapy)) cw_marked = bm_toggle(&cw);
    }
    if ((kd & KEY_X) && can_step(1)) { step_chapter(1, 0); return; }
    if ((kd & KEY_Y)) cw_marked = bm_toggle(&cw);
    clamp_top();
    if (top_line != before) dirty = true;
    if (dirty && ++savetick > 90) { prog_set(cw.id, rd_ch, cur_off(), rd_path); dirty = false; savetick = 0; }
    if ((kd & KEY_B) || (tap && hit(&rb[5], tapx, tapy))) {
        prog_set(cw.id, rd_ch, cur_off(), rd_path);
        scr = S_WORK;
    }
}

/* ================= main ================= */
int main(void) {
    gfxInitDefault();
    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE);
    C2D_Init(C2D_DEFAULT_MAX_OBJECTS);
    C2D_Prepare();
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
    net_init();
    music_init();
    has_last = last_get(&last_it);

    while (aptMainLoop()) {
        poll();
        if (kd & KEY_SELECT) { night = !night; theme(); }
        if (scr == S_MENU && (kd & KEY_START)) break;

        frame_begin();
        switch (scr) {
        case S_MENU: draw_menu(); break;
        case S_LIST: {
            LC *l = &cv.lc;
            draw_top_item(l->n ? &l->it[l->sel] : NULL, cv.title, l->sel, l->n);
            list_draw_bottom(l, cv.title, cv.paged, cv.page);
            break; }
        case S_WORK: draw_work(); break;
        case S_CHAPS:
            draw_top_item(&chs[chc.sel], cw.title, chc.sel, chc.n);
            list_draw_bottom(&chc, "Chapters", false, 1);
            break;
        case S_READ: draw_reader(); break;
        case S_SET: draw_settings(); break;
        }
        frame_end();

        switch (scr) {
        case S_MENU: menu_input(); break;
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
        }
    }

    if (scr == S_READ) prog_set(cw.id, rd_ch, cur_off(), rd_path);
    net_exit();
    C2D_TextBufDelete(tb);
    C2D_TextBufDelete(mtb);
    C2D_Fini();
    C3D_Fini();
    gfxExit();
    return 0;
}