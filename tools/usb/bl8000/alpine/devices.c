// SPDX-License-Identifier: GPL-2.0-only
/* Inventory from fixed sysfs attributes. Never open a device or issue I/O. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "phone.h"

#define DEVICE_SYSFS "/sys"
#define DIR_FLAGS (O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW)
#define MAX_HOSTS 32
#define UFS_LUNS 8

static int child_dir(int fd, const char *name)
{
	return fd < 0 ? -1 : openat(fd, name, DIR_FLAGS);
}

/* Never follow an attribute symlink, accept a device node or truncate a line. */
static bool read_attr(int dir, const char *name, char *out, size_t cap)
{
	struct stat info;
	ssize_t n;
	int fd;

	if (dir < 0 || fstatat(dir, name, &info, AT_SYMLINK_NOFOLLOW) ||
	    !S_ISREG(info.st_mode))
		return false;
	fd = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0)
		return false;
	do {
		n = read(fd, out, cap);
	} while (n < 0 && errno == EINTR);
	close(fd);
	if (n < 2 || (size_t)n == cap || out[n - 1] != '\n')
		return false;
	out[n - 1] = '\0';
	return strcspn(out, "\r\n") == (size_t)n - 1;
}

static bool consume(const char **cursor, const char *prefix)
{
	size_t len = strlen(prefix);

	if (strncmp(*cursor, prefix, len))
		return false;
	*cursor += len;
	return true;
}

static bool pin_tuple(const char **cursor, bool mux_only)
{
	const char *p = *cursor;
	int i;

	for (i = 0; i < 4; i++) {
		if (i && *p++ != '/')
			return false;
		if (!*p || !strchr(i == 0 || mux_only ? "0123456789abcdef" :
				   "01", *p))
			return false;
		p++;
	}
	*cursor = p;
	return true;
}

static bool valid_sample(const char *p)
{
	return consume(&p, "dt=ok bus=spi1 cs=0 max_hz=10000000 sample=gpio") &&
	       consume(&p, " irq14=") && pin_tuple(&p, false) &&
	       consume(&p, " reset25=") && pin_tuple(&p, false) &&
	       consume(&p, " avdd110=") && pin_tuple(&p, false) &&
	       consume(&p, " spi_mux=") && pin_tuple(&p, true) && !*p;
}

static int touch_status(int root)
{
	static const char *const reasons[] = {
		"board", "spi1", "child", "pio", "lines", "pinctrl",
	};
	int kernel = child_dir(root, "kernel");
	int display = child_dir(kernel, "bl8000_display");
	char buf[256];
	const char *p = buf;
	bool ok = read_attr(display, "touch", buf, sizeof(buf));
	size_t i;

	if (display >= 0)
		close(display);
	if (kernel >= 0)
		close(kernel);
	if (!ok) {
		fputs("Touch status unavailable. Use the local root ACM session.\n", stderr);
		return 1;
	}
	if (valid_sample(buf)) {
		puts(buf);
		puts("Control fields: mux/dir/output/input. SPI1 mux: CLK/CS/MI/MO.");
		puts("Board description and GPIO sample only. Touch IC not queried.");
		return 0;
	}
	if (consume(&p, "dt=reject sample=none stage=")) {
		for (i = 0; i < sizeof(reasons) / sizeof(*reasons); i++)
			if (!strcmp(p, reasons[i])) {
				printf("Touch DT not confirmed at %s. No GPIO read.\n", reasons[i]);
				return 1;
			}
	} else if (!strcmp(buf, "dt=ok sample=none stage=regmap") ||
		   !strcmp(buf, "dt=ok sample=none stage=read")) {
		puts("Touch DT confirmed. GPIO sample unavailable.");
		return 1;
	}
	fputs("Unrecognised touch status. No sample reported.\n", stderr);
	return 1;
}

/* Linux 4.19 SCSI state strings from drivers/scsi/scsi_sysfs.c. */
static const char *state_of(int fd)
{
	static const char *const states[] = {
		"created", "running", "cancel", "deleted", "quiesce",
		"offline", "transport-offline", "blocked", "created-blocked",
		"recovery", "cancel/recovery", "deleted/recovery",
	};
	char buf[32];
	size_t i;

	if (read_attr(fd, "state", buf, sizeof(buf)))
		for (i = 0; i < sizeof(states) / sizeof(*states); i++)
			if (!strcmp(buf, states[i]))
				return states[i];
	return "unknown";
}

