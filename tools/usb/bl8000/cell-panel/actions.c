// SPDX-License-Identifier: GPL-2.0-only
#include "panel.h"
#include <string.h>

const char *action_name(enum operation op)
{
	static const char *const labels[OP_COUNT]={
		[STATUS]="Статус двух SIM", [PROBE]="Опрос SIM", [NETWORK]="Регистрация",
		[MODES]="Доступные режимы", [SET_MODE]="Изменить режим сети",
		[AUTO]="Автовыбор сети", [MANUAL]="Выбор оператора",
		[ENABLE]="Оставить одну SIM", [BOTH]="Включить обе SIM", [OFF]="Отключить радио",
		[WATCH]="Ранние уведомления", [ADMIT]="Разрешить входящий", [DECLINE]="Отклонить запрос",
		[CALL_LIST]="Список вызовов", [DIAL]="Позвонить",
		[ANSWER]="Принять вызов", [REJECT]="Отклонить вызов", [HANGUP]="Завершить вызов",
		[TONE]="Тоновый набор", [AUDIO]="Состояние звука", [PREPARE]="Подготовить звук", [TALK]="Включить звук вызова",
		[MUTE]="Отключить микрофон", [UNMUTE]="Снять заглушение", [QUIET]="Остановить звук",
		[SMS_STATUS]="Состояние SMS", [SMS_ENABLE]="Включить SMS", [SMS_DISABLE]="Отключить SMS",
		[SMS_LIST]="Список сообщений", [SMS_READ]="Открыть сообщение", [SMS_SEND]="Написать SMS",
		[DATA_STATUS]="Состояние данных", [ALLOW]="Разрешить данные", [UP]="Подключить данные",
		[DOWN]="Отключить данные", [DISALLOW]="Запретить данные"
	};
	return op>NONE && op<OP_COUNT && labels[op] ? labels[op] : "Телефония";
}

const char *tech_name(unsigned n)
{
	static const char *const values[]={"Авто","GSM","UMTS","LTE","NR"};
	return n<5 ? values[n] : "—";
}

bool requires_acm(struct action a)
{
	return (a.op==UP || a.op==SMS_SEND) && (a.arg & ACM_INPUT);
}

bool operation_changes(enum operation op)
{
	switch (op) {
	case SET_MODE: case AUTO: case MANUAL: case ENABLE: case BOTH: case OFF:
	case WATCH: case ADMIT: case DECLINE:
	case DIAL: case ANSWER: case REJECT: case HANGUP: case TONE:
	case PREPARE: case TALK: case MUTE: case UNMUTE: case QUIET:
	case SMS_ENABLE: case SMS_DISABLE: case SMS_SEND:
	case ALLOW: case UP: case DOWN: case DISALLOW: return true;
	default: return false;
	}
}

/* Controls and dispatch use the same criteria. phone remains authoritative. */
bool permitted(const struct model *m, struct action a)
{
	bool sim = sim_ready(m);
	if (a.op==NONE) return false;
	if (a.op<STATUS) return true;
	if (a.op==STATUS) return m->md.ready;
	if (!available(m)) return false;
	switch (a.op) {
	case PROBE: case OFF: case CALL_LIST: case AUDIO: case QUIET:
	case SMS_STATUS: case SMS_DISABLE: case DATA_STATUS: return true;
	case BOTH: return !strcmp(m->radio.line[0].card,"ready") &&
			  !strcmp(m->radio.line[1].card,"ready");
	case ENABLE: case AUTO: case NETWORK: case MODES: case PREPARE: return sim;
	case MANUAL: return sim && a.arg<5 && a.arg==m->tech;
	case SET_MODE:
		if (!sim || !m->show_modes) return false;
		for (unsigned i=0;i<m->mode_count;++i)
			if (m->modes[i].id==a.arg) return true;
		return false;
	case WATCH: return sim && !m->call.count && !m->radio.line[m->slot-1].watching;
	case ADMIT: case DECLINE: return sim && a.arg && m->radio.line[m->slot-1].ticket==a.arg;
	case DIAL: return sim && !m->radio.line[m->slot-1].ticket && m->digits[0] &&
			(m->digits[0]!='+' || m->digits[1]) && !m->call.count;
	case ANSWER: case REJECT: return m->call.incoming;
	case TONE: return m->call.active && m->call.id==a.arg;
	case HANGUP: return m->call.voice && !m->call.incoming && m->call.id==a.arg;
	case TALK: return m->call.active && m->call.id==a.arg && m->audio.ready &&
			!m->audio.talking && !m->audio.uncertain;
	case MUTE: case UNMUTE:
		return m->audio.talking && m->audio.slot==m->slot &&
			(m->audio.muted == (a.op==UNMUTE));
	case SMS_ENABLE: return sim;
	case SMS_LIST: return sim;
	case SMS_READ:
		if (!sim || !m->mail.list_valid) return false;
		for (unsigned i=0;i<m->mail.count;i++)
			if (m->mail.list[i].id==a.arg && m->mail.list[i].ready)
				return true;
		return false;
	case SMS_SEND:
		return sim && m->mail.known && m->mail.enabled && m->mail.sending &&
			!m->mail.failed && !(a.arg & ~ACM_INPUT);
	case ALLOW: case DISALLOW:
		return !m->md.ccif_only && (sim || a.op==DISALLOW) && !m->net.active;
	case UP:
		return !m->md.ccif_only && sim && m->net.known && !m->net.active &&
			!m->net.uncertain && (a.arg & ~ACM_INPUT)==m->family && m->family<4;
	case DOWN:
		return !m->md.ccif_only && (!m->net.known || m->net.slot==m->slot);
	default: return false;
	}
}

