#include "gfx.h"
#include "hw.h"
#include "audio.h"
#include "usb.h"
#include "bt.h"
#include "library.h"
#include "eq.h"
#include "cover.h"
#include "search.h"
#include "diag.h"
#include "playlist.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <poll.h>
#include <time.h>
#include <math.h>
#include <dirent.h>
#include <signal.h>
#include <sys/stat.h>

#define VERSION "0.1"
#define MUSIC_ROOT "/mnt/sd_0"
#define STATE_FILE "/mnt/sd_0/ap80dev/player_state.txt"
#define CMD_FIFO "/tmp/ap80p.cmd"
#define EXIT_TO_STOCK 20
#define EXIT_RESTART 21   // boot.sh restarts the player (used by deploy)

#define C_BG     0x101216
#define C_PANEL  0x1c1f26
#define C_LINE   0x2a2e37
#define C_TEXT   0xffffff
#define C_DIM    0xb4b9c4
#define C_ACCENT 0x05a1de   // iPod blue (was orange 0xff8a3d)
#define C_PRESS  0x2b303b
// iPod classic selection and scrubber colours, sampled from the reference photo:
// the selected row runs light blue (top) to deep blue (bottom); the scrubber uses the same blue.
#define IPOD_SEL_TOP 0x2db9ee
#define IPOD_SEL_MID 0x05a1de
#define IPOD_SEL_BOT 0x0090d2
#define C_SCRUB      0x05a1de

static struct {
    int volume, max_volume, brightness, timeout_idx, filter, resume_play, auto_rotate, orientation, text_size, vol_step;
    char browse[PATH_MAXLEN];
    char queue_root[PATH_MAXLEN]; int queue_recursive;
    char track[PATH_MAXLEN]; double pos;
    int bt_on, bt_volume; char bt_mac[18], bt_name[64];   // Bluetooth output; volume is per output
    int autooff_idx;                                     // index into autooff_min
    int shuffle;
    int lib_mode;
    float eq_manual[EQ_BANDS];                           // trim of each band, dB
    float eq_mseb[MSEB_N];                               // MSEB-style controls, steps -6..+6
} cfg = { 25, 100, 120, 2, 0, 0, 0, ROT_PORTRAIT, 0, 1, MUSIC_ROOT, "", 0, "", 0, 0, 60, "", "", 1, 0, 1, { 0 }, { 0 }};

static const int timeouts[] = { 15, 30, 60, 120, 300, 0 };
static const char *timeout_names[] = { "15 s", "30 s", "1 мин", "2 мин", "5 мин", "Никогда" };
static const int autooff_min[] = { 5, 10, 15, 30, 60, 0 };   // power off after this long with nothing played or touched
static const char *autooff_names[] = { "5 мин", "10 мин", "15 мин", "30 мин", "1 час", "Никогда" };
static const char *orient_names[] = { "Портрет", "Альбом", "Портрет, вверх ногами", "Альбом, перевёрнутый" };
static const char *filter_names[] = { "Линейная фаза, быстрый", "Линейная фаза, медленный", "Минимальная фаза, быстрый", "Минимальная фаза, медленный",
                                      "Аподизирующий, быстрый", "Аподизирующий, медленный", "Испр. минимальная фаза", "Жёсткий срез" };

static int usb_mode;          // 0 = normal, 1 = "connected to computer" prompt, 2 = SD card exported over USB
static int usb_prompt_done;   // prompt already answered for this cable connection

// "a,b,c" <-> float arrays for the state file
static void fmt_floats(char *o, size_t n, const float *a, int cnt) {
    o[0] = 0;
    for (int i = 0; i < cnt; i++) {
        char t[16]; snprintf(t, sizeof t, i ? ",%.1f" : "%.1f", a[i]);
        strncat(o, t, n - strlen(o) - 1);
    }
}
static void parse_floats(const char *s, float *out, int cnt) {
    for (int i = 0; i < cnt && *s; i++) {
        char *e; out[i] = strtof(s, &e);
        if (e == s) break;
        s = *e == ',' ? e + 1 : e;
    }
}

static void save_state(void) {
    if (usb_mode == 2) return;  // SD card belongs to the computer
    char eman[256], eseb[128];
    fmt_floats(eman, sizeof eman, cfg.eq_manual, EQ_BANDS);
    fmt_floats(eseb, sizeof eseb, cfg.eq_mseb, MSEB_N);
    audio_status_t st; audio_status(&st);
    if (st.has_queue) { snprintf(cfg.track, sizeof cfg.track, "%s", st.path); cfg.pos = st.pos; }
    char tmp[] = STATE_FILE ".tmp";
    FILE *f = fopen(tmp, "w"); if (!f) return;
    fprintf(f, "volume=%d\nmax_volume=%d\nbrightness=%d\ntimeout=%d\nfilter=%d\nresume_play=%d\nauto_rotate=%d\norientation=%d\ntext_size=%d\nvol_step=%d\nbrowse=%s\nqueue_root=%s\nqueue_recursive=%d\ntrack=%s\npos=%.1f\nbt_on=%d\nbt_volume=%d\nbt_mac=%s\nbt_name=%s\nauto_off=%d\nshuffle=%d\nlib_mode=%d\neq_manual=%s\neq_mseb=%s\n",
            cfg.volume, cfg.max_volume, cfg.brightness, cfg.timeout_idx, cfg.filter, cfg.resume_play, cfg.auto_rotate, cfg.orientation, cfg.text_size, cfg.vol_step, cfg.browse,
            cfg.queue_root, cfg.queue_recursive, cfg.track, cfg.pos, cfg.bt_on, cfg.bt_volume, cfg.bt_mac, cfg.bt_name, cfg.autooff_idx, cfg.shuffle, cfg.lib_mode, eman, eseb);
    fclose(f); rename(tmp, STATE_FILE);
}

static void load_state(void) {
    FILE *f = fopen(STATE_FILE, "r"); if (!f) return;
    char line[PATH_MAXLEN + 32];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *v = strchr(line, '='); if (!v) continue; *v++ = 0;
        if (!strcmp(line, "volume")) cfg.volume = atoi(v);
        else if (!strcmp(line, "max_volume")) cfg.max_volume = atoi(v);
        else if (!strcmp(line, "brightness")) cfg.brightness = atoi(v);
        else if (!strcmp(line, "timeout")) cfg.timeout_idx = atoi(v);
        else if (!strcmp(line, "filter")) cfg.filter = atoi(v);
        else if (!strcmp(line, "resume_play")) cfg.resume_play = atoi(v);
        else if (!strcmp(line, "auto_rotate")) cfg.auto_rotate = atoi(v);
        else if (!strcmp(line, "orientation")) cfg.orientation = atoi(v);
        else if (!strcmp(line, "text_size")) cfg.text_size = atoi(v);
        else if (!strcmp(line, "vol_step")) cfg.vol_step = atoi(v);
        else if (!strcmp(line, "browse")) snprintf(cfg.browse, sizeof cfg.browse, "%s", v);
        else if (!strcmp(line, "queue_root")) snprintf(cfg.queue_root, sizeof cfg.queue_root, "%s", v);
        else if (!strcmp(line, "queue_recursive")) cfg.queue_recursive = atoi(v);
        else if (!strcmp(line, "track")) snprintf(cfg.track, sizeof cfg.track, "%s", v);
        else if (!strcmp(line, "pos")) cfg.pos = atof(v);
        else if (!strcmp(line, "bt_on")) cfg.bt_on = atoi(v) != 0;
        else if (!strcmp(line, "bt_volume")) cfg.bt_volume = atoi(v);
        else if (!strcmp(line, "bt_mac")) snprintf(cfg.bt_mac, sizeof cfg.bt_mac, "%s", v);
        else if (!strcmp(line, "bt_name")) snprintf(cfg.bt_name, sizeof cfg.bt_name, "%s", v);
        else if (!strcmp(line, "auto_off")) cfg.autooff_idx = atoi(v);
        else if (!strcmp(line, "shuffle")) cfg.shuffle = atoi(v) != 0;
        else if (!strcmp(line, "lib_mode")) cfg.lib_mode = atoi(v) != 0;
        else if (!strcmp(line, "eq_manual")) parse_floats(v, cfg.eq_manual, EQ_BANDS);
        else if (!strcmp(line, "eq_mseb")) parse_floats(v, cfg.eq_mseb, MSEB_N);
    }
    fclose(f);
    if (cfg.max_volume < 10 || cfg.max_volume > 100) cfg.max_volume = 100;
    if (cfg.volume < 0) cfg.volume = 0; if (cfg.volume > cfg.max_volume) cfg.volume = cfg.max_volume;
    if (cfg.bt_volume < 0) cfg.bt_volume = 0; if (cfg.bt_volume > cfg.max_volume) cfg.bt_volume = cfg.max_volume;
    if (cfg.brightness < 5 || cfg.brightness > 255) cfg.brightness = 120;
    if (cfg.timeout_idx < 0 || cfg.timeout_idx > 5) cfg.timeout_idx = 2;
    if (cfg.autooff_idx < 0 || cfg.autooff_idx > 5) cfg.autooff_idx = 1;
    cfg.filter &= 7; cfg.orientation &= 3; cfg.auto_rotate = !!cfg.auto_rotate; cfg.text_size &= 3;
    if (cfg.vol_step < 1 || cfg.vol_step > 3) cfg.vol_step = 1;
}

typedef struct { char *name; int is_dir; } entry_t;
static entry_t *ents; static int nents, has_audio_here, lib_gen;
static srch_t cur_q;                       // the search query, compiled (cur_q.nw = its words)
static int srch_on, srch_kbd;              // search is open; its keypad is shown
static int *vis, nvis;                     // file mode: the entries of this folder that match the query
static int cover_full;                     // the cover of the playing track is shown at full size
static int filtering(void) { return srch_on && cur_q.nw > 0; }
static void vis_rebuild(void);

static int hidden(const char *n) {
    return n[0] == '.' || !strcmp(n, "ap80dev") || !strcmp(n, "book") || !strcmp(n, "screensavers") || !strcmp(n, "System Volume Information") || !strcmp(n, "$RECYCLE.BIN") || !strcmp(n, "LOST.DIR");
}
static int ent_cmp(const void *a, const void *b) {
    const entry_t *x = a, *y = b;
    if (x->is_dir != y->is_dir) return y->is_dir - x->is_dir;
    return strcasecmp(x->name, y->name);
}
static int is_dir_path(const char *p) { struct stat s; return !stat(p, &s) && S_ISDIR(s.st_mode); }

static void lib_load(const char *dir) {
    for (int i = 0; i < nents; i++) free(ents[i].name);
    free(ents); ents = NULL; nents = 0; has_audio_here = 0;
    DIR *d = opendir(dir); if (!d) return;
    int cap = 0; struct dirent *e; char p[PATH_MAXLEN];
    while ((e = readdir(d))) {
        if (hidden(e->d_name)) continue;
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        int isd = e->d_type == DT_DIR || (e->d_type == DT_UNKNOWN && is_dir_path(p));
        if (!isd && !audio_is_audio_file(e->d_name)) continue;
        if (nents == cap) { cap = cap ? cap * 2 : 64; ents = realloc(ents, cap * sizeof *ents); }
        ents[nents++] = (entry_t){ strdup(e->d_name), isd };
        if (!isd) has_audio_here = 1;
    }
    closedir(d);
    qsort(ents, nents, sizeof *ents, ent_cmp);
    lib_gen++;
    vis_rebuild();
}

typedef struct { char **v; int n, cap; } strvec_t;
static void sv_push(strvec_t *s, const char *p) { if (s->n == s->cap) { s->cap = s->cap ? s->cap * 2 : 64; s->v = realloc(s->v, s->cap * sizeof(char *)); } s->v[s->n++] = strdup(p); }
static int str_cmp(const void *a, const void *b) { return strcasecmp(*(char *const *)a, *(char *const *)b); }

// Collects audio files under dir (sorted; subfolders after the files of a folder when recursive).
static void collect(const char *dir, int recursive, strvec_t *out, int depth) {
    if (depth > 8 || out->n > 20000) return;
    DIR *d = opendir(dir); if (!d) return;
    strvec_t files = { 0 }, dirs = { 0 }; struct dirent *e; char p[PATH_MAXLEN];
    while ((e = readdir(d))) {
        if (hidden(e->d_name)) continue;
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        int isd = e->d_type == DT_DIR || (e->d_type == DT_UNKNOWN && is_dir_path(p));
        if (isd) { if (recursive) sv_push(&dirs, p); }
        else if (audio_is_audio_file(e->d_name)) sv_push(&files, p);
    }
    closedir(d);
    qsort(files.v, files.n, sizeof(char *), str_cmp); qsort(dirs.v, dirs.n, sizeof(char *), str_cmp);
    for (int i = 0; i < files.n; i++) { sv_push(out, files.v[i]); free(files.v[i]); }
    for (int i = 0; i < dirs.n; i++) { collect(dirs.v[i], 1, out, depth + 1); free(dirs.v[i]); }
    free(files.v); free(dirs.v);
}

static int start_queue(const char *root_in, int recursive, const char *track, double pos, int autoplay) {
    char root[PATH_MAXLEN]; snprintf(root, sizeof root, "%s", root_in);  // root_in may alias cfg.queue_root
    strvec_t s = { 0 }; collect(root, recursive, &s, 0);
    if (!s.n) { free(s.v); return -1; }
    int idx = track ? 0 : -1;
    if (track) {
        for (int i = 0; i < s.n; i++) if (!strcmp(s.v[i], track)) { idx = i; break; }
        if (strcmp(s.v[idx], track)) pos = 0;
    }
    snprintf(cfg.queue_root, sizeof cfg.queue_root, "%s", root); cfg.queue_recursive = recursive;
    pl_save(s.v, s.n);
    audio_set_queue(s.v, s.n, idx, pos, autoplay);
    return 0;
}

enum { SCR_LIBRARY, SCR_PLAYER, SCR_SETTINGS, SCR_COUNT };   // also the order of the tray buttons
static int screen = SCR_LIBRARY;
static int screen_on = 1, dirty = 1;
static long last_input_ms, toast_until_ms; static char toast[128];
static int battery = -1, charging, headset;
static int scroll[SCR_COUNT], content_h[SCR_COUNT];   // per-page vertical scroll (px)
static int touch_active, touch_dragging, touch_x0, touch_y0, touch_scroll0, press_id = -1;
static int scrub_active, scrub_x;                  // dragging the seek bar
static int settings_page;                          // 0 = settings list, 1 = Bluetooth
static bt_status_t bts;                            // latest Bluetooth status
static int out_bt;                                 // playing to Bluetooth (else the jack)
static int forget_armed = -1; static long forget_until;   // "Forget" needs a second tap
static char pending_select[18];                    // use this device once pairing finishes
static long touch_t0;                              // when the finger went down (long press)
static int sheet_open, sheet_in_queue;             // the action sheet of a long press
static char sheet_path[PATH_MAXLEN];
static int qv_open, qv_focus; static char **qv_list; static int qv_n;   // the playlist screen, its copy of the list, and whether to scroll to the playing track on open

typedef struct { int x, y, w, h, id, arg; } button_t;
static button_t buttons[256]; static int nbuttons;
enum { B_NONE, B_BACK_DIR, B_PLAY_ALL, B_SHUFFLE_ALL, B_ENTRY, B_TAB, B_PLAYPAUSE, B_NEXT, B_PREV,
       B_SEEK, B_SET_DEC, B_SET_INC, B_SET_CYCLE, B_STOCK, B_POWEROFF, B_REBOOT, B_USB_STORAGE, B_USB_CHARGE, B_USB_DONE, B_USB_DAC, B_USB_DAC_DONE,
       B_BT_BACK, B_BT_POWER, B_BT_DEV, B_BT_FORGET, B_BT_SCAN, B_BT_FOUND, B_ADB, B_SHUFFLE, B_LIB_VIEW, B_GROUP, B_GTRACK, B_GROUP_PLAY, B_LIB_SCAN, B_LIB_ALL, B_LIB_FMT, B_META,
       B_EQ_BACK, B_EQ_TAB, B_EQ_BAND, B_EQ_MSEB, B_EQ_RESET,
       B_SEARCH_OPEN, B_SEARCH_CLOSE, B_SEARCH_FIELD, B_KEY, B_LIB_LIKES, B_LIKE_NOW, B_LIKE_TRACK, B_LIKE_FILE, B_COVER,
       B_QV_OPEN, B_QV_CLOSE, B_QV_PLAY, B_QV_REMOVE, B_SHEET_CLOSE, B_SHEET_NEXT, B_SHEET_END, B_SHEET_REMOVE, B_QV_GLOBAL };
enum { S_BT, S_TEXTSIZE, S_BRIGHT, S_TIMEOUT, S_AUTOOFF, S_AUTOROT, S_ORIENT, S_MAXVOL, S_VOLSTEP, S_FILTER, S_RESUME, S_LIBMODE, S_EQ };

static long now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000L + t.tv_nsec / 1000000; }
static void add_button(int x, int y, int w, int h, int id, int arg) { if (nbuttons < 256) buttons[nbuttons++] = (button_t){ x, y, w, h, id, arg }; }
static button_t *hit(int x, int y) {
    for (int i = nbuttons - 1; i >= 0; i--) { button_t *b = &buttons[i]; if (x >= b->x && x < b->x + b->w && y >= b->y && y < b->y + b->h) return b; }
    return NULL;
}
static void show_toast(const char *s) { snprintf(toast, sizeof toast, "%s", s); toast_until_ms = now_ms() + 1300; dirty = 1; }
static const char *base_name(const char *p) { const char *s = strrchr(p, '/'); return s ? s + 1 : p; }
static void strip_ext(char *s) { char *e = strrchr(s, '.'); if (e && e != s) *e = 0; }
static void fmt_time(char *o, int n, double t) { int s = t < 0 ? 0 : (int)t; snprintf(o, n, "%d:%02d", s / 60, s % 60); }

