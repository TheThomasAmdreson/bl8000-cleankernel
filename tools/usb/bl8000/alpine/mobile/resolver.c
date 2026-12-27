// SPDX-License-Identifier: GPL-2.0-only
/* The supplied initramfs has no /etc/resolv.conf. Only create an absent
 * file in that volatile /etc, preserve any operator configuration and
 * only withdraw the inode and exact bytes installed by this session. */
#define _GNU_SOURCE
#include "resolver.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

#define RESOLV "/etc/resolv.conf"

int resolver_add(struct resolver *state, int family, const void *ip)
{
	char text[INET6_ADDRSTRLEN], line[80];
	int length;

	if (!state || !ip || state->owned || state->existing)
		return -EINVAL;
	if (family == AF_INET) {
		uint32_t value = ntohl(((const struct in_addr *)ip)->s_addr);

		if (!(value >> 24) || (value >> 24) == 127 || (value >> 24) >= 224 ||
		    (value & 0xfffffffcU) == 0xc0a84d00U)
			return -EADDRNOTAVAIL;
	} else if (family == AF_INET6) {
		const struct in6_addr *a = ip;

		if (IN6_IS_ADDR_UNSPECIFIED(a) || IN6_IS_ADDR_LOOPBACK(a) ||
		    IN6_IS_ADDR_MULTICAST(a) || IN6_IS_ADDR_LINKLOCAL(a) ||
		    IN6_IS_ADDR_V4MAPPED(a))
			return -EADDRNOTAVAIL;
	} else {
		return -EAFNOSUPPORT;
	}
	if (!inet_ntop(family, ip, text, sizeof(text)))
		return -errno;
	length = snprintf(line, sizeof(line), "nameserver %s\n", text);
	if (length <= 0 || (size_t)length >= sizeof(line))
		return -EOVERFLOW;
	if (state->servers >= 3 || strstr(state->content, line))
		return 0;
	if ((size_t)length >= sizeof(state->content) - state->length)
		return -ENOSPC;
	memcpy(state->content + state->length, line, (size_t)length + 1);
	state->length += (size_t)length;
	state->servers++;
	return 0;
}

int resolver_install(struct resolver *state)
{
	char tmp[] = "/etc/.bl8000-dns-XXXXXX";
	struct stat st;
	struct statfs fs;
	int fd, ret = 0;
	ssize_t n;

	if (!state || state->owned || state->existing)
		return -EINVAL;
	if (lstat("/etc", &st) || !S_ISDIR(st.st_mode) || st.st_uid || (st.st_mode & 0022))
		return -EPERM;
	if (statfs("/etc", &fs) ||
	    ((unsigned long)fs.f_type != 0x01021994UL &&
	     (unsigned long)fs.f_type != 0x858458f6UL))
		return -EXDEV;
	if (!lstat(RESOLV, &st)) {
		state->existing = true;
		return 0;
	}
	if (errno != ENOENT)
		return -errno;
	if (!state->servers)
		return 0;
	fd = mkostemp(tmp, O_CLOEXEC);
	if (fd < 0)
		return -errno;
	n = write(fd, state->content, state->length);
	if (n < 0)
		ret = -errno;
	else if ((size_t)n != state->length)
		ret = -EIO;
	else if (fchmod(fd, 0644) || fstat(fd, &st))
		ret = -errno;
	if (close(fd) && !ret)
		ret = -errno;
	if (!ret) {
		if (!link(tmp, RESOLV)) {
			state->owned = true;
			state->inode = st.st_ino;
			state->device = st.st_dev;
		} else if (errno == EEXIST) {
			state->existing = true;
		} else {
			ret = -errno;
		}
	}
	if (unlink(tmp) && !ret)
		ret = -errno;
	return ret;
}

int resolver_verify(const struct resolver *state)
{
	struct stat st;
	char buf[sizeof(state->content)];
	int fd, ret = 0;
	ssize_t n;

	if (!state)
		return -EINVAL;
	if (!state->owned)
		return 0;
	fd = open(RESOLV, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1 ||
	    st.st_uid || st.st_dev != state->device || st.st_ino != state->inode ||
	    st.st_size != (off_t)state->length)
		ret = -ESTALE;
	if (!ret) {
		n = read(fd, buf, sizeof(buf));
		if (n != (ssize_t)state->length || memcmp(buf, state->content, state->length))
			ret = -ESTALE;
	}
	close(fd);
	if (ret)
		return ret;
	if (lstat(RESOLV, &st) || st.st_dev != state->device ||
	    st.st_ino != state->inode || st.st_nlink != 1)
		return -ESTALE;
	return 0;
}

int resolver_clear(struct resolver *state)
{
	int ret = resolver_verify(state);

	if (ret && ret != -ENOENT)
		return ret;
	if (!ret && state->owned && unlink(RESOLV))
		return -errno;
	memset(state, 0, sizeof(*state));
	return 0;
}