static void forget_screen(struct model *m)
{
	forget_private(m);
	m->show_modes=false;
	m->mode_count=0;
	m->offset=0;
	m->confirm=(struct action){0};
	m->call=(struct call){0};
	m->audio=(struct audio){0};
	m->mail=(struct mailbox){0};
	m->net=(struct internet){0};
	m->dirty=true;
}

static bool same_radio(const struct radio *a, const struct radio *b, bool strict)
{
	if (!a->known || !b->known || a->session!=b->session || a->primary!=b->primary ||
	    a->socket_id!=b->socket_id || a->ccif_only!=b->ccif_only)
		return false;
	for (int i=0;i<2;i++) {
		const struct channel *p=&a->line[i], *q=&b->line[i];
		if (p->generation!=q->generation || strcmp(p->card,q->card) ||
		    (strict && (p->cfun!=q->cfun || p->rings!=q->rings || p->events!=q->events ||
			p->ticket!=q->ticket || p->watching!=q->watching)))
			return false;
	}
	return true;
}

static bool held(const struct model *m, int64_t now)
{
	return m->pressed_at>0 && now-m->pressed_at>=CONFIRM_MS &&
		now-m->pressed_at<6000;
}

static void type_key(struct input *e, unsigned key)
{
	unsigned row=key/16, index=key%16;
	const char *s=row_keys(e,row);
	size_t len=strlen(e->text), n;
	while (index-- && *s)
		s+=unit_size((unsigned char)*s);
	if (!*s) return;
	n=unit_size((unsigned char)*s);
	if (len+n>=ENTRY_CAP) return;
	if (e->prompt==DESTINATION && ((*s=='+' && len) ||
	    len>=15u+(unsigned)(e->text[0]=='+'))) return;
	if (e->prompt==PLMN && len>=6) return;
	if (e->prompt==TONE_DIGIT && len) return;
	if (e->prompt==APN && len>=99) return;
	if (e->prompt==SEND_WORD && len>=4) return;
	memcpy(e->text+len,s,n);
	e->text[len+n]=0;
}

static void edit(struct model *m, struct action a, int64_t now)
{
	struct input *e=&m->input;
	size_t n=strlen(e->text);
	switch (a.op) {
	case KEY: type_key(e,a.arg); break;
	case CAPS: e->caps=!e->caps; break;
	case LANG: if (a.arg<3) e->layout=a.arg; break;
	case BACKSPACE:
		if (!n) break;
		do {
			--n;
		} while (n && ((unsigned char)e->text[n]&0xc0)==0x80);
		erase(e->text+n,sizeof(e->text)-n);
		break;
	case REVEAL_TEXT:
		m->reveal=!m->reveal;
		m->reveal_until=now+8000;
		e->offset=0;
		break;
	case PAGE_BACK: if (e->offset) --e->offset; break;
	case PAGE_NEXT: if (e->offset<8) ++e->offset; break;
	case ACCEPT_TEXT:
		if (input_ready(e) && held(m,now)) e->submit=true;
		break;
	case CANCEL_TEXT: e->cancel=true; break;
	default: break;
	}
}

