// SPDX-License-Identifier: GPL-2.0-only
/* Direct exec only. The client never opens a modem port or an IP socket. */
#define _GNU_SOURCE
#include "panel.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static struct termios saved, original;
static bool panel_active;
static bool hidden;

int64_t clock_ms(void)
{
	struct timespec ts;
	if (clock_gettime(CLOCK_BOOTTIME, &ts))
		return 0;
	return (int64_t)ts.tv_sec*1000 + ts.tv_nsec/1000000;
}

static bool on_console(void)
{
	struct stat gs, in, out;
	return !lstat("/dev/ttyGS0", &gs) && S_ISCHR(gs.st_mode) &&
	       !fstat(0,&in) && S_ISCHR(in.st_mode) && in.st_rdev == gs.st_rdev &&
	       !fstat(2,&out) && S_ISCHR(out.st_mode) && out.st_rdev == gs.st_rdev &&
	       isatty(0) && isatty(2);
}

int init_terminal(void)
{
	const struct rlimit zero = {0,0};
	struct stat st;
	umask(077);
	if (getuid() || geteuid() || !on_console() || !isatty(1) ||
	    lstat("/sbin/phone",&st) || !S_ISREG(st.st_mode) || st.st_uid ||
	    (st.st_mode & 0022) || !(st.st_mode & 0100) ||
	    setrlimit(RLIMIT_CORE,&zero) || prctl(PR_SET_DUMPABLE,0) ||
	    tcgetattr(0,&original))
		return -1;
	/* Keep the terminal quiet even outside explicit prompts. Pending
	 * input must never turn into shell commands after the panel closes. */
	saved=original;
	saved.c_lflag &= ~(ECHO|ECHONL);
	saved.c_lflag |= ICANON;
	if (tcsetattr(0,TCSAFLUSH,&saved))
		return -1;
	panel_active=true;
	return 0;
}

void restore_terminal(void)
{
	if (hidden) {
		if (!tcsetattr(0,TCSAFLUSH,&saved))
			hidden = false;
		fputs("\n", stderr);
	}
}

void finish_terminal(void)
{
	if (panel_active) {
		(void)tcsetattr(0,TCSAFLUSH,&original);
		panel_active=false;
	}
}

static int silence(void)
{
	struct termios t;
	if (hidden || !on_console() || tcgetattr(0,&saved))
		return -1;
	t = saved;
	t.c_lflag &= ~(ECHO|ECHONL);
	t.c_lflag |= ICANON;
	if (tcsetattr(0,TCSAFLUSH,&t))
		return -1;
	hidden = true;
	fputs("\nHidden ACM input. Wait for each prompt. Ctrl-C cancels the panel.\n",stderr);
	return 0;
}

