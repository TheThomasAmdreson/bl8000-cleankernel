// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "phone.h"
#include "pixels.h"

#define BL "/sys/class/backlight/bl8000/"
#define DIAG "/sys/kernel/bl8000_display/"
#define FB "/dev/fb0"

static int attr_read(const char *path, char *out, size_t cap)
{
	ssize_t n;
	int fd;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	n = read(fd, out, cap - 1);
	if (n < 0)
		n = -errno;
	close(fd);
	if (n <= 0)
		return n ? (int)n : -ENODATA;
	out[n] = 0;
	out[strcspn(out, "\r\n")] = 0;
	return 0;
}

static int attr_write(const char *path, const char *value)
{
	int fd, result;
	ssize_t n;
	size_t len = strlen(value);

	fd = open(path, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	n = write(fd, value, len);
	result = n < 0 ? -errno : (size_t)n == len ? 0 : -EIO;
	close(fd);
	return result;
}

static int get_level(void)
{
	char text[32];
	int ret = attr_read(BL "actual_brightness", text, sizeof(text));

	return ret ? ret : parse_level(text);
}

static int get_power(void)
{
	char text[16];
	int ret = attr_read(BL "bl_power", text, sizeof(text));

	if (ret)
		return ret;
	if (!strcmp(text, "0"))
		return FB_BLANK_UNBLANK;
	if (!strcmp(text, "4"))
		return FB_BLANK_POWERDOWN;
	return -EIO;
}

static int set_level(int level)
{
	char text[16];
	int ret;

	if (level < 0 || level > 255)
		return -EINVAL;
	ret = get_power();
	if (ret != FB_BLANK_UNBLANK)
		return ret < 0 ? ret : -EHOSTDOWN;
	snprintf(text, sizeof(text), "%u", (unsigned int)level);
	ret = attr_write(BL "brightness", text);
	if (ret)
		return ret;
	ret = get_level();
	return ret < 0 ? ret : ret == level ? 0 : -EIO;
}

static void field(const char *label, const char *path)
{
	char value[256];
	int ret = attr_read(path, value, sizeof(value));

	printf("%-14s %s\n", label, ret ? strerror(-ret) : value);
}

void display_info(void)
{
	field("display", DIAG "status");
	field("panel", DIAG "panel");
	field("consoles", "/sys/class/tty/console/active");
	field("VT", "/sys/class/tty/tty0/active");
	field("DRM", "/sys/class/drm/card0-DSI-1/status");
	field("fb0", "/sys/class/graphics/fb0/name");
	field("brightness", BL "brightness");
	field("actual", BL "actual_brightness");
	field("max", BL "max_brightness");
	field("bl_power", BL "bl_power");
}

/* Preserve the kernel brightness request across power transitions. A
 * deliberately zero setting has no visible level to restore on wake.
 */
static int screen(const char *action)
{
	char text[16];
	int actual = get_level();
	int power = get_power();
	bool on;
	int target, ret;

	if (actual < 0 || power < 0)
		return actual < 0 ? actual : power;
	if (!strcmp(action, "toggle"))
		on = power == FB_BLANK_POWERDOWN || !actual;
	else if (!strcmp(action, "off"))
		on = false;
	else if (!strcmp(action, "on"))
		on = true;
	else
		return -EINVAL;
	ret = attr_read(BL "brightness", text, sizeof(text));
	if (ret)
		return ret;
	target = parse_level(text);
	if (target < 0)
		return target;
	/* 4.19 rolls bl_power back on error, without restoring PWM.
	 * Rewriting the brightness triggers update_status even if the
	 * requested power state already matches.
	 */
	if ((on && !target) ||
	    (on && power == FB_BLANK_UNBLANK && actual != target) ||
	    (!on && power == FB_BLANK_POWERDOWN && actual)) {
		if (on && !target)
			target = 96;
		snprintf(text, sizeof(text), "%u", (unsigned int)target);
		ret = attr_write(BL "brightness", text);
		if (ret)
			return ret;
	}
	ret = attr_write(BL "bl_power", on ? "0" : "4");
	if (ret)
		return ret;
	power = get_power();
	actual = get_level();
	if (actual < 0 || power < 0)
		return actual < 0 ? actual : power;
	if (power != (on ? FB_BLANK_UNBLANK : FB_BLANK_POWERDOWN) ||
	    actual != (on ? target : 0))
		return -EIO;
	printf("BL8000 screen request %s, PWM %d/255\n", on ? "on" : "off", actual);
	field("panel", DIAG "panel");
	return 0;
}

/* Write only a validated BL8000 shadow. Never map a physical address. */
static int draw_pattern(const char *name)
{
	struct fb_fix_screeninfo f;
	struct fb_var_screeninfo v;
	uint32_t *frame;
	size_t pos, size;
	int fd, ret;
	unsigned int y;

	fd = open(FB, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return -errno;
	if (ioctl(fd, FBIOGET_FSCREENINFO, &f) ||
	    ioctl(fd, FBIOGET_VSCREENINFO, &v)) {
		ret = -errno;
		goto out;
	}
	if (memcmp(f.id, "bl8000-lk", sizeof("bl8000-lk")) ||
	    f.type != FB_TYPE_PACKED_PIXELS || f.visual != FB_VISUAL_TRUECOLOR ||
	    f.line_length != BL_STRIDE || f.smem_len != BL_STRIDE * BL_H ||
	    v.xres != BL_W || v.yres != BL_H || v.bits_per_pixel != 32 ||
	    v.xoffset || v.yoffset || v.red.offset != 16 || v.green.offset != 8 ||
	    v.blue.offset || v.red.length != 8 || v.green.length != 8 ||
	    v.blue.length != 8 || v.transp.length != 8 || v.transp.offset != 24) {
		ret = -ENOTSUP;
		goto out;
	}
	size = f.smem_len;
	frame = malloc(size);
	if (!frame) {
		ret = -ENOMEM;
		goto out;
	}
	ret = 0;
	for (y = 0; y < BL_H; y++) {
		ret = pattern_row(frame + y * (BL_STRIDE / 4), y, name);
		if (ret)
			goto free;
	}
	for (pos = 0; pos < size;) {
		ssize_t n = write(fd, (const char *)frame + pos, size - pos);

		if (n == -1 && errno == EINTR)
			continue;
		if (n <= 0) {
			ret = n ? -errno : -EIO;
			goto free;
		}
		pos += (size_t)n;
	}
	printf("fb0: submitted %s, %ux%u, stride %u\n", name, BL_W, BL_H, BL_STRIDE);
free:
	free(frame);
out:
	close(fd);
	return ret;
}

int display_cmd(int argc, char **argv)
{
	int lock, ret;

	if ((!strcmp(argv[1], "display") || !strcmp(argv[1], "screen")) && argc == 2) {
		display_info();
		return 0;
	}
	if (!strcmp(argv[1], "brightness") && argc == 2) {
		ret = get_level();
		if (ret >= 0) {
			printf("%d\n", ret);
			return 0;
		}
		goto error;
	}
	if (geteuid() || argc > 3) {
		fputs("Use phone help on the local ACM console.\n", stderr);
		return 2;
	}
	if (!strcmp(argv[1], "kms")) {
		if (argc == 3 && strcmp(argv[2], "bars"))
			return 2;
		ret = kms_cmd(argc == 3);
		if (ret)
			goto error;
		return 0;
	}
	lock = open(RUN "display.lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (lock < 0 || flock(lock, LOCK_EX)) {
		perror("display lock");
		if (lock >= 0)
			close(lock);
		return 1;
	}
	if (!strcmp(argv[1], "screen") && argc == 3) {
		ret = screen(argv[2]);
	} else if (!strcmp(argv[1], "pattern")) {
		ret = draw_pattern(argc == 3 ? argv[2] : "bars");
	} else if (!strcmp(argv[1], "brightness") && argc == 3) {
		int level = parse_level(argv[2]);

		ret = level < 0 ? level : set_level(level);
		if (!ret)
			printf("brightness %d/255\n", level);
	} else {
		ret = -EINVAL;
	}
	close(lock);
	if (!ret)
		return 0;
error:
	fprintf(stderr, "%s: %s (%d). See phone display.\n",
		argv[1], strerror(-ret), ret);
	return 1;
}
