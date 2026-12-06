#include "audio.h"
#include "eq.h"
#include "hw.h"
#include "bt.h"
#include "ffdec.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <math.h>
#include <signal.h>
#include <sys/wait.h>
#include <tinyalsa/asoundlib.h>
#include <fcntl.h>
#include <sys/ioctl.h>

#define DR_FLAC_IMPLEMENTATION
#define DR_MP3_IMPLEMENTATION
#define DR_WAV_IMPLEMENTATION
#include "../third_party/dr_flac.h"
#include "../third_party/dr_mp3.h"
#include "../third_party/dr_wav.h"

#define PERIOD_FRAMES 2048
#define PERIOD_COUNT 4

enum { DEC_NONE, DEC_FLAC, DEC_MP3, DEC_WAV, DEC_FF };
typedef struct {
    int kind; drflac *flac; drmp3 mp3; drwav wav; ffdec_t *ff;
    unsigned rate, ch, bits; uint64_t total, pos;
    char title[256], artist[256], album[256], codec[16];
} dec_t;

static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static pthread_t th;
static char **q, **q_orig; static int qn, qi, shuffle_on;
static int playing, quit, load_pending, autoplay_after_load;
static double load_pos = 0, want_seek = -1;
static dec_t dec; static int dec_open;
static struct pcm *pcm; static unsigned pcm_rate;
static char bt_want[18], bt_out[18];        // Bluetooth device to play to ("" = jack), device of the open stream
static pid_t bt_pid; static int bt_fd = -1; static int bt_gain = 65536;   // software volume, 16.16
static int cur_port; // 0 = off, HW_OUT_3_5MM, HW_OUT_2_5MM
static long last_jack_check;
static int err_output;                      // err came from the output, cleared once it plays again
static time_t last_active;
static char err[128];
static int usb_dac_on;
static unsigned usb_dac_rate;

static long mono_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec; }

int audio_is_audio_file(const char *n) {
    const char *e = strrchr(n, '.'); if (!e) return 0;
    static const char *exts[] = { ".flac", ".mp3", ".wav",   // built-in decoders; the rest go through FFmpeg
        ".m4a", ".m4b", ".mp4", ".aac", ".alac", ".ogg", ".oga", ".opus", ".ape", ".wv", ".tta", ".tak",
        ".aif", ".aiff", ".aifc", ".wma", ".dsf", ".dff", ".mpc", ".mka", ".caf", ".w64", ".mp2", NULL };
    for (int i = 0; exts[i]; i++) if (!strcasecmp(e, exts[i])) return 1;
    return 0;
}

// ---------- tags ----------
static void copy_tag(char *dst, const char *src, int n) { if (n > 255) n = 255; memcpy(dst, src, n); dst[n] = 0; }

static void flac_meta(void *ud, drflac_metadata *m) {
    dec_t *d = ud;
    if (m->type != DRFLAC_METADATA_BLOCK_TYPE_VORBIS_COMMENT) return;
    drflac_vorbis_comment_iterator it; drflac_uint32 len; const char *c;
    drflac_init_vorbis_comment_iterator(&it, m->data.vorbis_comment.commentCount, m->data.vorbis_comment.pComments);
    while ((c = drflac_next_vorbis_comment(&it, &len))) {
        if (len > 6 && !strncasecmp(c, "TITLE=", 6)) copy_tag(d->title, c + 6, len - 6);
        else if (len > 7 && !strncasecmp(c, "ARTIST=", 7)) copy_tag(d->artist, c + 7, len - 7);
        else if (len > 6 && !strncasecmp(c, "ALBUM=", 6)) copy_tag(d->album, c + 6, len - 6);
    }
}