// All sizes follow the "Text size" setting (gfx text scale). T(px) is a font size after scaling.
#define T(px) gfx_text_px(px)
#define LH(font, px) gfx_line_h(font, px)
static int landscape(void) { return gfx_w > gfx_h; }
// Status line and tray labels grow less, so three tray buttons still fit side by side.
static int cap_scale(int cap) { int old = gfx_text_scale(); if (old > cap) gfx_set_text_scale(cap); return old; }
static int status_h(void) { int o = cap_scale(125); int h = LH(FONT_BOLD, 19) + 11; gfx_set_text_scale(o); return h; }
static int tray_h(void) {
    int o = cap_scale(125), lh = LH(FONT_BOLD, 19); gfx_set_text_scale(o);
    return landscape() ? (lh + 46 > 72 ? lh + 46 : 72) : 58 + lh + 10;
}
// The search keypad takes the place of the tray: 3 x 4 keys in portrait, 6 x 2 in landscape.
static int kp_cols(void) { return landscape() ? 6 : 3; }
static int kp_rows(void) { return landscape() ? 2 : 4; }
static int kp_key_h(void) {
    int o = cap_scale(125), h;
    if (landscape()) h = LH(FONT_BOLD, 22) + LH(FONT_REG, 14) + 8;               // digit above its letters
    else { int a = LH(FONT_BOLD, 22), b = LH(FONT_REG, 14); h = (a > b ? a : b) + 14; }   // side by side
    gfx_set_text_scale(o);
    return h;
}
static int kp_h(void) { return 8 + kp_rows() * kp_key_h() + (kp_rows() - 1) * 6 + 8; }
static int kp_top(void) { return gfx_h - kp_h(); }
static int kp_visible(void) { return srch_on && srch_kbd && screen == SCR_LIBRARY && !usb_mode; }
// Key order: 1..9, then backspace, 0 and clear.
static const int kp_keys[12] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, KEY_BACK, 0, KEY_LANG };
static void kp_rect(int i, int *x, int *y, int *w, int *h) {
    int cols = kp_cols(), gap = 6, pad = 8;
    int kw = (gfx_w - 2 * pad - (cols - 1) * gap) / cols, kh = kp_key_h();
    *x = pad + (i % cols) * (kw + gap);
    *y = kp_top() + pad + (i / cols) * (kh + gap);
    *w = kw; *h = kh;
}

static int content_y(void) { return status_h(); }
static int content_bottom(void) { return usb_mode ? gfx_h : kp_visible() ? kp_top() : gfx_h - tray_h(); }

static void draw_chevron_left(int x, int y, int s, uint32_t c, uint32_t bg) {
    gfx_tri(x + s / 2, y - s / 2, x, y, x + s / 2, y + s / 2, c);
    gfx_tri(x + s / 2 + 1, y - s / 2 + 5, x + 6, y, x + s / 2 + 1, y + s / 2 - 5, bg);
}
static void draw_play_icon(int cx, int cy, int s, uint32_t c) { gfx_tri(cx - s / 3, cy - s / 2, cx - s / 3, cy + s / 2, cx + s * 2 / 3 - s / 6, cy, c); }
static void draw_pause_icon(int cx, int cy, int s, uint32_t c) { gfx_rect(cx - s / 2, cy - s / 2, s / 3, s, c); gfx_rect(cx + s / 6, cy - s / 2, s / 3, s, c); }
static void draw_skip_icon(int cx, int cy, int s, int dir, uint32_t c) {
    if (dir > 0) { gfx_tri(cx - s / 2, cy - s / 2, cx - s / 2, cy + s / 2, cx + s / 3, cy, c); gfx_rect(cx + s / 3, cy - s / 2, s / 6 + 1, s, c); }
    else { gfx_tri(cx + s / 2, cy - s / 2, cx + s / 2, cy + s / 2, cx - s / 3, cy, c); gfx_rect(cx - s / 3 - s / 6, cy - s / 2, s / 6 + 1, s, c); }
}
// Folder icon, s = width.
static void draw_folder_icon(int x, int y, int s, uint32_t c) { gfx_rrect(x, y, s * 2 / 5, s / 4, 3, c); gfx_rrect(x, y + s / 8, s, s * 5 / 8, 4, c); }
// shuffle icon, s = width.
static void draw_shuffle_icon(int cx, int cy, int s, uint32_t c) {
    int hw = s / 2, hh = s * 3 / 10;
    int x0 = cx - hw, x1 = cx + hw - 3;
    int y0 = cy - hh, y1 = cy + hh;
    for (int i = 0; i <= x1 - x0; i++) {
        int px = x0 + i;
        int py1 = y0 + (y1 - y0) * i / (x1 - x0);
        int py2 = y1 - (y1 - y0) * i / (x1 - x0);
        gfx_rect(px, py1 - 1, 2, 2, c);
        gfx_rect(px, py2 - 1, 2, 2, c);
    }
    gfx_tri(x1 - 2, y0 - 4, x1 + 4, y0, x1 - 2, y0 + 4, c);
    gfx_tri(x1 - 2, y1 - 4, x1 + 4, y1, x1 - 2, y1 + 4, c);
}
// Gear icon from primitives (the U+2699 glyph is missing from the fonts on the card).
static void draw_gear(int cx, int cy, int r, uint32_t c, uint32_t hole) {
    gfx_circle(cx, cy, r, c);
    for (int k = 0; k < 8; k++) {                        // 8 teeth around the rim
        double a = k * 3.14159265358979 / 4;
        int tx = cx + (int)(cos(a) * r * 0.95), ty = cy + (int)(sin(a) * r * 0.95);
        gfx_circle(tx, ty, r / 4 > 1 ? r / 4 : 2, c);
    }
    gfx_circle(cx, cy, r * 45 / 100, hole);              // centre hole
}
// Top y that vertically centers a line of text of this size on cy.
static int vc(int px, int cy) { return cy - T(px) * 29 / 50; }
static void text_vc(int font, int px, int x, int cy, int maxw, uint32_t c, const char *s) { gfx_text(font, px, x, vc(px, cy), maxw, c, s); }
static void text_center(int font, int px, int cx, int cy, int maxw, uint32_t c, const char *s) {
    int w = gfx_text_w(font, px, s); if (maxw && w > maxw) w = maxw;
    gfx_text(font, px, cx - w / 2, vc(px, cy), maxw, c, s);
}
// A full-width rounded button whose label wraps to fit. Returns its height.
static int big_button(int x, int y, int w, uint32_t bg, int font, uint32_t fg, const char *label, int id, int draw) {
    int px = 22, n = gfx_text_lines(font, px, w - 36, 2, label), lh = LH(font, px);
    int h = n * lh + 22; if (h < 56) h = 56;
    if (draw) {
        gfx_rrect(x, y, w, h, 12, bg);
        gfx_text_wrap(font, px, x + 18, y + (h - n * lh) / 2 + (lh - T(px)) / 4, w - 36, 2, fg, label);
        add_button(x, y, w, h, id, 0);
    }
    return h;
}

static int bt_connected(const char *mac) {
    for (int i = 0; i < bts.npaired; i++) if (!strcasecmp(bts.paired[i].mac, mac)) return bts.paired[i].connected;
    return 0;
}

static void draw_status_bar(void) {
    int o = cap_scale(125), h = status_h(), cy = h / 2;
    gfx_rect(0, 0, gfx_w, h, C_PANEL);
    char s[64];
    audio_status_t st; audio_status(&st);
    int x = 12;
    if (st.has_queue) { if (st.playing) draw_play_icon(x + 8, cy, 16, C_ACCENT); else draw_pause_icon(x + 8, cy, 14, C_DIM); x += 26; }
    snprintf(s, sizeof s, "Громкость %d", out_bt ? cfg.bt_volume : cfg.volume);
    x += gfx_text(FONT_BOLD, 19, x, vc(19, cy), 0, C_TEXT, s) + 12;
    int right = gfx_w - 12;
    if (battery >= 0) {
        snprintf(s, sizeof s, "%s%d%%", charging ? "+" : "", battery);
        int w = gfx_text_w(FONT_BOLD, 19, s), bx = gfx_w - 40;
        gfx_text(FONT_BOLD, 19, bx - w - 8, vc(19, cy), 0, C_TEXT, s);
        gfx_rect(bx, cy - 8, 28, 16, C_DIM); gfx_rect(bx + 2, cy - 6, 24, 12, C_PANEL); gfx_rect(bx + 28, cy - 4, 3, 8, C_DIM);
        gfx_rect(bx + 3, cy - 5, 22 * battery / 100, 10, battery <= 15 ? 0xe04848 : C_TEXT);
        right = bx - w - 16;
    }
    if (out_bt && right - x > 30) {
        snprintf(s, sizeof s, "BT %s", cfg.bt_name[0] ? cfg.bt_name : "headphones");
        gfx_text(FONT_REG, 17, x, vc(17, cy), right - x, bt_connected(cfg.bt_mac) ? C_ACCENT : C_DIM, s);
    } else if (!headset && right - x > 30) gfx_text(FONT_REG, 17, x, vc(17, cy), right - x, C_ACCENT, "нет наушников");
    gfx_set_text_scale(o);
}

// Bottom tray: Library / Player / Settings.
static void draw_tray(void) {
    int o = cap_scale(100);   // labels stay at normal size so each of the three cells fits its word
    int th = tray_h(), y = gfx_h - th, w = gfx_w / 3, lh = LH(FONT_BOLD, 19);
    gfx_rect(0, y, gfx_w, th, C_PANEL);
    gfx_rect(0, y, gfx_w, 1, C_LINE);
    static const char *labels[] = { "Библиотека", "Плеер", "Настройки" };
    for (int i = 0; i < 3; i++) {
        int x = i * w, active = screen == i, cx = x + w / 2;
        uint32_t c = active ? C_ACCENT : C_DIM;
        if (active) { gfx_rect(x + 12, y, w - 24, 4, C_ACCENT); }
        int isz = landscape() ? 24 : 30, lw = gfx_text_w(FONT_BOLD, 19, labels[i]);
        int icx, icy, lx, ly, lmax;
        if (landscape()) {
            lmax = w - isz - 16; if (lw > lmax) lw = lmax;
            int tot = isz + 10 + lw; icx = cx - tot / 2 + isz / 2; icy = y + th / 2; lx = icx + isz / 2 + 10; ly = vc(19, y + th / 2);
        } else { lmax = w - 8; if (lw > lmax) lw = lmax; icx = cx; icy = y + 32; lx = cx - lw / 2; ly = y + 56 + (lh - T(19)) / 4; }
        if (i == SCR_PLAYER) { gfx_circle(icx, icy, isz / 2, c); draw_play_icon(icx + 2, icy, isz / 2, C_PANEL); }
        else if (i == SCR_LIBRARY) draw_folder_icon(icx - isz / 2, icy - isz * 3 / 8, isz, c);
        else draw_gear(icx, icy, isz / 2, c, C_PANEL);
        gfx_text(FONT_BOLD, 19, lx, ly, lmax, active ? C_ACCENT : C_TEXT, labels[i]);
        add_button(x, y, w, th, B_TAB, i);
    }
    gfx_set_text_scale(o);
}

// Clamps a page's scroll and draws its scrollbar. view = visible height.
static void finish_scroll(int page, int top, int view) {
    int max = content_h[page] - view; if (max < 0) max = 0;
    if (scroll[page] > max) scroll[page] = max; if (scroll[page] < 0) scroll[page] = 0;
    if (max > 0) {
        int th = view * view / content_h[page]; if (th < 40) th = 40;
        gfx_rrect(gfx_w - 6, top + (view - th) * scroll[page] / max, 4, th, 2, C_DIM);
    }
}

#define LIST_X 70         // text column in lists
#define NAME_PX 22

// Heart from primitives. An outline is a smaller heart in the background colour inside the bigger one.
static void fill_heart(int cx, int cy, int s, uint32_t c) {
    int r = s / 4 > 1 ? s / 4 : 2, ty = cy - s / 8;
    gfx_circle(cx - r, ty, r, c);
    gfx_circle(cx + r, ty, r, c);
    gfx_tri(cx - 2 * r, ty, cx + 2 * r, ty, cx, cy + s / 2, c);
}
static void draw_heart(int cx, int cy, int s, int filled, uint32_t c, uint32_t bg) {
    if (filled) fill_heart(cx, cy, s, c);
    else { fill_heart(cx, cy, s, c); fill_heart(cx, cy, s - 6, bg); }
}
// Magnifier for the search button.
static void draw_search_icon(int cx, int cy) {
    gfx_circle(cx - 3, cy - 3, 9, C_TEXT);
    gfx_circle(cx - 3, cy - 3, 6, C_BG);
    for (int k = 0; k < 8; k++) gfx_rect(cx + 3 + k, cy + 3 + k, 3, 3, C_TEXT);
}
static void draw_backspace_icon(int cx, int cy, uint32_t c) {
    gfx_tri(cx - 10, cy, cx - 1, cy - 9, cx - 1, cy + 9, c);
    gfx_rect(cx - 1, cy - 4, 11, 8, c);
}

// The query in the header while searching. The end of a long query is shown; a cursor while the keypad is open.
static void draw_search_field(int x, int top, int hh) {
    int o = cap_scale(125), fh = hh - 16, fy = top + (hh - fh) / 2, fw = gfx_w - x - 14;
    int ty = fy + fh / 2, maxw = fw - 24, n = kin_len(), from = 0, lh = LH(FONT_REG, 22);
    char s[SEARCH_MAX * 4 + 8];
    gfx_rrect(x, fy, fw, fh, 10, C_PANEL);
    for (;;) {
        kin_utf8_from(from, s, sizeof s);
        if (from >= n || gfx_text_w(FONT_REG, 22, s) <= maxw) break;
        from++;
    }
    int tw = 0;
    if (n) { text_vc(FONT_REG, 22, x + 12, ty, maxw, C_TEXT, s); tw = gfx_text_w(FONT_REG, 22, s); if (tw > maxw) tw = maxw; }
    else if (!srch_kbd) text_vc(FONT_REG, 22, x + 12, ty, maxw, C_DIM, "Поиск");
    if (srch_kbd) gfx_rect(x + 12 + tw + 2, ty - lh / 2, 2, lh, C_ACCENT);
    add_button(x, fy, fw, fh, B_SEARCH_FIELD, 0);
    gfx_set_text_scale(o);
}

// The keypad: digits with their letters, backspace, 0 and clear. Taps between the keys do nothing.
static void draw_keypad(void) {
    int o = cap_scale(125), top = kp_top();
    gfx_rect(0, top, gfx_w, kp_h(), C_PANEL);
    gfx_rect(0, top, gfx_w, 1, C_LINE);
    add_button(0, top, gfx_w, kp_h(), B_NONE, 0);
    for (int i = 0; i < 12; i++) {
        int key, x, y, w, h;
        key = kp_keys[i];
        kp_rect(i, &x, &y, &w, &h);
        gfx_rrect(x, y, w, h, 10, C_LINE);
        int cx = x + w / 2, cy = y + h / 2;
        if (key == KEY_BACK) draw_backspace_icon(cx, cy, C_TEXT);
        else if (key == KEY_LANG) text_center(FONT_BOLD, 19, cx, cy, w - 8, C_ACCENT, kin_lang() ? "EN" : "RU");
        else {
            char d[2] = { (char)('0' + key), 0 };
            const char *letters = kin_letters(key);
            if (landscape()) {                       // digit above its letters
                text_center(FONT_BOLD, 22, cx, y + h * 2 / 5, w - 6, C_TEXT, d);
                text_center(FONT_REG, 14, cx, y + h * 4 / 5 - 2, w - 6, C_DIM, letters);
            } else {                                 // digit and letters side by side
                int dw = gfx_text_w(FONT_BOLD, 22, d), lw = gfx_text_w(FONT_REG, 14, letters), gap = 6;
                int tot = dw + gap + lw; if (tot > w - 8) tot = w - 8;
                int x0 = cx - tot / 2;
                text_vc(FONT_BOLD, 22, x0, cy, dw, C_TEXT, d);
                text_vc(FONT_REG, 14, x0 + dw + gap, cy, tot - dw - gap, C_DIM, letters);
            }
        }
        add_button(x, y, w, h, B_KEY, key);
    }
    gfx_set_text_scale(o);
}

// The query changed (typed, erased, opened or closed the search): recompile it, refresh the results.
static void query_changed(void) {
    char q[SEARCH_MAX * 4 + 1];
    kin_utf8(q, sizeof q);
    srch_compile(&cur_q, srch_on ? q : "");
    lib_set_search(srch_on ? q : "");
    vis_rebuild();
    scroll[SCR_LIBRARY] = 0; dirty = 1;
}
static void search_close(void) { srch_on = 0; srch_kbd = 0; kin_clear(); query_changed(); }

// File mode: the entries of this folder whose names match the query.
static void vis_rebuild(void) {
    nvis = 0;
    lib_gen++;                                   // the rows of the file list depend on the query
    if (!filtering()) return;
    int *nv = realloc(vis, (nents ? nents : 1) * sizeof *vis);
    if (!nv) return;
    vis = nv;
    for (int i = 0; i < nents; i++) {
        char nm[512]; snprintf(nm, sizeof nm, "%s", ents[i].name);
        if (!ents[i].is_dir) strip_ext(nm);
        if (srch_hit(&cur_q, nm, NULL, NULL)) vis[nvis++] = i;
    }
}

