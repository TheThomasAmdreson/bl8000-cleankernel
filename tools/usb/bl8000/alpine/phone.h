/* SPDX-License-Identifier: GPL-2.0 */
#ifndef BL8000_PHONE_H
#define BL8000_PHONE_H
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "version.h"

#define RUN "/run/bl8000/"
#define GADGET "/sys/kernel/config/usb_gadget/bl8000/"
#define AUTH RUN "authorized_keys"
#define HOST_PUB RUN "host_ed25519.pub"
#define LONG_POWER 42

int64_t monotonic_us(void);
int keys(bool monitor);
int supervise(void);
int sleep_service(void);
int sleep_command(int argc, char **argv);
int modem_command(int argc, char **argv);
int wifi_command(int argc, char **argv);
int gpu_command(int argc, char **argv);
int gpu_info(void);
int gpu_frame(void);
int request_action(const char *action);
int status(void);
void display_info(void);
int display_boot_level(void);
int display_cmd(int argc, char **argv);
int panel_sleep_cmd(const char *op);
int refresh_cmd(const char *op);
int refresh_readback(const char *op, char *reply, size_t cap);
enum kms_action { KMS_INFO, KMS_BARS, KMS_FLIP, KMS_PATH, KMS_IRQ, KMS_PROBE, KMS_MALI };
int kms_cmd(enum kms_action action);
int regulators(void);
int authorize(void);
int hostkey(void);
int devices_cmd(const char *cmd);
int peripheral_cmd(int argc, char **argv);
int trial_cmd(int argc, char **argv);
int monitor_service(void);
int heat_cmd(void);
int history_cmd(int argc, char **argv);
#endif