static int put_utf8(char *o, uint32_t c) {
    if (c < 0x80) { o[0] = c; return 1; }
    if (c < 0x800) { o[0] = 0xc0 | c >> 6; o[1] = 0x80 | (c & 63); return 2; }
    o[0] = 0xe0 | c >> 12; o[1] = 0x80 | (c >> 6 & 63); o[2] = 0x80 | (c & 63); return 3;
}
// ID3 "latin1" text in Russian libraries is almost always cp1251, so bytes >= 0x80 are decoded as cp1251.
static uint32_t cp1251(unsigned char b) {
    if (b >= 0xc0) return 0x410 + (b - 0xc0);
    if (b == 0xa8) return 0x401; if (b == 0xb8) return 0x451;
    return b < 0x80 ? b : '?';
}
static void id3_text(char *dst, const unsigned char *p, int n) {
    int o = 0; if (n < 1) { dst[0] = 0; return; }
    int enc = p[0]; p++; n--;
    if (enc == 1 || enc == 2) {
        int be = enc == 2;
        if (n >= 2 && p[0] == 0xff && p[1] == 0xfe) { be = 0; p += 2; n -= 2; }
        else if (n >= 2 && p[0] == 0xfe && p[1] == 0xff) { be = 1; p += 2; n -= 2; }
        for (int i = 0; i + 1 < n && o < 250; i += 2) {
            uint32_t c = be ? (p[i] << 8 | p[i + 1]) : (p[i + 1] << 8 | p[i]);
            if (!c) break; if (c >= 0xd800 && c < 0xe000) c = '?';
            o += put_utf8(dst + o, c);
        }
    } else if (enc == 3) {
        for (int i = 0; i < n && p[i] && o < 254; i++) dst[o++] = p[i];
    } else {
        for (int i = 0; i < n && p[i] && o < 250; i++) o += put_utf8(dst + o, cp1251(p[i]));
    }
    dst[o] = 0;
}
static void read_id3(const char *path, dec_t *d) {
    FILE *f = fopen(path, "rb"); if (!f) return;
    unsigned char h[10];
    if (fread(h, 1, 10, f) != 10 || memcmp(h, "ID3", 3) || h[3] < 3 || h[3] > 4) { fclose(f); return; }
    long size = (h[6] & 127) << 21 | (h[7] & 127) << 14 | (h[8] & 127) << 7 | (h[9] & 127);
    if (size > 512 * 1024) size = 512 * 1024;  // tags only, skip giant embedded covers
    unsigned char *b = malloc(size); if (!b) { fclose(f); return; }
    size = fread(b, 1, size, f); fclose(f);
    for (long i = 0; i + 10 <= size;) {
        const unsigned char *fr = b + i;
        if (!fr[0]) break;
        long fs = h[3] == 4 ? ((fr[4] & 127) << 21 | (fr[5] & 127) << 14 | (fr[6] & 127) << 7 | (fr[7] & 127))
                            : ((long)fr[4] << 24 | fr[5] << 16 | fr[6] << 8 | fr[7]);
        if (fs <= 0 || i + 10 + fs > size) break;
        int tn = fs > 600 ? 600 : (int)fs;
        if (!memcmp(fr, "TIT2", 4)) id3_text(d->title, fr + 10, tn);
        else if (!memcmp(fr, "TPE1", 4)) id3_text(d->artist, fr + 10, tn);
        else if (!memcmp(fr, "TALB", 4)) id3_text(d->album, fr + 10, tn);
        i += 10 + fs;
    }
    free(b);
}