static void toggle_like(const char *path) {
    if (!path || !path[0]) return;
    int on = !lib_is_liked(path);
    if (lib_set_liked(path, on) != 0) show_toast("Не удалось сохранить лайки");
    else show_toast(on ? "Добавлено в «Лайки»" : "Убрано из «Лайков»");
}

// File mode rows: the \"Play all\" and \"Shuffle\" rows are hidden while a search filters the folder.
static int file_top(void) { return filtering() || !nents ? 0 : 2; }
static int file_rows(void) { return filtering() ? nvis : file_top() + nents; }
static int row_ent(int r) { return filtering() ? vis[r] : r - file_top(); }   // the ents index of a row
static int row_right(const entry_t *e) { return e->is_dir ? 40 : 52; }      // room kept on the right of a name

// Library rows can wrap a long name onto two lines, so heights vary. They are cached and
// recomputed when the folder, text size or orientation changes.
static int *row_top, row_cache_n = -1, row_cache_w, row_cache_scale, row_cache_gen;
static int lib_row_h(int lines) { int h = lines * LH(FONT_REG, NAME_PX) + 26; return h < 70 ? 70 : h; }
static void lib_layout(int at_root) {
    int rows = file_rows(), top = file_top();
    if (row_cache_n == rows && row_cache_w == gfx_w && row_cache_scale == gfx_text_scale() && row_cache_gen == lib_gen) return;
    free(row_top); row_top = malloc((rows + 1) * sizeof(int));
    int y = 0;
    for (int r = 0; r < rows; r++) {
        row_top[r] = y;
        int lines = 1;
        if (r < top) {
            if (r == 0) lines = gfx_text_lines(FONT_BOLD, NAME_PX, gfx_w - LIST_X - 20, 2, has_audio_here || at_root ? "Играть всё" : "Играть всё (с подпапками)");
            else lines = gfx_text_lines(FONT_BOLD, NAME_PX, gfx_w - LIST_X - 20, 2, "Перемешать всё");
        } else {
            entry_t *e = &ents[row_ent(r)]; char name[512]; snprintf(name, sizeof name, "%s", e->name);
            if (!e->is_dir) strip_ext(name);
            lines = gfx_text_lines(FONT_REG, NAME_PX, gfx_w - LIST_X - row_right(e), 2, name);
        }
        y += lib_row_h(lines);
    }
    row_top[rows] = y;
    row_cache_n = rows; row_cache_w = gfx_w; row_cache_scale = gfx_text_scale(); row_cache_gen = lib_gen;
}


static int st_playing_path(const char *p) { audio_status_t st; audio_status(&st); return st.has_queue && !strcmp(st.path, p); }
// A simple eighth note, drawn with primitives (for "no cover").
static void draw_note_icon(int cx, int cy, int s, uint32_t c) {
    gfx_circle(cx - s / 4, cy + s / 4, s / 6 + 1, c);
    gfx_rect(cx - s / 4 + s / 6, cy - s / 3, s / 12 + 1, s / 3 + s / 4, c);
    gfx_rect(cx - s / 4 + s / 6, cy - s / 3, s / 5, s / 9 + 1, c);
}

// lib_view: 0 = menu, 1 = artists, 2 = albums, 3 = years (a group list, then its tracks),
//           4 = one format (its tracks), 5 = all songs (its tracks).
static int lib_view;
static int lib_gsel = -1;     // group inside views 1..3 (-1 = the list of groups); the format in view 4

// The list on screen: search results while a search filters, else the view's group kind.
// Category views: 1 artists, 2 albums, 3 years, 7 genres (4 formats, 5 all songs, 6 likes are separate).
static int is_group_view(int v) { return v == 1 || v == 2 || v == 3 || v == 7; }
static int view_kind(int v) { return v == 1 ? LIB_ARTISTS : v == 2 ? LIB_ALBUMS : v == 3 ? LIB_YEARS : LIB_GENRES; }

static int cur_kind(void) {
    if (filtering()) return LIB_SEARCH;
    if (is_group_view(lib_view)) return view_kind(lib_view);
    if (lib_view == 4) return LIB_FORMATS;
    if (lib_view == 6) return LIB_LIKES;
    return LIB_ALL;
}
static int cur_group(void) { return filtering() || lib_view == 5 || lib_view == 6 ? 0 : lib_gsel; }

// One row of the menu or of a group list: a title, a second line and a button.
static void draw_list_row(int ly, int bot, int y, int rh, const char *title, const char *sub, int id, int arg, uint32_t tc) {
    if (y + rh < ly || y > bot) return;
    gfx_text(FONT_BOLD, 22, 18, y + 12, gfx_w - 36, tc, title);
    gfx_text(FONT_REG, 18, 18, y + 12 + LH(FONT_BOLD, 22) + 4, gfx_w - 36, C_DIM, sub);
    gfx_rect(18, y + rh - 1, gfx_w - 36, 1, C_LINE);
    add_button(0, y < ly ? ly : y, gfx_w, rh - (y < ly ? ly - y : 0), id, arg);
}

// The ID3 menu: all songs, one row per format that has tracks, then artists, albums, years.
static void draw_section(int ly, int bot, int y, int m, const char *title) {
    if (y + 30 < ly || y > bot) return;
    gfx_text(FONT_BOLD, 15, m, y + 8, gfx_w - 2 * m, C_DIM, title);
}

// The ID3 menu: "All songs" as a button, then the formats and the categories as sections.
// Height of a one-title, one-line-subtitle row: at least the old fixed height, more when the text is large.
static int list_row_h(int base) {
    int need = LH(FONT_BOLD, 22) + LH(FONT_REG, 18) + 26;
    return need > base ? need : base;
}

static void draw_lib_menu(int ly, int bot) {
    int m = 18, w = gfx_w - 2 * m, view = bot - ly, rh = list_row_h(66);
    int scanning = lib_scan_running(), ready = lib_ready();
    int nfmt = lib_ngroups(LIB_FORMATS);
    int extra = scanning ? 52 : (!ready ? 90 : 0);
    content_h[SCR_LIBRARY] = extra + 64 + 30 + nfmt * rh + 30 + 5 * rh + (ready ? rh : 0) + 8;
    finish_scroll(SCR_LIBRARY, ly, view);
    gfx_clip(0, ly, gfx_w - 8, view);
    int y = ly - scroll[SCR_LIBRARY];
    if (scanning) {
        int done = 0, total = 0; lib_scan_progress(&done, &total);
        char s[96]; snprintf(s, sizeof s, "Индексация: %d из %d", done, total);
        text_center(FONT_REG, 20, gfx_w / 2, y + 24, w, C_DIM, s);
    } else if (!ready) {
        big_button(m, y + 12, w, C_ACCENT, FONT_BOLD, C_BG, "Индексировать", B_LIB_SCAN, 1);
    }
    y += extra;
    char sub[96];
    if (y + 64 >= ly && y <= bot) {
        char lbl[96]; snprintf(lbl, sizeof lbl, "Все песни · %d", lib_ntracks());
        gfx_rrect(m, y + 6, w, 52, 12, C_ACCENT);
        draw_play_icon(m + 30, y + 32, 18, C_BG);
        text_vc(FONT_BOLD, 22, m + 56, y + 32, w - 70, C_BG, lbl);
        add_button(m, y + 6, w, 52, B_LIB_ALL, 0);
    }
    y += 64;
    draw_section(ly, bot, y, m, "ФОРМАТЫ"); y += 30;
    for (int g = 0; g < nfmt; g++) {
        const lib_group_t *gr = lib_group(LIB_FORMATS, g);
        snprintf(sub, sizeof sub, "%d треков", gr->n);
        draw_list_row(ly, bot, y, rh, gr->key, sub, B_LIB_FMT, g, C_TEXT);
        y += rh;
    }
    draw_section(ly, bot, y, m, "КАТЕГОРИИ"); y += 30;
    static const char *kinds[] = { "Исполнители", "Альбомы", "Годы", "Жанры" };
    static const int views[] = { 1, 2, 3, 7 };
    for (int k = 0; k < 4; k++) {
        if (ready) snprintf(sub, sizeof sub, "%d групп", lib_ngroups(view_kind(views[k])));
        else snprintf(sub, sizeof sub, "—");
        draw_list_row(ly, bot, y, rh, kinds[k], sub, B_LIB_VIEW, views[k], C_TEXT);
        y += rh;
    }
    if (ready) snprintf(sub, sizeof sub, "%d треков", lib_likes_count());
    else snprintf(sub, sizeof sub, "—");
    draw_list_row(ly, bot, y, rh, "Лайки", sub, B_LIB_LIKES, 0, C_TEXT);
    y += rh;
    if (y + rh >= ly && y <= bot && ready) {                  // rescan on purpose; unchanged files are not re-read
        snprintf(sub, sizeof sub, "%d файлов в базе на карте", lib_ntracks());
        draw_list_row(ly, bot, y, rh, "Обновить базу", sub, B_LIB_SCAN, 1, C_ACCENT);
        y += rh;
    }
    gfx_clip(0, 0, gfx_w, gfx_h);
}

// Group list of views 1..3 (artists, albums or years).
static void draw_group_list(int ly, int bot) {
    int kind = cur_kind(), view = bot - ly, n = lib_ngroups(kind), rh = list_row_h(72);
    content_h[SCR_LIBRARY] = n * rh;
    finish_scroll(SCR_LIBRARY, ly, view);
    gfx_clip(0, ly, gfx_w - 8, view);
    if (!n) gfx_text_wrap(FONT_REG, 21, 18, ly + 30, gfx_w - 36, 3, C_DIM, "Нет треков. Проверьте, что на карте есть музыка с тегами.");
    for (int g = 0; g < n; g++) {
        const lib_group_t *gr = lib_group(kind, g);
        char sub[160];
        if (kind == LIB_ALBUMS) snprintf(sub, sizeof sub, "%s · %d треков", gr->sub, gr->n);
        else snprintf(sub, sizeof sub, "%d треков", gr->n);
        draw_list_row(ly, bot, ly + g * rh - scroll[SCR_LIBRARY], rh, gr->key, sub, B_GROUP, g, C_TEXT);
    }
    gfx_clip(0, 0, gfx_w, gfx_h);
}

// Tracks of the current list (a group, a format or all songs), with "Играть всё" on top.
static void draw_track_list(int ly, int bot) {
    audio_status_t st; audio_status(&st);
    int kind = cur_kind(), view = bot - ly, rh = list_row_h(66), play_h = 60;
    const lib_group_t *gr = lib_group(kind, cur_group());
    if (!gr || !gr->n) {
        const char *msg = !lib_ready() ? "Сначала проиндексируйте библиотеку." :
                          kind == LIB_LIKES ? "Пока нет лайков. Отмечайте треки значком-сердечком в списке или в плеере." :
                          kind == LIB_SEARCH ? "Ничего не найдено." : "Здесь пока нет треков.";
        gfx_clip(0, ly, gfx_w - 8, view);
        gfx_text_wrap(FONT_REG, 21, 18, ly + 30, gfx_w - 36, 3, C_DIM, msg);
        gfx_clip(0, 0, gfx_w, gfx_h);
        return;
    }
    content_h[SCR_LIBRARY] = play_h + gr->n * rh;
    finish_scroll(SCR_LIBRARY, ly, view);
    gfx_clip(0, ly, gfx_w - 8, view);
    int y0 = ly - scroll[SCR_LIBRARY];
    gfx_circle(36, y0 + play_h / 2, 20, C_ACCENT); draw_play_icon(38, y0 + play_h / 2, 16, C_BG);
    text_vc(FONT_BOLD, NAME_PX, LIST_X, y0 + play_h / 2, gfx_w - LIST_X - 20, C_ACCENT, "Играть всё");
    add_button(0, ly < y0 + play_h ? ly : y0, gfx_w, play_h, B_GROUP_PLAY, 0);
    for (int i = 0; i < gr->n; i++) {
        int y = y0 + play_h + i * rh;
        if (y + rh < ly) continue;
        if (y > bot) break;
        int ti = gr->idx[i];
        const lib_track_t *t = lib_track(ti);
        int here = st.has_queue && !strcmp(st.path, t->path);
        if (here) gfx_grad_rect(0, y, gfx_w, rh - 1, IPOD_SEL_TOP, IPOD_SEL_MID, IPOD_SEL_BOT);
        const char *sub = kind == LIB_ARTISTS ? t->album : (t->artist[0] ? t->artist : t->album);
        gfx_text(FONT_REG, NAME_PX, LIST_X - 40, y + 10, gfx_w - LIST_X - 20, C_TEXT, t->title);
        gfx_text(FONT_REG, 18, LIST_X - 40, y + 10 + LH(FONT_REG, NAME_PX) + 2, gfx_w - LIST_X - 20, C_DIM, sub);
        gfx_rect(LIST_X - 40, y + rh - 1, gfx_w - (LIST_X - 40), 1, C_LINE);
        int by = y < ly ? ly : y, bh = rh - (by - y);
        add_button(0, by, gfx_w, bh, B_GTRACK, i);
        int liked = lib_is_liked(t->path);
        draw_heart(gfx_w - 30, y + rh / 2, 22, liked, here ? C_TEXT : liked ? C_ACCENT : C_DIM, here ? IPOD_SEL_MID : C_BG);
        add_button(gfx_w - 56, by, 56, bh, B_LIKE_TRACK, ti);
    }
    gfx_clip(0, 0, gfx_w, gfx_h);
}

static void draw_lib_index(int ly, int bot) {
    if (lib_scan_running()) {
        int done = 0, total = 0; lib_scan_progress(&done, &total);
        int m = 18;
        char s[96]; snprintf(s, sizeof s, "Индексация: %d из %d", done, total);
        text_center(FONT_BOLD, 22, gfx_w / 2, ly + 60, gfx_w - 40, C_TEXT, s);
        gfx_rrect(m, ly + 100, gfx_w - 2 * m, 8, 4, C_LINE);
        if (total > 0) gfx_rrect(m, ly + 100, (gfx_w - 2 * m) * done / total, 8, 4, C_ACCENT);
        return;
    }
    if (is_group_view(lib_view) && lib_gsel < 0 && !filtering()) draw_group_list(ly, bot);
    else draw_track_list(ly, bot);
}

// Restores the playlist of the last track: the list the user started (a search, the likes, an ID3 list or a folder),
// positioned on the saved track. Without a saved list it falls back to the track's folder.
static int resume_queue(int autoplay) {
    char **list; int n = pl_load(&list);
    if (n > 0) {
        int idx = -1;
        for (int i = 0; i < n && idx < 0; i++) if (!strcmp(list[i], cfg.track)) idx = i;
        if (idx >= 0) { audio_set_queue(list, n, idx, cfg.pos, autoplay); return 0; }
        pl_free(list, n);
    }
    char root[PATH_MAXLEN];
    if (cfg.queue_root[0]) snprintf(root, sizeof root, "%s", cfg.queue_root);
    else {                                              // older state files: the track's own folder
        snprintf(root, sizeof root, "%s", cfg.track);
        char *sl = strrchr(root, '/'); if (sl) *sl = 0;
    }
    return start_queue(root, cfg.queue_recursive, cfg.track, cfg.pos, autoplay);
}

static void play_group(int kind, int g, int start) {
    const lib_group_t *gr = lib_group(kind, g);
    if (!gr || gr->n <= 0) return;
    if (start < 0 || start >= gr->n) start = 0;
    char **list = malloc(gr->n * sizeof *list);
    if (!list) return;
    for (int i = 0; i < gr->n; i++) list[i] = strdup(lib_track(gr->idx[i])->path);
    pl_save(list, gr->n);
    audio_set_queue(list, gr->n, start, 0, 1);
    cfg.queue_root[0] = 0; cfg.queue_recursive = 0;
    snprintf(cfg.track, sizeof cfg.track, "%s", lib_track(gr->idx[start])->path); cfg.pos = 0;
    screen = SCR_PLAYER; save_state(); dirty = 1;
}

// Three lines with bullets: the playlist button.
static void draw_queue_icon(int cx, int cy) {
    for (int k = 0; k < 3; k++) {
        gfx_rect(cx - 10, cy - 8 + k * 8, 3, 3, C_TEXT);
        gfx_rect(cx - 4, cy - 8 + k * 8, 14, 3, C_TEXT);
    }
}
static void draw_x_icon(int cx, int cy, uint32_t c) {
    for (int k = -7; k <= 7; k += 2) {
        gfx_rect(cx + k - 1, cy + k - 1, 3, 3, c);
        gfx_rect(cx + k - 1, cy - k - 1, 3, 3, c);
    }
}

