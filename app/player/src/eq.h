// 5-band parametric equalizer (RBJ peaking biquads), applied to the output samples.
#pragma once
#include <stdint.h>

#define EQ_PRESETS 5

// Preset numbers: 0 = off. Changing the preset takes effect on the next output period.
void eq_set_preset(int p);
int eq_preset(void);
const char *eq_name(int p);
// Clears the filter memory (call when a new track starts, so no click carries over).
void eq_reset(void);
// Processes interleaved stereo samples (24-bit values in 32-bit words) in place.
void eq_process(int32_t *buf, int frames, unsigned rate);