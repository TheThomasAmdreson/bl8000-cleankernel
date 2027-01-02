// SPDX-License-Identifier: GPL-2.0-only
/* Parse typed public phone replies; never present raw diagnostic output. */
#include "panel.h"
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void erase(void *p, size_t n)
{
	volatile unsigned char *s = p;
	while (n--)
		*s++ = 0;
}

void model_begin(struct model *m, int64_t now)
{
	memset(m, 0, sizeof(*m));
	m->slot = 1;
	m->pressed = -1;
	m->started = m->last_touch = now;
	m->dirty = true;
	note(m, NORMAL, "Ожидание статуса модема");
}

void forget_private(struct model *m)
{
	erase(m->digits, sizeof(m->digits));
	erase(&m->input, sizeof(m->input));
	erase(m->lines, sizeof(m->lines));
	m->line_count = 0;
	m->reading = m->reveal = false;
	m->reveal_until = m->hide_until = 0;
}

void note(struct model *m, enum tone tone, const char *fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	vsnprintf(m->note, sizeof(m->note), fmt, args);
	va_end(args);
	m->tone = tone;
	m->dirty = true;
}

/* A key is bound to exactly one complete token on one line. */
static bool token(const char *s, const char *name, char *dest, size_t cap)
{
	bool found = false;
	size_t k = strlen(name);

	if (!s || !dest || !cap)
		return false;
	dest[0] = 0;
	while (*s && *s != '\n') {
		size_t n = strcspn(s, " \n");
		if (n > k && s[k] == '=' && memcmp(s, name, k) == 0) {
			size_t i;
			if (found || n <= k + 1 || n - k - 1 >= cap)
				return false;
			for (i = k + 1; i < n; ++i)
				if (!isalnum((unsigned char)s[i]) &&
				    s[i] != '-' && s[i] != '_' && s[i] != '.' && s[i] != '+')
					return false;
			memcpy(dest, s + k + 1, n - k - 1);
			dest[n-k-1] = 0;
			found = true;
		}
		s += n;
		while (*s == ' ')
			++s;
	}
	return found;
}

static bool is(const char *s, const char *k, const char *want)
{
	char d[42];
	return token(s, k, d, sizeof(d)) && !strcmp(d, want);
}

static int64_t number(const char *s, const char *k)
{
	char d[24], *end;
	long long x;

	if (!token(s, k, d, sizeof(d)))
		return INT64_MIN;
	errno = 0;
	x = strtoll(d, &end, 10);
	if (errno || *end || x < INT_MIN || x > UINT_MAX)
		return INT64_MIN;
	return (int64_t)x;
}

static int value(const char *s, const char *k)
{
	int64_t x = number(s, k);
	return x < INT_MIN || x > INT_MAX ? INT_MIN : (int)x;
}

static const char *next(const char *s)
{
	const char *p = s ? strchr(s, '\n') : NULL;
	return p && p[1] ? p+1 : NULL;
}

bool available(const struct model *m)
{
	return m->md.ready && m->radio.known && m->md.session &&
	       m->md.session == m->radio.session && m->md.ccif_only == m->radio.ccif_only &&
	       m->slot >= 1 && m->slot <= 2;
}

bool sim_ready(const struct model *m)
{
	return available(m) && !strcmp(m->radio.line[m->slot-1].card, "ready");
}

const char *card_title(const struct channel *s)
{
	if (!strcmp(s->card, "ready"))
		return "Готова";
	if (!strcmp(s->card, "pin-required"))
		return "Нужен PIN";
	if (!strcmp(s->card, "puk-required"))
		return "Нужен PUK";
	if (!strcmp(s->card, "absent"))
		return "Нет карты";
	if (!strcmp(s->card, "unavailable"))
		return "Недоступна";
	return "Нет данных";
}

const char *reg_title(int x)
{
	switch (x) {
	case 0: return "Вне сети";
	case 1: return "В сети";
	case 2: return "Поиск";
	case 3: return "Отказ";
	case 5: return "Роуминг";
	default: return "—";
	}
}

const char *call_title(const char *s)
{
	if (!strcmp(s, "active")) return "Разговор";
	if (!strcmp(s, "held")) return "Удержание";
	if (!strcmp(s, "alerting")) return "Ожидание ответа";
	if (!strcmp(s, "dialing")) return "Набор";
	if (!strcmp(s, "waiting")) return "Вторая линия";
	if (!strcmp(s, "incoming")) return "Входящий вызов";
	return "Нет данных";
}

