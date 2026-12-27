// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "phone.h"
#include "wlan/wlan.h"

#define WIFI_ROOT "/sys/kernel/bl8000_wifi/"

/* No SSID, BSSID, MAC, credentials, raw firmware or private parameters. */
static int show_wifi(void)
{
	char state[1024];
	int ret, fd = open(WIFI_ROOT "state", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	ssize_t bytes;

	if (fd < 0)
		return -errno;
	bytes = read(fd, state, sizeof(state));
	ret = bytes < 0 ? -errno : 0;
	close(fd);
	if (ret)
		return ret;
	if (bytes < 1 || bytes == (ssize_t)sizeof(state) ||
	    state[bytes - 1] != '\n' || memchr(state, 0, (size_t)bytes))
		return -EPROTO;
	state[bytes - 1] = 0;
	if (strncmp(state, "state=", 6) || strchr(state, '\n'))
		return -EPROTO;
	puts(state);
	return 0;
}

int wifi_command(int argc, char **argv)
{
	const char *op = argc > 2 ? argv[2] : "status";
	int fd, ret = 0, status, guard = -1;

	if (getuid() || geteuid())
		return 2;
	if (!strcmp(op, "connect") || !strcmp(op, "disconnect") || !strcmp(op, "link"))
		return wlan_command(argc, argv);
	if (argc > 3)
		return 2;
	if (strcmp(op, "status")) {
		size_t n = strlen(op);
		ssize_t wrote;

		if (strcmp(op, "start-nvdata") && strcmp(op, "stop"))
			return 2;
		if (!strcmp(op, "stop")) {
			guard = wlan_stop_guard();
			if (guard < 0) {
				fprintf(stderr, "wifi: station cleanup failed (%d)\n", guard);
				return 1;
			}
		}
		fd = open(WIFI_ROOT "command", O_WRONLY | O_NOFOLLOW | O_CLOEXEC);
		if (fd < 0) {
			ret = -errno;
		} else {
			wrote = write(fd, op, n);
			if (wrote < 0)
				ret = -errno;
			else if ((size_t)wrote != n)
				ret = -EIO;
			if (close(fd) && !ret)
				ret = -errno;
		}
		if (guard >= 0)
			close(guard);
	}
	status = show_wifi();
	if (ret || status)
		fprintf(stderr, "wifi: command=%d status=%d\n", ret, status);
	return ret || status ? 1 : 0;
}