// The playlist screen: what plays next, with a tap to start from a track and a cross to take it out.
static void draw_queue_screen(int top, int hh, int bot) {
    int ly = top + hh, view = bot - ly, rh = list_row_h(66);
    audio_status_t st; audio_status(&st);
    draw_chevron_left(14, top + hh / 2, 26, C_ACCENT, C_BG);
    add_button(0, top, 80, hh, B_QV_CLOSE, 0);
    char title[64]; snprintf(title, sizeof title, "Очередь · %d", qv_n);
    text_vc(FONT_BOLD, 24, 52, top + hh / 2, gfx_w - 72, C_TEXT, title);
    gfx_rect(0, top + hh - 1, gfx_w, 1, C_LINE);
    if (!qv_n) { gfx_text_wrap(FONT_REG, 21, 18, ly + 30, gfx_w - 36, 3, C_DIM, "Очередь пуста. Удерживайте трек в списке, чтобы добавить его."); return; }
    content_h[SCR_LIBRARY] = qv_n * rh;
    if (qv_focus) {                                        // opened from the player: show the playing track
        qv_focus = 0;
        if (st.has_queue && st.index >= 0 && st.index < qv_n) {
            int want = st.index * rh - (view - rh) / 2;     // row near the middle of the visible area
            scroll[SCR_LIBRARY] = want > 0 ? want : 0;
        }
    }
    finish_scroll(SCR_LIBRARY, ly, view);
    gfx_clip(0, ly, gfx_w - 8, view);
    int y0 = ly - scroll[SCR_LIBRARY];
    for (int i = 0; i < qv_n; i++) {
        int y = y0 + i * rh;
        if (y + rh < ly) continue;
        if (y > bot) break;
        const char *p = qv_list[i];
        char name[256], sub[128];
        int ti = lib_find_path(p);
        if (ti >= 0) {
            const lib_track_t *t = lib_track(ti);
            snprintf(name, sizeof name, "%s", t->title);
            snprintf(sub, sizeof sub, "%s", t->artist[0] ? t->artist : t->album);
        } else {                                       // not in the index: the file name
            const char *b = strrchr(p, '/');
            snprintf(name, sizeof name, "%s", b ? b + 1 : p);
            char *dot = strrchr(name, '.'); if (dot) *dot = 0;
            sub[0] = 0;
        }
        int here = st.has_queue && !strcmp(st.path, p);
        if (here) gfx_grad_rect(0, y, gfx_w, rh - 1, IPOD_SEL_TOP, IPOD_SEL_MID, IPOD_SEL_BOT);
        gfx_text(FONT_REG, NAME_PX, LIST_X - 40, y + 10, gfx_w - LIST_X - 20, C_TEXT, name);
        gfx_text(FONT_REG, 18, LIST_X - 40, y + 10 + LH(FONT_REG, NAME_PX) + 2, gfx_w - LIST_X - 20, C_DIM, sub);
        gfx_rect(LIST_X - 40, y + rh - 1, gfx_w - (LIST_X - 40), 1, C_LINE);
        int by = y < ly ? ly : y, bh = rh - (by - y);
        add_button(0, by, gfx_w, bh, B_QV_PLAY, i);
        draw_x_icon(gfx_w - 30, y + rh / 2, here ? C_TEXT : C_DIM);
        add_button(gfx_w - 56, by, 56, bh, B_QV_REMOVE, i);
    }
    gfx_clip(0, 0, gfx_w, gfx_h);
}

// The action sheet of a long press: the track's name, then what to do with it. Smaller text, so it fits the screen.
static void draw_sheet(void) {
    int o = cap_scale(125);
    int m = 20, w = gfx_w - 2 * m, th = LH(FONT_BOLD, 20) + 24;
    int bh = LH(FONT_BOLD, 22) + 22; if (bh < 52) bh = 52;
    int nb = sheet_in_queue ? 4 : 3;
    int ph = th + nb * (bh + 8) + 14;
    int py = (gfx_h - ph) / 2; if (py < 8) py = 8;
    gfx_rect(0, 0, gfx_w, gfx_h, 0x0b0d12);
    add_button(0, 0, gfx_w, gfx_h, B_SHEET_CLOSE, 0);
    gfx_rrect(m, py, w, ph, 14, C_PANEL);
    const char *b = strrchr(sheet_path, '/');
    char name[160]; snprintf(name, sizeof name, "%s", b ? b + 1 : sheet_path);
    char *dot = strrchr(name, '.'); if (dot) *dot = 0;
    text_center(FONT_BOLD, 20, gfx_w / 2, py + th / 2, w - 24, C_TEXT, name);
    int y = py + th;
    struct { const char *label; int id; } items[4] = {
        { "Сыграть следующим", B_SHEET_NEXT }, { "В конец очереди", B_SHEET_END },
        { "Убрать из очереди", B_SHEET_REMOVE }, { "Отмена", B_SHEET_CLOSE } };
    int k = 0;
    for (int i = 0; i < 4; i++) {
        if (i == 2 && !sheet_in_queue) continue;      // "remove" only when the track is in the playlist
        gfx_rrect(m + 10, y, w - 20, bh, 10, C_LINE);
        int px = 22;                                  // shrink the label until it fits the button
        while (px > 14 && gfx_text_w(FONT_BOLD, px, items[i].label) > w - 40) px--;
        text_center(FONT_BOLD, px, gfx_w / 2, y + bh / 2, w - 40, items[i].id == B_SHEET_CLOSE ? C_DIM : C_TEXT, items[i].label);
        add_button(m + 10, y, w - 20, bh, items[i].id, 0);
        y += bh + 8; k++;
    }
    gfx_set_text_scale(o);
}

static void draw_library(void) {
    int at_root = !strcmp(cfg.browse, MUSIC_ROOT), top = content_y(), bot = content_bottom();
    int id3 = cfg.lib_mode == 1, searching = srch_on;
    int hh = LH(FONT_BOLD, 24) + 26; if (hh < 60) hh = 60;
    if (qv_open) { draw_queue_screen(top, hh, bot); return; }
    int show_back = searching || (id3 ? lib_view != 0 : !at_root);
    static const char *view_titles[] = { "Библиотека", "Исполнители", "Альбомы", "Годы", "", "Все песни", "Лайки", "Жанры" };
    const char *title;
    if (!id3) title = at_root ? "Библиотека" : base_name(cfg.browse);
    else if (lib_view == 4) { const lib_group_t *g = lib_group(LIB_FORMATS, lib_gsel); title = g ? g->key : "Формат"; }
    else if (is_group_view(lib_view) && lib_gsel >= 0) { const lib_group_t *g = lib_group(view_kind(lib_view), lib_gsel); title = g ? g->key : view_titles[lib_view]; }
    else title = view_titles[lib_view];
    int tx = 18;
    if (show_back) {
        draw_chevron_left(14, top + hh / 2, 26, C_ACCENT, C_BG);
        add_button(0, top, searching ? 48 : 80, hh, searching ? B_SEARCH_CLOSE : B_BACK_DIR, 0);
        tx = 52;
    }
    if (searching) draw_search_field(tx, top, hh);
    else {
        text_vc(FONT_BOLD, 24, tx, top + hh / 2, gfx_w - tx - 104, C_TEXT, title);
        draw_queue_icon(gfx_w - 80, top + hh / 2);
        add_button(gfx_w - 100, top, 40, hh, B_QV_OPEN, 0);
        draw_search_icon(gfx_w - 30, top + hh / 2);
        add_button(gfx_w - 60, top, 60, hh, B_SEARCH_OPEN, 0);
    }
    gfx_rect(0, top + hh - 1, gfx_w, 1, C_LINE);
    int ly = top + hh;
    if (id3) {
        if (lib_view == 0 && !filtering()) draw_lib_menu(ly, bot);
        else draw_lib_index(ly, bot);
        return;
    }

    int view = bot - ly, rows = file_rows(), top_rows = file_top(), filt = filtering();
    lib_layout(at_root);
    content_h[SCR_LIBRARY] = row_top[rows];
    finish_scroll(SCR_LIBRARY, ly, view);
    gfx_clip(0, ly, gfx_w - 8, view);
    if (!rows) gfx_text_wrap(FONT_REG, 21, 20, ly + 30, gfx_w - 40, 3, C_DIM, filt ? "Ничего не найдено" : "В этой папке нет музыки");
    int nlh = LH(FONT_REG, NAME_PX);
    for (int r = 0; r < rows; r++) {
        int y = ly + row_top[r] - scroll[SCR_LIBRARY], rh = row_top[r + 1] - row_top[r];
        if (y + rh < ly) continue;
        if (y > bot) break;
        int mid = y + rh / 2, by = y < ly ? ly : y, bh = rh - (by - y);
        if (r < top_rows) {
            if (r == 0) {
                const char *label = has_audio_here || at_root ? "Играть всё" : "Играть всё (с подпапками)";
                int n = gfx_text_lines(FONT_BOLD, NAME_PX, gfx_w - LIST_X - 20, 2, label);
                gfx_circle(36, mid, 20, C_ACCENT); draw_play_icon(38, mid, 16, C_BG);
                gfx_text_wrap(FONT_BOLD, NAME_PX, LIST_X, vc(NAME_PX, mid) - (n - 1) * nlh / 2, gfx_w - LIST_X - 20, 2, C_ACCENT, label);
                add_button(0, by, gfx_w, bh, B_PLAY_ALL, 0);
            } else {
                const char *label = "Перемешать всё";
                int n = gfx_text_lines(FONT_BOLD, NAME_PX, gfx_w - LIST_X - 20, 2, label);
                gfx_circle(36, mid, 20, C_PANEL);
                draw_shuffle_icon(36, mid, 20, C_ACCENT);
                gfx_text_wrap(FONT_BOLD, NAME_PX, LIST_X, vc(NAME_PX, mid) - (n - 1) * nlh / 2, gfx_w - LIST_X - 20, 2, C_ACCENT, label);
                add_button(0, by, gfx_w, bh, B_SHUFFLE_ALL, 0);
            }
        } else {
            int ei = row_ent(r);
            entry_t *e = &ents[ei];
            char name[512]; snprintf(name, sizeof name, "%s", e->name);
            char full[PATH_MAXLEN]; snprintf(full, sizeof full, "%s/%s", cfg.browse, e->name);
            int playing_this = !e->is_dir && st_playing_path(full);
            if (playing_this) gfx_grad_rect(0, y, gfx_w, rh - 1, IPOD_SEL_TOP, IPOD_SEL_MID, IPOD_SEL_BOT);
            if (e->is_dir) draw_folder_icon(20, mid - 12, 32, C_DIM);
            else {
                strip_ext(name);
                int o = gfx_text_scale(); gfx_set_text_scale(100);
                gfx_text(FONT_REG, 28, 24, mid - 18, 0, playing_this ? C_TEXT : C_DIM, "\xe2\x99\xaa");
                gfx_set_text_scale(o);
            }
            int maxw = gfx_w - LIST_X - row_right(e);
            int n = gfx_text_lines(FONT_REG, NAME_PX, maxw, 2, name);
            gfx_text_wrap(FONT_REG, NAME_PX, LIST_X, vc(NAME_PX, mid) - (n - 1) * nlh / 2, maxw, 2, C_TEXT, name);
            if (e->is_dir) { int o = gfx_text_scale(); gfx_set_text_scale(100); gfx_text(FONT_BOLD, 28, gfx_w - 32, mid - 18, 0, C_DIM, "\xe2\x80\xba"); gfx_set_text_scale(o); }
            add_button(0, by, gfx_w, bh, B_ENTRY, ei);
            if (!e->is_dir) {
                int liked = lib_is_liked(full);
                draw_heart(gfx_w - 30, mid, 22, liked, playing_this ? C_TEXT : liked ? C_ACCENT : C_DIM, playing_this ? IPOD_SEL_MID : C_BG);
                add_button(gfx_w - 56, by, 56, bh, B_LIKE_FILE, ei);
            }
        }
        gfx_rect(LIST_X, y + rh - 1, gfx_w - LIST_X, 1, C_LINE);
    }
    gfx_clip(0, 0, gfx_w, gfx_h);
}

#define COVER_PX 360
static uint32_t cover_px[COVER_PX * COVER_PX];
static int cover_ok;
static char cover_for[PATH_MAXLEN];
static int meta_on;           // the metadata panel instead of the cover and the tags

// Loads the cover of the track that is playing (once per track).
static void cover_update(void) {
    audio_status_t st; audio_status(&st);
    const char *p = st.has_queue ? st.path : "";
    if (!strcmp(cover_for, p)) return;
    snprintf(cover_for, sizeof cover_for, "%s", p);
    cover_ok = p[0] ? cover_load(p, cover_px, COVER_PX, COVER_PX) : 0;
    // The equalizer works on PCM only: DSD bypasses it.
    int dsd = p[0] && (strcasestr(p, ".dsf") || strcasestr(p, ".dff"));
    eq_set_bypass(dsd);
    dirty = 1;
}

static void draw_meta_panel(const audio_status_t *st, int x, int y, int w, int h) {
    int li = lib_find_path(st->path);
    const lib_track_t *t = li >= 0 ? lib_track(li) : NULL;
    const char *labels[5]; char vals[5][200]; int n = 0;
    labels[n] = "Файл"; snprintf(vals[n++], 200, "%s", base_name(st->path));
    {
        const char *dir = st->path;
        if (!strncmp(dir, MUSIC_ROOT, strlen(MUSIC_ROOT))) dir += strlen(MUSIC_ROOT);
        if (*dir == '/') dir++;
        char tmp[200]; snprintf(tmp, sizeof tmp, "%s", dir);
        char *sl = strrchr(tmp, '/'); if (sl) *sl = 0; else tmp[0] = 0;
        labels[n] = "Папка"; snprintf(vals[n++], 200, "%s", tmp[0] ? tmp : "корень карты");
    }
    labels[n] = "Формат"; snprintf(vals[n++], 200, "%s", t ? lib_track_format(t) : st->format);
    labels[n] = "Звук";
    if (st->rate) snprintf(vals[n++], 200, "%.1f кГц · %d бит · %d кан.", st->rate / 1000.0, st->bits, st->channels);
    else snprintf(vals[n++], 200, "—");
    labels[n] = "Трек и длительность";
    snprintf(vals[n++], 200, "%d из %d · %d:%02d", st->index + 1, st->count, (int)st->dur / 60, (int)st->dur % 60);

    int btn_h = 34, colw = (w - 30) / 2;
    int ih = LH(FONT_REG, 14) + LH(FONT_REG, 17) + 10;
    int avail = h - btn_h - 8;                       // rows stop above the close button
    gfx_clip(x, y, w, h);
    gfx_rrect(x, y, w, h, 12, C_PANEL);
    for (int i = 0; i < n; i++) {
        int col = i % 2, row = i / 2;
        int cx = x + 12 + col * (colw + 6), cy = y + 10 + row * ih;
        if (cy + ih > y + avail) break;
        gfx_text(FONT_REG, 14, cx, cy, colw, C_DIM, labels[i]);
        gfx_text(FONT_REG, 17, cx, cy + LH(FONT_REG, 14) + 2, colw, C_TEXT, vals[i]);
    }
    gfx_clip(0, 0, gfx_w, gfx_h);
    gfx_rrect(x, y + h - btn_h, 150, btn_h, 10, C_ACCENT);
    text_center(FONT_BOLD, 16, x + 75, y + h - btn_h / 2, 140, C_BG, "Закрыть");
    add_button(x, y + h - btn_h, 150, btn_h, B_META, 0);
}

