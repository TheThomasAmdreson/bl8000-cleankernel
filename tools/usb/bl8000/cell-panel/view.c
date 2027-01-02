// SPDX-License-Identifier: GPL-2.0-only
/* Layout uses logical portrait coordinates with compositor-controlled scale. */
#include "cairo-min.h"
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

enum palette {
	INK=0x102f38, DEEP=0x0c2831, MUTED=0x506773, LOW=0x6a808a, TEAL=0x006955,
	MINT=0xadf1cf, PALE=0xe0f6e9, PAPER=0xffffff, BG=0xf2f5f5, LINE=0xd9e3e4,
	DARK=0x224550, AMBER=0x784300, SAND=0xffeed1, RED=0x9f3230, PINK=0xfbe6e6,
	DIM=0xe4ebec
};
static cairo_t *c;
static struct model *state;
static int64_t frame;
static void rgb(int v)
{
	cairo_set_source_rgb(c, ((v>>16)&255)/255., ((v>>8)&255)/255., (v&255)/255.);
}

static void box(int x, int y, int w, int h, int r, int color)
{
	double a=1.5707963267948966;
	if (w<1 || h<1) return;
	rgb(color);
	if (r<=0) cairo_rectangle(c,x,y,w,h);
	else {
		cairo_arc(c,x+w-r,y+r,r,-a,0);
		cairo_arc(c,x+w-r,y+h-r,r,0,a);
		cairo_arc(c,x+r,y+h-r,r,a,2*a);
		cairo_arc(c,x+r,y+r,r,2*a,3*a);
		cairo_close_path(c);
	}
	cairo_fill(c);
}

static void line(int x, int y, int tx, int ty, int color, int width)
{
	rgb(color);
	cairo_set_line_width(c,width);
	cairo_move_to(c,x,y);
	cairo_line_to(c,tx,ty);
	cairo_stroke(c);
}

static void type(int x, int y, int max, int size, int color, bool bold, bool center, const char *s)
{
	cairo_text_extents_t ex;
	if (!s || !*s) return;
	cairo_select_font_face(c,"DejaVu Sans",CAIRO_FONT_SLANT_NORMAL,bold?1:0);
	cairo_set_font_size(c,size);
	cairo_text_extents(c,s,&ex);
	while (ex.x_advance>max && size>12) {
		cairo_set_font_size(c,--size);
		cairo_text_extents(c,s,&ex);
	}
	cairo_save(c);
	cairo_rectangle(c,x-1,y-size,max+2,2*size);
	cairo_clip(c);
	rgb(color);
	cairo_move_to(c,x+(center?(max-ex.x_advance)/2:0),y+size*.34);
	cairo_show_text(c,s);
	cairo_new_path(c);
	cairo_restore(c);
}

static void label(int x, int y, int max, int size, int color, bool bold, const char *s)
{
	type(x,y,max,size,color,bold,false,s);
}

static void info(int x, int y, int width, int size, int color, const char *fmt,...)
	__attribute__((format(printf,6,7)));
static void info(int x, int y, int width, int size, int color, const char *fmt,...)
{
	char buf[152];
	va_list ap;
	va_start(ap,fmt);
	vsnprintf(buf,sizeof(buf),fmt,ap);
	va_end(ap);
	label(x,y,width,size,color,true,buf);
	erase(buf,sizeof(buf));
}

static void target(int x, int y, int w, int h, enum operation op, unsigned arg)
{
	struct model *m=state;
	if (!op || m->nbuttons>=MAX_TOUCH) return;
	m->buttons[m->nbuttons++]=(struct button){x,y,w,h,{op,arg}};
}

int hit(const struct model *m, int x, int y)
{
	for (int i=(int)m->nbuttons-1;i>=0;i--) {
		const struct button *b=&m->buttons[i];
		if (x>=b->x && x<b->x+b->w && y>=b->y && y<b->y+b->h) return i;
	}
	return -1;
}

static void key(int x, int y, int w, int h, int bg, int fg, int size,
		const char *text, enum operation op, unsigned arg)
{
	struct model *m=state;
	bool on=permitted(m,(struct action){op,arg});
	bool down=on && m->pressed==(int)m->nbuttons;
	if (!on) { bg=DIM; fg=LOW; }
	if (down) { bg=INK; fg=MINT; }
	box(x,y,w,h,15,bg);
	if (on) target(x,y,w,h,op,arg);
	if (down && (op==EXECUTE || op==ACCEPT_TEXT)) {
		int64_t ms=frame-m->pressed_at;
		int progress=ms>=CONFIRM_MS?w-24:(int)(ms*(w-24)/CONFIRM_MS);
		if (progress>0) box(x+12,y+h-9,progress,4,0,MINT);
	}
	type(x,y+h/2,w,size,fg,true,true,text);
}