const char *family_name(unsigned n)
{
	static const char *const family[] = {"Авто", "IPv4", "IPv6", "Оба"};
	return n < 4 ? family[n] : "—";
}

bool status_parse(struct radio *to, const char *s)
{
	struct radio r = {0};
	int64_t session = number(s, "session");
	int main = value(s, "primary");
	if (!is(s, "radio", "attached") || session < 1 || main < 1 || main > 2)
		return false;
	r.session = (unsigned long)session;
	r.primary = (unsigned)main;
	if (!is(s,"ccif_only","0") && !is(s,"ccif_only","1"))
		return false;
	r.ccif_only = is(s,"ccif_only","1");
	for (unsigned i = 0; i < 2; i++) {
		struct channel *a = &r.line[i];
		int64_t generation;
		s = next(s);
		if (!s || value(s,"slot") != (int)i+1 ||
		    !token(s, "card", a->card, sizeof(a->card)))
			return false;
		generation = number(s, "generation");
		if (generation < 0 || number(s,"rings") < 0 ||
		    number(s,"call_events") < 0 || value(s,"cfun") == INT_MIN)
			return false;
		a->generation = (unsigned)generation;
		a->cfun = value(s, "cfun");
		a->cs = value(s,"cs");
		a->ps = value(s,"ps");
		a->eps = value(s,"eps");
		a->nr = value(s,"nr");
		a->ims = value(s,"ims");
		a->act = value(s,"act");
		a->rat = value(s,"erat");
		a->nr_capable = value(s,"nr_supported");
		a->rings = (unsigned)number(s,"rings");
		a->events = (unsigned)number(s,"call_events");
		a->watching = is(s,"call_watch","1");
		int64_t ticket = number(s,"ticket");
		if (ticket>0 && a->watching)
			a->ticket = (unsigned)ticket;
	}
	if (next(s))
		return false;
	r.known = true;
	*to = r;
	return true;
}

bool parse_modem(struct modem *r, const char *s)
{
	struct modem m = {0};
	int64_t boot = number(s, "session");

	if (!s || !strchr(s,'\n') || next(s) || boot < 0 || !token(s,"stage",m.stage,sizeof(m.stage)) ||
	    !token(s,"failed_at",m.failed,sizeof(m.failed)) ||
	    !token(s,"dma_check",m.dma,sizeof(m.dma)) ||
	    value(s,"ready") == INT_MIN || value(s,"error") == INT_MIN)
		return false;
	m.known = true;
	m.session = (unsigned long)boot;
	m.hs1 = value(s,"probe_hs1");
	m.hs2 = value(s,"probe_hs2");
	m.missing = value(s,"hs1_missing");
	m.error = value(s,"error");
	m.cleanup = value(s,"cleanup");
	m.dma_error = value(s,"dma_error");
	m.ccif_only = is(s,"ccif_only","1");
	m.eea = is(s,"dma_mode","eea") && is(s,"md_profile","eea155") && is(s,"eea_pack","1");
	m.ready = boot > 0 && is(s,"lk","verified") && is(s,"lk_error","0") &&
		is(s,"ready","1") && is(s,"stage","ready") && is(s,"state","4") &&
		is(s,"prepared","1") && is(s,"fs","1") && is(s,"grant","1") &&
		is(s,"power","1") && is(s,"power_error","0") &&
		is(s,"ccif_probe","0") && is(s,"failed_at","none") && !m.error && !m.cleanup &&
		((m.ccif_only && is(s,"dma_mode","ccif")) ||
		 (is(s,"ccif_only","0") && is(s,"lk_dpmaif","guarded") && !m.dma_error &&
		  ((is(s,"dma_mode","strict") && is(s,"dma_check","ok")) ||
		   (m.eea && (is(s,"dma_check","eea-visible") || is(s,"dma_check","ok"))))));
	*r = m;
	return true;
}