static void draw_player(void) {
    audio_status_t st; audio_status(&st);
    int top = content_y(), bot = content_bottom(), land = landscape(), m = 20, w = gfx_w - 2 * m;
    if (!st.has_queue) {
        int y = top + 30;
        y += gfx_text_wrap(FONT_BOLD, 26, m, y, w, 2, C_TEXT, "Ничего не играет") * LH(FONT_BOLD, 26) + 12;
        gfx_text_wrap(FONT_REG, 21, m, y, w, 4, C_DIM, "Выберите песню или папку в библиотеке.");
        return;
    }
    // bottom-up: controls, seek bar, format line
    int ctl_h = land ? 78 : 104, r = land ? 32 : 38;
    int cy = bot - ctl_h / 2 - (land ? 2 : 6);
    int cx = gfx_w / 2;
    int gap = land ? 115 : 86;

    // Назад (слева от центра)
    draw_skip_icon(cx - gap, cy, 26, -1, C_TEXT);
    add_button(cx - gap - 40, cy - 44, 80, 88, B_PREV, 0);

    // Play / Pause (строго по центру экрана)
    gfx_circle(cx, cy, r, C_ACCENT);
    if (st.playing) draw_pause_icon(cx, cy, r * 2 / 3, C_BG);
    else draw_play_icon(cx + 3, cy, r * 3 / 4, C_BG);
    add_button(cx - r - 6, cy - r - 10, 2 * r + 12, 2 * r + 20, B_PLAYPAUSE, 0);

    // Вперёд (справа от центра)
    draw_skip_icon(cx + gap, cy, 26, 1, C_TEXT);
    add_button(cx + gap - 40, cy - 44, 80, 88, B_NEXT, 0);

    // Перемешать (в правом углу на той же линии cy)
    int sx = gfx_w - (land ? 48 : 30);
    draw_shuffle_icon(sx, cy, 22, cfg.shuffle ? C_ACCENT : C_DIM);
    add_button(sx - 26, cy - 44, 52, 88, B_SHUFFLE, 0);

    // Like the playing track (left, mirrors the shuffle button)
    int hx = land ? 48 : 30, liked = lib_is_liked(st.path);
    draw_heart(hx, cy, 26, liked, liked ? C_ACCENT : C_DIM, C_BG);
    add_button(hx - 24, cy - 44, 48, 88, B_LIKE_NOW, 0);


    int tlh19 = LH(FONT_BOLD, 19);
    int py = cy - r - 18 - tlh19 - (land ? 4 : 14);   // seek bar, with the times under it
    double frac = st.dur > 0 ? st.pos / st.dur : 0;
    if (scrub_active) frac = (double)(scrub_x - m) / w;   // follow the finger until release
    if (frac > 1) frac = 1; if (frac < 0) frac = 0;
    gfx_rrect(m, py, w, 8, 4, C_LINE);
    if ((int)(w * frac) > 0) gfx_grad_rect(m, py, (int)(w * frac), 8, IPOD_SEL_TOP, IPOD_SEL_MID, IPOD_SEL_BOT);
    gfx_circle(m + (int)(w * frac), py + 4, scrub_active ? 15 : 10, scrub_active ? C_SCRUB : C_TEXT);
    add_button(0, py - 20, gfx_w, 36, B_SEEK, 0);
    char t1[16], t2[16]; fmt_time(t1, sizeof t1, scrub_active ? frac * st.dur : st.pos); fmt_time(t2, sizeof t2, st.dur);
    gfx_text(FONT_BOLD, 19, m, py + 16, 0, scrub_active ? C_SCRUB : C_DIM, t1);
    gfx_text(FONT_BOLD, 19, m + w - gfx_text_w(FONT_BOLD, 19, t2), py + 16, 0, C_DIM, t2);
    // the playlist, between the two times
    draw_queue_icon(gfx_w / 2, py + 26);
    add_button(gfx_w / 2 - 24, py + 12, 48, 36, B_QV_GLOBAL, 0);
    
    // upper area: cover on the left, ID3 tags on the right
    int ut = top + 8, ub = py - 14, uh = ub - ut;
    if (meta_on) { draw_meta_panel(&st, m, ut, w, uh); return; }
    int cs = w * 46 / 100; if (cs > uh - 4) cs = uh - 4; if (cs < 0) cs = 0;
    int tx0 = m;
    if (cs >= 60) {
        int cy0 = ut + (uh - cs) / 2;
        if (cover_ok) { gfx_image(m, cy0, cs, cs, cover_px, COVER_PX, COVER_PX); add_button(m, cy0, cs, cs, B_COVER, 0); }
        else {
            gfx_rrect(m, cy0, cs, cs, 10, C_PANEL);
            draw_note_icon(m + cs / 2, cy0 + cs / 2, cs / 3, C_DIM);
        }
        tx0 = m + cs + 14;
    }
    int tw = gfx_w - m - tx0;
    // ID3 only. The file name is shown only when the tags have neither an artist nor a title.
    char title[300], artist[600];
    if (!st.title[0] && !st.artist[0]) { snprintf(title, sizeof title, "%s", base_name(st.path)); strip_ext(title); }
    else snprintf(title, sizeof title, "%s", st.title);
    if (st.artist[0] && st.album[0]) snprintf(artist, sizeof artist, "%s \xe2\x80\x94 %s", st.artist, st.album);
    else snprintf(artist, sizeof artist, "%s", st.artist[0] ? st.artist : st.album);
    int tpx = land ? 24 : 26, spx = land ? 18 : 20;
    int tlh = LH(FONT_BOLD, tpx), slh = LH(FONT_REG, spx);
    int btn_h = 34, text_bot = ub - btn_h - 8;
    int y = cs >= 60 ? ut + (uh - cs) / 2 : ut + 4;
    if (title[0] && y + tlh <= text_bot) {
        int tl = (text_bot - y) / tlh; if (tl > 3) tl = 3;
        y += gfx_text_wrap(FONT_BOLD, tpx, tx0, y, tw, tl, C_TEXT, title) * tlh + 6;
    }
    if (artist[0] && y + slh <= text_bot) {
        int al = (text_bot - y) / slh; if (al > 2) al = 2;
        y += gfx_text_wrap(FONT_REG, spx, tx0, y, tw, al, C_DIM, artist) * slh + 2;
    }
    if (st.error[0] && y + slh <= text_bot) gfx_text(FONT_REG, 16, tx0, y + 4, tw, 0xe04848, st.error);
    // the metadata button, under the text
    int bw = tw < 150 ? tw : 150;
    gfx_rrect(tx0, ub - btn_h, bw, btn_h, 10, C_PANEL);
    int mpx = 16;                                    // the largest size that fits the column
    while (mpx > 11 && gfx_text_w(FONT_BOLD, mpx, "Мета-данные") > bw - 8) mpx--;
    text_center(FONT_BOLD, mpx, tx0 + bw / 2, ub - btn_h / 2, bw - 8, C_ACCENT, "Мета-данные");
    add_button(tx0, ub - btn_h, bw, btn_h, B_META, 0);
}

static const int text_sizes[] = { 100, 125, 150, 175 };
static const char *text_size_names[] = { "Обычный", "Крупный", "Больше", "Самый крупный" };

static int  adb_cached = -1;
static long adb_checked = 0;
static int adb_running(void) {
    long t = now_ms();
    if (adb_cached < 0 || t - adb_checked > 3000) {
        adb_cached  = system("pidof adbd >/dev/null 2>&1") == 0;
        adb_checked = t;
    }
    return adb_cached;
}
static void adb_toggle(void) {
    int running = adb_running();
    int rc = system(running ? "/etc/init.d/K90adb stop" : "/etc/init.d/K90adb start");
    adb_cached = -1;
    show_toast(rc == 0 ? (running ? "ADB выключен" : "ADB включён")
                       : "Не удалось изменить ADB");
    dirty = 1;
}

#define EQ_TAB_H 40
#define EQ_COLW 44
static int eq_tab;            // 0 = 10 bands, 1 = MSEB
static int eq_pan, eq_pan0;   // horizontal scroll of the band columns, px
static int eq_axis;           // gesture on a band or an MSEB control: 0 undecided, 1 vertical, 2 horizontal
static int press_arg;         // argument of the pressed button
static const char *eq_band_label[EQ_BANDS] = { "31", "62", "125", "250", "500", "1k", "2k", "4k", "8k", "16k" };
static const char *mseb_names[MSEB_N] = { "Температура", "Глубина баса", "Текстура баса", "Плотность нот",
                                          "Вокал", "Сибилянты LF/HF", "Импульс (атака)", "Воздух" };

static int eq_hh(void) { int hh = LH(FONT_BOLD, 24) + 26; return hh < 60 ? 60 : hh; }
static int eq_top(void) { return content_y() + eq_hh() + EQ_TAB_H + 6; }
static int eq_sy0(void) { return eq_top() + 26; }     // top of the sliders (room for the value)
static int eq_sy1(void) { return content_bottom() - 48; }  // bottom of the sliders (room for the label)
static int eq_pan_max(void) { int w = 8 + EQ_BANDS * EQ_COLW + 8; return w > gfx_w ? w - gfx_w : 0; }
static void eq_clamp_pan(void) { if (eq_pan < 0) eq_pan = 0; if (eq_pan > eq_pan_max()) eq_pan = eq_pan_max(); }

static const char *eq_summary(void) {
    for (int b = 0; b < EQ_BANDS; b++) if (cfg.eq_manual[b] != 0) return "настроен";
    for (int i = 0; i < MSEB_N; i++) if (cfg.eq_mseb[i] != 0) return "настроен";
    return "выкл";
}
static void eq_apply(void) {
    float c[EQ_BANDS], t[EQ_BANDS];
    eq_mseb_contrib(cfg.eq_mseb, c);
    for (int b = 0; b < EQ_BANDS; b++) {
        float v = cfg.eq_manual[b] + c[b];
        t[b] = v > 12 ? 12 : v < -12 ? -12 : v;
    }
    eq_set_gains(t);
}
// A band follows the finger: y on the screen -> total gain of the band (0.5 dB steps).
static void eq_band_set(int b, int y) {
    int sy0 = eq_sy0(), sy1 = eq_sy1();
    if (sy1 <= sy0 || b < 0 || b >= EQ_BANDS) return;
    float g = 12.0f - (float)(y - sy0) * 24.0f / (float)(sy1 - sy0);
    g = roundf(g * 2.0f) / 2.0f;
    if (g > 12) g = 12; if (g < -12) g = -12;
    float c[EQ_BANDS]; eq_mseb_contrib(cfg.eq_mseb, c);
    cfg.eq_manual[b] = g - c[b];
    eq_apply(); save_state(); dirty = 1;
}
// An MSEB control follows the finger across the row: x -> -6..+6 steps (0.5 steps).
static void eq_mseb_set(int i, int x) {
    int x0 = 18, x1 = gfx_w - 18;
    if (i < 0 || i >= MSEB_N || x1 <= x0) return;
    float v = -6.0f + (float)(x - x0) * 12.0f / (float)(x1 - x0);
    v = roundf(v * 2.0f) / 2.0f;
    if (v > 6) v = 6; if (v < -6) v = -6;
    cfg.eq_mseb[i] = v;
    eq_apply(); save_state(); dirty = 1;
}
static int eq_press_active(void) { return settings_page == 2 && (press_id == B_EQ_BAND || press_id == B_EQ_MSEB); }
// Drag on a band: sideways pans the columns, up/down sets the gain. On an MSEB control: sideways sets it,
// up/down scrolls the page.
static void eq_touch_move(const hw_event_t *e) {
    int dx = e->x - touch_x0, dy = e->y - touch_y0;
    if (!eq_axis) {
        if (abs(dx) < 10 && abs(dy) < 10) return;
        eq_axis = abs(dx) > abs(dy) ? 2 : 1;
        eq_pan0 = eq_pan;
    }
    if (press_id == B_EQ_BAND) {
        if (eq_axis == 2) { eq_pan = eq_pan0 - dx; eq_clamp_pan(); }
        else eq_band_set(press_arg, e->y);
    } else {
        if (eq_axis == 2) eq_mseb_set(press_arg, e->x);
        else scroll[SCR_SETTINGS] = touch_scroll0 - dy;
    }
    dirty = 1;
}

static void draw_eq_page(void) {
    int top = content_y(), bot = content_bottom(), hh = eq_hh(), m = 18;
    gfx_rect(0, top, gfx_w, hh, C_BG);
    draw_chevron_left(14, top + hh / 2, 26, C_ACCENT, C_BG); add_button(0, top, 120, hh, B_EQ_BACK, 0);
    text_vc(FONT_BOLD, 24, 52, top + hh / 2, gfx_w - 52 - 110, C_TEXT, "Эквалайзер");
    gfx_rrect(gfx_w - m - 92, top + hh / 2 - 18, 92, 36, 10, C_PANEL);
    text_center(FONT_BOLD, 16, gfx_w - m - 46, top + hh / 2, 84, C_ACCENT, "Сброс");
    add_button(gfx_w - m - 92, top + hh / 2 - 18, 92, 36, B_EQ_RESET, 0);
    int ty = top + hh, half = gfx_w / 2;
    static const char *tabs[] = { "10 полос", "MSEB" };
    for (int i = 0; i < 2; i++) {
        int x = i * half, on = eq_tab == i;
        text_center(FONT_BOLD, 19, x + half / 2, ty + EQ_TAB_H / 2, half - 8, on ? C_ACCENT : C_DIM, tabs[i]);
        if (on) gfx_rect(x + 16, ty + EQ_TAB_H - 4, half - 32, 4, C_ACCENT);
        add_button(x, ty, half, EQ_TAB_H, B_EQ_TAB, i);
    }
    gfx_rect(0, ty + EQ_TAB_H - 1, gfx_w, 1, C_LINE);
    int y0 = eq_top();
    if (eq_tab == 0) {
        float c[EQ_BANDS]; eq_mseb_contrib(cfg.eq_mseb, c);
        int sy0 = eq_sy0(), sy1 = eq_sy1(), mid = sy0 + (sy1 - sy0) / 2;
        gfx_clip(0, y0, gfx_w, bot - y0);
        for (int b = 0; b < EQ_BANDS; b++) {
            int x = 8 + b * EQ_COLW - eq_pan;
            if (x + EQ_COLW < 0 || x > gfx_w) continue;
            float g = cfg.eq_manual[b] + c[b];
            g = g > 12 ? 12 : g < -12 ? -12 : g;
            int cx = x + EQ_COLW / 2, ny = sy0 + (int)((12.0f - g) * (sy1 - sy0) / 24.0f);
            gfx_rect(cx - 2, sy0, 4, sy1 - sy0, C_LINE);
            int ya = ny < mid ? ny : mid, yb = ny < mid ? mid : ny;
            gfx_rect(cx - 2, ya, 4, yb - ya + 1, C_ACCENT);
            gfx_rect(x + 6, mid, EQ_COLW - 12, 1, C_DIM);
            gfx_rrect(x + 4, ny - 7, EQ_COLW - 8, 14, 6, C_TEXT);
            char v[16]; snprintf(v, sizeof v, "%+.1f", g);
            text_center(FONT_REG, 14, cx, sy0 - 14, EQ_COLW, C_TEXT, v);
            text_center(FONT_REG, 14, cx, sy1 + 20, EQ_COLW, C_DIM, eq_band_label[b]);
            add_button(x, sy0 - 26, EQ_COLW, sy1 - sy0 + 72, B_EQ_BAND, b);
        }
        gfx_clip(0, 0, gfx_w, gfx_h);
    } else {
        int rh = 58;
        content_h[SCR_SETTINGS] = MSEB_N * rh + 8;
        finish_scroll(SCR_SETTINGS, y0, bot - y0);
        gfx_clip(0, y0, gfx_w, bot - y0);
        for (int i = 0; i < MSEB_N; i++) {
            int y = y0 + i * rh - scroll[SCR_SETTINGS];
            if (y + rh < y0 || y > bot) continue;
            gfx_text(FONT_REG, 20, m, y + 8, gfx_w - 2 * m - 70, C_TEXT, mseb_names[i]);
            char v[16]; snprintf(v, sizeof v, "%+.1f", cfg.eq_mseb[i]);
            gfx_text(FONT_BOLD, 18, gfx_w - m - gfx_text_w(FONT_BOLD, 18, v), y + 8, 0, C_ACCENT, v);
            int tx0 = m, tx1 = gfx_w - m, tyy = y + 38, cxm = (tx0 + tx1) / 2;
            float f = (cfg.eq_mseb[i] + 6.0f) / 12.0f;
            int px = tx0 + (int)(f * (tx1 - tx0));
            gfx_rect(tx0, tyy, tx1 - tx0, 4, C_LINE);
            gfx_rect(cxm - 1, tyy - 4, 2, 12, C_DIM);
            if (px > cxm) gfx_rect(cxm, tyy, px - cxm, 4, C_ACCENT);
            else gfx_rect(px, tyy, cxm - px, 4, C_ACCENT);
            gfx_rrect(px - 9, tyy - 8, 18, 20, 8, C_TEXT);
            add_button(0, y < y0 ? y0 : y, gfx_w, rh - (y < y0 ? y0 - y : 0), B_EQ_MSEB, i);
        }
        gfx_clip(0, 0, gfx_w, gfx_h);
    }
}

