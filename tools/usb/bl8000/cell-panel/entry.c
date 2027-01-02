// SPDX-License-Identifier: GPL-2.0-only
/* Private on-screen terminal. Every character, including any explicit
 * confirmation word, must come from the operator. No pseudo input scripts. */
#define _GNU_SOURCE
#include "panel.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

void close_private(struct child *c)
{
	if (c->tty>=3)
		close(c->tty);
	c->tty = -1;
	c->expected = NO_PROMPT;
	erase(c->prompt_text,sizeof(c->prompt_text));
}

int private_tty(struct child *c, enum operation op)
{
	char path[80];
	struct termios t;
	struct stat st;
	int slave = -1;

	c->tty = posix_openpt(O_RDWR|O_NOCTTY|O_NONBLOCK|O_CLOEXEC);
	if (c->tty < 3 || grantpt(c->tty) || unlockpt(c->tty) ||
	    ptsname_r(c->tty,path,sizeof(path)) || strncmp(path,"/dev/pts/",9))
		goto bad;
	slave = open(path,O_RDWR|O_NOCTTY|O_CLOEXEC|O_NOFOLLOW);
	if (slave<3 || fstat(slave,&st) || st.st_uid || !S_ISCHR(st.st_mode) ||
	    fchmod(slave,0600) || tcgetattr(slave,&t))
		goto bad;
	t.c_lflag &= ~(ISIG|ECHO|ECHONL);
	t.c_lflag |= ICANON;
	t.c_iflag &= ~(IXON|ICRNL);
	if (tcsetattr(slave,TCSAFLUSH,&t))
		goto bad;
	c->expected = op==UP ? APN : op==MANUAL ? PLMN : op==TONE ? TONE_DIGIT : DESTINATION;
	return slave;
bad:
	if (slave>=0) close(slave);
	close_private(c);
	return -1;
}

static bool prompt_match(struct model *m, struct child *c)
{
	struct input *e = &m->input;
	const char *p = c->prompt_text;
	switch (c->expected) {
	case DESTINATION: return !strcmp(p,"Destination ");
	case MESSAGE: return !strcmp(p,"Text (one UTF-8 line) ");
	case APN: return !strcmp(p,"APN ");
	case TONE_DIGIT: return !strcmp(p,"Tone (one digit, * or #): ");
	case PLMN: return !strcmp(p,"Operator MCC+MNC (5 or 6 digits) ");
	case SEND_WORD:
		for (unsigned i=1;i<=16;i++) {
			char exact[128];
			snprintf(exact,sizeof(exact),
				"SIM %u, %u SMS part(s), carrier rates may apply. Type SEND to confirm ",
				m->slot,i);
			if (!strcmp(p,exact)) {
				e->parts=i;
				return true;
			}
		}
		return false;
	default: return false;
	}
}

/* Accept one manually completed line after the recognised, current prompt. */
static int input_line(struct model *m, struct child *c)
{
	struct input *e = &m->input;
	size_t len = strlen(e->text);
	char line[ENTRY_CAP+1];
	ssize_t sent;
	if (!input_ready(e) || c->expected!=e->prompt || len>=ENTRY_CAP)
		return -1;
	memcpy(line,e->text,len);
	line[len++]='\n';
	sent = write(c->tty,line,len);
	erase(line,sizeof(line));
	if (sent != (ssize_t)len)
		return -1;
	if (e->prompt==DESTINATION) {
		memcpy(e->to,e->text,len);
		c->expected = MESSAGE;
	} else if (e->prompt==MESSAGE) {
		memcpy(e->body,e->text,len);
		c->expected = SEND_WORD;
	} else {
		c->expected = NO_PROMPT;
		erase(e,sizeof(*e));
	}
	e->prompt = NO_PROMPT;
	erase(e->text,sizeof(e->text));
	e->submit = false;
	e->caps = false;
	e->layout = 0;
	m->reveal = false;
	m->dirty = true;
	return 0;
}

int feed_terminal(struct model *m, struct child *c)
{
	size_t n;
	ssize_t got;
	struct input *e = &m->input;
	if (c->tty<3 || !c->pid || c->expected==NO_PROMPT)
		return 0;
	if (e->cancel)
		return -1;
	if (e->prompt)
		return e->submit ? input_line(m,c) : 0;
	n = strlen(c->prompt_text);
	if (n>=sizeof(c->prompt_text)-1)
		return -1;
	got = read(c->tty,c->prompt_text+n,sizeof(c->prompt_text)-n-1);
	if (got<0 && (errno==EAGAIN || errno==EINTR || errno==EIO))
		return 0;
	if (got<=0 || memchr(c->prompt_text+n,'\0',(size_t)got))
		return -1;
	c->prompt_text[n+(size_t)got] = 0;
	if (prompt_match(m,c)) {
		erase(c->prompt_text,sizeof(c->prompt_text));
		e->prompt=c->expected;
		m->reveal = false;
		m->reveal_until = 0;
		m->dirty = true;
	}
	return 0;
}
