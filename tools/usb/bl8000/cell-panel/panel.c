// SPDX-License-Identifier: GPL-2.0-only
/* Manual, single-user touchscreen client for the temporary BL8000 Weston. */
#define _GNU_SOURCE
#include "wayland-min.h"
#include "cairo-min.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define DISPLAY_NAME "bl8000-test"
#define RUNTIME "/run/bl8000-west/runtime"
#define SCALE 2

struct pixels {
	unsigned char *data;
	size_t size;
	obj *buffer;
	bool busy;
	int w, h;
};
struct app {
	struct model m;
	struct child call;
	struct wl_display *d;
	obj *compositor, *shm, *seat, *touch, *base, *surface, *shell, *top;
	struct pixels p[2];
	int w,h;
	bool configured, failed;
	uint32_t seat_name, down_time;
	int32_t finger;
	int contacts;
	struct action touched;
};

static volatile sig_atomic_t interrupted;

static void stop(int sig)
{
	(void)sig;
	interrupted=1;
}

static bool trusted(void)
{
	struct stat st;
	const char *dir=getenv("XDG_RUNTIME_DIR");
	return dir && !strcmp(dir,RUNTIME) && !getenv("WAYLAND_SOCKET") &&
	       !lstat(RUNTIME,&st) && S_ISDIR(st.st_mode) && !st.st_uid &&
	       !(st.st_mode&0077) && !lstat(RUNTIME "/" DISPLAY_NAME,&st) &&
	       S_ISSOCK(st.st_mode) && !st.st_uid;
}

static bool connected(void)
{
	char buf[32]={0};
	int fd=open("/sys/class/udc/usb0/state",O_RDONLY|O_CLOEXEC);
	if (fd<0) return false;
	ssize_t n=read(fd,buf,sizeof(buf)-1);
	close(fd);
	if (n<=0 || strcmp(buf,"configured\n")) return false;
	fd=open("/sys/class/backlight/bl8000/actual_brightness",O_RDONLY|O_CLOEXEC);
	if (fd<0) return false;
	n=read(fd,buf,sizeof(buf)-1);
	close(fd);
	return n>0 && buf[0]>='1' && buf[0]<='9';
}

static void release_pixels(void *data, obj *b)
{
	struct pixels *p=data;
	if (b!=p->buffer) return;
	p->busy=false;
	/* The compositor released this copy. Erase old screen contents. */
	if (p->data) erase(p->data,p->size);
}
static listener buffer_events[]={(listener)release_pixels};

static void unmap_pixels(struct pixels *p)
{
	if (p->data) {
		erase(p->data,p->size);
		munmap(p->data,p->size);
	}
	memset(p,0,sizeof(*p));
}