#define LABEL_PX 22
#define VALUE_PX 20
static void draw_bt_page(void);
static void draw_settings(void) {
    if (settings_page == 1) { draw_bt_page(); return; }
    if (settings_page == 2) { draw_eq_page(); return; }
    int top = content_y(), bot = content_bottom(), view = bot - top;
    char v[64];
    struct { const char *label; int kind, id; } rows[] = {   // kind 1 = -/+, 0 = tap to change
        { "Bluetooth", 0, S_BT }, { "Размер текста", 0, S_TEXTSIZE }, { "Яркость", 1, S_BRIGHT }, { "Экран погаснет через", 0, S_TIMEOUT }, { "Автовыключение", 0, S_AUTOOFF },
        { "Автоповорот", 0, S_AUTOROT }, { "Ориентация", 0, S_ORIENT }, { "Макс. громкость", 1, S_MAXVOL }, { "Шаг громкости", 0, S_VOLSTEP },
        { "Фильтр ЦАП", 0, S_FILTER }, { "При запуске", 0, S_RESUME },
        { "Библиотека", 0, S_LIBMODE }, { "Эквалайзер", 0, S_EQ },
    };
    int nrows = sizeof rows / sizeof rows[0], m = 18, bw = gfx_w - 2 * m;
    int llh = LH(FONT_REG, LABEL_PX), vlh = LH(FONT_BOLD, VALUE_PX);
    int bs = T(18) + 12; if (bs < 36) bs = 36;             // -/+ button size (smaller, so the row fits)
    int ctl_vw = gfx_text_w(FONT_BOLD, VALUE_PX, "100%");  // widest value the -/+ rows show
    int ctl_w = 2 * bs + ctl_vw + 24;                      // "-  100%  +" without wasted space
    // pass 0 measures, pass 1 draws
    int y0 = top - scroll[SCR_SETTINGS], y = y0;
    for (int pass = 0; pass < 2; pass++) {
        y = y0;
        if (pass) { finish_scroll(SCR_SETTINGS, top, view); gfx_clip(0, top, gfx_w - 8, view); y = y0 = top - scroll[SCR_SETTINGS]; }
        for (int i = 0; i < nrows; i++) {
            int dim = 0;
            switch (rows[i].id) {
            case S_BT: snprintf(v, sizeof v, "%s \xe2\x80\xba", !cfg.bt_on ? "Выкл" : cfg.bt_mac[0] ? cfg.bt_name : "Вкл"); break;
            case S_TEXTSIZE: snprintf(v, sizeof v, "%s", text_size_names[cfg.text_size]); break;
            case S_BRIGHT: snprintf(v, sizeof v, "%d%%", cfg.brightness * 100 / 255); break;
            case S_TIMEOUT: snprintf(v, sizeof v, "%s", timeout_names[cfg.timeout_idx]); break;
            case S_AUTOOFF: snprintf(v, sizeof v, "%s", autooff_names[cfg.autooff_idx]); break;
            case S_AUTOROT: snprintf(v, sizeof v, "%s", cfg.auto_rotate ? "Вкл" : "Выкл"); break;
            case S_ORIENT: snprintf(v, sizeof v, "%s", orient_names[cfg.auto_rotate ? gfx_rotation() : cfg.orientation]); dim = cfg.auto_rotate; break;
            case S_FILTER: snprintf(v, sizeof v, "%s", filter_names[cfg.filter]); break;
            case S_MAXVOL: snprintf(v, sizeof v, "%d", cfg.max_volume); break;
            case S_VOLSTEP: snprintf(v, sizeof v, "%d за щелчок", cfg.vol_step); break;
            case S_RESUME: snprintf(v, sizeof v, "%s", cfg.resume_play ? "Продолжить воспроизведение" : "Пауза"); break;
            case S_LIBMODE: snprintf(v, sizeof v, "%s", cfg.lib_mode ? "ID3" : "Файлы"); break;
            case S_EQ: snprintf(v, sizeof v, "%s", eq_summary()); break;
            }
            int kind = rows[i].kind;
            int lw = gfx_text_w(FONT_REG, LABEL_PX, rows[i].label), vw = gfx_text_w(FONT_BOLD, VALUE_PX, v);
            int right_w = kind == 1 ? ctl_w : vw;
            int stacked = m + lw + 16 + right_w + m > gfx_w;    // label above, control below
            int rh = stacked ? llh + (kind == 1 ? bs : vlh) + 30 : (kind == 1 ? bs : llh) + 24;
            if (rh < 68) rh = 68;
            if (pass) {
                int lcy = stacked ? y + 12 + llh / 2 : y + rh / 2;                 // label line center
                int ccy = stacked ? y + 12 + llh + 6 + (kind == 1 ? bs : vlh) / 2 : y + rh / 2;  // control center
                text_vc(FONT_REG, LABEL_PX, m, lcy, stacked ? bw : gfx_w - 2 * m - right_w - 16, dim ? C_DIM : C_TEXT, rows[i].label);
                if (kind == 1) {
                    int xp = gfx_w - m - bs, xm = gfx_w - m - ctl_w;
                    gfx_rrect(xm, ccy - bs / 2, bs, bs, 10, C_PANEL); text_center(FONT_BOLD, 22, xm + bs / 2, ccy, 0, C_ACCENT, "\xe2\x88\x92");
                    gfx_rrect(xp, ccy - bs / 2, bs, bs, 10, C_PANEL); text_center(FONT_BOLD, 22, xp + bs / 2, ccy, 0, C_ACCENT, "+");
                    text_center(FONT_BOLD, VALUE_PX, (xm + bs + xp) / 2, ccy, 0, C_TEXT, v);
                    add_button(xm - 12, y, bs + 24, rh, B_SET_DEC, rows[i].id);
                    add_button(xp - 12, y, bs + 24 + m, rh, B_SET_INC, rows[i].id);
                } else {
                    int maxw = stacked ? bw : right_w; if (vw > maxw) vw = maxw;
                    text_vc(FONT_BOLD, VALUE_PX, gfx_w - m - vw, ccy, maxw, dim ? C_DIM : C_ACCENT, v);
                    if (!dim) add_button(0, y, gfx_w, rh, B_SET_CYCLE, rows[i].id);
                }
                gfx_rect(m, y + rh - 1, gfx_w - m, 1, C_LINE);
            }
            y += rh;
        }
        y += 14;
        int usb = usb_host_connected();
        y += big_button(m, y, bw, usb ? C_ACCENT : C_PANEL, usb ? FONT_BOLD : FONT_REG, usb ? C_BG : C_TEXT,
                        usb ? "USB-накопитель (копировать музыку)" : "Вернуться к штатному плееру", usb ? B_USB_STORAGE : B_STOCK, pass) + 14;
        if (usb) {
            y += big_button(m, y, bw, C_PANEL, FONT_BOLD, C_ACCENT,
                            "Режим USB-ЦАП (звуковая карта)", B_USB_DAC, pass) + 14;
        }
        int adb = adb_running();
        char adb_label[96];
        snprintf(adb_label, sizeof adb_label, "ADB: %s (нажмите, чтобы %s)",
                 adb ? "включён" : "выключен",
                 adb ? "выключить" : "включить");
        y += big_button(m, y, bw, C_PANEL, FONT_REG, C_TEXT, adb_label, B_ADB, pass) + 14;
        y += big_button(m, y, bw, C_PANEL, FONT_REG, C_TEXT, "Перезагрузить", B_REBOOT, pass) + 14;
        y += big_button(m, y, bw, C_PANEL, FONT_REG, 0xff6a6a, "Выключить", B_POWEROFF, pass) + 14;
        y += LH(FONT_REG, 16) + 20;
        if (!pass) content_h[SCR_SETTINGS] = y - y0;
    }
    gfx_clip(0, 0, gfx_w, gfx_h);
}

// A row with a name, an optional second line, and an optional text button on the right.
static int bt_row(int y, int pass, const char *name, const char *sub, uint32_t name_c, int id, int arg,
                  const char *right, uint32_t right_c, int right_id) {
    int m = 18, rw = right ? gfx_text_w(FONT_BOLD, 19, right) + 28 : 0, maxw = gfx_w - 2 * m - rw;
    int nl = gfx_text_lines(FONT_BOLD, 22, maxw, 2, name), sl = sub ? gfx_text_lines(FONT_REG, 18, maxw, 2, sub) : 0;
    int nlh = nl * LH(FONT_BOLD, 22), slh = sl * LH(FONT_REG, 18);
    int rh = nlh + slh + 24; if (rh < 68) rh = 68;
    if (pass) {
        int ty = y + (rh - nlh - slh) / 2;
        gfx_text_wrap(FONT_BOLD, 22, m, ty + (LH(FONT_BOLD, 22) - T(22)) / 4, maxw, 2, name_c, name);
        if (sub) gfx_text_wrap(FONT_REG, 18, m, ty + nlh, maxw, 2, C_DIM, sub);
        add_button(0, y, gfx_w - rw - m, rh, id, arg);
        if (right) { text_vc(FONT_BOLD, 19, gfx_w - m - rw + 28, y + rh / 2, 0, right_c, right); add_button(gfx_w - rw - m, y, rw + m, rh, right_id, arg); }
        gfx_rect(m, y + rh - 1, gfx_w - m, 1, C_LINE);
    }
    return rh;
}
static int bt_section(int y, int pass, const char *label) {
    if (pass) gfx_text(FONT_BOLD, 17, 18, y + 16, gfx_w - 36, C_DIM, label);
    return LH(FONT_BOLD, 17) + 22;
}
static int bt_note(int y, int pass, uint32_t c, const char *text) {
    int w = gfx_w - 36, n = gfx_text_lines(FONT_REG, 18, w, 6, text);
    if (pass) gfx_text_wrap(FONT_REG, 18, 18, y + 12, w, 6, c, text);
    return n * LH(FONT_REG, 18) + 20;
}

static void draw_bt_page(void) {
    int top = content_y(), bot = content_bottom(), m = 18;
    int hh = LH(FONT_BOLD, 24) + 26; if (hh < 60) hh = 60;
    int ly = top + hh, view = bot - ly, y0 = ly, y = y0;
    long t = now_ms();
    for (int pass = 0; pass < 2; pass++) {
        if (pass) { finish_scroll(SCR_SETTINGS, ly, view); gfx_clip(0, ly, gfx_w - 8, view); }
        y = y0 = ly - scroll[SCR_SETTINGS];
        y += bt_row(y, pass, "Bluetooth", NULL, C_TEXT, B_BT_POWER, 0, cfg.bt_on ? "Вкл" : "Выкл", cfg.bt_on ? C_ACCENT : C_DIM, B_BT_POWER);
        if (!cfg.bt_on) y += bt_note(y, pass, C_DIM, "Включите, чтобы играть на Bluetooth-наушники, колонки или в автомобиль.");
        else if (!bts.powered) y += bt_note(y, pass, C_DIM, "Включение\xe2\x80\xa6");
        else {
            y += bt_section(y, pass, "Сопряжённые устройства");
            for (int i = 0; i < bts.npaired; i++) {
                bt_dev_t *d = &bts.paired[i];
                int sel = !strcasecmp(d->mac, cfg.bt_mac), armed = forget_armed == i && t < forget_until;
                const char *sub = sel ? (d->connected ? (headset ? "Подключено · разъём для наушников занят" : "Подключено · играет здесь")
                                                      : "Подключится по нажатию «Играть»")
                                      : (d->connected ? "Подключено · нажмите, чтобы выбрать" : "Нажмите, чтобы выбрать");
                y += bt_row(y, pass, d->name, sub, sel ? C_ACCENT : C_TEXT, B_BT_DEV, i,
                            armed ? "Забыть?" : "Забыть", armed ? 0xff6a6a : C_DIM, B_BT_FORGET);
            }
            if (!bts.npaired) y += bt_note(y, pass, C_DIM, "Сопряжённых устройств пока нет.");
            y += 14;
            y += big_button(m, y, gfx_w - 2 * m, C_PANEL, FONT_REG, bts.scanning ? C_DIM : C_TEXT,
                            bts.scanning ? "Поиск" : "Поиск новых устройств", bts.scanning ? B_NONE : B_BT_SCAN, pass) + 6;
            if (bts.nfound) {
                y += bt_section(y, pass, "Найдено · нажмите для сопряжения");
                for (int i = 0; i < bts.nfound; i++) {
                    bt_dev_t *d = &bts.found[i];
                    y += bt_row(y, pass, d->name, !strcasecmp(bts.pairing, d->mac) ? "Сопряжение" : d->mac, C_TEXT, B_BT_FOUND, i, NULL, 0, 0);
                }
            }
            if (bts.msg[0]) y += bt_note(y, pass, 0xff6a6a, bts.msg);
            y += bt_note(y, pass, C_DIM, "Чтобы добавить наушники, переведите их в режим сопряжения и запустите поиск. Разъём для наушников используется, когда в него что-то вставлено.");
        }
        y += 10;
        if (!pass) content_h[SCR_SETTINGS] = y - y0;
    }
    gfx_clip(0, 0, gfx_w, gfx_h);
    // header last, so it wins over rows scrolled under it
    gfx_rect(0, top, gfx_w, hh, C_BG);
    draw_chevron_left(14, top + hh / 2, 26, C_ACCENT, C_BG); add_button(0, top, 120, hh, B_BT_BACK, 0);
    text_vc(FONT_BOLD, 24, 52, top + hh / 2, gfx_w - 66, C_TEXT, "Bluetooth");
    gfx_rect(0, top + hh - 1, gfx_w, 1, C_LINE);
}

static void draw_usb_prompt(void) {
    int top = content_y(), m = 20, w = gfx_w - 2 * m, land = landscape();
    int y = top + (land ? 10 : 24);
    y += gfx_text_wrap(FONT_BOLD, 26, m, y, w, 2, C_TEXT, "Подключено к компьютеру") * LH(FONT_BOLD, 26) + 8;
    y += gfx_text_wrap(FONT_REG, 19, m, y, w, 4, C_DIM, "Выберите режим работы USB:") * LH(FONT_REG, 19) + 14;
    int bh = LH(FONT_BOLD, 22) + (land ? 22 : 28);
    if (land) {
        int bw = (w - 24) / 3;
        if (y + bh > gfx_h - 8) y = gfx_h - 8 - bh;
        gfx_rrect(m, y, bw, bh, 12, C_ACCENT); text_center(FONT_BOLD, 20, m + bw / 2, y + bh / 2, bw - 12, C_BG, "Накопитель");
        add_button(m, y, bw, bh, B_USB_STORAGE, 0);
        gfx_rrect(m + bw + 12, y, bw, bh, 12, C_PANEL); text_center(FONT_BOLD, 20, m + bw + 12 + bw / 2, y + bh / 2, bw - 12, C_ACCENT, "USB-ЦАП");
        add_button(m + bw + 12, y, bw, bh, B_USB_DAC, 0);
        gfx_rrect(m + 2 * (bw + 12), y, bw, bh, 12, C_PANEL); text_center(FONT_BOLD, 20, m + 2 * (bw + 12) + bw / 2, y + bh / 2, bw - 12, C_TEXT, "Зарядка");
        add_button(m + 2 * (bw + 12), y, bw, bh, B_USB_CHARGE, 0);
    } else {
        gfx_rrect(m, y, w, bh, 14, C_ACCENT); text_center(FONT_BOLD, 23, gfx_w / 2, y + bh / 2, w - 16, C_BG, "USB-накопитель");
        add_button(m, y, w, bh, B_USB_STORAGE, 0);
        y += bh + 12;
        gfx_rrect(m, y, w, bh, 14, C_PANEL); text_center(FONT_BOLD, 23, gfx_w / 2, y + bh / 2, w - 16, C_ACCENT, "USB-ЦАП");
        add_button(m, y, w, bh, B_USB_DAC, 0);
        y += bh + 12;
        gfx_rrect(m, y, w, bh, 14, C_PANEL); text_center(FONT_BOLD, 23, gfx_w / 2, y + bh / 2, w - 16, C_TEXT, "Только зарядка");
        add_button(m, y, w, bh, B_USB_CHARGE, 0);
    }
}
static void draw_usb_storage(void) {
    int top = content_y(), m = 20, w = gfx_w - 2 * m, land = landscape();
    int bh = LH(FONT_BOLD, 24) + 30; if (bh < (land ? 56 : 68)) bh = land ? 56 : 68;
    int by = gfx_h - bh - (land ? 12 : 24), y = top + (land ? 12 : 28);
    gfx_clip(0, 0, gfx_w, by - 8);
    y += gfx_text_wrap(FONT_BOLD, 26, m, y, w, 1, C_ACCENT, "USB-накопитель") * LH(FONT_BOLD, 26) + 10;
    y += gfx_text_wrap(FONT_REG, 20, m, y, w, 6, C_TEXT,
        "SD-карта теперь диск на компьютере. Скопируйте музыку, затем извлеките диск на компьютере или отключите кабель.") * LH(FONT_REG, 20) + 10;
    gfx_text_wrap(FONT_REG, 18, m, y, w, 4, C_DIM, "Диск появится через несколько секунд. Нажмите «Готово» только после извлечения.");
    gfx_clip(0, 0, gfx_w, gfx_h);
    gfx_rrect(m, by, w, bh, 14, C_PANEL); text_center(FONT_BOLD, 24, gfx_w / 2, by + bh / 2, w - 16, C_TEXT, "Готово");
    add_button(m, by, w, bh, B_USB_DONE, 0);
}
static void draw_usb_dac(void) {
    int top = content_y(), m = 20, w = gfx_w - 2 * m, land = landscape();
    int bh = LH(FONT_BOLD, 24) + 30; if (bh < (land ? 56 : 68)) bh = land ? 56 : 68;
    int by = gfx_h - bh - (land ? 12 : 24), y = top + (land ? 12 : 28);
    y += gfx_text_wrap(FONT_BOLD, 26, m, y, w, 1, C_ACCENT, "Режим USB-ЦАП") * LH(FONT_BOLD, 26) + 12;
    unsigned r = audio_usb_dac_rate();
    char info[64];
    if (r) snprintf(info, sizeof info, "Активен · %.1f кГц · %s", r / 1000.0, hw_detect_wired_port() == HW_OUT_2_5MM ? "2.5 мм" : "3.5 мм");
    else snprintf(info, sizeof info, "Ожидание потока с компьютера…");
    y += gfx_text_wrap(FONT_REG, 21, m, y, w, 3, C_TEXT, info) * LH(FONT_REG, 21) + 10;
    gfx_text_wrap(FONT_REG, 18, m, y, w, 4, C_DIM, "Выберите «AP80 Pro» в настройках звука на ПК. Громкость регулируется колёсиком.");
    gfx_rrect(m, by, w, bh, 14, C_PANEL); text_center(FONT_BOLD, 24, gfx_w / 2, by + bh / 2, w - 16, C_TEXT, "Выйти");
    add_button(m, by, w, bh, B_USB_DAC_DONE, 0);
}
// The cover at full size: the largest square the screen below the status bar holds. A tap returns.
static int cover_zoomed(void) {
    audio_status_t st; audio_status(&st);
    return cover_full && cover_ok && st.has_queue && !meta_on && screen == SCR_PLAYER;
}
static void draw_cover_full(void) {
    int top = content_y(), area = gfx_h - top, sz = gfx_w < area ? gfx_w : area;
    gfx_rect(0, top, gfx_w, area, C_BG);
    gfx_image((gfx_w - sz) / 2, top + (area - sz) / 2, sz, sz, cover_px, COVER_PX, COVER_PX);
    add_button(0, top, gfx_w, area, B_COVER, 0);
}

static void render(void) {
    nbuttons = 0;
    gfx_clip(0, 0, gfx_w, gfx_h);
    gfx_clear(C_BG);
    if (usb_mode == 1) draw_usb_prompt();
    else if (usb_mode == 2) draw_usb_storage();
    else if (usb_mode == 3) draw_usb_dac();
    else if (cover_zoomed()) draw_cover_full();
    else {
        if (screen == SCR_LIBRARY) {
            draw_library();
            if (kp_visible()) draw_keypad();
        }
        else if (screen == SCR_PLAYER) draw_player();
        else draw_settings();
        if (!kp_visible()) draw_tray();
    }
    draw_status_bar();
    if (sheet_open) draw_sheet();                     // the action sheet covers the screen
    if (toast_until_ms > now_ms()) {
        int maxw = gfx_w - 60, n = gfx_text_lines(FONT_BOLD, 30, maxw, 2, toast), lh = LH(FONT_BOLD, 30);
        int w = (n > 1 ? maxw : gfx_text_w(FONT_BOLD, 30, toast)) + 40;
        int h = n * lh + 30, y = (content_y() + content_bottom()) / 2 - h / 2;
        gfx_rrect((gfx_w - w) / 2, y, w, h, 16, 0x343a47);
        if (n == 1) text_center(FONT_BOLD, 30, gfx_w / 2, y + h / 2, maxw, C_TEXT, toast);
        else gfx_text_wrap(FONT_BOLD, 30, (gfx_w - w) / 2 + 20, y + 15, maxw, 2, C_TEXT, toast);
    }
    gfx_present();
    dirty = 0;
}

