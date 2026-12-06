#include "eq.h"
#include <math.h>

#define BANDS EQ_BANDS
// Centre frequencies (Hz) of the ten octave bands and their Q (one octave wide).
static const double band_hz[BANDS] = { 31, 62, 125, 250, 500, 1000, 2000, 4000, 8000, 16000 };
static const double band_q = 1.41;

// Our own mapping of the eight MSEB-style controls onto the bands (dB per step). HiBy's exact
// curves are not published; these shapes follow the names of the controls.
static const float mseb_map[MSEB_N][BANDS] = {
    { 0.5f, 0.5f, 0.4f, 0.2f, 0.0f, 0.0f, -0.2f, -0.3f, -0.4f, -0.5f },  // overall temperature (warm <-> bright)
    { 1.0f, 1.0f, 0.6f, 0.2f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f },     // bass extension (sub bass)
    { 0.2f, 0.5f, 1.0f, 0.6f, 0.2f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f },     // bass texture (mid bass)
    { 0.0f, 0.0f, 0.2f, 0.6f, 1.0f, 0.5f, 0.0f, 0.0f, 0.0f, 0.0f },     // note thickness (lower mids)
    { 0.0f, 0.0f, 0.0f, 0.2f, 0.5f, 1.0f, 1.0f, 0.5f, 0.0f, 0.0f },     // voice (presence)
    { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.2f, 0.6f, 1.0f, 0.6f },     // sibilance LF/HF
    { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.2f, 0.5f, 0.8f, 0.6f, 0.3f },     // impulse response (attack)
    { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.2f, 0.6f, 1.0f },     // air
};

static volatile float gain_db[BANDS];        // total gain per band, set by the UI
static volatile int gains_ver, bypass_on;
static int cur_ver = -1; static unsigned cur_rate;
static int active;                            // any band is not 0 dB

typedef struct { double b0, b1, b2, a1, a2; } biquad_t;
static biquad_t bq[BANDS];
// Per channel and band: the last two inputs and outputs.
static float st_x[2][BANDS][2], st_y[2][BANDS][2];

void eq_set_gains(const float *g) {
    for (int b = 0; b < BANDS; b++) {
        float v = g[b];
        gain_db[b] = v > 12.0f ? 12.0f : v < -12.0f ? -12.0f : v;
    }
    gains_ver = gains_ver + 1;
}
void eq_set_bypass(int on) { bypass_on = on ? 1 : 0; gains_ver = gains_ver + 1; }

void eq_mseb_contrib(const float *p, float *out) {
    for (int b = 0; b < BANDS; b++) {
        float s = 0;
        for (int i = 0; i < MSEB_N; i++) s += p[i] * mseb_map[i][b];
        out[b] = s;
    }
}

void eq_reset(void) {
    for (int c = 0; c < 2; c++)
        for (int b = 0; b < BANDS; b++)
            st_x[c][b][0] = st_x[c][b][1] = st_y[c][b][0] = st_y[c][b][1] = 0;
}

// RBJ peaking filter for one band at the given sample rate.
static void design(int band, double db, unsigned rate) {
    double A = pow(10.0, db / 40.0);
    double w0 = 2.0 * M_PI * band_hz[band] / (double)rate;
    double alpha = sin(w0) / (2.0 * band_q);
    double a0 = 1.0 + alpha / A;
    biquad_t *f = &bq[band];
    f->b0 = (1.0 + alpha * A) / a0;
    f->b1 = (-2.0 * cos(w0)) / a0;
    f->b2 = (1.0 - alpha * A) / a0;
    f->a1 = (-2.0 * cos(w0)) / a0;
    f->a2 = (1.0 - alpha / A) / a0;
}

static void recompute(unsigned rate) {
    int any = 0;
    for (int b = 0; b < BANDS; b++) {
        double g = gain_db[b];
        if (g != 0.0) any = 1;
        design(b, g, rate);
    }
    eq_reset();
    active = any;
    cur_ver = gains_ver; cur_rate = rate;
}

void eq_process(int32_t *buf, int frames, unsigned rate) {
    if (bypass_on) return;                           // DSD: no work at all
    if (gains_ver != cur_ver || rate != cur_rate) {
        if (!rate) return;
        recompute(rate);
    }
    if (!active) return;                             // all bands at 0 dB
    const float scale = 1.0f / 8388608.0f;           // 2^23: 24-bit full scale
    for (int i = 0; i < frames; i++) {
        for (int c = 0; c < 2; c++) {
            float x = buf[i * 2 + c] * scale;
            for (int b = 0; b < BANDS; b++) {
                biquad_t *f = &bq[b];
                float *xs = st_x[c][b], *ys = st_y[c][b];
                float y = (float)(f->b0 * x + f->b1 * xs[0] + f->b2 * xs[1] - f->a1 * ys[0] - f->a2 * ys[1]);
                xs[1] = xs[0]; xs[0] = x;
                ys[1] = ys[0]; ys[0] = y;
                x = y;
            }
            float v = x * 8388607.0f;
            if (v > 8388607.0f) v = 8388607.0f;
            if (v < -8388608.0f) v = -8388608.0f;
            buf[i * 2 + c] = (int32_t)v;
        }
    }
}