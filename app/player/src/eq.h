#pragma once
#include <stdint.h>

#define EQ_BANDS 10
#define MSEB_N 8

// Total gain of each band in dB (-12..+12). Takes effect on the next output period.
void eq_set_gains(const float *g);
// 1 = no processing (DSD is not equalized)
void eq_set_bypass(int on);
// The gains the MSEB controls add to the bands: p[i] is in steps (-6..+6), out[b] in dB.
void eq_mseb_contrib(const float *p, float *out);
// Clears the filter memory (call when a new track starts, so no click carries over).
void eq_reset(void);
// Processes interleaved stereo samples (24-bit values in 32-bit words) in place.
void eq_process(int32_t *buf, int frames, unsigned rate);