// ---------- decoders ----------
static void dec_close(dec_t *d) {
    if (d->kind == DEC_FLAC) drflac_close(d->flac);
    else if (d->kind == DEC_MP3) drmp3_uninit(&d->mp3);
    else if (d->kind == DEC_WAV) drwav_uninit(&d->wav);
    else if (d->kind == DEC_FF) ffdec_close(d->ff);
    d->kind = DEC_NONE;
}
static int dec_open_file(dec_t *d, const char *path) {
    memset(d, 0, sizeof *d);
    const char *e = strrchr(path, '.'); if (!e) return -1;
    if (!strcasecmp(e, ".flac")) {
        d->flac = drflac_open_file_with_metadata(path, flac_meta, d, NULL);
        if (!d->flac) return -1;
        d->kind = DEC_FLAC; d->rate = d->flac->sampleRate; d->ch = d->flac->channels; d->bits = d->flac->bitsPerSample; d->total = d->flac->totalPCMFrameCount;
    } else if (!strcasecmp(e, ".mp3")) {
        if (!drmp3_init_file(&d->mp3, path, NULL)) return -1;
        d->kind = DEC_MP3; d->rate = d->mp3.sampleRate; d->ch = d->mp3.channels; d->bits = 16; d->total = drmp3_get_pcm_frame_count(&d->mp3);
        read_id3(path, d);
    } else if (!strcasecmp(e, ".wav")) {
        if (!drwav_init_file(&d->wav, path, NULL)) return -1;
        d->kind = DEC_WAV; d->rate = d->wav.sampleRate; d->ch = d->wav.channels; d->bits = d->wav.bitsPerSample; d->total = d->wav.totalPCMFrameCount;
    } else {
        ffdec_info_t in;
        if (!(d->ff = ffdec_open(path, &in))) return -1;
        d->kind = DEC_FF; d->rate = in.rate; d->ch = in.ch; d->bits = in.bits; d->total = in.total;
        memcpy(d->title, in.title, 256); memcpy(d->artist, in.artist, 256); memcpy(d->album, in.album, 256);
        snprintf(d->codec, sizeof d->codec, "%s", in.codec);
    }
    if (!d->ch || !d->rate) { dec_close(d); return -1; }
    return 0;
}
// Reads up to n frames as stereo, 24-bit samples in 32-bit containers (S24_LE).
static int dec_read(dec_t *d, int32_t *out, int n) {
    static int32_t tmp[PERIOD_FRAMES * 8]; static int16_t tmp16[PERIOD_FRAMES * 8];
    unsigned ch = d->ch > 8 ? 8 : d->ch; uint64_t got = 0;
    if (d->kind == DEC_FF) { int k = ffdec_read(d->ff, out, n); d->pos += k; return k; }   // already stereo S24
    if (d->kind == DEC_FLAC) got = drflac_read_pcm_frames_s32(d->flac, n, tmp);
    else if (d->kind == DEC_WAV) got = drwav_read_pcm_frames_s32(&d->wav, n, tmp);
    else if (d->kind == DEC_MP3) { got = drmp3_read_pcm_frames_s16(&d->mp3, n, tmp16); for (uint64_t i = 0; i < got * ch; i++) tmp[i] = (int32_t)tmp16[i] << 16; }
    for (uint64_t i = 0; i < got; i++) {
        int32_t l = tmp[i * ch], r = ch > 1 ? tmp[i * ch + 1] : l;
        out[i * 2] = l >> 8; out[i * 2 + 1] = r >> 8;
    }
    d->pos += got; return (int)got;
}
static void dec_seek(dec_t *d, uint64_t frame) {
    if (d->total && frame > d->total) frame = d->total;
    int ok = 0;
    if (d->kind == DEC_FLAC) ok = drflac_seek_to_pcm_frame(d->flac, frame);
    else if (d->kind == DEC_MP3) ok = drmp3_seek_to_pcm_frame(&d->mp3, frame);
    else if (d->kind == DEC_WAV) ok = drwav_seek_to_pcm_frame(&d->wav, frame);
    else if (d->kind == DEC_FF) ok = !ffdec_seek(d->ff, frame);
    if (ok) d->pos = frame;
}

static int read_int_file(const char *path, int *out) {
    FILE *f = fopen(path, "r");
    int v;
    if (!f) return -1;
    if (fscanf(f, "%d", &v) != 1) { fclose(f); return -1; }
    fclose(f);
    *out = v;
    return 0;
}

