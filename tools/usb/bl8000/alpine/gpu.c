// SPDX-License-Identifier: GPL-2.0-only
/* Fixed BL8000 power commands. A state read never opens a JM device. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "phone.h"

#define GPU_ROOT "/sys/kernel/bl8000_gpu/"

static int gpu_read(const char *path, const char *prefix)
{
	char line[4096];
	ssize_t n;
	int fd, ret;

	fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	n = read(fd, line, sizeof(line));
	ret = n < 0 ? -errno : 0;
	close(fd);
	if (ret)
		return ret;
	if (n <= 1 || (size_t)n >= sizeof(line) || line[n - 1] != '\n' ||
	    memchr(line, 0, (size_t)n) || memchr(line, '\n', (size_t)n - 1))
		return -EPROTO;
	line[n - 1] = 0;
	if (strncmp(line, prefix, strlen(prefix)))
		return -EPROTO;
	return puts(line) < 0 ? -EIO : 0;
}

static int gpu_write(const char *op)
{
	int fd = open(GPU_ROOT "command", O_WRONLY | O_CLOEXEC | O_NOFOLLOW);
	size_t len = strlen(op);
	ssize_t n;
	int ret;

	if (fd < 0)
		return -errno;
	/* Never repeat a partially accepted transition. */
	n = write(fd, op, len);
	ret = n < 0 ? -errno : (size_t)n == len ? 0 : -EIO;
	if (close(fd) && !ret)
		ret = -errno;
	return ret;
}

int gpu_command(int argc, char **argv)
{
	const char *op = argc == 3 ? argv[2] : "status";
	int ret, status = 0;

	if (getuid() || geteuid() || (argc != 2 && argc != 3))
		return 2;
	if (!strcmp(op, "info"))
		return gpu_info();
	if (!strcmp(op, "frame"))
		return gpu_frame();
	if (!strcmp(op, "limits")) {
		ret = gpu_read(GPU_ROOT "limits", "thermal_valid=");
	} else if (!strcmp(op, "budget")) {
		ret = gpu_read(GPU_ROOT "budget", "thermal=");
	} else {
		if (!strcmp(op, "status"))
			ret = 0;
		else if (!strcmp(op, "start") || !strcmp(op, "stop") ||
			 !strcmp(op, "min") || !strcmp(op, "auto"))
			ret = gpu_write(op);
		else
			return 2;
		status = gpu_read(GPU_ROOT "state", "state=");
	}
	if (ret || status)
		fprintf(stderr, "gpu: command=%d status=%d\n", ret, status);
	return ret || status ? 1 : 0;
}
