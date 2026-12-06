#include "usb.h"
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mount.h>
#include <sys/ioctl.h>
#include <linux/fs.h>

#define GADGET "/sys/class/android_usb/android0"
#define LUN_FILE GADGET "/f_mass_storage/lun/file"
#define SD_DISK "/dev/mmcblk0"
#define SD_PART "/dev/mmcblk0p1"
#define SD_MOUNT "/mnt/sd_0"
#define SD_FSTYPE "exfat"
#define SD_OPTS "fmask=0022,dmask=0022,iocharset=utf8,namecase=1,errors=remount-ro"

#define CHG_CURR_MAX "/sys/class/power_supply/usb/constant_charge_current_max"

static int exporting;
static char saved_curr[32];
static int chg_paused = -1;

static int write_str(const char *path, const char *s) {
    FILE *f = fopen(path, "w"); if (!f) return -1;
    int rc = fputs(s, f) < 0 ? -1 : 0; if (fclose(f)) rc = -1; return rc;
}
static int read_str(const char *path, char *buf, int n) {
    FILE *f = fopen(path, "r"); buf[0] = 0; if (!f) return -1;
    if (!fgets(buf, n, f)) buf[0] = 0; fclose(f); buf[strcspn(buf, "\r\n")] = 0; return 0;
}

int usb_host_connected(void) { char s[32]; read_str(GADGET "/state", s, sizeof s); return !strcmp(s, "CONFIGURED"); }
int usb_power(void) { char s[8]; read_str("/sys/class/power_supply/usb/online", s, sizeof s); return s[0] == '1'; }

static void clear_exfat_dirty(void) {
    int fd = open(SD_PART, O_RDWR | O_SYNC); if (fd < 0) return;
    unsigned char b[2], name[8];
    if (pread(fd, name, 8, 3) == 8 && !memcmp(name, "EXFAT   ", 8) && pread(fd, b, 2, 106) == 2 && (b[0] & 2)) {
        b[0] &= ~2;
        if (pwrite(fd, b, 2, 106) == 2) fsync(fd);
    }
    ioctl(fd, BLKFLSBUF, 0); close(fd);
    fd = open(SD_DISK, O_RDONLY);
    if (fd >= 0) { ioctl(fd, BLKFLSBUF, 0); close(fd); }
}

static void gadget(const char *functions) {
    write_str(GADGET "/enable", "0");
    write_str(GADGET "/functions", functions);
    write_str(GADGET "/enable", "1");
}

int usb_storage_enter(char *msg, int n) {
    sync();
    int tries = 0;
    while (umount2(SD_MOUNT, 0) && tries++ < 15) {
        if (errno == EINVAL) break;
        usleep(200000);
    }
    if (tries > 15) { snprintf(msg, n, "SD-карта занята (%s)", strerror(errno)); return -1; }
    clear_exfat_dirty();
    gadget("mass_storage,adb");
    if (write_str(LUN_FILE, SD_DISK) && write_str(LUN_FILE, SD_PART)) {
        snprintf(msg, n, "Не удалось открыть SD-карту");
        gadget("adb");
        mount(SD_PART, SD_MOUNT, SD_FSTYPE, MS_RELATIME, SD_OPTS);
        return -1;
    }
    exporting = 1;
    return 0;
}

int usb_storage_done(void) {
    if (!exporting) return 1;
    char f[256]; read_str(LUN_FILE, f, sizeof f);
    return !f[0] || !usb_power();
}

int usb_storage_exit(char *msg, int n) {
    write_str(LUN_FILE, "");
    gadget("adb");
    exporting = 0;
    int rc = -1;
    for (int i = 0; i < 10 && rc; i++) {
        rc = mount(SD_PART, SD_MOUNT, SD_FSTYPE, MS_RELATIME, SD_OPTS);
        if (rc && errno == EBUSY) { rc = 0; break; }
        if (rc) usleep(300000);
    }
    if (rc) { snprintf(msg, n, "Не удалось смонтировать SD-карту (%s)", strerror(errno)); return -1; }
    return 0;
}

void usb_dac_charge_tick(int battery_pct) {
    if (battery_pct < 0) return;
    if (battery_pct >= 80 && chg_paused != 1) {
        write_str(CHG_CURR_MAX, "0");
        chg_paused = 1;
    } else if (battery_pct <= 50 && chg_paused != 0) {
        write_str(CHG_CURR_MAX, saved_curr[0] ? saved_curr : "780");
        chg_paused = 0;
    }
}

int usb_dac_enter(char *msg, int n) {
    read_str(CHG_CURR_MAX, saved_curr, sizeof saved_curr);
    write_str(CHG_CURR_MAX, "0");
    write_str(GADGET "/enable", "0");
    write_str("/sys/class/android_usb/f_uac_sa/dsd_native_enable", "0");
    write_str("/sys/class/android_usb/f_uac_sa/string_assoc", "AP80 Pro X");
    write_str(GADGET "/bDeviceClass", "239");
    write_str(GADGET "/bDeviceSubClass", "2");
    write_str(GADGET "/bDeviceProtocol", "1");
    write_str(GADGET "/idVendor", "C502");
    write_str(GADGET "/idProduct", "0072");
    write_str(GADGET "/iManufacturer", "Hidizs");
    write_str(GADGET "/iProduct", "AP80 Pro X");
    write_str(GADGET "/functions", "uac_sa,hid");
    if (write_str(GADGET "/enable", "1")) {
        snprintf(msg, n, "Не удалось включить USB-ЦАП");
        usb_dac_exit();
        return -1;
    }
    return 0;
}

int usb_dac_exit(void) {
    if (saved_curr[0]) write_str(CHG_CURR_MAX, saved_curr);
    write_str(GADGET "/enable", "0");
    write_str(GADGET "/bDeviceClass", "0");
    write_str(GADGET "/bDeviceSubClass", "0");
    write_str(GADGET "/bDeviceProtocol", "0");
    write_str(GADGET "/idVendor", "18D1");
    write_str(GADGET "/idProduct", "0D02");
    write_str(GADGET "/functions", "adb");
    write_str(GADGET "/enable", "1");
    return 0;
}