// ---------- output ----------
// The headphone jack goes through tinyalsa (hw:0,0, 24-bit). Bluetooth goes to an aplay process on the
// BlueZ ALSA plugin, which accepts only 16-bit; the pipe to it paces us.
static void pcm_release(void) {
    if (pcm) { pcm_close(pcm); pcm = NULL; }
    if (bt_fd >= 0) {
        kill(bt_pid, SIGTERM); close(bt_fd); bt_fd = -1;
        int st; waitpid(bt_pid, &st, 0);
    }
}
// static int pcm_ensure(unsigned rate, const char *bt, int target_port) {
//     if (bt[0]) {
//         if ((pcm || bt_fd >= 0) && pcm_rate == rate && !strcmp(bt, bt_out)) return 0;
//         pcm_release();
//         if (cur_port) { hw_set_output(HW_OUT_OFF); cur_port = 0; }
//         bt_pid = bt_aplay(bt, rate, &bt_fd);
//         if (bt_pid < 0) {
//             bt_fd = -1;
//             snprintf(err, sizeof err, "Ошибка вывода Bluetooth");
//             err_output = 1;
//             return -1;
//         }
//         snprintf(bt_out, sizeof bt_out, "%s", bt);
//         pcm_rate = rate;
//         return 0;
//     }

//     if (pcm && pcm_rate == rate && !bt_out[0]) {
//         if (cur_port != target_port) {
//             hw_set_output(target_port);
//             cur_port = target_port;
//         }
//         return 0;
//     }

//     pcm_release();
//     bt_out[0] = 0;
//     if (cur_port != target_port) {
//         hw_set_output(target_port);
//         cur_port = target_port;
//         usleep(30000);
//     }

//     struct pcm_config cfg = {
//         .channels = 2, .rate = rate, .period_size = PERIOD_FRAMES,
//         .period_count = PERIOD_COUNT, .format = PCM_FORMAT_S24_LE
//     };
//     pcm = pcm_open(0, 0, PCM_OUT, &cfg);
//     if (!pcm || !pcm_is_ready(pcm)) {
//         snprintf(err, sizeof err, "Audio output error: %s", pcm ? pcm_get_error(pcm) : "open");
//         fprintf(stderr, "%s\n", err);
//         err_output = 1;
//         pcm_release();
//         return -1;
//     }
//     pcm_rate = rate;
//     return 0;
// }
static int pcm_ensure(unsigned rate, const char *bt, int target_port, unsigned period_frames) {
    if (bt[0]) {
        if ((pcm || bt_fd >= 0) && pcm_rate == rate && !strcmp(bt, bt_out)) return 0;
        pcm_release();
        if (cur_port) { hw_set_output(HW_OUT_OFF); cur_port = 0; }
        bt_pid = bt_aplay(bt, rate, &bt_fd);
        if (bt_pid < 0) {
            bt_fd = -1;
            snprintf(err, sizeof err, "Ошибка вывода Bluetooth");
            err_output = 1;
            return -1;
        }
        snprintf(bt_out, sizeof bt_out, "%s", bt);
        pcm_rate = rate;
        return 0;
    }
    if (pcm && pcm_rate == rate && !bt_out[0]) {
        if (cur_port != target_port) { hw_set_output(target_port); cur_port = target_port; }
        return 0;
    }
    pcm_release();
    bt_out[0] = 0;
    if (cur_port != target_port) {
        hw_set_output(target_port);
        cur_port = target_port;
        usleep(30000);
    }
    struct pcm_config cfg = {
        .channels = 2,
        .rate = rate,
        .period_size = period_frames,
        .period_count = PERIOD_COUNT,
        .format = PCM_FORMAT_S24_LE
    };
    pcm = pcm_open(0, 0, PCM_OUT, &cfg);
    if (!pcm || !pcm_is_ready(pcm)) {
        snprintf(err, sizeof err, "Audio output error: %s", pcm ? pcm_get_error(pcm) : "open");
        fprintf(stderr, "%s\n", err);
        err_output = 1;
        pcm_release();
        return -1;
    }
    pcm_rate = rate;
    return 0;
}
static int out_write(int32_t *buf, int n) {
    eq_process(buf, n, pcm_rate);
    if (pcm) {
        if (pcm_writei(pcm, buf, n) >= 0) return 0;
        fprintf(stderr, "pcm_writei: %s\n", pcm_get_error(pcm)); pcm_release(); return 0;   // reopened on the next period
    }
    static int16_t s16[PERIOD_FRAMES * 2];
    int g = bt_gain;
    for (int i = 0; i < n * 2; i++) {
        int64_t v = ((int64_t)buf[i] * g) >> 24;            // 24-bit sample -> 16-bit, with volume
        s16[i] = v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v;
    }
    const char *p = (const char *)s16; int left = n * 4;
    while (left > 0) {
        int k = write(bt_fd, p, left);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) { pcm_release(); return -1; }            // aplay quit: the device is gone or out of reach
        p += k; left -= k;
    }
    return 0;
}