static void page_by(struct model *m, int sign)
{
	int total=m->reading?(int)m->line_count:m->show_modes?
		(int)m->mode_count:(int)m->mail.count;
	int step=m->reading?READ_STEP:m->show_modes?MODE_STEP:MAIL_STEP;
	int next=m->offset+sign*step;
	if (next>=0 && next<total) m->offset=next;
}

void choose(struct model *m, struct action a, int64_t now)
{
	size_t n=strlen(m->digits);
	m->last_touch=now;
	m->dirty=true;
	if (m->input.prompt) {
		edit(m,a,now);
		return;
	}
	if (m->pending.op || a.op==NONE) return;
	if (m->confirm.op) {
		if (a.op==CANCEL) {
			m->confirm=(struct action){0};
			note(m,NORMAL,"Отменено");
			return;
		}
		if (a.op!=EXECUTE || !held(m,now) || now>=m->expires) return;
		a=m->confirm;
		m->confirm=(struct action){0};
	} else {
		switch (a.op) {
		case CLOSE: m->quit=true; return;
		case REFRESH: m->next_status=0; m->explicit_status=true; return;
		case TAB:
			if (a.arg>DATA) return;
			m->page=(enum page)a.arg;
			m->offset=0;
			m->show_modes=false;
			forget_private(m);
			return;
		case SELECT_SIM:
			if (a.arg>=1 && a.arg<=2 && a.arg!=m->slot) {
				forget_screen(m);
				m->slot=a.arg;
				m->next_status=0;
				note(m,NORMAL,"Выбрана SIM %u. Радиорежим не менялся",m->slot);
			}
			return;
		case DIGIT:
			if (a.arg<=10 && !(a.arg==10 && n) &&
			    n<15u+(unsigned)(m->digits[0]=='+')) {
				m->digits[n]=a.arg==10?'+':(char)('0'+a.arg);
				m->digits[n+1]=0;
			}
			return;
		case ERASE: if (n) m->digits[n-1]=0; return;
		case REVEAL: m->reveal=!m->reveal; m->reveal_until=now+8000; return;
		case PAGE_BACK: page_by(m,-1); return;
		case PAGE_NEXT: page_by(m,1); return;
		case SMS_BACK:
			forget_private(m); m->offset=0; m->show_modes=false;
			note(m,NORMAL,"Закрыто");
			return;
		case FAMILY: if (a.arg<4) m->family=a.arg; return;
		case TECH: if (a.arg<5) m->tech=a.arg; return;
		default: if (a.op<STATUS || a.op>=OP_COUNT) return;
		}
		if (!permitted(m,a)) return;
		m->anchor=m->radio;
		if (operation_changes(a.op) || a.op==SMS_READ) {
			m->confirm=a;
			m->expires=now+20000;
			return;
		}
	}
	if (!permitted(m,a)) return;
	m->pending=a;
	m->requested=true;
	m->precheck=operation_changes(a.op) || a.op==SMS_READ;
}

static void unavailable(struct model *m)
{
	forget_screen(m);
	m->radio=(struct radio){0};
	m->pending=(struct action){0};
	m->precheck=m->requested=m->explicit_status=false;
	note(m,NOTICE,!m->md.ready ? "Модем не готов. Смотрите этап запуска" :
	     "Служба radio недоступна. Проверьте ACM");
}

static bool update_radio(struct model *m, const struct child *c)
{
	struct radio r={0};
	bool first=!m->radio.known;
	if (!status_parse(&r,c->reply) || !m->md.ready || m->md.session!=r.session ||
	    m->md.ccif_only!=r.ccif_only)
		return false;
	r.socket_id=c->socket_id;
	if (!same_radio(&m->radio,&r,false)) {
		forget_screen(m);
		note(m,NORMAL,first?"Служба доступна. Опросите SIM":"Сеанс SIM изменился");
	} else {
		for (unsigned i=0;i<2;i++) {
			struct channel *a=&m->radio.line[i], *b=&r.line[i];
			if (a->act==b->act && a->cfun==b->cfun && a->cs==b->cs && a->eps==b->eps &&
			    a->nr==b->nr && a->ps==b->ps && a->rat==b->rat) {
				memcpy(b->voice,a->voice,sizeof(b->voice));
				memcpy(b->packet,a->packet,sizeof(b->packet));
				b->lte_dbm=a->lte_dbm;
				b->nr_dbm=a->nr_dbm;
			}
			if (a->events!=b->events || a->rings!=b->rings || a->ticket!=b->ticket) {
				if (i+1==m->slot)
					m->call=(struct call){0};
				note(m,NOTICE,b->ticket?"Запрос на SIM %u. Откройте вызовы":
				     "Событие на SIM %u. Обновите вызовы",i+1);
			}
		}
		if (m->explicit_status)
			note(m,NORMAL,"Статус службы обновлён");
	}
	m->radio=r;
	m->explicit_status=false;
	return true;
}

