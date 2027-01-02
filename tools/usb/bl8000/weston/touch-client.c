// SPDX-License-Identifier: GPL-2.0-only
/* Full-screen wl_touch proof for the private BL8000 RAM kit.
 * No evdev access, screen capture, file-backed traces or terminal input. */
#define _GNU_SOURCE
#include "../cell-panel/wayland-min.h"
#include "../cell-panel/cairo-min.h"
#include "touch-stats.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define RUNTIME "/run/bl8000-west/runtime"
#define DISPLAY_NAME "bl8000-test"
#define SCALE 2
#define PITCH (4 * SCALE * CANVAS_W)
#define BYTES (PITCH * SCALE * CANVAS_H)
#define TURN 6.283185307179586

extern const struct wl_interface wl_callback_interface;
extern void wl_proxy_destroy(obj *);
extern void cairo_set_source_surface(cairo_t *, cairo_surface_t *, double, double);

struct buffer {
	obj *object;
	unsigned char *pixels;
	bool busy;
};

struct app {
	struct stats counters;
	struct wl_display *display;
	obj *compositor, *shm, *base, *seat, *touch, *surface, *shell, *window;
	obj *callback;
	uint32_t seat_id;
	struct buffer image[2];
	cairo_surface_t *trail;
	cairo_t *pen;
	unsigned armed_up, seconds;
	int64_t ready_ms, last_ms;
	bool configured, dirty;
};

static volatile sig_atomic_t stopping;

static void interrupt(int signal_number)
{
	(void)signal_number;
	stopping = 1;
}