// static unsigned parse_uac_rate(const uint32_t *info, int words, unsigned cur) {
//     static const unsigned valid[] = { 44100, 48000, 88200, 96000, 176400, 192000, 352800, 384000 };
//     for (int i = 0; i < words; i++) {
//         for (int j = 0; j < 8; j++) {
//             if (info[i] == valid[j]) return valid[j];
//         }
//     }
//     return cur ? cur : 48000;
// }

// static void run_usb_dac(void) {
//     int ufd = -1;
//     for (int i = 0; i < 30 && ufd < 0; i++) {
//         ufd = open("/dev/uac_sa", O_RDWR);
//         if (ufd < 0) usleep(100000);
//     }
//     if (ufd < 0) return;

//     uint64_t prep[32] = { 0 };
//     ioctl(ufd, 2, prep); // FIGETBSZ (prepare)

//     static int32_t raw[960 * 2]; // static: выровнено по 4 байтам и не нагружает стек потока
//     uint64_t info[32] = { 0 };
//     uint64_t start_arg[32] = { 0 };

//     unsigned rate = 48000;
//     int prepared = 0;

//     for (;;) {
//         pthread_mutex_lock(&lk);
//         int active = usb_dac_on && !quit;
//         pthread_mutex_unlock(&lk);
//         if (!active) break;

//         memset(info, 0, sizeof info);
//         if (ioctl(ufd, 0, info) == 0) {
//             unsigned r = parse_uac_rate((const uint32_t *)info, 64, rate);
//             if (r != rate || !prepared) {
//                 rate = r;
//                 usb_dac_rate = rate;
//                 ioctl(ufd, 1, start_arg); // FIBMAP (start stream)
//                 prepared = 1;
//             }
//         }

//         int target_port = hw_detect_wired_port();
//         if (pcm_ensure(rate, "", target_port) != 0) {
//             usleep(50000);
//             continue;
//         }

//         int rd = read(ufd, raw, sizeof raw);
//         if (rd > 0) {
//             int frames = rd / 8;
//             volatile int32_t *vp = raw;
//             for (int i = 0; i < frames * 2; i++)
//                 vp[i] = (int32_t)((uint32_t)vp[i] >> 8);
//             out_write(raw, frames);
//             last_active = mono_s();
//         } else {
//             prepared = 0;
//             usleep(10000);
//         }
//     }

//     close(ufd);
//     usb_dac_rate = 0;
//     pcm_release();
// }

typedef struct {
    uint32_t format;   // 1 = PCM
    uint32_t rate;     // 44100, 48000, 96000, 192000, 384000
    uint32_t bits;     // 16, 24, 32
    uint32_t pad[13];
} uac_info_t;