static void button(int x, int y, int w, const char *s, enum operation op, unsigned arg, int bg)
{
	key(x,y,w,65,bg,bg==PINK?RED:bg==TEAL || bg==INK?PAPER:bg==PALE?TEAL:INK,19,s,op,arg);
}

static void pair(int y, const char *a, enum operation one, const char *b, enum operation two)
{
	button(24,y,240,a,one,0,PAPER);
	button(276,y,240,b,two,0,PAPER);
}

static void heading(void)
{
	struct model *m=state;
	box(0,0,540,247,0,DEEP);
	/* Fixed SIM emblem, never imply a four-bar reading. */
	line(31,24,45,24,MINT,2);
	line(45,24,52,31,MINT,2);
	line(52,31,52,48,MINT,2);
	line(52,48,31,48,MINT,2);
	line(31,48,31,24,MINT,2);
	box(36,34,11,9,2,MINT);
	line(41,34,41,43,DEEP,1);
	label(68,36,350,16,MINT,true,"BL8000    /    0.16");
	label(26,85,380,35,PAPER,true,"Телефония");
	box(450,28,66,66,18,DARK);
	line(474,52,492,70,PAPER,3);
	line(474,70,492,52,PAPER,3);
	target(450,28,66,66,CLOSE,0);
	for (unsigned i=0;i<2;i++) {
		int x=24+252*(int)i;
		bool active=m->slot==i+1;
		bool valid=available(m);
		const struct channel *p=&m->radio.line[i];
		box(x,124,240,98,18,active?MINT:DARK);
		info(x+18,151,200,17,active?TEAL:MINT,"SIM %u%s",i+1,
		     valid && m->radio.primary==i+1?"   ·   основная":"");
		label(x+18,190,205,23,active?DEEP:PAPER,true,valid?card_title(p):"Нет данных");
		target(x,124,240,98,SELECT_SIM,i+1);
	}
}

static void nav_icon(unsigned index, int x, int y, int v)
{
	switch (index) {
	case MOBILE:
		for (int i=0;i<4;i++) box(x-15+i*8,y+6-i*6,6,8+i*6,2,v);
		break;
	case CALLS:
		for (int j=0;j<3;j++)
			for (int i=0;i<3;i++) box(x-13+i*10,y-12+j*10,6,6,3,v);
		break;
	case SMS:
		box(x-15,y-12,31,24,6,v);
		line(x-10,y+16,x-4,y+9,v,4);
		line(x-8,y-4,x+8,y-4,PAPER,2);
		line(x-8,y+3,x+4,y+3,PAPER,2);
		break;
	case DATA:
		line(x-7,y-14,x-7,y+14,v,3);
		line(x-14,y-6,x-7,y-14,v,3);
		line(x,y-6,x-7,y-14,v,3);
		line(x+7,y+14,x+7,y-14,v,3);
		line(x+14,y+6,x+7,y+14,v,3);
		line(x,y+6,x+7,y+14,v,3);
		break;
	}
}

static void navigation(void)
{
	static const char *const sections[]={"Сеть","Вызовы","SMS","Данные"};
	struct model *m=state;
	static const int bg[]={DIM,PALE,SAND,PINK};
	static const int fg[]={INK,TEAL,AMBER,RED};
	box(24,1045,492,68,15,bg[m->tone]);
	type(33,1079,474,18,fg[m->tone],true,true,m->note);
	box(0,1129,540,101,0,PAPER);
	if (!available(m)) {
		type(25,1179,490,18,MUTED,true,true,"Проверка службы каждые 5 секунд");
		return;
	}
	for (unsigned i=0;i<4;i++) {
		int x=(int)i*135, col=i==m->page?TEAL:MUTED;
		if (i==m->page) box(x+26,1129,83,5,2,TEAL);
		nav_icon(i,x+67,1163,col);
		type(x,1203,135,18,col,true,true,sections[i]);
		target(x,1129,135,101,TAB,i);
	}
}

static void subhead(const char *title, const char *action, enum operation op)
{
	label(26,295,303,29,INK,true,title);
	key(342,266,174,58,PALE,TEAL,18,action,op,0);
}