static bool parse_calls(struct model *m, const char *s)
{
	int count = value(s,"calls");
	struct call c = {0};

	if (value(s,"slot") != (int)m->slot || count < 0 || count > 8)
		return false;
	c.known = true;
	c.count = (unsigned)count;
	for (int i = 0; i < count; ++i) {
		int id;
		s = next(s);
		id = value(s,"index");
		if (id < 1 || id > 255 || !token(s,"state",c.state,sizeof(c.state)))
			return false;
		c.id = (unsigned)id;
		c.single = count == 1 && is(s,"group","0");
		c.ims = c.single && !m->md.ccif_only && is(s,"kind","ims-voice");
		c.voice = c.ims || (c.single && is(s,"kind","voice"));
		c.incoming = c.voice && is(s,"direction","1") &&
			(is(s,"state","incoming") || is(s,"state","waiting"));
		c.active = c.voice && is(s,"state","active");
	}
	if (next(s))
		return false;
	m->call = c;
	note(m, NORMAL, "Список вызовов обновлён");
	return true;
}

static bool parse_data(struct model *m, const char *s)
{
	struct internet r = { .known = true };
	if (is(s,"data","unavailable") && is(s,"reason","ccif-only") && m->md.ccif_only) {
		m->net=(struct internet){0};
		note(m,NOTICE,"CCIF обслуживает команды без IP");
		return true;
	}
	if (!is(s,"data","off")) {
		int n = value(s,"contexts"), slot = value(s,"slot");
		if ((!is(s,"data","configured") && !is(s,"data","inactive")) ||
		    n < 0 || n > 24 || slot < 1 || slot > 2)
			return false;
		r.used = true;
		r.slot = (unsigned)slot;
		r.uncertain = !is(s,"uncertain","0");
		r.error = value(s,"error");
		r.cleanup = value(s,"cleanup");
		r.active = is(s,"data","configured") && !r.uncertain &&
			!r.error && !r.cleanup && n;
		r.dns = is(s,"dns","operator") || is(s,"dns","existing");
		for (int i = 0; i < n; ++i) {
			s = next(s);
			if (value(s,"context") != i)
				return false;
			if (!is(s,"up","1") || !is(s,"owned","1") || !is(s,"error","0"))
				r.active = false;
			r.v4 |= is(s,"v4","1");
			r.v6 |= is(s,"v6","1");
		}
		r.active &= r.v4 || r.v6;
	}
	m->net = r;
	note(m, NORMAL, "Состояние передачи данных обновлено");
	return true;
}

static bool parse_sms(struct model *m, const char *s)
{
	struct mailbox *b = &m->mail;
	if (value(s,"slot") != (int)m->slot ||
	    (!is(s,"enabled","0") && !is(s,"enabled","1")))
		return false;
	b->known = true;
	b->enabled = is(s,"enabled","1");
	b->sending = is(s,"mo","1");
	b->receiving = is(s,"mt","1");
	b->failed = is(s,"failure","1") || is(s,"mode_unknown","1");
	note(m, b->failed ? NEGATIVE : NORMAL, b->failed ?
	     "Ошибка SMS. Проверьте состояние в ACM" : "Состояние SMS обновлено");
	return true;
}

/* The underlying client has escaped control and direction-changing codes.
 * Display the body only, never the address. Preserve visible escapes and
 * reject malformed UTF-8 and control bytes. Page by complete UTF-8 units. */
static bool message_body(struct model *m, const char *s, unsigned id, int64_t now)
{
	const unsigned char *p, *end;
	size_t i = 0;
	unsigned column = 0, line = 0;
	char *z;
	const char *q;
	unsigned long got;

	if (strncmp(s, "id=", 3))
		return false;
	errno = 0;
	got = strtoul(s+3, &z, 10);
	if (errno || got != id || strncmp(z," from=\"",7))
		return false;
	q = z+7;
	while (*q && *q != '"') {
		if (*q == '\\' && q[1]) q++;
		q++;
	}
	if (strncmp(q, "\" text=\"", 8))
		return false;
	p = (const unsigned char *)(q+8);
	end = p + strlen((const char *)p);
	if ((size_t)(end-p)<2 || end[-1]!='\n' || end[-2]!='"')
		return false;
	end -= 2;
	forget_private(m);
	while (p < end) {
		unsigned n = *p < 128 ? 1 : *p < 194 ? 0 : *p < 224 ? 2 :
			*p < 240 ? 3 : *p < 245 ? 4 : 0;
		if (!n || (size_t)(end-p) < n || *p < ' ' || *p == 127)
			goto bad;
		for (unsigned j=1; j<n; ++j)
			if ((p[j]&192) != 128)
				goto bad;
		if ((n == 3 && ((*p == 224 && p[1] < 160) || (*p == 237 && p[1] >= 160))) ||
		    (n == 4 && ((*p == 240 && p[1] < 144) || (*p == 244 && p[1] >= 144))))
			goto bad;
		if (column == 25) {
			line++;
			column = 0;
			i = 0;
		}
		if (line >= MAX_LINES || i+n >= sizeof(m->lines[0]))
			goto bad;
		memcpy(m->lines[line]+i,p,n);
		i += n;
		p += n;
		column++;
	}
	m->line_count = line+1;
	m->offset = 0;
	m->reading = true;
	m->hide_until = now + VIEW_MS;
	note(m, NOTICE, "Текст исчезнет через 20 секунд");
	return true;
bad:
	forget_private(m);
	return false;
}

