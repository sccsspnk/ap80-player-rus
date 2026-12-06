#include "eq.h"
#include <math.h>

#define BANDS 5
// Centre frequencies (Hz) and Q of the bands.
static const double band_hz[BANDS] = { 60.0, 250.0, 1000.0, 4000.0, 12000.0 };
static const double band_q = 1.0;

// Gains per preset, in dB, for the bands above.
static const float preset_db[EQ_PRESETS][BANDS] = {
    { 0, 0, 0, 0, 0 },            // off (bypass)
    { 6, 4, 1, 0, 0 },            // bass
    { 4, 2, -1, 2, 4 },           // rock
    { -2, 0, 3, 4, 1 },           // vocal
    { 0, 0, 0, 3, 6 },            // treble
};
static const char *preset_names[EQ_PRESETS] = { "Выкл", "Басы", "Рок", "Вокал", "Высокие" };

// Requested by the UI (volatile: the audio thread picks it up on its next period).
static volatile int want_preset;
// What the filters are currently computed for.
static int cur_preset = -1;
static unsigned cur_rate;

typedef struct { double b0, b1, b2, a1, a2; } biquad_t;
static biquad_t bq[BANDS];
// Per channel and band: the last two inputs and outputs.
static float st_x[2][BANDS][2], st_y[2][BANDS][2];

void eq_set_preset(int p) { if (p >= 0 && p < EQ_PRESETS) want_preset = p; }
int eq_preset(void) { return want_preset; }
const char *eq_name(int p) { return p >= 0 && p < EQ_PRESETS ? preset_names[p] : preset_names[0]; }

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

static void recompute(unsigned rate, int preset) {
    for (int b = 0; b < BANDS; b++) design(b, preset_db[preset][b], rate);
    eq_reset();
    cur_preset = preset; cur_rate = rate;
}

void eq_process(int32_t *buf, int frames, unsigned rate) {
    int p = want_preset;
    if (p == 0) return;                              // bypass: no work at all
    if (p != cur_preset || rate != cur_rate) {
        if (!rate) return;
        recompute(rate, p);
    }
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