static void diagnostic(void)
{
	struct modem *p=&state->md;
	subhead("Запуск модема","Обновить",REFRESH);
	box(24,352,492,249,24,PAPER);
	box(44,375,10,10,5,p->ready?TEAL:AMBER);
	label(68,380,410,23,INK,true,!p->known?"Статус MD1 недоступен":
		p->ready?"Ожидание службы radio":"Модем ещё не готов");
	if (p->known) {
		info(44,431,451,19,MUTED,"Этап   %s     /     %s",p->stage,p->failed);
		info(44,473,451,19,INK,"Код   %d     ·     Очистка   %d",p->error,p->cleanup);
		info(44,516,451,18,INK,"Проба HS1   %d     ·     HS2   %d",p->hs1,p->hs2);
		if (p->missing>=0)
			info(44,559,451,18,INK,"Маска HS1   %d     ·     DMA   %s",p->missing,p->dma);
		else info(44,559,451,18,INK,"DMA   %s     ·     Код   %d",p->dma,p->dma_error);
	} else {
		label(44,451,444,20,MUTED,false,"Сверьте версию Alpine и ядра.");
		label(44,498,444,20,MUTED,false,"Нужен локальный интерфейс MD1.");
	}
	box(24,625,492,247,24,DEEP);
	label(45,666,450,22,MINT,true,"Перед запуском");
	label(45,718,450,19,PAPER,false,"Проверьте модем в консоли ACM.");
	label(45,764,450,19,PAPER,false,"После HS2 вручную запустите radio.");
	label(45,810,450,19,PAPER,false,"В панели выберите SIM и опросите её.");
	label(28,921,480,18,MUTED,false,"Панель сама не включает радиосвязь.");
	label(28,963,480,18,MUTED,false,"Закрытие панели сохраняет состояние сети.");
}

static void pager(int y, int count, int step)
{
	struct model *m=state;
	char caption[52];
	snprintf(caption,sizeof(caption),"%d  /  %d",count?m->offset/step+1:0,(count+step-1)/step);
	button(24,y,150,"Назад",m->offset?PAGE_BACK:NONE,0,PAPER);
	type(174,y+33,192,20,MUTED,true,true,caption);
	button(366,y,150,"Далее",m->offset+step<count?PAGE_NEXT:NONE,0,PAPER);
}

/* Physical modes from the board's documented ERAT mapping. Several
 * Android IDs alias the same mode, so keep each ID and its preference. */
static const char *mode_name(unsigned rat)
{
	switch (rat) {
	case 0: return "GSM";
	case 1: return "WCDMA";
	case 2: return "GSM / WCDMA";
	case 3: return "LTE";
	case 5: return "LTE / WCDMA";
	case 6: return "LTE / GSM / WCDMA";
	case 15: return "NR";
	case 19: return "NR / LTE";
	case 22: return "NR / LTE / GSM / WCDMA";
	default: return "Профиль модема";
	}
}

static void modes_view(void)
{
	struct model *m=state;
	subhead("Режимы сети","К сети",SMS_BACK);
	label(28,354,477,17,MUTED,false,"Профили Android, доступные этой SIM");
	if (!m->mode_count)
		label(28,427,479,21,INK,true,"Нет подтверждённых режимов");
	for (unsigned i=0;i<MODE_STEP && m->offset+i<m->mode_count;i++) {
		struct mode *v=&m->modes[m->offset+i];
		char s[112];
		snprintf(s,sizeof(s),"ID %u   ·   %s   ·   ERAT %u,%u",v->id,mode_name(v->rat),v->rat,v->pref);
		button(24,385+78*(int)i,492,s,SET_MODE,v->id,PAPER);
	}
	pager(951,(int)m->mode_count,MODE_STEP);
}

