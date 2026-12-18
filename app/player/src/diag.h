#pragma once
// Call every main-loop tick: t = monotonic ms, active = the USB DAC is in use.
void diag_dac_tick(long t, int active);