static void forget_result(struct model *m, enum operation op)
{
	if (op>=CALL_LIST && op<=DECLINE) m->call=(struct call){0};
	if (op>=AUDIO && op<=QUIET) m->audio=(struct audio){0};
	if (op>=SMS_STATUS && op<=SMS_SEND) m->mail=(struct mailbox){0};
	if (op>=DATA_STATUS) m->net=(struct internet){0};
	if (op>=PROBE && op<=OFF) {
		m->show_modes=false;
		m->mode_count=0;
	}
}

static void clear_pending(struct model *m)
{
	m->pending=(struct action){0};
	m->precheck=m->requested=false;
	m->dirty=true;
}

static void begin_request(struct model *m, struct child *c, int64_t now)
{
	struct action a=m->pending;
	struct action now_op=m->precheck?(struct action){STATUS,0}:a;
	bool ok;
	m->requested=false;
	read_modem(m);
	ok=permitted(m,now_op) && command_start(m,c,now_op,now)==0;
	if (now_op.op==DIAL) forget_private(m);
	if (!ok) {
		if (a.op==STATUS) unavailable(m);
		else {
			forget_private(m);
			note(m,NEGATIVE,"Не удалось запустить команду. Проверьте ACM");
			clear_pending(m);
		}
		m->next_status=now+5000;
	}
}

/* Poll only the cached service status. Every probe, network change, call,
 * text, audio request and data operation requires a fresh human action. */
void service(struct model *m, struct child *c, int64_t now)
{
	struct action a=m->pending;
	int result;
	if (m->reveal && now>=m->reveal_until) {
		m->reveal=false;
		m->dirty=true;
	}
	if (m->reading && now>=m->hide_until) {
		forget_private(m);
		m->offset=0;
		note(m,NORMAL,"Сообщение скрыто");
	}
	if (m->confirm.op && now>=m->expires) {
		m->confirm=(struct action){0};
		note(m,NOTICE,"Время подтверждения истекло");
	}
	if (c->pid) {
		bool cancelled=m->input.cancel;
		if (feed_terminal(m,c)<0) {
			drop_client(c);
			result=-1;
		} else {
			result=command_read(c,now);
		}
		if (!result) return;
		read_modem(m);
		if (a.op==STATUS || m->precheck) {
			bool ok=result>0 && update_radio(m,c);
			erase(c,sizeof(*c));
			m->next_status=now+5000;
			if (!ok) {
				unavailable(m);
				return;
			}
			if (m->precheck) {
				m->precheck=false;
				if (!same_radio(&m->radio,&m->anchor,true) || !permitted(m,a)) {
					forget_private(m);
					note(m,NOTICE,"Состояние изменилось. Команда отменена");
				} else {
					begin_request(m,c,now);
					return;
				}
			}
		} else {
			forget_private(m);
			if (result<0 || !available(m) || !decipher(m,a,c->reply,now)) {
				forget_result(m,a.op);
				if (cancelled) note(m,NORMAL,"Ввод отменён");
				else if (operation_changes(a.op))
					note(m,NEGATIVE,"Результат неизвестен. Не повторяйте команду");
				else note(m,NEGATIVE,"Нет подтверждённых данных. Проверьте ACM");
			}
			erase(c,sizeof(*c));
			m->next_status=now+1000;
		}
		clear_pending(m);
		m->repeat_block=now+200;
		return;
	}
	if (m->requested) {
		begin_request(m,c,now);
		return;
	}
	if (!a.op && m->pressed<0 && !m->confirm.op && !m->reading && now>=m->next_status) {
		m->pending=(struct action){STATUS,0};
		begin_request(m,c,now);
	}
}