static void mobile_page(void)
{
	struct model *m=state;
	const struct channel *s=&m->radio.line[m->slot-1];
	if (m->show_modes) { modes_view(); return; }
	subhead("Мобильная сеть","Опрос SIM",PROBE);
	box(24,342,492,244,22,PAPER);
	static const char *const legend[]={"Голос CS","Данные PS","LTE / EPS","5G / NR","IMS"};
	const int reg[]={s->cs,s->ps,s->eps,s->nr,s->ims};
	for (int i=0;i<5;i++) {
		int x=45+(i%2)*236, y=368+(i/2)*63;
		label(x,y,206,16,MUTED,false,legend[i]);
		label(x,y+27,210,21,reg[i]==1?TEAL:INK,true,reg_title(reg[i]));
	}
	label(281,494,210,16,MUTED,false,"Голос  /  данные");
	info(281,521,208,20,INK,"%s  /  %s",*s->voice?s->voice:"—",*s->packet?s->packet:"—");
	line(45,542,494,542,LINE,1);
	label(45,562,144,16,MUTED,false,"При опросе");
	if (s->lte_dbm) info(191,562,149,16,INK,"LTE  %d дБм",s->lte_dbm);
	else label(191,562,149,16,MUTED,false,"LTE  —");
	if (s->nr_dbm) info(351,562,142,16,INK,"5G  %d дБм",s->nr_dbm);
	else label(351,562,142,16,MUTED,false,"5G  —");
	pair(603,"Регистрация",NETWORK,"Режимы сети",MODES);
	label(27,711,479,19,INK,true,"Выбор оператора");
	for (unsigned i=0;i<5;i++)
		key(24+100*(int)i,742,92,60,m->tech==i?INK:PAPER,m->tech==i?PAPER:INK,
		    18,tech_name(i),TECH,i);
	button(24,815,240,"Код оператора",MANUAL,m->tech,PAPER);
	button(276,815,240,"Автовыбор",AUTO,0,PAPER);
	if (s->cfun>=0)
		info(27,915,482,17,MUTED,"Оба слота     ·     SIM %u    CFUN %d",m->slot,s->cfun);
	else label(27,915,482,17,MUTED,false,"Радио для обоих слотов");
	char caption[40];
	snprintf(caption,sizeof(caption),"Только SIM %u",m->slot);
	button(24,949,171,caption,ENABLE,0,PAPER);
	button(204,949,134,"Обе SIM",BOTH,0,PAPER);
	button(347,949,169,"Выключить",OFF,0,PINK);
}

static void number_view(int x, int y, int width, const char *digits, bool visible)
{
	size_t n=strlen(digits);
	char mask[80]={0};
	if (!n) { label(x,y,width,22,LOW,false,"Введите номер"); return; }
	if (visible) label(x,y,width,31,INK,true,digits);
	else {
		for (size_t i=0;i<n && i<16;i++) strcat(mask,i+2<n || n<=3?"•":(char[2]){digits[i],0});
		label(x,y,width,28,INK,true,mask);
		erase(mask,sizeof(mask));
	}
}

static void calls_page(void)
{
	struct model *m=state;
	const struct call *a=&m->call;
	const struct audio *v=&m->audio;
	const struct channel *line=&m->radio.line[m->slot-1];
	subhead("Вызовы","Обновить",CALL_LIST);
	if (line->ticket && !a->count && !v->talking) {
		info(26,347,485,20,TEAL,"Запрос на SIM %u",m->slot);
		box(24,382,492,223,24,PAPER);
		label(46,435,450,22,INK,true,"Входящее соединение");
		label(46,490,450,18,MUTED,false,"Сначала разрешите входящий вызов.");
		label(46,525,450,18,MUTED,false,"Затем обновите список и ответьте.");
		label(46,560,450,18,MUTED,false,"Разрешение не включает микрофон.");
		button(24,635,240,"Разрешить",ADMIT,line->ticket,TEAL);
		button(276,635,240,"Отклонить",DECLINE,line->ticket,PINK);
		return;
	}
	if (!a->known) label(26,351,485,18,MUTED,false,"Обновите список для управления вызовами");
	else if (!a->count) label(26,351,485,18,MUTED,false,"Активных вызовов нет");
	else if (!a->voice) info(26,351,485,17,AMBER,"Вызовов %u. Нужна одна голосовая линия",a->count);
	else info(26,351,485,19,TEAL,"%s    ·    линия %u",call_title(a->state),a->id);
	if (a->count) {
		box(24,393,492,253,24,PAPER);
		label(46,435,450,18,MUTED,false,a->ims?"Голосовой вызов IMS":"Мобильный вызов");
		label(46,494,450,30,INK,true,a->voice?call_title(a->state):"Другой тип вызова");
		info(46,552,445,19,MUTED,"SIM %u     ·     Сверяйте состояние вручную",m->slot);
		if (a->incoming) {
			button(24,685,240,"Принять",ANSWER,0,TEAL);
			button(276,685,240,"Отклонить",REJECT,0,PINK);
		} else {
			button(24,685,240,"Тоновый набор",TONE,a->id,PAPER);
			button(276,685,240,"Завершить",HANGUP,a->id,PINK);
		}
	} else {
		box(24,378,492,68,15,PAPER);
		number_view(40,412,332,m->digits,m->reveal);
		key(382,380,132,64,PALE,TEAL,17,m->reveal?"Скрыть":"Показать",REVEAL,0);
		const char *const keys[]={"1","2","3","4","5","6","7","8","9","+","0","Стереть"};
		for (int i=0;i<12;i++) {
			unsigned v0=i==9?10:i==10?0:(unsigned)i+1;
			key(24+(i%3)*167,459+(i/3)*63,158,55,PAPER,INK,i==11?18:26,keys[i],i==11?ERASE:DIGIT,v0);
		}
		button(24,714,240,"Позвонить",DIAL,0,TEAL);
		button(276,714,240,line->watching?"Ожидание":"Уведомления",WATCH,0,PAPER);
	}
	label(26,821,319,22,INK,true,"Звук вызова");
	key(343,793,173,55,PALE,TEAL,17,"Статус звука",AUDIO,0);
	if (v->known && v->talking)
		info(27,870,480,17,TEAL,"Звук SIM %u     ·     Микрофон %s",v->slot,v->muted?"отключён":"активен");
	else if (v->known)
		info(27,870,480,17,v->error || v->uncertain?RED:MUTED,"Тракт   %s     ·     Готовность %s",v->state,v->ready?"да":"нет");
	else label(27,870,482,17,MUTED,false,"Проверьте состояние перед запуском звука");
	button(24,895,240,"Подготовить",PREPARE,0,PAPER);
	button(276,895,240,"Включить",TALK,a->id,PAPER);
	button(24,970,240,v->muted?"Снять заглушение":"Выкл. микрофон",v->muted?UNMUTE:MUTE,0,PAPER);
	button(276,970,240,"Остановить",QUIET,0,PINK);
}

