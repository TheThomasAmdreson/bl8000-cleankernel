/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BL8000_RESOLVER_H
#define BL8000_RESOLVER_H
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

struct resolver {
	char content[256];
	size_t length;
	unsigned int servers;
	dev_t device;
	ino_t inode;
	bool owned, existing;
};

int resolver_add(struct resolver *state, int family, const void *ip);
int resolver_install(struct resolver *state);
int resolver_verify(const struct resolver *state);
int resolver_clear(struct resolver *state);
#endif