static void update_accel_power(void);
static void set_screen_on(int on) {
    if (on == screen_on) return;
    screen_on = on;
    // Backlight only. jzfb's SET_SLEEP suspends the controller even with a frame in flight; that
    // buffer then stays "busy" forever and a later GET_EMPTY_BUF spins in the kernel (hung UI).
    if (on) { hw_set_brightness(cfg.brightness); dirty = 1; }
    else hw_set_brightness(0);
    update_accel_power();
}
static void change_volume(int d) {
    int *pv = out_bt ? &cfg.bt_volume : &cfg.volume;
    int v = *pv + d; if (v < 0) v = 0; if (v > cfg.max_volume) v = cfg.max_volume;
    *pv = v; if (out_bt) audio_set_soft_volume(v); else hw_set_volume(v);
    char s[32]; snprintf(s, sizeof s, v ? "Громкость %d" : "Без звука", v); if (screen_on) show_toast(s);
}
static void enter_dir(const char *dir) {
    snprintf(cfg.browse, sizeof cfg.browse, "%s", dir);
    lib_load(cfg.browse);
    if (srch_on) search_close();                 // a search applies to one folder
    scroll[SCR_LIBRARY] = 0; dirty = 1;
}

static void power_off(void) {
    set_screen_on(1);
    gfx_clear(C_BG); gfx_text(FONT_BOLD, 24, 90, 220, 0, C_TEXT, "Выключение\xe2\x80\xa6"); gfx_present();
    audio_pause(); save_state(); audio_shutdown();
    sync(); sleep(1);
    hw_set_brightness(0);
    execl("/sbin/poweroff", "poweroff", (char *)NULL);
    system("poweroff");
    exit(0);
}

static void reboot_device(void) {
    set_screen_on(1);
    gfx_clear(C_BG);
    gfx_text(FONT_BOLD, 24, 70, 220, 0, C_TEXT, "Перезагрузка\xe2\x80\xa6");
    gfx_present();
    audio_pause();
    save_state();
    audio_shutdown();
    sync();
    sleep(1);
    hw_set_brightness(0);
    execl("/sbin/reboot", "reboot", (char *)NULL);
    system("reboot");
    exit(0);
}

static void usb_dac_start(void) {
    char msg[128];
    if (adb_running()) { system("/etc/init.d/K90adb stop"); adb_cached = -1; }
    audio_pause();
    save_state();
    if (usb_dac_enter(msg, sizeof msg)) {
        show_toast(msg);
        if (!adb_running()) { system("/etc/init.d/K90adb start"); adb_cached = -1; }
        return;
    }
    audio_set_usb_dac(1);
    usb_mode = 3; dirty = 1;
}
static void usb_dac_stop(void) {
    audio_set_usb_dac(0);
    diag_dac_tick(0, 0);                     // the next session starts its own baseline
    usb_dac_exit();
    usb_mode = 0; usb_prompt_done = 1; dirty = 1;
    last_input_ms = now_ms();
    show_toast("Режим USB-ЦАП выключен");
    if (!adb_running()) { system("/etc/init.d/K90adb start"); adb_cached = -1; }
}

static void usb_enter(void) {
    char msg[128];
    if (adb_running()) {
        system("/etc/init.d/K90adb stop");
        adb_cached = -1;
    }
    save_state();
    audio_set_queue(NULL, 0, 0, 0, 0);                       // closes every file on the card
    for (int i = 0; i < 40 && !audio_files_closed(); i++) usleep(50000);
    lib_load("/nonexistent");                                // drop the directory listing
    lib_scan_abort();
    if (usb_storage_enter(msg, sizeof msg)) {
        usb_mode = 0; show_toast(msg);
        lib_load(cfg.browse);
        if (cfg.track[0]) resume_queue(0);
        return;
    }
    usb_mode = 2; dirty = 1;
}
static void usb_leave(void) {
    char msg[128];
    int rc = usb_storage_exit(msg, sizeof msg);
    usb_mode = 0; usb_prompt_done = 1; dirty = 1;
    last_input_ms = now_ms();   // restart the auto power off timer
    if (rc) { show_toast(msg); return; }
    if (!is_dir_path(cfg.browse)) snprintf(cfg.browse, sizeof cfg.browse, "%s", MUSIC_ROOT);
    lib_load(cfg.browse); scroll[SCR_LIBRARY] = 0;
    if (cfg.track[0] && access(cfg.track, R_OK) == 0) resume_queue(0);
    show_toast("SD-карта готова");
    if (!adb_running()) {
        system("/etc/init.d/K90adb start");
        adb_cached = -1;
    }
}

static void apply_rotation(int r) {
    if (r == gfx_rotation()) return;
    gfx_set_rotation(r); dirty = 1;
    touch_active = 0; scrub_active = 0;   // a touch in progress belonged to the old layout
}
static void update_accel_power(void) { hw_accel_enable(cfg.auto_rotate && screen_on); }

// Android-style auto-rotate: switch when gravity clearly points along one screen axis
// (tilted more than ~35 degrees from flat, and that axis dominates) for about 0.75 s.
static void auto_rotate_tick(long t) {
    static int cand = -1; static long cand_since;
    int gx, gy, gz;
    if (!cfg.auto_rotate || !hw_accel_gravity(&gx, &gy, &gz)) return;
    int ax = abs(gx), ay = abs(gy), r = -1;
    long plane2 = (long)gx * gx + (long)gy * gy, all2 = plane2 + (long)gz * gz;
    if (all2 > 0 && plane2 * 3 > all2) {                    // not lying flat
        if (ay > ax * 3 / 2) r = gy > 0 ? ROT_PORTRAIT : ROT_PORTRAIT_FLIP;
        else if (ax > ay * 3 / 2) r = gx > 0 ? ROT_LANDSCAPE_FLIP : ROT_LANDSCAPE;
    }
    if (r < 0 || r == gfx_rotation()) { cand = -1; return; }
    if (r != cand) { cand = r; cand_since = t; return; }
    if (t - cand_since >= 700) { apply_rotation(r); cand = -1; }
}

// Bluetooth is the output when it is on, a device is chosen and nothing is plugged into the jack.
static void update_output(void) {
    static char cur[18] = "?";
    int want = cfg.bt_on && cfg.bt_mac[0] && !headset;
    const char *mac = want ? cfg.bt_mac : "";
    if (!strcmp(cur, mac)) return;
    snprintf(cur, sizeof cur, "%s", mac);
    out_bt = want; audio_set_bluetooth(mac); dirty = 1;
}
static void bt_select(const char *mac, const char *name) {
    snprintf(cfg.bt_mac, sizeof cfg.bt_mac, "%s", mac ? mac : "");
    snprintf(cfg.bt_name, sizeof cfg.bt_name, "%s", name ? name : "");
    update_output(); save_state(); dirty = 1;
}
static void bt_tick(void) {
    static int seen = -1;
    int g = bt_gen(); if (g == seen) return;
    seen = g;
    bt_status_t prev = bts; bt_status(&bts); dirty = 1;
    if (pending_select[0] && !bts.pairing[0]) {   // pairing finished
        const char *name = bt_name(&bts, pending_select);
        if (name) bt_select(pending_select, name);
        pending_select[0] = 0;
    }
    // A paired device that connects by itself (headphones switched on, the car) becomes the output.
    for (int i = 0; i < bts.npaired; i++) {
        bt_dev_t *d = &bts.paired[i];
        if (!d->connected || !strcasecmp(d->mac, cfg.bt_mac)) continue;
        int was = 0;
        for (int j = 0; j < prev.npaired; j++) if (!strcasecmp(prev.paired[j].mac, d->mac)) was = prev.paired[j].connected;
        if (!was) { bt_select(d->mac, d->name); char s[96]; snprintf(s, sizeof s, "%s подключён", d->name); if (screen_on) show_toast(s); }
    }
    const char *name = cfg.bt_mac[0] ? bt_name(&bts, cfg.bt_mac) : NULL;
    if (name && strcmp(name, cfg.bt_name)) { snprintf(cfg.bt_name, sizeof cfg.bt_name, "%s", name); save_state(); }
}
static void bt_button(button_t *b) {
    audio_status_t st;
    switch (b->id) {
    case B_BT_BACK: settings_page = 0; scroll[SCR_SETTINGS] = 0; break;
    case B_BT_POWER:
        cfg.bt_on = !cfg.bt_on; bt_set_power(cfg.bt_on);
        if (!cfg.bt_on && out_bt) audio_pause();
        update_output(); save_state(); break;
    case B_BT_DEV:
        if (b->arg < 0 || b->arg >= bts.npaired) break;
        if (!strcasecmp(bts.paired[b->arg].mac, cfg.bt_mac)) {   // tap the chosen device again: back to the jack
            if (out_bt) audio_pause();
            bt_disconnect(cfg.bt_mac); bt_select(NULL, NULL);
        } else {
            bt_select(bts.paired[b->arg].mac, bts.paired[b->arg].name);
            audio_status(&st);
            if (!st.playing && !bts.paired[b->arg].connected) bt_connect(cfg.bt_mac);
        }
        break;
    case B_BT_FORGET:
        if (b->arg < 0 || b->arg >= bts.npaired) break;
        if (forget_armed == b->arg && now_ms() < forget_until) {
            if (!strcasecmp(bts.paired[b->arg].mac, cfg.bt_mac)) { if (out_bt) audio_pause(); bt_select(NULL, NULL); }
            bt_forget(bts.paired[b->arg].mac); forget_armed = -1;
        } else { forget_armed = b->arg; forget_until = now_ms() + 3000; }
        break;
    case B_BT_SCAN: bt_scan(); break;
    case B_BT_FOUND:
        if (b->arg < 0 || b->arg >= bts.nfound || bts.pairing[0]) break;
        snprintf(pending_select, sizeof pending_select, "%s", bts.found[b->arg].mac);
        bt_pair(pending_select); break;
    }
    if (b->id != B_BT_FORGET) forget_armed = -1;
    dirty = 1;
}

static void settings_change(int id, int d) {
    switch (id) {
    case S_BRIGHT: cfg.brightness += d * 20; if (cfg.brightness < 10) cfg.brightness = 10; if (cfg.brightness > 255) cfg.brightness = 255; hw_set_brightness(cfg.brightness); break;
    case S_TIMEOUT: cfg.timeout_idx = (cfg.timeout_idx + 1) % 6; break;
    case S_AUTOOFF: cfg.autooff_idx = (cfg.autooff_idx + 1) % 6; break;
    case S_FILTER: cfg.filter = (cfg.filter + 1) & 7; hw_set_filter(cfg.filter); break;
    case S_MAXVOL: cfg.max_volume += d * 5; if (cfg.max_volume < 20) cfg.max_volume = 20; if (cfg.max_volume > 100) cfg.max_volume = 100;
        if (cfg.volume > cfg.max_volume) { cfg.volume = cfg.max_volume; hw_set_volume(cfg.volume); }
        if (cfg.bt_volume > cfg.max_volume) { cfg.bt_volume = cfg.max_volume; audio_set_soft_volume(cfg.bt_volume); } break;
    case S_RESUME: cfg.resume_play = !cfg.resume_play; break;
    case S_TEXTSIZE: cfg.text_size = (cfg.text_size + 1) & 3; gfx_set_text_scale(text_sizes[cfg.text_size]); break;
    case S_VOLSTEP: cfg.vol_step = cfg.vol_step % 3 + 1; break;
    case S_AUTOROT:
        cfg.auto_rotate = !cfg.auto_rotate;
        if (cfg.auto_rotate) cfg.orientation = gfx_rotation(); else apply_rotation(cfg.orientation);
        update_accel_power(); break;
    case S_ORIENT: cfg.orientation = (cfg.orientation + 1) & 3; apply_rotation(cfg.orientation); break;
    case S_LIBMODE:
        cfg.lib_mode = !cfg.lib_mode; lib_view = 0; lib_gsel = -1; scroll[SCR_LIBRARY] = 0; if (srch_on) search_close();
        if (cfg.lib_mode && !usb_mode) lib_scan_start(MUSIC_ROOT, 0);   // index in the background
        break;
    case S_EQ: settings_page = 2; eq_tab = 0; eq_pan = 0; scroll[SCR_SETTINGS] = 0; break;
    case S_BT: settings_page = 1; scroll[SCR_SETTINGS] = 0; forget_armed = -1; break;
    }
    save_state(); dirty = 1;
}

// The track a row stands for, for the long-press sheet. Returns 0 for rows that are not tracks.
static int button_track_path(const button_t *b, char *out) {
    if (b->id == B_GTRACK) {
        const lib_group_t *gr = lib_group(cur_kind(), cur_group());
        if (!gr || b->arg < 0 || b->arg >= gr->n) return 0;
        snprintf(out, PATH_MAXLEN, "%s", lib_track(gr->idx[b->arg])->path);
        return 1;
    }
    if (b->id == B_ENTRY) {
        if (b->arg < 0 || b->arg >= nents || ents[b->arg].is_dir) return 0;
        snprintf(out, PATH_MAXLEN, "%s/%s", cfg.browse, ents[b->arg].name);
        return 1;
    }
    if (b->id == B_QV_PLAY) {
        if (b->arg < 0 || b->arg >= qv_n) return 0;
        snprintf(out, PATH_MAXLEN, "%s", qv_list[b->arg]);
        return 1;
    }
    return 0;
}
static void open_sheet(const char *path) {
    snprintf(sheet_path, sizeof sheet_path, "%s", path);
    sheet_in_queue = pl_index(path) >= 0;
    sheet_open = 1;
    dirty = 1;
}
static void qv_reload(void) { pl_free(qv_list, qv_n); qv_n = pl_order(&qv_list); }   // the order that plays next
static void qv_close(void) { qv_open = 0; pl_free(qv_list, qv_n); qv_list = NULL; qv_n = 0; }