static const char *message_state(const char *s)
{
	static const struct { const char *key, *text; } entries[]={
		{"waiting","Сборка"},{"ready","Открыть"},{"expired","Истекло время"},
		{"conflict","Конфликт"},{"uncertain","Неизвестно"},{"refused","Отказ"},
		{"partial","Часть принята"},{"accepted","Принято модемом"},{"delivered","Доставлено"}
	};
	for (unsigned i=0;i<sizeof(entries)/sizeof(entries[0]);i++)
		if (!strcmp(s,entries[i].key)) return entries[i].text;
	return "Нет статуса";
}

static void sms_page(void)
{
	struct model *m=state;
	const struct mailbox *b=&m->mail;
	if (m->reading) {
		subhead("Сообщение","Скрыть",SMS_BACK);
		box(24,351,492,570,21,PAPER);
		for (int i=0;i<READ_STEP && (unsigned)(m->offset+i)<m->line_count;i++)
			label(42,379+i*31,456,21,INK,false,m->lines[m->offset+i]);
		pager(950,(int)m->line_count,READ_STEP);
		return;
	}
	subhead("Сообщения","Статус SMS",SMS_STATUS);
	box(24,350,492,111,18,PAPER);
	label(43,383,450,23,b->failed?RED:b->enabled?TEAL:INK,true,!b->known?"Проверьте состояние SMS":
		b->failed?"Нужна проверка в ACM":b->enabled?"SMS включены":"SMS отключены");
	if (b->known)
		info(43,426,450,17,MUTED,"Приём  %s     ·     Отправка  %s",b->receiving?"да":"нет",b->sending?"да":"нет");
	else label(43,426,450,17,MUTED,false,"Список хранится только в памяти службы");
	button(24,476,240,b->enabled?"Отключить":"Включить",b->enabled?SMS_DISABLE:SMS_ENABLE,0,PAPER);
	button(276,476,240,"Обновить список",SMS_LIST,0,PAPER);
	if (!b->list_valid || !b->count) {
		label(30,637,478,24,INK,true,b->list_valid?"Сообщений нет":"Сообщения ещё не прочитаны");
		label(30,687,478,18,MUTED,false,"Выберите «Обновить список».");
		label(30,731,478,18,MUTED,false,"Номера отправителей скрыты.");
	} else {
		for (unsigned i=0;i<MAIL_STEP && (unsigned)m->offset+i<b->count;i++) {
			const struct letter *d=&b->list[m->offset+i];
			char row[108];
			snprintf(row,sizeof(row),"%s  #%u     ·     %s",d->incoming?"Входящее":"Исходящее",
				d->id,message_state(d->state));
			key(24,556+(int)i*60,492,54,d->ready?PALE:PAPER,d->ready?TEAL:INK,18,
			    row,d->ready?SMS_READ:NONE,d->id);
		}
		pager(864,(int)b->count,MAIL_STEP);
	}
	button(24,957,309,"Написать SMS",SMS_SEND,0,TEAL);
	button(345,957,171,"Через ACM",SMS_SEND,ACM_INPUT,PAPER);
}

