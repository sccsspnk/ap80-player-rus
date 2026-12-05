#pragma once

int usb_host_connected(void);
int usb_power(void);

int usb_storage_enter(char *msg, int n);
int usb_storage_done(void);
int usb_storage_exit(char *msg, int n);

int usb_dac_enter(char *msg, int n);
int usb_dac_exit(void);