/* Never present a cached URC as a new registration measurement. Ignore
 * duplicate or incomplete samples. A concurrent event still appears on
 * the private console with its own source and age. */
static int measured(const char *rows, const char *rat, const char *field)
{
	bool found = false;
	int power = 0;

	for (const char *s = rows; s; s = next(s)) {
		int v;
		if (!is(s,"rf",rat))
			continue;
		if (found || !is(s,"source","query") || number(s,"age_ms")<0)
			return 0;
		found = true;
		v = value(s,field);
		if (v >= -140 && v <= -44)
			power = v;
	}
	return power;
}

bool decipher(struct model *m, struct action a, const char *s, int64_t now)
{
	struct channel *sim = &m->radio.line[m->slot-1];
	switch (a.op) {
	case CALL_LIST:
		return parse_calls(m,s);
	case WATCH:
		if (value(s,"slot")!=(int)m->slot || !is(s,"call_watch","enabled"))
			return false;
		sim->watching=true;
		note(m,NOTICE,"Ранние уведомления включены для SIM %u",m->slot);
		return true;
	case ADMIT: case DECLINE:
		if (value(s,"slot")!=(int)m->slot ||
		    !is(s,"call_offer",a.op==ADMIT?"admitted":"declined"))
			return false;
		sim->ticket=0;
		note(m,NOTICE,a.op==ADMIT?"Разрешено. Обновите вызовы для ответа":"Запрос отклонён");
		return true;
	case DIAL: case ANSWER: case REJECT: case HANGUP: case TONE:
		if (!is(s,"call_command","accepted") || value(s,"slot") != (int)m->slot)
			return false;
		if (a.op==TONE) {
			note(m,NOTICE,"Запрос тонового сигнала принят");
			return true;
		}
		m->call = (struct call){0};
		note(m, NOTICE, "Запрос принят. Обновите список вызовов");
		return true;
	case AUDIO: case PREPARE: case TALK: case MUTE: case UNMUTE: case QUIET: {
		struct audio q = { .known = true };
		if (!token(s,"voice",q.state,sizeof(q.state)))
			return false;
		if (!is(s,"voice","closed")) {
			int slot = value(s,"slot");
			if (slot < 0 || slot > 2)
				return false;
			q.slot = (unsigned)slot;
			q.ready = is(s,"ready","1");
			q.muted = is(s,"mic_mute_ack","1");
			q.error = value(s,"voice_error");
			q.uncertain = !is(s,"uncertain","0") || !is(s,"cleanup_error","0");
			q.talking = !q.uncertain && !q.error && q.ready &&
				is(s,"voice","talking") && is(s,"on_ack","1") && is(s,"local_pcm","1");
		}
		m->audio = q;
		note(m,NORMAL,"Состояние звукового тракта обновлено");
		return true;
	}
	case SMS_STATUS: case SMS_ENABLE: case SMS_DISABLE:
		return parse_sms(m,s);
	case SMS_LIST: {
		struct mailbox b = m->mail;
		b.count = 0;
		if (is(s,"messages","empty") && !next(s)) s=NULL;
		for (;s && *s;s=next(s)) {
			struct letter *d;
			int64_t id = number(s,"id");
			if (b.count >= MAX_MSG || id < 1 ||
			    (!is(s,"direction","in") && !is(s,"direction","out")))
				return false;
			d = &b.list[b.count++];
			if (!token(s,"state",d->state,sizeof(d->state)))
				return false;
			d->id = (unsigned)id;
			d->incoming = is(s,"direction","in");
			d->ready = d->incoming && is(s,"state","ready");
		}
		b.list_valid = true;
		m->mail = b;
		m->offset = 0;
		note(m,NORMAL,"Список SMS обновлён");
		return true;
	}
	case SMS_READ:
		return message_body(m,s,a.arg,now);
	case SMS_SEND:
		if (!is(s,"send","accepted") || number(s,"id") < 1 ||
		    number(s,"total") < 1 || number(s,"accepted") != number(s,"total"))
			return false;
		m->mail.list_valid = false;
		note(m,NOTICE,"SMS принята модемом. Доставка неизвестна");
		return true;
	case DATA_STATUS: case UP: case DOWN:
		return parse_data(m,s);
	case ALLOW: case DISALLOW:
		if (is(s,"data_permission","managed_by_modem")) {
			note(m,NORMAL,"Разрешением управляет модем");
			return true;
		}
		if (!is(s,"data_permission","accepted") || value(s,"slot") != (int)m->slot)
			return false;
		note(m,NOTICE,"Команда данных принята. Проверьте статус");
		return true;
	case ENABLE: case BOTH: case OFF:
		if (!is(s,"power_readback","confirmed") ||
		    value(s,"enabled_slots")!=(a.op==OFF?0:a.op==BOTH?3:(int)m->slot))
			return false;
		note(m,NORMAL,"Выбор радиопротоколов подтверждён");
		return true;
	case AUTO: case MANUAL:
		if (!is(s,a.op == MANUAL ? "manual_selection" : "automatic_selection","accepted") ||
		    (!is(s,"operator_readback","confirmed") && !is(next(s),"operator_readback","confirmed")))
			return false;
		note(m,NOTICE,"Выбор сети подтверждён. Опросите SIM");
		return true;
	case MODES:
		if (value(s,"slot") != (int)m->slot)
			return false;
		m->mode_count = 0;
		for (s=next(s); s; s=next(s)) {
			struct mode *v;
			if (is(s,"nr_modes","eea_ril_table")) continue;
			int id = value(s,"android"), rat = value(s,"erat"), pref = value(s,"preference");
			if (id<0 || id>33 || rat<0 || rat>255 || pref<0 || pref>255 ||
			    m->mode_count >= 34)
				return false;
			v = &m->modes[m->mode_count++];
			v->id = (unsigned)id;
			v->rat = (unsigned)rat;
			v->pref = (unsigned)pref;
		}
		m->show_modes = true;
		m->offset = 0;
		note(m,NORMAL,"Профили, предложенные службой");
		return true;
	case SET_MODE: {
		bool found=false;
		if (value(s,"slot") != (int)m->slot) return false;
		s=next(s);
		if (is(s,"nr_modes","eea_ril_table")) s=next(s);
		if (!is(s,"rat_readback","confirmed") || next(s)) return false;
		for (unsigned i=0;i<m->mode_count;i++)
			if (m->modes[i].id==a.arg && value(s,"erat")==(int)m->modes[i].rat &&
			    value(s,"preference")==(int)m->modes[i].pref)
				found=true;
		if (!found) return false;
		m->show_modes = false;
		note(m,POSITIVE,"Режим подтверждён. Проверьте регистрацию");
		return true;
	}
	case NETWORK:
		if (value(s,"slot") != (int)m->slot || !next(s))
			return false;
		sim->rat = value(s,"erat");
		s=next(s);
		sim->cs = value(s,"cs");
		sim->ps = value(s,"ps");
		sim->eps = value(s,"eps");
		sim->nr = value(s,"nr");
		sim->ims = value(s,"ims");
		(void)token(s,"packet",sim->packet,sizeof(sim->packet));
		(void)token(next(s),"voice",sim->voice,sizeof(sim->voice));
		sim->act = value(s,"act");
		sim->lte_dbm = measured(next(s),"lte","rsrp_dbm");
		sim->nr_dbm = measured(next(s),"nr","ss_rsrp_dbm");
		note(m,NORMAL,"Регистрация сети обновлена");
		return true;
	case PROBE:
		if (!is(s,"radio","attached") || number(s,"session")!=(int64_t)m->radio.session ||
		    value(next(s),"slot") != (int)m->slot)
			return false;
		note(m,NORMAL,"Ответ SIM получен. Читаю статус");
		return true;
	default:
		return false;
	}
}