static void data_page(void)
{
	struct model *m=state;
	const struct internet *d=&m->net;
	subhead("Передача данных","Статус IP",DATA_STATUS);
	if (m->md.ccif_only) {
		box(24,357,492,215,20,SAND);
		label(45,402,450,23,AMBER,true,"Доступен только CCIF");
		label(45,460,451,19,AMBER,false,"Команды модема доступны без IP.");
		label(45,509,451,19,AMBER,false,"Для интернета требуется допуск DMA.");
		info(28,627,480,19,INK,"Проверка DMA   %s     ·     Код   %d",m->md.dma,m->md.dma_error);
		return;
	}
	box(24,353,492,213,23,PAPER);
	label(44,394,452,24,d->active?TEAL:INK,true,!d->known?"Проверьте состояние IP":
		d->uncertain?"Требуется проверка в ACM":d->active?"Адрес настроен":
		d->used?"Сеанс неактивен":"Пакетный сеанс закрыт");
	if (d->used) {
		info(44,450,452,18,MUTED,"SIM %u   ·   IPv4 %s   ·   IPv6 %s   ·   DNS %s",d->slot,
			d->v4?"да":"нет",d->v6?"да":"нет",d->dns?"да":"нет");
	}
	label(44,518,452,18,MUTED,false,"Доступ к интернету отдельно не проверялся.");
	pair(587,"Разрешить",ALLOW,"Запретить",DISALLOW);
	label(27,695,479,19,INK,true,"Семейство адресов");
	for (unsigned i=0;i<4;i++)
		key(24+(int)i*125,728,117,64,m->family==i?INK:PAPER,m->family==i?PAPER:INK,
			19,family_name(i),FAMILY,i);
	button(24,824,310,"Подключить",UP,m->family,TEAL);
	button(346,824,170,"Через ACM",UP,m->family|ACM_INPUT,PAPER);
	button(24,905,492,"Отключить данные",DOWN,0,PINK);
	label(27,1003,485,17,m->md.eea?AMBER:MUTED,false,m->md.eea?
		"Ручной запуск EEA. Возможна тарификация.":"Строгий допуск DMA. Возможна тарификация.");
}

static void confirmation(void)
{
	struct model *m=state;
	struct action a=m->confirm;
	const char *line1="Команду получит служба телефона.";
	const char *line2="Проверьте выбор перед продолжением.";
	bool warning=false;
	char buf[112]={0};
	switch (a.op) {
	case ENABLE:
		line1="Радио второй SIM отключится.";
		line2="Связь на втором слоте может прерваться.";
		warning=true; break;
	case BOTH:
		line1="Включится радио обоих слотов.";
		line2="Возможна регистрация в роуминге.";
		break;
	case OFF:
		line1="Отключится радио обоих слотов.";
		line2="Вызовы и интернет могут прерваться.";
		warning=true; break;
	case DIAL:
		line1="Проверьте последние цифры номера.";
		line2="Возможна плата за вызов.";
		break;
	case WATCH:
		line1="Подключить ранние уведомления о вызовах.";
		line2="Нужно будет вручную разрешить звонок."; break;
	case ADMIT:
		line1="Показать поступивший звонок.";
		line2="Ответ и микрофон требуют отдельного действия."; break;
	case DECLINE: line1="Входящий запрос будет отклонён."; warning=true; break;
	case ANSWER: line1="Входящий вызов будет принят."; break;
	case REJECT: line1="Вызов будет отклонён."; warning=true; break;
	case HANGUP:
		snprintf(buf,sizeof(buf),"Завершится вызов на линии %u.",a.arg);
		line1=buf; warning=true; break;
	case TALK:
		line1="Включатся микрофон и разговорный динамик.";
		line2="Проверьте звук с собеседником.";
		break;
	case PREPARE: line1="Будет подготовлен звуковой тракт."; break;
	case TONE:
		line1="Введите один символ на следующем экране.";
		line2="Сигнал будет передан собеседнику.";
		break;
	case UNMUTE:
		line1="Снимется заглушение микрофона и звука.";
		line2="Собеседник сможет вас слышать.";
		break;
	case QUIET: line1="Остановится звук. Вызов останется."; break;
	case SMS_ENABLE:
		line1="Служба начнёт принимать SMS в память.";
		line2="Сообщения исчезнут при остановке службы.";
		break;
	case SMS_SEND:
		line1=requires_acm(a)?"Номер и текст введите в консоли ACM.":"Введите адресата и текст на экране.";
		line2="Отправку подтвердите отдельно словом SEND.";
		break;
	case SMS_READ:
		line1="Текст появится на экране на 20 секунд.";
		line2="Убедитесь, что рядом нет посторонних.";
		break;
	case UP:
		snprintf(buf,sizeof(buf),"Режим %s. Ввод APN %s.",family_name(m->family),
			requires_acm(a)?"через ACM":"на экране");
		line1=buf; line2=m->md.eea?"Ручной режим EEA. Возможна тарификация.":"Могут измениться маршруты и DNS.";
		break;
	case DOWN:
		line1="Активное IP-соединение будет закрыто.";
		warning=true; break;
	case DISALLOW: line1="Передача данных может прекратиться."; break;
	case ALLOW: line1="Передача данных может тарифицироваться."; break;
	case SET_MODE:
		for (unsigned i=0;i<m->mode_count;i++) {
			if (m->modes[i].id!=a.arg) continue;
			snprintf(buf,sizeof(buf),"ID %u   ·   %s",a.arg,mode_name(m->modes[i].rat));
		}
		line1=buf; line2="Возможен перерыв связи.";
		break;
	case MANUAL:
		snprintf(buf,sizeof(buf),"Технология %s. Введите MCC и MNC.",tech_name(m->tech));
		line1=buf; line2="Возможен перерыв связи или роуминг.";
		break;
	case AUTO:
		line1="Модем сам выберет оператора.";
		line2="Возможен перерыв связи или роуминг.";
		break;
	default: break;
	}
	box(0,0,CANVAS_W,CANVAS_H,0,DEEP);
	label(31,102,479,19,MINT,true,"ПОДТВЕРЖДЕНИЕ");
	label(30,169,480,33,PAPER,true,action_name(a.op));
	box(24,251,492,320,24,PAPER);
	if (a.op==BOTH || a.op==OFF)
		label(46,307,450,24,INK,true,"SIM 1  +  SIM 2");
	else info(46,307,446,24,INK,"SIM %u    ·    %s",m->slot,card_title(&m->radio.line[m->slot-1]));
	if (a.op==DIAL) number_view(46,366,443,m->digits,m->reveal);
	label(46,440,442,19,INK,false,line1);
	label(46,506,442,19,INK,false,line2);
	label(31,676,473,21,MINT,true,"Удерживайте кнопку одну секунду");
	label(31,724,473,18,PAPER,false,"Отпустите её, когда полоска заполнится.");
	info(31,803,475,19,PAPER,"На подтверждение осталось %lld с",(long long)((m->expires-frame+999)/1000));
	key(24,896,492,95,warning?PINK:MINT,warning?RED:INK,23,action_name(a.op),EXECUTE,0);
	key(24,1023,492,84,DARK,PAPER,23,"Отмена",CANCEL,0);
}