static int lun_type(int fd)
{
	char buf[8];
	int n;

	if (!read_attr(fd, "type", buf, sizeof(buf)) ||
	    strlen(buf) > 2 || strspn(buf, "0123456789") != strlen(buf))
		return -1;
	n = buf[0] - '0';
	if (buf[1])
		n = n * 10 + buf[1] - '0';
	return n < 32 ? n : -1;
}

static bool controller_bound(int fd)
{
	static const char suffix[] = "/bus/platform/drivers/ufshcd-mtk";
	char link[256];
	ssize_t n;

	/* The link is checked by name. Its target is never opened. */
	n = readlinkat(fd, "driver", link, sizeof(link));
	return n >= (ssize_t)sizeof(suffix) - 1 && (size_t)n < sizeof(link) &&
	       !memcmp(link + n - (sizeof(suffix) - 1), suffix, sizeof(suffix) - 1);
}

static bool ufs_host(int fd, const char *name, const char **state)
{
	int cls = child_dir(fd, "scsi_host");
	int host = child_dir(cls, name);
	char proc[32];
	bool valid = read_attr(host, "proc_name", proc, sizeof(proc)) &&
		     !strcmp(proc, "ufshcd");

	if (valid)
		*state = state_of(host);
	if (host >= 0)
		close(host);
	if (cls >= 0)
		close(cls);
	return valid;
}

/* This HCI has a single target on channel 0. Check only the general LUNs,
 * never query boot, device management or RPMB well-known LUNs.
 */
static unsigned int list_luns(int host, unsigned int id)
{
	char name[40];
	unsigned int lun, count = 0;
	int target;

	snprintf(name, sizeof(name), "target%u:0:0", id);
	target = child_dir(host, name);
	if (target < 0)
		return 0;
	for (lun = 0; lun < UFS_LUNS; lun++) {
		struct stat block;
		const char *published;
		int node, type;

		snprintf(name, sizeof(name), "%u:0:0:%u", id, lun);
		node = child_dir(target, name);
		if (node < 0)
			continue;
		type = lun_type(node);
		if (!fstatat(node, "block", &block, AT_SYMLINK_NOFOLLOW))
			published = S_ISDIR(block.st_mode) ? "present" : "unknown";
		else
			published = errno == ENOENT ? "absent" : "unknown";
		printf("  lun=%u type=%d state=%s block_dir=%s\n",
		       lun, type, state_of(node), published);
		count++;
		close(node);
	}
	close(target);
	return count;
}

static int storage_status(int root)
{
	int devices = child_dir(root, "devices");
	int platform = child_dir(devices, "platform");
	int hci = child_dir(platform, "11270000.ufshci");
	unsigned int id, hosts = 0, luns = 0;
	int result = 1;

	if (devices >= 0)
		close(devices);
	if (platform >= 0)
		close(platform);
	if (hci < 0) {
		fputs("UFS platform node unavailable in sysfs.\n", stderr);
		return 1;
	}
	if (!controller_bound(hci)) {
		puts("UFS controller found. ufshcd-mtk binding not confirmed.");
		goto out;
	}
	puts("UFS controller 11270000.ufshci bound to ufshcd-mtk.");
	for (id = 0; id < MAX_HOSTS; id++) {
		char name[24];
		const char *state = NULL;
		int host;

		snprintf(name, sizeof(name), "host%u", id);
		host = child_dir(hci, name);
		if (host < 0)
			continue;
		if (ufs_host(host, name, &state)) {
			printf("host=%u state=%s\n", id, state);
			luns += list_luns(host, id);
			hosts++;
		}
		close(host);
	}
	printf("hosts=%u general_luns=%u. Snapshot of host0..31, LUN 0..7 only.\n",
	       hosts, luns);
	puts("No storage access test. A missing block directory is expected with BLK_DEV_SD disabled.");
	result = hosts ? 0 : 1;
out:
	close(hci);
	return result;
}

int devices_cmd(const char *cmd)
{
	int fd, result;

	if (!cmd || (strcmp(cmd, "storage") && strcmp(cmd, "touch")))
		return 2;
	fd = open(DEVICE_SYSFS, DIR_FLAGS);
	if (fd < 0) {
		fputs("sysfs is unavailable.\n", stderr);
		return 1;
	}
	result = !strcmp(cmd, "touch") ? touch_status(fd) : storage_status(fd);
	close(fd);
	return result;
}