/* Allocate unlinked RAM files. Never truncate or reuse the front buffer. */
static int allocate_pixels(struct app *a, struct pixels *p, int w, int h)
{
	char path[]=RUNTIME "/.cell-XXXXXX";
	int fd=mkostemp(path,O_CLOEXEC);
	obj *pool;
	if (fd<0) return -1;
	p->w=w; p->h=h;
	p->size=(size_t)w*(size_t)h*4;
	if (unlink(path) || ftruncate(fd,(off_t)p->size)) {
		close(fd);
		return -1;
	}
	p->data=mmap(NULL,p->size,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
	if (p->data==MAP_FAILED) {
		p->data=NULL;
		close(fd);
		return -1;
	}
	pool=create_obj(a->shm,0,&wl_shm_pool_interface,fd,(int32_t)p->size);
	close(fd);
	if (!pool) return -1;
	/* RGB24 Cairo surfaces are native-endian XRGB8888 on this AArch64 target. */
	p->buffer=create_obj(pool,0,&wl_buffer_interface,0,w,h,w*4,1u);
	release_obj(pool,1);
	if (!p->buffer || wl_proxy_add_listener(p->buffer,buffer_events,p)) return -1;
	return 0;
}

static int paint(struct app *a)
{
	int w=a->w*SCALE, h=a->h*SCALE;
	struct pixels *p=!a->p[0].busy?&a->p[0]:&a->p[1];
	cairo_surface_t *surface;
	cairo_t *ctx;
	int bad;
	if (!a->configured || !a->m.dirty || p->busy) return 0;
	if (p->data && (p->w!=w || p->h!=h)) {
		release_obj(p->buffer,0);
		unmap_pixels(p);
	}
	if (!p->data && allocate_pixels(a,p,w,h)) return -1;
	surface=cairo_image_surface_create_for_data(p->data,CAIRO_FORMAT_RGB24,w,h,w*4);
	ctx=cairo_create(surface);
	render(ctx,&a->m,w,h,clock_ms());
	cairo_surface_flush(surface);
	bad=cairo_status(ctx) || cairo_surface_status(surface);
	cairo_destroy(ctx);
	cairo_surface_destroy(surface);
	if (bad) return -1;
	request(a->surface,8,SCALE);
	request(a->surface,1,p->buffer,0,0);
	request(a->surface,2,0,0,a->w,a->h);
	request(a->surface,6);
	p->busy=true;
	return 0;
}

static int key_at(struct app *a, int32_t x, int32_t y)
{
	double sx=a->w/(double)CANVAS_W, sy=a->h/(double)CANVAS_H;
	double k=sx<sy?sx:sy;
	return hit(&a->m,(int)((x/256.-(a->w-k*CANVAS_W)*.5)/k),
		   (int)((y/256.-(a->h-k*CANVAS_H)*.5)/k));
}

static void clear_press(struct app *a)
{
	a->m.pressed=-1;
	a->m.pressed_at=0;
	a->touched=(struct action){0};
	a->m.dirty=true;
}

static void down(void *data, obj *touch, uint32_t serial, uint32_t time, obj *surface,
		 int32_t id, int32_t x, int32_t y)
{
	struct app *a=data;
	struct model *m=&a->m;
	int64_t now=clock_ms();
	(void)touch; (void)serial;
	if (++a->contacts!=1 || surface!=a->surface || !a->configured ||
	    m->dirty || now<m->repeat_block || (m->pending.op && !m->input.prompt)) {
		clear_press(a);
		return;
	}
	a->finger=id;
	a->down_time=time;
	m->pressed=key_at(a,x,y);
	if (m->pressed<0) return;
	a->touched=m->buttons[m->pressed].action;
	m->pressed_at=now;
	m->dirty=true;
}

static void up(void *data, obj *touch, uint32_t serial, uint32_t time, int32_t id)
{
	struct app *a=data;
	struct model *m=&a->m;
	int64_t now=clock_ms();
	(void)touch; (void)serial;
	if (a->contacts>0 && --a->contacts==0 && id==a->finger &&
	    m->pressed>=0 && (unsigned)m->pressed<m->nbuttons) {
		struct action tap=m->buttons[m->pressed].action;
		bool hold=tap.op==EXECUTE || tap.op==ACCEPT_TEXT;
		if (tap.op==a->touched.op && tap.arg==a->touched.arg &&
		    (!hold || (uint32_t)(time-a->down_time)>=CONFIRM_MS) &&
		    now-m->pressed_at<6000 && now>=m->repeat_block && !interrupted &&
		    (!hold || connected()))
			choose(m,tap,now);
	}
	clear_press(a);
}

static void motion(void *data, obj *touch, uint32_t time, int32_t id, int32_t x, int32_t y)
{
	struct app *a=data;
	(void)touch; (void)time;
	if (id!=a->finger || a->m.pressed!=key_at(a,x,y))
		clear_press(a);
}

static void touch_frame(void *data, obj *touch) { (void)data; (void)touch; }
static void cancel(void *data, obj *touch)
{
	struct app *a=data;
	(void)touch;
	a->contacts=0;
	clear_press(a);
}
static listener touch_events[]={(listener)down,(listener)up,(listener)motion,
	(listener)touch_frame,(listener)cancel};

static void capabilities(void *data, obj *seat, uint32_t caps)
{
	struct app *a=data;
	if (caps & 4u) {
		if (a->touch) return;
		a->touch=create_obj(seat,2,&wl_touch_interface);
		if (!a->touch || wl_proxy_add_listener(a->touch,touch_events,a))
			a->failed=true;
	} else if (a->touch) a->failed=true;
}

static void seat_label(void *data, obj *seat, const char *name)
{ (void)data; (void)seat; (void)name; }
static listener seat_events[]={(listener)capabilities,(listener)seat_label};

static void ping(void *data, obj *base, uint32_t serial)
{ (void)data; request(base,3,serial); }
static listener wm_events[]={(listener)ping};

static obj *bind_global(obj *registry, uint32_t name, const struct wl_interface *what, uint32_t v)
{
	return wl_proxy_marshal_flags(registry,0,what,v,0,name,what->name,v,NULL);
}

static void global(void *data, obj *registry, uint32_t name, const char *what, uint32_t version)
{
	struct app *a=data;
	if (!strcmp(what,"wl_compositor") && version>=3 && !a->compositor)
		a->compositor=bind_global(registry,name,&wl_compositor_interface,3);
	if (!strcmp(what,"wl_shm") && !a->shm)
		a->shm=bind_global(registry,name,&wl_shm_interface,1);
	if (!strcmp(what,"xdg_wm_base") && !a->base) {
		a->base=bind_global(registry,name,&xdg_base,1);
		if (!a->base || wl_proxy_add_listener(a->base,wm_events,a)) a->failed=true;
	}
	if (!strcmp(what,"wl_seat") && !a->seat && version>=5) {
		a->seat_name=name;
		a->seat=bind_global(registry,name,&wl_seat_interface,5);
		if (!a->seat || wl_proxy_add_listener(a->seat,seat_events,a)) a->failed=true;
	}
}

static void global_removed(void *data, obj *registry, uint32_t name)
{
	struct app *a=data;
	(void)registry;
	if (a->seat_name==name) a->failed=true;
}
static listener registry_events[]={(listener)global,(listener)global_removed};

static void configured(void *data, obj *shell, uint32_t serial)
{
	struct app *a=data;
	request(shell,4,serial);
	a->configured=true;
	a->m.dirty=true;
}
static listener shell_events[]={(listener)configured};

static void resized(void *data, obj *top, int32_t w, int32_t h, struct wl_array *states)
{
	struct app *a=data;
	(void)top; (void)states;
	if (!w || !h) return;
	if (w<300 || w>900 || h<570 || h>1800 || h<w) {
		a->failed=true;
		return;
	}
	if (a->w!=w || a->h!=h) {
		a->w=w; a->h=h;
		clear_press(a);
	}
}
static void closed(void *data, obj *top)
{
	(void)top;
	((struct app *)data)->m.quit=true;
}
static listener window_events[]={(listener)resized,(listener)closed};

static int window(struct app *a)
{
	obj *registry;
	a->w=CANVAS_W;
	a->h=CANVAS_H;
	a->d=wl_display_connect(DISPLAY_NAME);
	if (!a->d) return -1;
	registry=wl_proxy_marshal_flags((obj *)a->d,1,&wl_registry_interface,1,0,NULL);
	if (!registry || wl_proxy_add_listener(registry,registry_events,a) ||
	    wl_display_roundtrip(a->d)<0 || wl_display_roundtrip(a->d)<0 ||
	    a->failed || !a->compositor || !a->shm || !a->base || !a->touch)
		return -1;
	a->surface=create_obj(a->compositor,0,&wl_surface_interface);
	if (!a->surface) return -1;
	a->shell=create_obj(a->base,2,&xdg_surface,a->surface);
	if (!a->shell || wl_proxy_add_listener(a->shell,shell_events,a)) return -1;
	a->top=create_obj(a->shell,1,&xdg_top);
	if (!a->top || wl_proxy_add_listener(a->top,window_events,a)) return -1;
	request(a->top,2,"BL8000");
	request(a->top,3,"local.bl8000.Telephony");
	request(a->top,11,NULL);
	request(a->surface,6);
	return 0;
}

/* poll() also observes HUP on the controlling ACM instance. Do not read
 * keyboard input here. The foreground phone client alone can consume it. */
static int events(struct app *a, int timeout)
{
	struct wl_display *d=a->d;
	struct pollfd fds[]={{wl_display_get_fd(d),POLLIN,0},{0,0,0},{-1,POLLIN,0},{-1,POLLIN,0}};
	int n;
	if (a->call.pid) {
		fds[2].fd=a->call.fd;
		if (a->call.tty>=3 && !a->m.input.prompt && a->call.expected)
			fds[3].fd=a->call.tty;
	}
	while (wl_display_prepare_read(d)<0)
		if (wl_display_dispatch_pending(d)<0) return -1;
	if (wl_display_flush(d)<0) {
		if (errno!=EAGAIN) { wl_display_cancel_read(d); return -1; }
		fds[0].events|=POLLOUT;
	}
	n=poll(fds,4,timeout);
	if (n>0 && (fds[0].revents&POLLIN)) {
		if (wl_display_read_events(d)<0) return -1;
	} else wl_display_cancel_read(d);
	if (n<0) return errno==EINTR?0:-1;
	if ((fds[0].revents|fds[1].revents)&(POLLHUP|POLLERR|POLLNVAL)) return -1;
	return wl_display_dispatch_pending(d)<0?-1:0;
}

static int loop(struct app *a)
{
	int64_t next=0, previous=0;
	struct model *m=&a->m;
	while (!interrupted && !m->quit && !a->failed) {
		int64_t now=clock_ms();
		if (!now || (!a->configured && now-m->started>7000)) return -1;
		if (now>=next) {
			if (!connected()) return -1;
			next=now+1000;
		}
		/* Do not interrupt a long modem transaction solely because the UI
		 * is idle. A private input prompt retains the short idle limit. */
		bool awaiting_result=a->call.pid && !m->precheck && m->pending.op!=STATUS &&
			!a->call.interactive && !a->call.expected;
		if (!awaiting_result && (now-m->started>=SESSION_MS || now-m->last_touch>=IDLE_MS))
			break;
		if (awaiting_result)
			m->last_touch=now;
		if (a->configured) {
			service(m,&a->call,now);
			if (m->confirm.op && previous/1000!=now/1000) m->dirty=true;
			if (m->pressed>=0 && (a->touched.op==EXECUTE || a->touched.op==ACCEPT_TEXT))
				m->dirty=true;
			if (paint(a)) return -1;
		}
		previous=now;
		if (events(a,m->pressed<0?240:45)) return -1;
	}
	return a->failed || interrupted ? -1 : 0;
}

int main(void)
{
	struct app a={0};
	int ret=-1;
	struct sigaction sa={.sa_handler=stop};
	sigemptyset(&sa.sa_mask);
	if (sigaction(SIGINT,&sa,NULL) || sigaction(SIGTERM,&sa,NULL) ||
	    sigaction(SIGHUP,&sa,NULL) || sigaction(SIGQUIT,&sa,NULL) ||
	    signal(SIGPIPE,SIG_IGN)==SIG_ERR || signal(SIGTSTP,SIG_IGN)==SIG_ERR ||
	    signal(SIGCHLD,SIG_DFL)==SIG_ERR ||
	    !trusted() || !connected() || init_terminal()) {
		fputs("Required local ACM, Weston or display is unavailable.\n",stderr);
		return 1;
	}
	model_begin(&a.m,clock_ms());
	if (!window(&a)) ret=loop(&a);
	if (a.call.pid && operation_changes(a.m.pending.op)) {
		fputs("Command outcome unknown. Check status before any further action.\n",stderr);
		ret=-1;
	}
	drop_client(&a.call);
	finish_terminal();
	if (a.d) wl_display_disconnect(a.d);
	unmap_pixels(&a.p[0]);
	unmap_pixels(&a.p[1]);
	erase(&a,sizeof(a));
	if (ret) fputs("Panel stopped. Check local ACM and Weston.\n",stderr);
	return ret!=0;
}