/* Complete fragments only. Text is never copied into the general status. */
static void fragment(const char *s, unsigned start, unsigned len, char *dest)
{
	unsigned n=0;
	while (start-- && *s) s+=unit_size((unsigned char)*s);
	while (len-- && *s) {
		unsigned k=unit_size((unsigned char)*s);
		memcpy(dest+n,s,k);
		n+=k;
		s+=k;
	}
	dest[n]=0;
}

static void keyboard(void)
{
	struct model *m=state;
	struct input *e=&m->input;
	static const char *const names[]={"","Получатель","Текст SMS","Отправка SMS","Точка доступа","Код оператора","Тоновый набор"};
	const char *hint="", *line1=e->prompt==SEND_WORD?e->body:e->text;
	unsigned count=unit_count(e->text), full=unit_count(line1);
	bool text=e->prompt==APN || e->prompt==MESSAGE;
	char chunk[124];
	box(0,0,CANVAS_W,CANVAS_H,0,BG);
	info(26,56,410,18,TEAL,"SIM %u    /    Закрытый ввод",m->slot);
	label(25,112,490,34,INK,true,names[e->prompt]);
	switch (e->prompt) {
	case DESTINATION: hint="До 15 цифр. Плюс допустим в начале."; break;
	case MESSAGE: hint="Одна строка UTF-8 до 511 байт."; break;
	case SEND_WORD: hint="Введите SEND. Возможна плата за каждую часть."; break;
	case APN: hint="Введите APN, полученный от оператора."; break;
	case PLMN: hint="Введите 5 или 6 цифр MCC и MNC подряд."; break;
	case TONE_DIGIT: hint="Один сигнал на активной линии."; break;
	default: break;
	}
	label(26,167,488,18,MUTED,false,hint);
	box(24,204,492,298,21,PAPER);
	if (e->prompt==SEND_WORD) {
		number_view(42,242,253,e->to,m->reveal);
		info(330,242,165,17,INK,"Частей   %u",e->parts);
	} else info(42,242,449,17,MUTED,"Символов   %u     ·     Байт   %zu",count,strlen(e->text));
	if (m->reveal) {
		unsigned base=e->offset*100;
		if (e->prompt!=SEND_WORD) base=full>100?full-100:0;
		for (unsigned j=0;j<4 && base+25*j<full;j++) {
			fragment(line1,base+25*j,25,chunk);
			label(42,286+30*(int)j,454,21,INK,false,chunk);
			erase(chunk,sizeof(chunk));
		}
	} else label(42,314,450,20,MUTED,false,full?"Ввод скрыт":"Ожидание ввода");
	if (e->prompt==SEND_WORD) {
		info(42,425,230,18,INK,"Подтверждение   %u/4",count);
		if (m->reveal && full>100) {
			key(280,400,99,54,PALE,TEAL,16,"Назад",e->offset?PAGE_BACK:NONE,0);
			key(389,400,104,54,PALE,TEAL,16,"Далее",(e->offset+1)*100<full?PAGE_NEXT:NONE,0);
		}
	}
	if (text) {
		key(24,517,89,55,e->layout==0?INK:PAPER,e->layout==0?PAPER:INK,17,"ABC",LANG,0);
		if (e->prompt==MESSAGE)
			key(119,517,89,55,e->layout==1?INK:PAPER,e->layout==1?PAPER:INK,17,"АБВ",LANG,1);
		key(214,517,89,55,e->layout==2?INK:PAPER,e->layout==2?PAPER:INK,17,"123",LANG,2);
		key(309,517,89,55,PAPER,INK,18,e->caps?"Строчн.":"Прописн.",CAPS,0);
	}
	key(402,517,114,55,PALE,TEAL,17,m->reveal?"Скрыть":"Показать",REVEAL_TEXT,0);
	for (unsigned r=0;r<4;r++) {
		const char *s=row_keys(e,r);
		unsigned n=unit_count(s);
		if (!n) continue;
		int width=510/(int)n;
		for (unsigned i=0;i<n;i++) {
			char k[6]={0};
			unsigned len=unit_size((unsigned char)*s);
			memcpy(k,s,len);
			key((540-width*(int)n)/2+(int)i*width,592+(int)r*72,width-5,64,PAPER,INK,22,
				*k==' '?"Пробел":k,KEY,r*16+i);
			s+=len;
		}
	}
	key(24,900,221,62,PAPER,INK,19,"Удалить символ",BACKSPACE,0);
	label(260,931,255,16,MUTED,false,"Удерживайте 1 секунду");
	const char *verb=e->prompt==SEND_WORD?"Отправить SMS":e->prompt==APN?"Подключить":
		e->prompt==PLMN?"Выбрать оператора":e->prompt==TONE_DIGIT?"Передать сигнал":"Продолжить";
	key(24,986,492,85,TEAL,PAPER,22,verb,input_ready(e)?ACCEPT_TEXT:NONE,0);
	button(24,1100,492,"Отменить ввод",CANCEL_TEXT,0,PAPER);
}

