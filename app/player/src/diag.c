// Diagnostics for the USB DAC mode. While the DAC is active, every 10 s one line is appended to
// DIAG_LOG on the card: system CPU load, this process's CPU load, and the load average.
// ADB is off in DAC mode, so the log is read after the session (adb pull), when ADB is back.
#include "diag.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef DIAG_LOG
#define DIAG_LOG      "/mnt/sd_0/ap80dev/dac_log.txt"
#endif
#define DIAG_EVERY_MS 10000L
#define DIAG_HZ       100.0    // USER_HZ: clock ticks per second in /proc

static long prev_t;
static unsigned long long prev_total, prev_idle, prev_self;
static int have_prev;

// First line of /proc/stat: total and idle jiffies.
static int read_cpu(unsigned long long *total, unsigned long long *idle) {
    FILE *f = fopen("/proc/stat", "r");
    if (!f) return -1;
    char line[256];
    int ok = fgets(line, sizeof line, f) != NULL;
    fclose(f);
    if (!ok || strncmp(line, "cpu ", 4)) return -1;
    unsigned long long v[10] = { 0 };
    int n = sscanf(line + 4, "%llu %llu %llu %llu %llu %llu %llu %llu %llu %llu",
                   &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8], &v[9]);
    if (n < 4) return -1;
    unsigned long long t = 0;
    for (int i = 0; i < n; i++) t += v[i];
    *total = t;
    *idle = v[3] + (n > 4 ? v[4] : 0);       // idle + iowait
    return 0;
}

// utime + stime of this process, in clock ticks (fields 14 and 15 of /proc/self/stat).
static int read_self(unsigned long long *ticks) {
    FILE *f = fopen("/proc/self/stat", "r");
    if (!f) return -1;
    char buf[512];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    char *p = strrchr(buf, ')');              // the command name may contain spaces
    if (!p) return -1;
    // After ')' the first field is state (field 3): utime is the 12th token, stime the 13th.
    char *tok[16] = { 0 };
    int k = 0;
    for (char *s = strtok(p + 1, " "); s && k < 16; s = strtok(NULL, " ")) tok[k++] = s;
    if (k < 13) return -1;
    *ticks = strtoull(tok[11], NULL, 10) + strtoull(tok[12], NULL, 10);
    return 0;
}

static void read_loadavg(char *out, size_t n) {
    FILE *f = fopen("/proc/loadavg", "r");
    out[0] = 0;
    if (!f) return;
    if (!fgets(out, (int)n, f)) out[0] = 0;
    fclose(f);
    char *nl = strchr(out, '\n'); if (nl) *nl = 0;
}

// Called from the main loop with the monotonic time in ms and whether the DAC is active.
void diag_dac_tick(long t, int active) {
    if (!active) { have_prev = 0; return; }
    if (have_prev && t - prev_t < DIAG_EVERY_MS) return;

    unsigned long long total, idle, self;
    if (read_cpu(&total, &idle) || read_self(&self)) return;

    char la[64];
    read_loadavg(la, sizeof la);
    FILE *f = fopen(DIAG_LOG, "a");
    if (f) {
        if (have_prev && total > prev_total && t > prev_t) {
            double dt_s = (t - prev_t) / 1000.0;
            double busy = 100.0 * (double)((total - prev_total) - (idle - prev_idle)) / (double)(total - prev_total);
            double self_pct = 100.0 * (double)(self - prev_self) / (DIAG_HZ * dt_s);
            fprintf(f, "t=%lds system_cpu=%.1f%% player_cpu=%.1f%% load=[%s]\n",
                    t / 1000, busy, self_pct, la);
        } else {
            fprintf(f, "t=%lds dac_started load=[%s]\n", t / 1000, la);
        }
        fclose(f);
    }
    prev_t = t; prev_total = total; prev_idle = idle; prev_self = self; have_prev = 1;
}