static void run_usb_dac(void) {
    int ufd = -1;
    for (int i = 0; i < 30 && ufd < 0; i++) {
        ufd = open("/dev/uac_sa", O_RDWR | O_NONBLOCK);
        if (ufd < 0) usleep(100000);
    }
    if (ufd < 0) return;

    uint64_t arg[32] = { 0 };
    ioctl(ufd, 2, arg); // FIGETBSZ (prepare)

    static int32_t raw[4096 * 2]; // достаточно для 192/384 кГц без дропов
    uac_info_t info;
    unsigned rate = 0;
    int target_port = hw_detect_wired_port();
    long last_port_check = mono_s();

    for (;;) {
        pthread_mutex_lock(&lk);
        int active = usb_dac_on && !quit;
        pthread_mutex_unlock(&lk);
        if (!active) break;

        memset(arg, 0, sizeof(arg));
        ioctl(ufd, 0, arg);

        memset(&info, 0, sizeof(info));
        if (ioctl(ufd, 1, &info) == 0 && info.rate >= 44100 && info.rate <= 384000) {
            if (info.rate != rate) {
                fprintf(stderr, "uac_sa: format=%u rate=%u bits=%u\n",
                        info.format, info.rate, info.bits);
                rate = info.rate;
                usb_dac_rate = rate;
                pcm_release();
            }
        }

        if (!rate) {
            usleep(5000);
            continue;
        }

        long now = mono_s();
        if (now - last_port_check >= 1) {
            target_port = hw_detect_wired_port();
            last_port_check = now;
        }

        // Период всегда ~10 мс независимо от частоты (441 для 44.1к, 1920 для 192к, 3840 для 384к)
        unsigned period = rate / 100;
        if (period < 480) period = 480;
        if (period > 4096) period = 4096;

        if (pcm_ensure(rate, "", target_port, period) != 0) {
            usleep(20000);
            continue;
        }

        int rd = read(ufd, raw, sizeof raw);
        if (rd > 0) {
            int frames = rd / 8;
            if (frames > 0) {
                int32_t *vp = raw;
                for (int i = 0; i < frames * 2; i++) {
                    vp[i] = (int32_t)((uint32_t)vp[i] >> 8);
                }
                out_write(raw, frames);
                last_active = now;
            }
        } else {
            usleep(1000);
        }
    }

    close(ufd);
    usb_dac_rate = 0;
    pcm_release();
}

// ---------- worker ----------
static void *worker(void *arg) {
    (void)arg;
    static int32_t buf[PERIOD_FRAMES * 2];
    pthread_mutex_lock(&lk);
    while (!quit) {
        if (usb_dac_on) {
            playing = 0;
            pthread_mutex_unlock(&lk);
            pcm_release();
            run_usb_dac();
            pthread_mutex_lock(&lk);
            last_active = mono_s();
            continue;
        }
        if (load_pending) {
            load_pending = 0;
            char *path = qi >= 0 && qi < qn ? strdup(q[qi]) : NULL;
            double pos = load_pos; int ap = autoplay_after_load;
            if (dec_open) { dec_close(&dec); dec_open = 0; }
            pthread_mutex_unlock(&lk);
            dec_t nd; int rc = path ? dec_open_file(&nd, path) : -1;
            if (!rc && pos > 0) dec_seek(&nd, (uint64_t)(pos * nd.rate));
            eq_reset();
            pthread_mutex_lock(&lk);
            if (!path) { playing = 0; err[0] = 0; }          // queue cleared: all files closed
            else if (rc) {
                snprintf(err, sizeof err, "Cannot play %s", path ? (strrchr(path, '/') ? strrchr(path, '/') + 1 : path) : "(none)");
                if (ap && qi + 1 < qn) { qi++; load_pos = 0; load_pending = 1; autoplay_after_load = 1; }
                else playing = 0;
            } else if (load_pending) { dec_close(&nd); }   // superseded while opening
            else { dec = nd; dec_open = 1; playing = ap; err[0] = 0; err_output = 0; }
            free(path);
            continue;
        }
        if (want_seek >= 0 && dec_open) { dec_seek(&dec, (uint64_t)(want_seek * dec.rate)); want_seek = -1; }
        if (!playing || !dec_open) {
            if (pcm || bt_fd >= 0) { pthread_mutex_unlock(&lk); pcm_release(); pthread_mutex_lock(&lk); last_active = mono_s(); }
            if (!load_pending && want_seek < 0 && !quit && !usb_dac_on && !(playing && dec_open))
                pthread_cond_wait(&cv, &lk);
            continue;
        }
        unsigned rate = dec.rate; char bt[18]; snprintf(bt, sizeof bt, "%s", bt_want);
        int target_port = cur_port ? cur_port : HW_OUT_3_5MM;
        long now = mono_s();
        if (!bt[0] && (now - last_jack_check >= 1 || !cur_port)) {
            target_port = hw_detect_wired_port();
            last_jack_check = now;
        }
        pthread_mutex_unlock(&lk);
        int n = 0, ok = pcm_ensure(rate, bt, target_port, PERIOD_FRAMES) == 0;
        if (ok) {
            n = dec_read(&dec, buf, PERIOD_FRAMES);
            if (n > 0 && out_write(buf, n)) ok = 0;
        }
        pthread_mutex_lock(&lk);
        last_active = mono_s();
        if (!ok) {
            if (!err_output) { snprintf(err, sizeof err, "Устройство Bluetooth недоступно"); err_output = 1; }
            playing = 0; continue;
        }
        if (err_output) { err[0] = 0; err_output = 0; }
        if (n <= 0 && !load_pending && want_seek < 0) {          // end of track
            if (qi + 1 < qn) { qi++; load_pos = 0; load_pending = 1; autoplay_after_load = 1; }
            else { playing = 0; load_pos = 0; load_pending = 1; autoplay_after_load = 0; }  // end of queue: rewind, stop
        }
    }
    pthread_mutex_unlock(&lk);
    pcm_release();
    return NULL;
}