static void busy(void)
{
	struct model *m=state;
	box(0,0,540,1230,0,DEEP);
	info(29,405,490,20,MINT,"SIM %u    /    Выполняется",m->slot);
	label(29,479,490,30,PAPER,true,action_name(m->pending.op));
	bool acm=requires_acm(m->pending) && !m->precheck;
	label(29,583,482,19,PAPER,false,acm?"Следуйте приглашениям в консоли ACM.":"Ожидание ответа локальной службы.");
	label(29,639,482,19,PAPER,false,acm?"Ввод в терминале скрыт.":"Не повторяйте запрос.");
	label(29,850,482,17,MINT,false,"Закрытие панели не отменяет команды модема.");
}

void render(cairo_t *ctx, struct model *m, int w, int h, int64_t now)
{
	double sx=w/(double)CANVAS_W, sy=h/(double)CANVAS_H;
	double s=sx<sy?sx:sy;
	c=ctx;
	state=m;
	frame=now;
	m->nbuttons=0;
	cairo_save(c);
	rgb(DEEP);
	cairo_paint(c);
	cairo_translate(c,(w-CANVAS_W*s)*.5,(h-CANVAS_H*s)*.5);
	cairo_scale(c,s,s);
	box(0,0,CANVAS_W,CANVAS_H,0,BG);
	if (m->input.prompt) keyboard();
	else if (m->confirm.op) confirmation();
	else if (m->pending.op && m->pending.op!=STATUS) busy();
	else {
		heading();
		if (!available(m)) diagnostic();
		else switch (m->page) {
		case MOBILE: mobile_page(); break;
		case CALLS: calls_page(); break;
		case SMS: sms_page(); break;
		case DATA: data_page(); break;
		}
		navigation();
	}
	cairo_restore(c);
	m->dirty=false;
	c=NULL;
	state=NULL;
}
