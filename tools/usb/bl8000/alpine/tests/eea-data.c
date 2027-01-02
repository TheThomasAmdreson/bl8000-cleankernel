// SPDX-License-Identifier: GPL-2.0-only
/* Real PDN parser and session manager, inert CMUX and netlink endpoints.
 * No devices, operator, packets, resolver files or host routes are used. */
#include <assert.h>
#include <stdarg.h>
#ifdef __APPLE__
#define EREMOTEIO 121
#endif
#include "data.c"

static struct bl_pdn_context live;
static unsigned int active_list, routes, clear_count, releases, installed;
static int64_t clock_ms;
static enum { DUAL, COLLISION, V4_ONLY, SAME_FAMILY, FOREIGN, REVOKED, NO_LINK } scenario;
static unsigned int acks;
static struct bl_link *owner;

void wipe(void *p, size_t n) { memset(p, 0, n); }
int64_t session_now(void) { return clock_ms; }
int session_pump(struct session *s, int ms) { (void)s; clock_ms += ms; return 0; }
bool valid_slot(unsigned int n) { return n == 1 || n == 2; }
bool same_card(struct session *s, const struct request *r)
{
	return r->slot == 1 && r->card_generation == s->slots[0].generation;
}
int require_sim(struct session *s, unsigned int slot) { (void)s; assert(slot == 1); return 0; }
int bl_mux_open(struct bl_mux *m, int dlci)
{
	(void)m;
	assert(dlci == 44 || dlci == 45);
	return 0;
}
int print_reply(struct response *out, const char *format, ...)
{
	size_t left = sizeof(out->text) - out->size;
	va_list args;
	int n;

	va_start(args, format);
	n = vsnprintf(out->text + out->size, left, format, args);
	va_end(args);
	assert(n >= 0 && (size_t)n < left);
	out->size += n;
	return 0;
}

int bl_link_verify(struct bl_link *l, struct bl_eif_link *v)
{
	assert(l == owner);
	*v = (struct bl_eif_link){ .verified = true, .up = l->up, .cleared = l->cleared,
		.net_if = l->net_if, .mtu = l->mtu };
	if (v->up)
		v->ip = live.ip;
	return 0;
}
int bl_link_apply(struct bl_link *l, const struct bl_pdn_context *c, struct bl_eif_link *v)
{
	assert(!owner || owner == l);
	assert(c->trans_id == 103 && c->net_if == 3 && c->aid == 4);
	assert(c->family == (scenario == V4_ONLY ? BL_PDN_V4 : BL_PDN_V4V6));
	owner = l;
	l->net_if = c->net_if;
	l->ifindex = 7;
	l->mtu = scenario == V4_ONLY ? c->mtu : c->mtu6;
	assert(l->mtu == (scenario == V4_ONLY ? 1460 : 1420));
	live = *c;
	if (scenario == NO_LINK)
		return -EIO;
	l->up = true;
	return bl_link_verify(l, v);
}
int bl_link_routes(struct bl_link *l, const struct bl_pdn_context *c)
{
	assert(l == owner && l->up && c->have_bearer && c->active);
	assert(!routes && !l->routes);
	l->routes = c->family;
	routes++;
	return 0;
}
int bl_link_clear(struct bl_link *l, struct bl_eif_link *v)
{
	if (!l->ifindex)
		return 0;
	assert(l == owner);
	if (!l->cleared) {
		clear_count++;
		l->up = false;
		l->routes = 0;
		l->cleared = true;
	}
	return bl_link_verify(l, v);
}
int wl_network_lock(void) { return dup(1); }
int resolver_add(struct resolver *r, int af, const void *ip)
{
	assert(ip && (af == AF_INET || af == AF_INET6));
	r->servers++;
	return 0;
}
int resolver_verify(const struct resolver *r) { return r->owned ? 0 : -EIO; }
int resolver_clear(struct resolver *r) { r->owned = false; return 0; }
int resolver_install(struct resolver *r)
{
	assert(!installed && routes == 1);
	r->owned = true;
	installed++;
	return 0;
}