int audio_init(void) { last_active = mono_s(); return pthread_create(&th, NULL, worker, NULL); }

void audio_shutdown(void) {
    pthread_mutex_lock(&lk); quit = 1; usb_dac_on = 0; pthread_cond_signal(&cv); pthread_mutex_unlock(&lk);
    pthread_join(th, NULL);
    if (dec_open) dec_close(&dec);
    hw_set_output(HW_OUT_OFF);
    cur_port = 0;
}

void audio_set_usb_dac(int on) {
    pthread_mutex_lock(&lk);
    usb_dac_on = !!on;
    if (usb_dac_on) playing = 0;
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&lk);
}

unsigned audio_usb_dac_rate(void) {
    return usb_dac_rate;
}

static void apply_shuffle(int full_random) {
    if (!q || qn <= 1) return;
    if (!shuffle_on) {
        char *cur = (qi >= 0 && qi < qn) ? q[qi] : NULL;
        for (int i = 0; i < qn; i++) {
            q[i] = q_orig[i];
            if (cur && q[i] == cur) qi = i;
        }
        return;
    }

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    srand((unsigned)(ts.tv_nsec ^ ts.tv_sec));

    if (full_random) {
        for (int i = qn - 1; i > 0; i--) {
            int j = rand() % (i + 1);
            char *tmp = q[i];
            q[i] = q[j];
            q[j] = tmp;
        }
        qi = 0;
        return;
    }

    if (qi > 0 && qi < qn) {
        char *tmp = q[0];
        q[0] = q[qi];
        q[qi] = tmp;
        qi = 0;
    }
    for (int i = qn - 1; i > 1; i--) {
        int j = 1 + rand() % i;
        char *tmp = q[i];
        q[i] = q[j];
        q[j] = tmp;
    }
}

void audio_set_queue(char **paths, int count, int index, double pos, int autoplay) {
    pthread_mutex_lock(&lk);
    for (int i = 0; i < qn; i++) free(q_orig ? q_orig[i] : q[i]);
    free(q);
    free(q_orig);
    q = paths;
    q_orig = count > 0 ? malloc(count * sizeof(char *)) : NULL;
    if (q_orig) memcpy(q_orig, paths, count * sizeof(char *));
    qn = count;
    int full_rnd = (index < 0);
    qi = (index < 0 || index >= count) ? 0 : index;
    if (shuffle_on && count > 1) apply_shuffle(full_rnd);
    load_pos = pos;
    load_pending = 1;
    autoplay_after_load = autoplay && count > 0;
    want_seek = -1;
    if (!count) playing = 0;
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&lk);
}

void audio_set_shuffle(int on) {
    pthread_mutex_lock(&lk);
    on = !!on;
    if (on != shuffle_on) {
        shuffle_on = on;
        apply_shuffle(0);
    }
    pthread_mutex_unlock(&lk);
}

int audio_get_shuffle(void) {
    pthread_mutex_lock(&lk);
    int s = shuffle_on;
    pthread_mutex_unlock(&lk);
    return s;
}

