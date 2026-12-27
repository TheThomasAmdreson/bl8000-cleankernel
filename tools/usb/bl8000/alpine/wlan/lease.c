// SPDX-License-Identifier: GPL-2.0-only
/* Dedicated udhcpc callback. No shell, default script, route change,
 * network action or diagnostic output is possible from the hook. */
#define _GNU_SOURCE
#include "wlan.h"
#include <arpa/inet.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <sys/prctl.h>

static bool host(uint32_t ip)
{
	return (ip >> 24) && (ip >> 24) != 127 && (ip >> 24) < 224 &&
	       (ip >> 16) != 0xa9fe && (ip & 0xfffffffcU) != 0xc0a84d00U;
}

bool wl_valid_offer(const struct wl_offer *o, bool internet)
{
	uint32_t mask, ip, gw, network, broadcast;
	unsigned int i;

	if (!o || !o->seconds || o->count > 3)
		return false;
	mask = ntohl(o->mask.s_addr);
	ip = ntohl(o->address.s_addr);
	gw = ntohl(o->router.s_addr);
	/* Ordinary infrastructure IPv4, at least one host and one peer. */
	if (mask < 0xff000000U || mask > 0xfffffffcU || (~mask & (~mask + 1U)))
		return false;
	network = ip & mask;
	broadcast = network | ~mask;
	if (!host(ip) || ip == network || ip == broadcast ||
	    (0xc0a84d00U & mask) == network || (0xa9fe0000U & mask) == network)
		return false;
	if (internet && !gw)
		return false;
	if (gw && (!host(gw) || gw == ip || (gw & mask) != network ||
		   gw == broadcast || gw == network))
		return false;
	for (i = 0; i < o->count; i++) {
		uint32_t dns = ntohl(o->dns[i].s_addr);

		if (!host(dns) || dns == ip || dns == network || dns == broadcast)
			return false;
	}
	return true;
}

static int list(const char *text, struct in_addr *out, unsigned int max,
		unsigned int *count)
{
	unsigned int n = 0, items = 0;

	*count = 0;
	if (!text)
		return 0;
	if (strnlen(text, 1024) == 1024)
		return -E2BIG;
	while (*text) {
		char token[INET_ADDRSTRLEN];
		struct in_addr addr;
		size_t len;

		text += strspn(text, " ");
		if (!*text)
			break;
		len = strcspn(text, " ");
		if (!len || len >= sizeof(token) || ++items > 64)
			return -EINVAL;
		memcpy(token, text, len);
		token[len] = 0;
		if (inet_pton(AF_INET, token, &addr) != 1)
			return -EINVAL;
		if (n < max)
			out[n++] = addr;
		text += len;
	}
	*count = n;
	return 0;
}

static bool offer(struct wl_offer *o)
{
	const char *ip = getenv("ip"), *mask = getenv("subnet");
	const char *lease = getenv("lease");
	unsigned int routers;
	unsigned long duration;
	char *end;

	if (!ip || !mask || inet_pton(AF_INET, ip, &o->address) != 1 ||
	    inet_pton(AF_INET, mask, &o->mask) != 1 ||
	    list(getenv("router"), &o->router, 1, &routers) ||
	    list(getenv("dns"), o->dns, 3, &o->count) ||
	    !lease || !*lease || strspn(lease, "0123456789") != strlen(lease))
		return false;
	errno = 0;
	duration = strtoul(lease, &end, 10);
	if (errno || *end || !duration || duration > UINT32_MAX)
		return false;
	o->seconds = (uint32_t)duration;
	return wl_valid_offer(o, false);
}

int wlan_lease(int argc, char **argv)
{
	struct wl_request request = { .magic = WL_MAGIC, .parent = getppid() };
	struct wl_report reply;
	const char *name = getenv("interface");
	int ret;

	if (getuid() || geteuid() || argc != 2 || strcmp(argv[0], WL_HOOK) ||
	    request.parent < 2 || !name || !*name || strlen(name) >= sizeof(request.name))
		return 2;
	if (prctl(PR_SET_PDEATHSIG, SIGKILL) || request.parent != getppid())
		return 1;
	memcpy(request.name, name, strlen(name) + 1);
	if (!strcmp(argv[1], "deconfig"))
		request.op = WL_DECONFIG;
	else if (!strcmp(argv[1], "nak"))
		request.op = WL_NAK;
	else if (!strcmp(argv[1], "leasefail"))
		request.op = WL_NOLEASE;
	else if (!strcmp(argv[1], "bound") || !strcmp(argv[1], "renew")) {
		request.op = !strcmp(argv[1], "bound") ? WL_BOUND : WL_RENEW;
		if (!offer(&request.offer))
			request.op = WL_INVALID;
	} else {
		return 2;
	}
	ret = wl_call(&request, &reply, 6500);
	wl_wipe(&request, sizeof(request));
	return ret || reply.error || reply.cleanup ? 1 : 0;
}