static void on_button(button_t *b, int tx) {
    audio_status_t st;
    switch (b->id) {
    case B_BACK_DIR: {
        if (cfg.lib_mode == 1) {                       // one level up: track list -> group list -> menu
            if (is_group_view(lib_view) && lib_gsel >= 0) lib_gsel = -1;
            else { lib_view = 0; lib_gsel = -1; }
            scroll[SCR_LIBRARY] = 0; dirty = 1; break;
        }
        char p[PATH_MAXLEN]; snprintf(p, sizeof p, "%s", cfg.browse); char *s = strrchr(p, '/');
        if (s && s > p && strcmp(cfg.browse, MUSIC_ROOT)) { *s = 0; if (strlen(p) < strlen(MUSIC_ROOT)) snprintf(p, sizeof p, "%s", MUSIC_ROOT); enter_dir(p); }
        break; }
    case B_TAB:
        if (b->arg == SCR_SETTINGS && screen == SCR_SETTINGS && settings_page) { settings_page = 0; scroll[SCR_SETTINGS] = 0; }
        if (b->arg != SCR_PLAYER) cover_full = 0;
        if (qv_open) qv_close();
        sheet_open = 0;
        screen = b->arg; dirty = 1; break;
    case B_LIB_VIEW:
        if (usb_mode) { show_toast("Сначала выйдите из USB-режима"); break; }
        lib_view = b->arg; lib_gsel = -1; scroll[SCR_LIBRARY] = 0;
        if (lib_view > 0 && lib_scan_start(MUSIC_ROOT, 0) < 0) show_toast("Не хватает памяти для библиотеки");
        dirty = 1; break;
    case B_LIB_SCAN:
        if (usb_mode) { show_toast("Сначала выйдите из USB-режима"); break; }
        if (lib_scan_start(MUSIC_ROOT, 1) < 0) show_toast("Не хватает памяти для библиотеки");
        else show_toast("Обновление базы");
        dirty = 1; break;
    case B_EQ_BACK: settings_page = 0; scroll[SCR_SETTINGS] = 0; break;
    case B_EQ_TAB: eq_tab = b->arg; eq_pan = 0; scroll[SCR_SETTINGS] = 0; break;
    case B_EQ_BAND: eq_band_set(b->arg, touch_y0); break;
    case B_EQ_MSEB: eq_mseb_set(b->arg, touch_x0); break;
    case B_EQ_RESET:
        memset(cfg.eq_manual, 0, sizeof cfg.eq_manual); memset(cfg.eq_mseb, 0, sizeof cfg.eq_mseb);
        eq_apply(); save_state(); dirty = 1; break;
    case B_LIB_ALL: lib_view = 5; lib_gsel = -1; scroll[SCR_LIBRARY] = 0; dirty = 1; break;
    case B_LIB_FMT: lib_view = 4; lib_gsel = b->arg; scroll[SCR_LIBRARY] = 0; dirty = 1; break;
    case B_META: meta_on = !meta_on; dirty = 1; break;
    case B_GROUP: lib_gsel = b->arg; scroll[SCR_LIBRARY] = 0; dirty = 1; break;
    case B_GROUP_PLAY: play_group(cur_kind(), cur_group(), 0); break;
    case B_GTRACK: play_group(cur_kind(), cur_group(), b->arg); break;
    case B_PLAY_ALL:
        if (start_queue(cfg.browse, 1, NULL, 0, 1)) show_toast("Здесь нет музыки");
        else { screen = SCR_PLAYER; save_state(); }
        dirty = 1; break;
    case B_ENTRY: {
        if (b->arg < 0 || b->arg >= nents) break;
        char p[PATH_MAXLEN]; snprintf(p, sizeof p, "%s/%s", cfg.browse, ents[b->arg].name);
        if (ents[b->arg].is_dir) enter_dir(p);
        else { start_queue(cfg.browse, 0, p, 0, 1); screen = SCR_PLAYER; save_state(); dirty = 1; }
        break; }
    case B_PLAYPAUSE: audio_toggle(); save_state(); dirty = 1; break;
    case B_SHUFFLE_ALL:
        cfg.shuffle = 1;
        audio_set_shuffle(1);
        if (start_queue(cfg.browse, 1, NULL, 0, 1)) show_toast("Здесь нет музыки");
        else { screen = SCR_PLAYER; save_state(); }
        dirty = 1; break;
    case B_NEXT: audio_next(); dirty = 1; break;
    case B_PREV: audio_prev(); dirty = 1; break;
    case B_SEEK: audio_status(&st); if (st.dur > 0) { double f = (double)(tx - 20) / (gfx_w - 40); if (f < 0) f = 0; if (f > 1) f = 1; audio_seek(f * st.dur); } dirty = 1; break;
    case B_SET_DEC: settings_change(b->arg, -1); break;
    case B_SET_INC: settings_change(b->arg, +1); break;
    case B_SET_CYCLE: settings_change(b->arg, +1); break;
    case B_STOCK:
        audio_pause(); save_state(); audio_shutdown(); hw_set_brightness(cfg.brightness);
        exit(EXIT_TO_STOCK);
    case B_REBOOT: reboot_device(); break;
    case B_POWEROFF: power_off(); break;
    case B_USB_STORAGE: usb_enter(); break;
    case B_USB_CHARGE: usb_mode = 0; usb_prompt_done = 1; dirty = 1; break;
    case B_USB_DONE: usb_leave(); break;
    case B_ADB: adb_toggle(); break;
    case B_USB_DAC: usb_dac_start(); break;
    case B_USB_DAC_DONE: usb_dac_stop(); break;
    case B_BT_BACK: case B_BT_POWER: case B_BT_DEV: case B_BT_FORGET: case B_BT_SCAN: case B_BT_FOUND: bt_button(b); break;
    case B_SEARCH_OPEN: srch_on = 1; srch_kbd = 1; kin_clear(); query_changed(); break;
    case B_SEARCH_CLOSE: search_close(); break;
    case B_SEARCH_FIELD: srch_kbd = !srch_kbd; dirty = 1; break;
    case B_KEY:
        if (b->arg == KEY_BACK) kin_erase();
        else if (b->arg == KEY_LANG) { kin_toggle_lang(); dirty = 1; break; }
        else kin_press(b->arg, now_ms());
        query_changed(); break;
    case B_LIB_LIKES: lib_view = 6; lib_gsel = -1; scroll[SCR_LIBRARY] = 0; dirty = 1; break;
    case B_QV_OPEN: qv_reload(); qv_open = 1; qv_focus = 1; scroll[SCR_LIBRARY] = 0; dirty = 1; break;
    case B_QV_CLOSE: qv_close(); dirty = 1; break;
    case B_QV_GLOBAL: screen = SCR_LIBRARY; qv_reload(); qv_open = 1; qv_focus = 1; scroll[SCR_LIBRARY] = 0; dirty = 1; break;
    case B_QV_PLAY: pl_play(b->arg); dirty = 1; break;
    case B_QV_REMOVE: if (!pl_remove_at(b->arg)) show_toast("Убрано из очереди"); qv_reload(); dirty = 1; break;
    case B_SHEET_CLOSE: sheet_open = 0; dirty = 1; break;
    case B_SHEET_NEXT: sheet_open = 0; show_toast(pl_insert(sheet_path, 1) ? "Не удалось добавить" : "Сыграет следующим"); if (qv_open) qv_reload(); dirty = 1; break;
    case B_SHEET_END: sheet_open = 0; show_toast(pl_insert(sheet_path, 0) ? "Не удалось добавить" : "Добавлено в конец очереди"); if (qv_open) qv_reload(); dirty = 1; break;
    case B_SHEET_REMOVE: {
        sheet_open = 0;
        int i = pl_index(sheet_path);
        if (i >= 0 && !pl_remove_at(i)) show_toast("Убрано из очереди");
        if (qv_open) qv_reload();
        dirty = 1; break; }
    case B_COVER: cover_full = !cover_full; dirty = 1; break;
    case B_LIKE_NOW: audio_status(&st); if (st.has_queue) toggle_like(st.path); dirty = 1; break;
    case B_LIKE_TRACK: { const lib_track_t *t = lib_track(b->arg); if (t) toggle_like(t->path); dirty = 1; break; }
    case B_LIKE_FILE: {
        if (b->arg < 0 || b->arg >= nents) break;
        char p[PATH_MAXLEN]; snprintf(p, sizeof p, "%s/%s", cfg.browse, ents[b->arg].name);
        toggle_like(p); dirty = 1; break; }
    case B_SHUFFLE:
        cfg.shuffle = !cfg.shuffle;
        audio_set_shuffle(cfg.shuffle);
        save_state();
        if (qv_open) qv_reload();                       // the playlist shows the new play order
        show_toast(cfg.shuffle ? "Перемешивание: Вкл" : "Перемешивание: Выкл");
        dirty = 1;
        break;
    }
}

static void handle(hw_event_t *e) {
    long t = now_ms();
    int was_off = !screen_on;
    if (e->type != EV_TOUCH_MOVE) last_input_ms = t;
    if (usb_mode && usb_mode != 3 && e->type != EV_POWER_SHORT && e->type < EV_TOUCH_DOWN) return;
    if (usb_mode == 3 && (e->type == EV_KEY_PLAY || e->type == EV_KEY_NEXT || e->type == EV_KEY_PREV)) return;
    switch (e->type) {
    case EV_KEY_PLAY: audio_toggle(); save_state(); dirty = 1; break;
    case EV_KEY_NEXT: audio_next(); dirty = 1; break;
    case EV_KEY_PREV: audio_prev(); dirty = 1; break;
    case EV_VOL_UP: change_volume(+cfg.vol_step); break;
    case EV_VOL_DOWN: change_volume(-cfg.vol_step); break;
    case EV_POWER_SHORT: set_screen_on(!screen_on); break;
    case EV_POWER_LONG: power_off(); break;
    case EV_TOUCH_DOWN:
        if (was_off) break;
        touch_active = 1; touch_dragging = 0; touch_x0 = e->x; touch_y0 = e->y; touch_scroll0 = scroll[screen]; touch_t0 = now_ms();
        { button_t *b = hit(e->x, e->y); press_id = b ? b->id : -1; press_arg = b ? b->arg : 0; eq_axis = 0; }
        if (press_id == B_SEEK) { scrub_active = 1; scrub_x = e->x; dirty = 1; }
        break;
    case EV_TOUCH_MOVE:
        if (!touch_active) break;
        if (eq_press_active()) { eq_touch_move(e); last_input_ms = t; break; }
        if (scrub_active) { scrub_x = e->x; dirty = 1; last_input_ms = t; break; }
        if (!touch_dragging && abs(e->y - touch_y0) > 12) touch_dragging = 1;
        if (touch_dragging && !usb_mode && screen != SCR_PLAYER) { scroll[screen] = touch_scroll0 - (e->y - touch_y0); dirty = 1; last_input_ms = t; }
        break;
    case EV_TOUCH_UP:
        if (!touch_active) break;
        touch_active = 0; press_id = -1;
        if (eq_axis) { eq_axis = 0; dirty = 1; break; }   // a gesture on the equalizer, not a tap
        if (scrub_active) {   // seek to where the finger was lifted
            scrub_active = 0;
            audio_status_t st; audio_status(&st);
            if (st.dur > 0) { double f = (double)(scrub_x - 20) / (gfx_w - 40); if (f < 0) f = 0; if (f > 1) f = 1; audio_seek(f * st.dur); }
            dirty = 1; break;
        }
        if (!touch_dragging) {
            button_t *b = hit(touch_x0, touch_y0);
            char p[PATH_MAXLEN];
            if (b && now_ms() - touch_t0 >= 500 && button_track_path(b, p)) open_sheet(p);   // long press: actions for this track
            else if (b) on_button(b, touch_x0);
        }
        dirty = 1; break;
    }
}

static int cmd_fd = -1, cmd_wfd = -1;
static void cmd_open(void) {
    unlink(CMD_FIFO);
    if (mkfifo(CMD_FIFO, 0600)) return;
    cmd_fd = open(CMD_FIFO, O_RDONLY | O_NONBLOCK);
    cmd_wfd = open(CMD_FIFO, O_WRONLY | O_NONBLOCK);  // keep a writer so reads never hit EOF
}
static void cmd_run(char *line) {
    hw_event_t e = { 0 }; int x, y, x2, y2, ms_hold = 0; char a[64], p[256];
    if (sscanf(line, "tap %d %d", &x, &y) == 2) {
        if (!screen_on) set_screen_on(1);
        if (dirty) render();
        e = (hw_event_t){ EV_TOUCH_DOWN, x, y }; handle(&e); e.type = EV_TOUCH_UP; handle(&e);
    } else if (sscanf(line, "hold %d %d %d", &x, &y, &ms_hold) == 3) {   // long press: finger down, wait, up
        if (!screen_on) set_screen_on(1);
        if (dirty) render();
        e = (hw_event_t){ EV_TOUCH_DOWN, x, y }; handle(&e);
        struct timespec ts = { ms_hold / 1000, (ms_hold % 1000) * 1000000L }; nanosleep(&ts, NULL);
        e.type = EV_TOUCH_UP; handle(&e);
    } else if (sscanf(line, "drag %d %d %d %d", &x, &y, &x2, &y2) == 4) {
        e = (hw_event_t){ EV_TOUCH_DOWN, x, y }; handle(&e);
        for (int i = 1; i <= 8; i++) { e = (hw_event_t){ EV_TOUCH_MOVE, x + (x2 - x) * i / 8, y + (y2 - y) * i / 8 }; handle(&e); }
        e.type = EV_TOUCH_UP; handle(&e);
    } else if (sscanf(line, "key %63s", a) == 1) {
        int t = !strcmp(a, "play") ? EV_KEY_PLAY : !strcmp(a, "next") ? EV_KEY_NEXT : !strcmp(a, "prev") ? EV_KEY_PREV :
                !strcmp(a, "up") ? EV_VOL_UP : !strcmp(a, "down") ? EV_VOL_DOWN : !strcmp(a, "power") ? EV_POWER_SHORT : EV_NONE;
        e.type = t; if (t) handle(&e);
    } else if (sscanf(line, "rot %d", &x) == 1) {
        apply_rotation(x & 3);
    } else if (sscanf(line, "shot %255s", p) == 1) {
        render(); gfx_screenshot(p);
    } else if (!strncmp(line, "restart", 7)) {
        audio_pause(); save_state(); audio_shutdown(); exit(EXIT_RESTART);
    } else if (!strncmp(line, "quit", 4)) {
        audio_pause(); save_state(); audio_shutdown(); exit(0);
    }
}
static void cmd_read(void) {
    static char buf[1024]; static int len;
    int n = read(cmd_fd, buf + len, sizeof buf - 1 - len);
    if (n <= 0) return;
    len += n; buf[len] = 0;
    char *s = buf, *nl;
    while ((nl = strchr(s, '\n'))) { *nl = 0; cmd_run(s); s = nl + 1; }
    len = strlen(s); memmove(buf, s, len + 1);
}

static void on_signal(int sig) { (void)sig; save_state(); _exit(0); }

int main(int argc, char **argv) {
    const char *assets = argc > 1 ? argv[1] : "/mnt/sd_0/ap80dev/player";
    char fr[512], fb[512];
    snprintf(fr, sizeof fr, "%s/font.ttf", assets); snprintf(fb, sizeof fb, "%s/font-Bold.ttf", assets);
    signal(SIGPIPE, SIG_IGN); signal(SIGTERM, on_signal); signal(SIGINT, on_signal);
    if (gfx_init(fr, fb)) return 1;
    hw_init();
    load_state();
    eq_apply();
    hw_set_brightness(cfg.brightness); hw_set_volume(cfg.volume); hw_set_filter(cfg.filter); audio_set_soft_volume(cfg.bt_volume);
    gfx_set_rotation(cfg.orientation); gfx_set_text_scale(text_sizes[cfg.text_size]); update_accel_power();
    audio_init();
    audio_set_shuffle(cfg.shuffle);
    headset = hw_headset(); battery = hw_battery(); charging = hw_charging();
    bt_init(cfg.bt_on); update_output();
    if (!is_dir_path(cfg.browse) || strncmp(cfg.browse, MUSIC_ROOT, strlen(MUSIC_ROOT))) snprintf(cfg.browse, sizeof cfg.browse, "%s", MUSIC_ROOT);
    lib_load(cfg.browse);
    lib_load_cache();     
    // Resume: open the player if something was played before, otherwise the library.
    if (cfg.track[0] && access(cfg.track, R_OK) == 0 && !resume_queue(cfg.resume_play && headset))
        screen = SCR_PLAYER;
    cmd_open();
    last_input_ms = now_ms();

    int in_fds[8], nin = hw_input_fds(in_fds, 8);
    long last_tick = 0, last_save = now_ms(), last_play_ms = now_ms(); int last_index = -1, last_playing = -1;
    for (;;) {
        struct pollfd pf[10]; int n = 0;
        for (int i = 0; i < nin; i++) pf[n++] = (struct pollfd){ in_fds[i], POLLIN, 0 };
        if (cmd_fd >= 0) pf[n++] = (struct pollfd){ cmd_fd, POLLIN, 0 };
        int timeout = hw_power_pending_ms() ? 100 : lib_scan_running() ? 20 : screen_on ? 250 : 1000;
        poll(pf, n, timeout);
        for (int i = 0; i < n; i++) {
            if (!(pf[i].revents & POLLIN)) continue;
            if (pf[i].fd == cmd_fd) { cmd_read(); continue; }
            hw_event_t ev[32]; int k = hw_input_read(pf[i].fd, ev, 32);
            for (int j = 0; j < k; j++) {
                if (ev[j].type >= EV_TOUCH_DOWN) gfx_map_touch(ev[j].x, ev[j].y, &ev[j].x, &ev[j].y);
                handle(&ev[j]);
            }
        }
        bt_tick();
        if (hw_power_check_long()) { hw_event_t e = { EV_POWER_LONG, 0, 0 }; handle(&e); }
        long t = now_ms();
        if (lib_scan_running()) {                     // a few files per pass: the UI stays responsive
            static long last_scan_draw;
            lib_scan_step(2);
            if (t - last_scan_draw > 250) { last_scan_draw = t; dirty = 1; }
        }
        static long last_acc;
        if (cfg.auto_rotate && screen_on && t - last_acc >= 250) { last_acc = t; hw_accel_sample(); if (!usb_mode && !touch_active) auto_rotate_tick(t); }
        if (t - last_tick >= 500) {
            last_tick = t;
            int hs = hw_headset();
            if (hs != headset) { headset = hs; dirty = 1; if (!hs) { audio_pause(); show_toast("Наушники отключены"); } update_output(); }
            if (forget_armed >= 0 && t > forget_until) { forget_armed = -1; dirty = 1; }
            if (usb_mode == 2) { if (usb_storage_done()) usb_leave(); }
            else if (usb_mode == 3) {
                // Redraw only when the sample rate changes: a full redraw every tick kept the CPU busy for nothing.
                static unsigned last_dac_rate;
                unsigned r = audio_usb_dac_rate();
                if (!usb_power()) usb_dac_stop();
                else if (r != last_dac_rate) { last_dac_rate = r; dirty = 1; }
                diag_dac_tick(t, 1);             // CPU load into the log on the card, every 10 s
            }
            else if (!usb_power()) { usb_prompt_done = 0; if (usb_mode == 1) { usb_mode = 0; dirty = 1; } }
            else if (!usb_mode && !usb_prompt_done && usb_host_connected()) { usb_mode = 1; set_screen_on(1); last_input_ms = t; dirty = 1; }
            static int bat_tick; if (++bat_tick >= 60) { bat_tick = 0; battery = hw_battery(); charging = hw_charging(); dirty = 1; }
            audio_status_t st; audio_status(&st);
            if (st.playing) { dirty = 1; last_play_ms = t; }
            int off = autooff_min[cfg.autooff_idx];
            long idle_ms = t - (last_input_ms > last_play_ms ? last_input_ms : last_play_ms);
            if (off && !usb_mode && !touch_active && idle_ms > off * 60000L) power_off();
            if (st.index != last_index || st.playing != last_playing) { last_index = st.index; last_playing = st.playing; dirty = 1; if (st.has_queue) save_state(); }
            cover_update();
            if (st.playing && t - last_save > 15000) { last_save = t; save_state(); }
            int idle = audio_idle_seconds(); if (idle > 30) audio_amp_off();
            int to = timeouts[cfg.timeout_idx];
            if (screen_on && to && t - last_input_ms > to * 1000L && !touch_active) set_screen_on(0);
            if (toast_until_ms && t > toast_until_ms) { toast_until_ms = 0; dirty = 1; }
        }
        if (dirty && screen_on) render();
    }
}