static void answer(payload_fn fn, void *ctx, const char *text)
{
	int ret = fn(ctx, text, strlen(text));

	if (ret)
		fprintf(stderr, "fixture response error %d\n", ret);
	assert(!ret);
}
static void event(struct session *s, int dlci, const char *line)
{
	assert(data_event(s, dlci, dlci == 44 ? 0 : 1, line, strlen(line)));
}
int at_request(struct session *s, unsigned int slot, int role, const char *command,
	       const char *tag, unsigned int timeout, struct at_result *result,
	       payload_fn fn, void *context)
{
	(void)tag;
	assert(slot == 1 && timeout > 0 && data_can_write(s, slot, role));
	if (result)
		*result = (struct at_result){ .complete = true, .sent = true };
	if (role == BL_RADIO_NETAGENT) {
		assert(!strcmp(command, "AT+EIF=103, \"ifst\", \"up\", 1") ||
		       !strcmp(command, "AT+EIF=103, \"ifst\", \"down\", 0"));
		acks++;
		return 0;
	}
	assert(role == BL_RADIO_DATA);
	if (!strcmp(command, "AT+CGDCONT=?"))
		answer(fn, context, "+CGDCONT: (1-16),\"IP\"");
	else if (!strcmp(command, "AT+EIAREG=1") || !strcmp(command, "AT+ECCAUSE=1"))
		assert(!fn);
	else if (!strcmp(command, "AT+CGACT?")) {
		if (scenario == FOREIGN || (active_list && !(releases & 1)))
			answer(fn, context, "+CGACT: 4,1");
		if (active_list && !(releases & 2) && scenario != V4_ONLY)
			answer(fn, context, "+CGACT: 6,1");
		active_list++;
	} else if (!strcmp(command, "AT+EAPNACT=1,\"example\",\"default\",-1")) {
		answer(fn, context, "+CGEV: ME PDN ACT 4");
		if (scenario != V4_ONLY)
			answer(fn, context, "+CGEV: ME PDN ACT 6");
	} else if (!strcmp(command, "AT+EPDN=4,\"ifst\",20")) {
		/* The independent interface notification can precede either
		 * solicited EPDN line. No link should yet be claimed. */
		event(s, 44, "+EIF: 103,\"ifup\",1,\"192.0.2.17\",0");
		events(s, s->data);
		assert(!owner && !acks);
		answer(fn, context, "+EPDN: 4,\"new\",3,103,1460,1,\"192.0.2.17\"");
	} else if (!strcmp(command, "AT+EPDN=6,\"ifst\",20")) {
		if (scenario == REVOKED)
			event(s, 2, "+CGEV: NW PDN DEACT 4");
		if (scenario == COLLISION)
			answer(fn, context, "+EPDN: 6,\"new\",3,203,1420,2");
		else if (scenario == SAME_FAMILY)
			answer(fn, context, "+EPDN: 6,\"new\",3,103,1420,1,\"192.0.2.18\"");
		else
			answer(fn, context, "+EPDN: 6,\"new\",3,103,1420,2,"
			       "\"32.1.13.184.0.0.0.0.0.0.0.0.0.0.0.1\"");
	} else if (!strcmp(command, "AT+CGCONTRDP=4"))
		answer(fn, context, "+CGCONTRDP: 4,2,\"example\",\"192.0.2.17\",,\"192.0.2.53\"");
	else if (!strcmp(command, "AT+CGCONTRDP=6"))
		answer(fn, context, "+CGCONTRDP: 6,3,\"example\"");
	else if (!strcmp(command, "AT+EAPNACT=0,4,1")) {
		assert(!(releases & 1) && scenario != REVOKED && scenario != FOREIGN);
		releases |= 1;
		answer(fn, context, "+CGEV: ME PDN DEACT 4");
		if (scenario == V4_ONLY)
			event(s, 44, "+EIF: 103,\"ifdown\"");
	} else if (!strcmp(command, "AT+EAPNACT=0,6,1")) {
		assert(!(releases & 2) && scenario != FOREIGN);
		releases |= 2;
		answer(fn, context, "+CGEV: ME PDN DEACT 6");
		if (scenario == DUAL)
			event(s, 44, "+EIF: 103,\"ifdown\"");
	} else {
		abort();
	}
	return 0;
}

/* The test never enters the terminal or IPC clients. */
int check_card_before_input(struct request *r, bool pin) { (void)r; (void)pin; abort(); }
int read_line_private(char *s, size_t n, const char *p, bool h)
{ (void)s; (void)n; (void)p; (void)h; abort(); }
int radio_exchange(struct request *r, unsigned int n) { (void)r; (void)n; abort(); }
int read_uint(const char *s, unsigned int n, uint32_t *v)
{ (void)s; (void)n; (void)v; abort(); }

static void run_case(void)
{
	static struct session s;
	struct request r = { .slot = 1, .card_generation = 5, .size = 7,
		.data = "example", .arg = BL_PDN_ANY, .op = OP_DATA_UP };
	struct response response = {};
	int ret;

	memset(&s, 0, sizeof(s));
	s.major = 1;
	s.subscribed[0] = true;
	s.slots[0].generation = 5;
	clock_ms = 1;
	owner = NULL;
	active_list = routes = clear_count = releases = installed = acks = 0;
	ret = data_dispatch(&s, &r, &response);
	if (scenario == DUAL || scenario == V4_ONLY) {
		assert(!ret && s.data && s.data->active && acks == 1 && !releases);
		assert(routes == 1 && installed == 1 && live.ip.have_v4);
		assert(live.ip.have_v6 == (scenario == DUAL));
		assert(strstr(response.text, "v4=1 v6=0 routes=1 "));
		assert((strstr(response.text, "v4=0 v6=1 routes=2 ") != NULL) ==
		       (scenario == DUAL));
		assert(!strstr(response.text, "example") && !strstr(response.text, "192.0."));
		r.op = OP_DATA_STATUS;
		assert(!data_dispatch(&s, &r, &response) && installed == 1 && routes == 1);
		r.op = OP_DATA_DOWN;
		assert(!data_dispatch(&s, &r, &response));
		assert(acks == 2 && clear_count == 1 &&
		       releases == (scenario == V4_ONLY ? 1U : 3U));
	} else {
		assert(ret && !routes && !installed && !acks);
		assert(scenario == NO_LINK ? clear_count == 1 : clear_count == 0);
		assert(scenario == FOREIGN ? !releases :
		       scenario == REVOKED ? releases == 2 : releases == 3);
	}
	assert(!data_finish(&s));
}

int main(void)
{
	for (scenario = DUAL; scenario <= NO_LINK; ++scenario)
		run_case();
	puts("EEA packet service: split IPv4+IPv6, shared link, revocation and unwind passed");
	return 0;
}