static int64_t now_ms(void)
{
	struct timespec t;

	if (clock_gettime(CLOCK_MONOTONIC, &t))
		return -1;
	return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static bool trusted(void)
{
	const char *runtime = getenv("XDG_RUNTIME_DIR");
	const char *display = getenv("WAYLAND_DISPLAY");
	struct stat st;

	return !getuid() && !geteuid() && runtime && !strcmp(runtime, RUNTIME) &&
	       display && !strcmp(display, DISPLAY_NAME) &&
	       !getenv("WAYLAND_SOCKET") && !getenv("WAYLAND_DEBUG") &&
	       !lstat(RUNTIME, &st) && S_ISDIR(st.st_mode) &&
	       !st.st_uid && !(st.st_mode & 0077) &&
	       !lstat(RUNTIME "/" DISPLAY_NAME, &st) && S_ISSOCK(st.st_mode) && !st.st_uid;
}

static const unsigned colors[] = { 0x64efc2, 0xffbc64, 0x7ecbff, 0xf699cd };

static void ink(cairo_t *c, unsigned rgb)
{
	cairo_set_source_rgb(c, (rgb >> 16) / 255., (rgb >> 8 & 255) / 255.,
			     (rgb & 255) / 255.);
}

static void box(cairo_t *c, double x, double y, double w, double h, double r,
		unsigned rgb)
{
	ink(c, rgb);
	cairo_new_path(c);
	cairo_arc(c, x+w-r, y+r, r, 3*TURN/4, TURN);
	cairo_arc(c, x+w-r, y+h-r, r, 0, TURN/4);
	cairo_arc(c, x+r, y+h-r, r, TURN/4, TURN/2);
	cairo_arc(c, x+r, y+r, r, TURN/2, 3*TURN/4);
	cairo_close_path(c);
	cairo_fill(c);
}

static void dot(cairo_t *c, int x, int y, int radius, unsigned rgb)
{
	ink(c, rgb);
	cairo_new_path(c);
	cairo_arc(c, x, y, radius, 0, TURN);
	cairo_fill(c);
}

static void label(cairo_t *c, int x, int y, int size, unsigned rgb, bool strong,
		  const char *s)
{
	ink(c, rgb);
	cairo_select_font_face(c, "DejaVu Sans", CAIRO_FONT_SLANT_NORMAL,
			       strong ? CAIRO_FONT_WEIGHT_BOLD : CAIRO_FONT_WEIGHT_NORMAL);
	cairo_set_font_size(c, size);
	cairo_move_to(c, x, y);
	cairo_show_text(c, s);
}

static void counter(cairo_t *c, int x, const char *title, unsigned count)
{
	char s[32];

	snprintf(s, sizeof(s), "%u", count);
	label(c, x, 1086, 16, 0x93b9c1, false, title);
	label(c, x, 1131, count > 9999 ? 24 : 32, 0xf1fbff, true, s);
}

static void render_ui(struct app *a, cairo_t *c)
{
	const struct stats *s = &a->counters;
	unsigned tone = s->drags ? 0x64efc2 : 0xfec87e;
	char time_left[32];

	cairo_scale(c, SCALE, SCALE);
	ink(c, 0x091d28);
	cairo_paint(c);
	label(c, 30, 49, 16, 0x64efc2, true, "BL8000    /    WAYLAND");
	snprintf(time_left, sizeof(time_left), "%u с", a->seconds);
	box(c, 428, 22, 82, 42, 20, 0x16424b);
	label(c, 447, 50, 19, 0xe2fff6, true, time_left);
	label(c, 28, 92, 34, 0xf3f9fb, true, "Проверка касаний");
	label(c, 30, 124, 18, 0xc9dfe6, false, "Проведите линию по сетке и отпустите палец.");
	box(c, GRID_X, GRID_Y, GRID_W, GRID_H, 24, 0x22505b);
	box(c, GRID_X+2, GRID_Y+2, GRID_W-4, GRID_H-4, 22, 0x0e303d);
	for (int y = 163; y < 1020; y += 37)
		for (int x = 48; x <= 492; x += 37)
			dot(c, x, y, 2, 0x285562);
	if (!s->down)
		label(c, 135, 597, 22, 0x9bc4cb, false, "Здесь появится линия");
	counter(c, 31, "Нажатия", s->down);
	counter(c, 192, "Движения", s->motion);
	counter(c, 373, "Отпускания", s->up);
	box(c, 28, 1161, CANVAS_W - 56, 45, 16, 0x123441);
	dot(c, 51, 1183, 6, tone);
	label(c, 71, 1190, 18, tone, true, !s->down ? "Жду касания" :
	      s->active ? "Палец на экране" :
	      s->drags ? "Штрих получен" : "Нужно провести линию");
	cairo_rectangle(c, GRID_X, GRID_Y, GRID_W, GRID_H);
	cairo_clip(c);
	cairo_surface_flush(a->trail);
	cairo_set_source_surface(c, a->trail, 0, 0);
	cairo_paint(c);
	for (unsigned i = 0; i < TOUCH_SLOTS; ++i) {
		const struct point *p = &s->p[i];

		if (p->used) {
			dot(c, p->x, p->y, 15, 0xf1fbff);
			dot(c, p->x, p->y, 11, colors[p->color]);
		}
	}
}

static void release(void *data, obj *object)
{
	struct buffer *p = data;

	if (p->object == object)
		p->busy = false;
}
static listener buffer_events[] = { (listener)release };

static void presented(void *data, obj *object, uint32_t timestamp)
{
	struct app *a = data;

	(void)timestamp;
	if (a->callback != object) {
		reject(&a->counters, "callback");
		return;
	}
	wl_proxy_destroy(object);
	a->callback = NULL;
	++a->counters.callbacks;
	a->counters.ack_up = a->armed_up;
	if (!a->ready_ms)
		a->ready_ms = now_ms();
}
static listener presentation_events[] = { (listener)presented };

static int allocate(struct app *a, struct buffer *p)
{
	char name[] = RUNTIME "/.touch-XXXXXX";
	int fd = mkostemp(name, O_CLOEXEC);
	obj *pool;

	if (fd < 0)
		return -1;
	if (unlink(name) || ftruncate(fd, BYTES)) {
		close(fd);
		return -1;
	}
	p->pixels = mmap(NULL, BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p->pixels == MAP_FAILED) {
		p->pixels = NULL;
		close(fd);
		return -1;
	}
	pool = create_obj(a->shm, 0, &wl_shm_pool_interface, fd, BYTES);
	close(fd);
	if (!pool)
		return -1;
	p->object = create_obj(pool, 0, &wl_buffer_interface, 0, CANVAS_W * SCALE,
			       CANVAS_H * SCALE, PITCH, 1u);
	release_obj(pool, 1);
	return p->object ? wl_proxy_add_listener(p->object, buffer_events, p) : -1;
}

static int paint(struct app *a)
{
	cairo_surface_t *surface;
	cairo_t *c;
	struct buffer *p = !a->image[0].busy ? a->image : a->image + 1;
	int status;

	if (p->busy || a->callback || !a->dirty || !a->configured)
		return 0;
	if (!p->pixels && allocate(a, p))
		return -1;
	surface = cairo_image_surface_create_for_data(p->pixels, CAIRO_FORMAT_RGB24,
						CANVAS_W * SCALE, CANVAS_H * SCALE, PITCH);
	c = cairo_create(surface);
	render_ui(a, c);
	cairo_surface_flush(surface);
	status = cairo_status(c) || cairo_surface_status(surface) || cairo_status(a->pen);
	cairo_destroy(c);
	cairo_surface_destroy(surface);
	if (status)
		return -1;
	request(a->surface, 8, SCALE);
	request(a->surface, 1, p->object, 0, 0);
	request(a->surface, 2, 0, 0, CANVAS_W, CANVAS_H);
	a->callback = wl_proxy_marshal_flags(a->surface, 3, &wl_callback_interface, 1, 0, NULL);
	if (!a->callback || wl_proxy_add_listener(a->callback, presentation_events, a))
		return -1;
	a->armed_up = a->counters.up;
	request(a->surface, 6);
	p->busy = true;
	a->dirty = false;
	++a->counters.commits;
	return 0;
}

/* wl_fixed is in logical surface units. Permit a contact drifting over
 * an edge, but never index memory or report the original coordinates. */
static int axis(int32_t x, int limit)
{
	return x < 0 ? 0 : x / 256 < limit ? x / 256 : limit - 1;
}

static void down(void *data, obj *dev, uint32_t serial, uint32_t time,
		 obj *surface, int32_t id, int32_t fx, int32_t fy)
{
	struct app *a = data;
	struct point *p;

	(void)serial;
	(void)time;
	if (dev != a->touch || surface != a->surface || !a->configured || !a->counters.commits) {
		reject(&a->counters, "surface");
		return;
	}
	p = finger_down(&a->counters, id, axis(fx, CANVAS_W), axis(fy, CANVAS_H));
	if (p)
		dot(a->pen, p->x, p->y, 9, colors[p->color]);
	a->dirty = true;
}

static void motion(void *data, obj *dev, uint32_t time, int32_t id, int32_t fx, int32_t fy)
{
	struct app *a = data;
	struct point *p = lookup(&a->counters, id);
	int x = axis(fx, CANVAS_W), y = axis(fy, CANVAS_H);
	int old_x, old_y;

	(void)time;
	if (dev != a->touch || !p) {
		reject(&a->counters, "invalid-motion");
		return;
	}
	old_x = p->x;
	old_y = p->y;
	p = finger_motion(&a->counters, id, x, y);
	if (!p)
		return;
	ink(a->pen, colors[p->color]);
	cairo_set_line_width(a->pen, 6);
	cairo_move_to(a->pen, old_x, old_y);
	cairo_line_to(a->pen, x, y);
	cairo_stroke(a->pen);
	dot(a->pen, x, y, 3, colors[p->color]);
	a->dirty = true;
}

static void up(void *data, obj *dev, uint32_t serial, uint32_t time, int32_t id)
{
	struct app *a = data;
	struct point *p = lookup(&a->counters, id);

	(void)serial;
	(void)time;
	if (dev != a->touch || !p) {
		reject(&a->counters, "invalid-up");
		return;
	}
	dot(a->pen, p->x, p->y, 9, colors[p->color]);
	dot(a->pen, p->x, p->y, 4, 0x0e303d);
	finger_up(&a->counters, id);
	a->dirty = true;
}

static void frame(void *data, obj *dev)
{
	struct app *a = data;

	if (dev != a->touch || a->counters.frames >= EVENT_LIMIT)
		reject(&a->counters, "invalid-frame");
	else
		++a->counters.frames;
}

static void cancel(void *data, obj *dev)
{
	struct app *a = data;

	(void)dev;
	touch_cancelled(&a->counters);
}

static listener touch_events[] = {
	(listener)down, (listener)up, (listener)motion, (listener)frame, (listener)cancel
};

static void capabilities(void *data, obj *seat, uint32_t bits)
{
	struct app *a = data;

	if (!(bits & 4U)) {
		if (a->touch)
			reject(&a->counters, "seat-lost");
		return;
	}
	if (a->touch)
		return;
	a->touch = create_obj(seat, 2, &wl_touch_interface);
	if (!a->touch || wl_proxy_add_listener(a->touch, touch_events, a))
		reject(&a->counters, "touch-bind");
}

static void seat_label(void *data, obj *seat, const char *name)
{
	(void)data;
	(void)seat;
	(void)name;
}
static listener seat_events[] = { (listener)capabilities, (listener)seat_label };

static void ping(void *data, obj *base, uint32_t serial)
{
	(void)data;
	request(base, 3, serial);
}
static listener wm_events[] = { (listener)ping };

static obj *bind_global(obj *registry, uint32_t name, const struct wl_interface *what, uint32_t v)
{
	return wl_proxy_marshal_flags(registry, 0, what, v, 0, name, what->name, v, NULL);
}

static void global(void *data, obj *registry, uint32_t name, const char *what, uint32_t version)
{
	struct app *a = data;

	if (!strcmp(what, "wl_compositor") && version >= 3 && !a->compositor)
		a->compositor = bind_global(registry, name, &wl_compositor_interface, 3);
	if (!strcmp(what, "wl_shm") && !a->shm)
		a->shm = bind_global(registry, name, &wl_shm_interface, 1);
	if (!strcmp(what, "xdg_wm_base") && !a->base) {
		a->base = bind_global(registry, name, &xdg_base, 1);
		if (!a->base || wl_proxy_add_listener(a->base, wm_events, a))
			reject(&a->counters, "shell-bind");
	}
	/* Only one seat. v5 deliberately excludes the v6 shape/orientation events. */
	if (!strcmp(what, "wl_seat") && version >= 5) {
		if (a->seat) {
			reject(&a->counters, "ambiguous-seat");
			return;
		}
		a->seat_id = name;
		a->seat = bind_global(registry, name, &wl_seat_interface, 5);
		if (!a->seat || wl_proxy_add_listener(a->seat, seat_events, a))
			reject(&a->counters, "seat-bind");
	}
}

static void removed(void *data, obj *registry, uint32_t name)
{
	struct app *a = data;

	(void)registry;
	if (a->seat && a->seat_id == name)
		reject(&a->counters, "seat-lost");
}
static listener registry_events[] = { (listener)global, (listener)removed };

static void configured(void *data, obj *shell, uint32_t serial)
{
	struct app *a = data;

	request(shell, 4, serial);
	a->configured = true;
	a->dirty = true;
}
static listener shell_events[] = { (listener)configured };

static void resized(void *data, obj *top, int32_t w, int32_t h, struct wl_array *states)
{
	struct app *a = data;

	(void)top;
	(void)states;
	if ((w || h) && (w != CANVAS_W || h != CANVAS_H))
		reject(&a->counters, "geometry");
}

static void closed(void *data, obj *top)
{
	struct app *a = data;

	(void)top;
	reject(&a->counters, "closed");
}
static listener top_events_touch[] = { (listener)resized, (listener)closed };

static int window(struct app *a)
{
	obj *registry;

	a->display = wl_display_connect(DISPLAY_NAME);
	if (!a->display)
		return -1;
	registry = wl_proxy_marshal_flags((obj *)a->display, 1, &wl_registry_interface, 1, 0, NULL);
	if (!registry || wl_proxy_add_listener(registry, registry_events, a) ||
	    wl_display_roundtrip(a->display) < 0 || wl_display_roundtrip(a->display) < 0 ||
	    a->counters.error || !a->compositor || !a->shm || !a->base)
		return -1;
	if (!a->touch) {
		reject(&a->counters, "no-seat-touch");
		return -1;
	}
	a->surface = create_obj(a->compositor, 0, &wl_surface_interface);
	if (!a->surface)
		return -1;
	a->shell = create_obj(a->base, 2, &xdg_surface, a->surface);
	if (!a->shell || wl_proxy_add_listener(a->shell, shell_events, a))
		return -1;
	a->window = create_obj(a->shell, 1, &xdg_top);
	if (!a->window || wl_proxy_add_listener(a->window, top_events_touch, a))
		return -1;
	request(a->window, 2, "BL8000 Touch");
	request(a->window, 3, "local.bl8000.Touch");
	request(a->window, 11, NULL);
	request(a->surface, 6);
	return 0;
}

static int dispatch(struct app *a, int wait_ms)
{
	struct wl_display *d = a->display;
	struct pollfd fd = { .fd = wl_display_get_fd(d), .events = POLLIN };
	int n;

	while (wl_display_prepare_read(d) < 0)
		if (wl_display_dispatch_pending(d) < 0 || stopping)
			return -1;
	if (wl_display_flush(d) < 0) {
		if (errno != EAGAIN) {
			wl_display_cancel_read(d);
			return -1;
		}
		fd.events |= POLLOUT;
	}
	n = poll(&fd, 1, wait_ms);
	if (n > 0 && (fd.revents & POLLIN)) {
		if (wl_display_read_events(d) < 0)
			return -1;
	} else {
		wl_display_cancel_read(d);
	}
	if (n < 0)
		return errno == EINTR ? 0 : -1;
	if (fd.revents & (POLLHUP | POLLERR | POLLNVAL))
		return -1;
	return wl_display_dispatch_pending(d) < 0 ? -1 : 0;
}

static void run(struct app *a)
{
	int64_t begin = now_ms();

	if (begin <= 0 || window(a)) {
		reject(&a->counters, "connect");
		return;
	}
	while (!stopping && !a->counters.error) {
		int64_t now = now_ms();
		unsigned seconds;

		if (now < begin || a->ready_ms < 0 || (!a->ready_ms && now-begin >= 5000)) {
			reject(&a->counters, "first-frame");
			break;
		}
		if (a->ready_ms && now-a->ready_ms >= PASS_MS) {
			/* A gesture at the deadline must be acknowledged or fail.
			 * Drain only callbacks already available, never fake a lift. */
			if (dispatch(a, 0))
				reject(&a->counters, "connection");
			break;
		}
		seconds = (unsigned)((PASS_MS - (a->ready_ms ? now-a->ready_ms : 0) + 999) / 1000);
		if (seconds != a->seconds) {
			a->seconds = seconds;
			a->dirty = true;
		}
		if (a->dirty && !a->callback && now-a->last_ms >= 32) {
			if (paint(a))
				reject(&a->counters, "draw");
			a->last_ms = now;
		}
		if (dispatch(a, a->dirty ? 16 : 80))
			reject(&a->counters, "connection");
	}
	if (stopping)
		reject(&a->counters, "interrupted");
}

int main(int argc, char **argv)
{
	unsigned char *trail = NULL;
	struct app app = { 0 };
	struct stats *s = &app.counters;
	struct rlimit limit = { 0, 0 };
	struct sigaction sa = { .sa_handler = interrupt };
	const char *why;

	(void)argv;
	sigemptyset(&sa.sa_mask);
	if (argc != 1 || setrlimit(RLIMIT_CORE, &limit) || !trusted() ||
	    sigaction(SIGTERM, &sa, NULL) || sigaction(SIGINT, &sa, NULL) ||
	    sigaction(SIGHUP, &sa, NULL) || sigaction(SIGQUIT, &sa, NULL) ||
	    signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
		reject(s, "environment");
		goto done;
	}
	alarm(19);
	trail = calloc((size_t)CANVAS_W * CANVAS_H, 4);
	if (!trail) {
		reject(s, "memory");
		goto done;
	}
	app.trail = cairo_image_surface_create_for_data(trail, 0, CANVAS_W, CANVAS_H, 4 * CANVAS_W);
	app.pen = cairo_create(app.trail);
	if (cairo_status(app.pen))
		reject(s, "draw");
	else
		run(&app);
	cairo_destroy(app.pen);
	cairo_surface_destroy(app.trail);
done:
	if (app.display)
		wl_display_disconnect(app.display);
	for (unsigned i = 0; i < 2; i++)
		if (app.image[i].pixels)
			munmap(app.image[i].pixels, BYTES);
	free(trail);
	alarm(0);
	why = outcome(s);
	printf("touch_probe=%s stage=%s down=%u motion=%u up=%u cancel=%u "
	       "frames=%u peak=%u active=%u drags=%u commits=%u callbacks=%u ack_up=%u\n",
	       why ? "failed" : "ok", why ? why : "complete",
	       s->down, s->motion, s->up, s->cancel, s->frames, s->peak, s->active,
	       s->drags, s->commits, s->callbacks, s->ack_up);
	if (fflush(stdout))
		return 1;
	return why != NULL;
}