void read_modem(struct model *m)
{
	struct modem md = {0};
	char buf[2048];
	int fd = open("/sys/kernel/bl8000_md/state",O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
	if (fd >= 0) {
		ssize_t n = read(fd,buf,sizeof(buf)-1);
		close(fd);
		if (n > 0 && buf[n-1] == '\n' && !memchr(buf,'\0',(size_t)n)) {
			buf[n] = 0;
			(void)parse_modem(&md,buf);
		}
	}
	if (m->md.ready != md.ready || m->md.session != md.session ||
	    m->md.ccif_only != md.ccif_only || m->md.eea != md.eea)
		m->radio.known = false;
	m->md = md;
}

static ino_t socket_id(void)
{
	struct stat st;
	if (lstat("/run/bl8000/radio.sock",&st) || st.st_uid ||
	    !S_ISSOCK(st.st_mode) || (st.st_mode&0077))
		return 0;
	return st.st_ino;
}

static bool parameters(struct action a, unsigned slot, char **av, char *arg)
{
	static char *const tech[] = {NULL, "gsm", "umts", "lte", "nr"};
	static char *const families[] = {"auto", "v4", "v6", "dual"};
	if (slot < 1 || slot > 2)
		return false;
	av[0] = "/sbin/phone";
	av[3] = slot == 1 ? "1" : "2";
	snprintf(arg, 12, "%u", a.arg);
	switch (a.op) {
	case STATUS:       av[1]="radio"; av[2]="status"; av[3]=NULL; break;
	case PROBE:        av[1]="radio"; av[2]="probe"; break;
	case NETWORK:      av[1]="radio"; av[2]="access"; break;
	case MODES:        av[1]="radio"; av[2]="modes"; break;
	case SET_MODE:     av[1]="radio"; av[2]="mode"; av[4]=arg; return a.arg<=33;
	case MANUAL:
		if (a.arg>=5) return false;
		av[1]="radio"; av[2]="manual"; av[4]=tech[a.arg]; break;
	case AUTO:         av[1]="radio"; av[2]="auto"; break;
	case ENABLE:       av[1]="radio"; av[2]="on"; break;
	case BOTH:         av[1]="radio"; av[2]="on"; av[3]="both"; break;
	case OFF:          av[1]="radio"; av[2]="off"; av[3]=NULL; break;
	case WATCH:        av[1]="call"; av[2]="watch"; break;
	case ADMIT: case DECLINE:
		av[1]="call"; av[2]=a.op==ADMIT?"admit":"decline"; av[4]=arg; return a.arg>0;
	case CALL_LIST:    av[1]="call"; av[2]="list"; break;
	case DIAL:         av[1]="call"; av[2]="dial"; break;
	case ANSWER:       av[1]="call"; av[2]="answer"; break;
	case REJECT:       av[1]="call"; av[2]="reject"; break;
	case TONE:         av[1]="call"; av[2]="tone"; av[4]=arg; return a.arg && a.arg<=255;
	case HANGUP:       av[1]="call"; av[2]="hangup"; av[4]=arg; return a.arg && a.arg<=255;
	case AUDIO:        av[1]="voice"; av[2]="status"; av[3]=NULL; break;
	case PREPARE:      av[1]="voice"; av[2]="prepare"; av[3]=NULL; break;
	case TALK:         av[1]="voice"; av[2]="start"; av[4]=arg; return a.arg && a.arg<=255;
	case MUTE:         av[1]="voice"; av[2]="mute"; av[3]="mic"; break;
	case UNMUTE:       av[1]="voice"; av[2]="mute"; av[3]="off"; break;
	case QUIET:        av[1]="voice"; av[2]="stop"; av[3]=NULL; break;
	case SMS_STATUS:   av[1]="sms"; av[2]="status"; break;
	case SMS_ENABLE:   av[1]="sms"; av[2]="on"; break;
	case SMS_DISABLE:  av[1]="sms"; av[2]="off"; break;
	case SMS_LIST:     av[1]="sms"; av[2]="list"; break;
	case SMS_READ:     av[1]="sms"; av[2]="read"; av[4]=arg; return a.arg>0;
	case SMS_SEND:     av[1]="sms"; av[2]="send"; break;
	case DATA_STATUS:  av[1]="data"; av[2]="status"; av[3]=NULL; break;
	case ALLOW:        av[1]="data"; av[2]="allow"; break;
	case UP:
		a.arg &= ~ACM_INPUT;
		if (a.arg>=4) return false;
		av[1]="data"; av[2]="up"; av[4]=families[a.arg]; break;
	case DOWN:         av[1]="data"; av[2]="down"; break;
	case DISALLOW:     av[1]="data"; av[2]="disallow"; break;
	default: return false;
	}
	return true;
}

static void close_pair(int p[2])
{
	if (p[0] >= 0) close(p[0]);
	if (p[1] >= 0) close(p[1]);
}

int command_start(struct model *m, struct child *c, struct action a, int64_t now)
{
	int out[2] = {-1,-1}, in[2] = {-1,-1};
	char *av[6] = {0}, arg[12];
	char *const env[] = {"PATH=/sbin:/bin:/usr/sbin:/usr/bin","LANG=C.UTF-8",NULL};
	bool interactive = requires_acm(a);
	bool screen = !interactive && (a.op==SMS_SEND || a.op==UP || a.op==MANUAL || a.op==TONE);
	pid_t pid, parent = getpid();

	if (c->pid)
		return -1;
	c->tty = -1;
	if (!parameters(a,m->slot,av,arg) || !m->md.ready)
		return -1;
	if (a.op == TALK && m->call.ims)
		av[2] = "ims";
	c->socket_id = socket_id();
	if (!c->socket_id || (a.op != STATUS && m->radio.socket_id != c->socket_id))
		return -1;
	if (pipe2(out,O_CLOEXEC) || fcntl(out[0],F_SETFL,O_NONBLOCK))
		goto bad;
	if (a.op == DIAL) {
		/* All digits came from the local keypad. No argv, tty, log or file. */
		size_t len = strlen(m->digits);
		const char *digits = m->digits + (m->digits[0]=='+');
		if (!*digits || strspn(digits,"0123456789") != strlen(digits) ||
		    strlen(digits)>15 || pipe2(in,O_CLOEXEC) ||
		    write(in[1],m->digits,len) != (ssize_t)len || write(in[1],"\n",1)!=1)
			goto bad;
		close(in[1]); in[1] = -1;
	}
	if (screen && (in[0]=private_tty(c,a.op))<0)
		goto bad;
	if (interactive && silence())
		goto bad;
	pid = fork();
	if (pid < 0)
		goto bad;
	if (!pid) {
		int nil = open("/dev/null",O_RDWR|O_CLOEXEC);
		if (nil<0 || prctl(PR_SET_PDEATHSIG,SIGTERM) || getppid()!=parent ||
		    (!interactive && (dup2(in[0]>=0?in[0]:nil,0)<0 || dup2(screen ? in[0] : nil,2)<0)) ||
		    dup2(out[1],1)<0)
			_exit(126);
		execve(av[0],av,env);
		_exit(127);
	}
	close_pair(in);
	close(out[1]);
	c->pid = pid;
	c->fd = out[0];
	c->interactive = interactive;
	c->deadline = now + (a.op==SMS_SEND ? 1800000 :
		a.op==STATUS ? 8000 : a.op==UP ? 600000 :
		a.op==MANUAL || a.op==AUTO ? 1210000 : 310000);
	return 0;
bad:
	close_private(c);
	close_pair(out);
	close_pair(in);
	restore_terminal();
	return -1;
}

/* Closing the local client does not undo a command already sent. */
void drop_client(struct child *c)
{
	if (c->pid > 0) {
		kill(c->pid,SIGKILL);
		while (waitpid(c->pid,NULL,0)<0 && errno==EINTR) {}
		close(c->fd);
	}
	close_private(c);
	restore_terminal();
	erase(c,sizeof(*c));
}

/* Return 1 for a complete successful response, 0 when pending, -1 otherwise. */
int command_read(struct child *c, int64_t now)
{
	int state;
	pid_t p;

	if (!c->pid)
		return -1;
	if (now >= c->deadline) {
		drop_client(c);
		return -1;
	}
	for (;;) {
		ssize_t n = read(c->fd,c->reply+c->n,sizeof(c->reply)-c->n);
		if (n<0 && errno==EINTR)
			continue;
		if (n<0 && (errno==EWOULDBLOCK || errno==EAGAIN))
			return 0;
		if (n<0 || (n>0 && (c->n+(size_t)n>MAX_RESPONSE ||
					   memchr(c->reply+c->n,0,(size_t)n)))) {
			drop_client(c);
			return -1;
		}
		if (!n)
			break;
		c->n+=(size_t)n;
	}
	p = waitpid(c->pid,&state,WNOHANG);
	if (!p || (p<0 && errno==EINTR))
		return 0;
	close(c->fd);
	c->pid = 0;
	close_private(c);
	restore_terminal();
	c->reply[c->n] = 0;
	return p>0 && c->socket_id == socket_id() && WIFEXITED(state) && WEXITSTATUS(state)==0 ? 1 : -1;
}
