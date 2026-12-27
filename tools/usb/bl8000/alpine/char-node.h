/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_CHAR_NODE_H
#define BL8000_CHAR_NODE_H

#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>

/*
 * The initramfs mounts tmpfs on /dev. The kernel publishes the class
 * device synchronously, but mdev is invoked with UMH_NO_WAIT. Only wait
 * for a missing node after its particular class device was registered.
 * Do not open, consume, create or replace any node while waiting.
 */
static inline int bl_wait_char_node(const char *path, const char *sys,
				 unsigned int timeout_ms, struct stat *before)
{
	struct stat registered, by_number;
	struct timespec start, now;
	char devt[80];
	int64_t elapsed;
	int n;

	if (stat(sys, &registered))
		return -errno;
	if (!S_ISDIR(registered.st_mode))
		return -ENODEV;
	if (clock_gettime(CLOCK_BOOTTIME, &start))
		return -errno;
	while (lstat(path, before)) {
		if (errno != ENOENT)
			return -errno;
		if (clock_gettime(CLOCK_BOOTTIME, &now))
			return -errno;
		elapsed = (int64_t)(now.tv_sec - start.tv_sec) * 1000 +
			  (now.tv_nsec - start.tv_nsec) / 1000000;
		if (elapsed < 0 || elapsed >= timeout_ms)
			return -ETIMEDOUT;
		if (poll(NULL, 0, timeout_ms - elapsed < 10 ?
				  (int)(timeout_ms - elapsed) : 10) < 0)
			return -errno;
	}
	if (!S_ISCHR(before->st_mode))
		return -ENODEV;
	if (before->st_uid || (before->st_mode & 0077))
		return -EACCES;
	n = snprintf(devt, sizeof(devt), "/sys/dev/char/%u:%u",
		     (unsigned int)major(before->st_rdev),
		     (unsigned int)minor(before->st_rdev));
	if (n < 0 || (size_t)n >= sizeof(devt))
		return -EOVERFLOW;
	if (stat(devt, &by_number))
		return -errno;
	return by_number.st_dev == registered.st_dev &&
	       by_number.st_ino == registered.st_ino ? 0 : -ENODEV;
}

#endif