static void cmd_play(int p) {
    pthread_mutex_lock(&lk);
    if (qn && !usb_dac_on) { if (load_pending) autoplay_after_load = p; else playing = p && dec_open; }
    pthread_cond_signal(&cv); pthread_mutex_unlock(&lk);
}
void audio_play(void) { cmd_play(1); }
void audio_pause(void) { cmd_play(0); }
void audio_toggle(void) {
    pthread_mutex_lock(&lk); int p = load_pending ? autoplay_after_load : playing; pthread_mutex_unlock(&lk);
    cmd_play(!p);
}
static void jump(int to) {
    pthread_mutex_lock(&lk);
    if (to >= 0 && to < qn) { int p = load_pending ? autoplay_after_load : playing; qi = to; load_pos = 0; load_pending = 1; autoplay_after_load = p; want_seek = -1; }
    pthread_cond_signal(&cv); pthread_mutex_unlock(&lk);
}
void audio_next(void) { pthread_mutex_lock(&lk); int t = qi + 1; pthread_mutex_unlock(&lk); jump(t); }
void audio_prev(void) {
    pthread_mutex_lock(&lk);
    double pos = dec_open && dec.rate ? (double)dec.pos / dec.rate : 0; int t = qi - 1;
    if (pos > 3 || t < 0) { want_seek = 0; pthread_cond_signal(&cv); pthread_mutex_unlock(&lk); return; }
    pthread_mutex_unlock(&lk); jump(t);
}
void audio_seek(double sec) {
    pthread_mutex_lock(&lk); if (dec_open) want_seek = sec < 0 ? 0 : sec; pthread_cond_signal(&cv); pthread_mutex_unlock(&lk);
}

int audio_files_closed(void) {
    pthread_mutex_lock(&lk); int c = !dec_open && !load_pending && !pcm && bt_fd < 0; pthread_mutex_unlock(&lk); return c;
}

int audio_idle_seconds(void) {
    pthread_mutex_lock(&lk);
    int idle = (playing || usb_dac_on) ? 0 : (int)(mono_s() - last_active);
    int on = cur_port != 0;
    pthread_mutex_unlock(&lk);
    return on ? idle : -1;
}

void audio_status(audio_status_t *st) {
    memset(st, 0, sizeof *st);
    pthread_mutex_lock(&lk);
    st->has_queue = qn > 0; st->count = qn; st->index = qi;
    st->playing = load_pending ? autoplay_after_load : playing;
    if (qn && qi < qn) snprintf(st->path, sizeof st->path, "%s", q[qi]);
    if (dec_open && !load_pending) {
        st->pos = want_seek >= 0 ? want_seek : (double)dec.pos / dec.rate; st->dur = (double)dec.total / dec.rate;
        st->rate = dec.rate; st->bits = dec.bits; st->channels = dec.ch;
        snprintf(st->title, sizeof st->title, "%s", dec.title); snprintf(st->artist, sizeof st->artist, "%s", dec.artist);
        snprintf(st->album, sizeof st->album, "%s", dec.album);
        snprintf(st->format, sizeof st->format, "%s", dec.kind == DEC_FLAC ? "FLAC" : dec.kind == DEC_MP3 ? "MP3" : dec.kind == DEC_WAV ? "WAV" : dec.codec);
    } else st->pos = load_pos;
    snprintf(st->error, sizeof st->error, "%s", err);
    pthread_mutex_unlock(&lk);
}

void audio_set_bluetooth(const char *mac) {
    pthread_mutex_lock(&lk); snprintf(bt_want, sizeof bt_want, "%s", mac ? mac : ""); pthread_cond_signal(&cv); pthread_mutex_unlock(&lk);
}
void audio_set_soft_volume(int vol) {
    if (vol < 0) vol = 0; if (vol > 100) vol = 100;
    bt_gain = vol ? (int)(65536.0 * pow(10.0, -(100 - vol) * 0.8 / 20.0)) : 0;   // same curve as the DAC
}

void audio_amp_off(void) {
    pthread_mutex_lock(&lk);
    if (!playing && !usb_dac_on && !pcm && cur_port) {
        hw_set_output(HW_OUT_OFF);
        cur_port = 0;
    }
    pthread_mutex_unlock(&lk);
}
