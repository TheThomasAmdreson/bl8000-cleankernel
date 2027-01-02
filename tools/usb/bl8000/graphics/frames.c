// SPDX-License-Identifier: GPL-2.0-only
/* Send eight controlled wl_shm updates via the private compositor.
 * Only the compositor opens the GPU. wl_callback times pacing, never
 * the physical refresh rate. The supervisor checks DRM receipts too. */
#define _GNU_SOURCE
#include "../cell-panel/wayland-min.h"
#include "../cell-panel/cairo-min.h"
#include <string.h>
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

#define RUNTIME "/run/bl8000-gl/runtime"
#define DISPLAY_NAME "bl8000-gl"
#define SCALE 2
#define PITCH (4 * SCALE * CANVAS_W)
#define BYTES (PITCH * SCALE * CANVAS_H)
#define TURN 6.283185307179586

extern const struct wl_interface wl_callback_interface;
extern void wl_proxy_destroy(obj *);

struct buffer {
	obj *object;
	unsigned char *pixels;
	bool busy;
};


#define UPDATES 8
struct app {
	struct wl_display *display;
	obj *compositor, *shm, *base, *surface, *shell, *window, *callback;
	struct buffer image[2];
	unsigned commits, callbacks;
	int64_t next_ms;
	bool configured;
	const char *failure;
};

static void reject(struct app *a, const char *why)
{
	if (!a->failure)
		a->failure = why;
}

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

static void render_ui(struct app *a, cairo_t *c)
{
	static const unsigned swatches[8] = {
		0xf8fbff, 0xffdb63, 0x68ebe9, 0x5bce78,
		0xd36fc6, 0xf16464, 0x487ce6, 0x030a11
	};
	const unsigned white = 0xf0f7ff, mint = 0x61f3c3, soft = 0x9ebcce;
	char count[24];
	const int n = (int)a->commits;

	cairo_scale(c, SCALE, SCALE);
	ink(c, 0x091924);
	cairo_paint(c);
	label(c, 30, 53, 16, mint, true, "BL8000   /   0.16");
	label(c, 368, 53, 16, soft, true, "WESTON    GL");
	label(c, 28, 133, 48, white, true, "Смена кадров");
	label(c, 30, 176, 20, soft, false, "Следите за движением метки слева направо.");
	box(c, 30, 240, 480, 660, 26, 0x102b3b);
	for (int i = 0; i < UPDATES; i++) {
		int x = 74 + i * 56;
		for (int y = 370; y <= 706; y += 28)
			dot(c, x, y, 2, 0x285069);
		dot(c, x, 762, i == n ? 7 : 4, i <= n ? mint : 0x355669);
	}
	snprintf(count, sizeof(count), "%02d / 08", n + 1);
	label(c, 55, 307, 24, white, true, count);
	label(c, 355, 305, 16, soft, false, "WAYLAND");
	/* A thin ring, solid centre and white marker must move together. */
	int x = 74 + n * 56, y = 538;
	ink(c, mint);
	cairo_new_path(c);
	cairo_arc(c, x, y, 33, 0, TURN);
	cairo_set_line_width(c, 2);
	cairo_stroke(c);
	dot(c, x, y, 23, mint);
	box(c, x - 8, y - 8, 16, 16, 3, 0x0c2430);
	box(c, x - 2, 630, 4, 76, 1, white);
	ink(c, 0x345161);
	cairo_rectangle(c, 54, 818, 432, 2);
	cairo_fill(c);
	label(c, 56, 864, 18, soft, false, "1080 × 2460    /    Основной экран");
	label(c, 30, 985, 17, soft, true, "КОНТРОЛЬ ЦВЕТА");
	for (int i = 0; i < 8; i++) {
		ink(c, swatches[i]);
		cairo_rectangle(c, 30+60*i, 1011, 60, 84);
		cairo_fill(c);
	}
	label(c, 30, 1171, 19, white, false, "После восьмой позиции вернётся консоль.");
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
		reject(a, "callback");
		return;
	}
	wl_proxy_destroy(object);
	a->callback = NULL;
	if (++a->callbacks != a->commits)
		reject(a, "callback");
	if (a->callbacks == UPDATES/2) {
		puts("gl_callbacks=4");
		if (fflush(stdout))
			reject(a, "progress");
	}
	a->next_ms = now_ms() + 540;
}
static listener presentation_events[] = { (listener)presented };

static int allocate(struct app *a, struct buffer *p)
{
	char name[] = RUNTIME "/.frame-XXXXXX";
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

	if (p->busy || a->callback || !a->configured)
		return 0;
	if (!p->pixels && allocate(a, p))
		return -1;
	surface = cairo_image_surface_create_for_data(p->pixels, CAIRO_FORMAT_RGB24,
						CANVAS_W * SCALE, CANVAS_H * SCALE, PITCH);
	c = cairo_create(surface);
	render_ui(a, c);
	cairo_surface_flush(surface);
	status = cairo_status(c) || cairo_surface_status(surface);
	cairo_destroy(c);
	cairo_surface_destroy(surface);
	if (status)
		return -1;
	request(a->surface, 8, SCALE);
	request(a->surface, 1, p->object, 0, 0);
	if (a->commits)
		request(a->surface, 2, 38, 270, 464, 512);
	else
		request(a->surface, 2, 0, 0, CANVAS_W, CANVAS_H);
	a->callback = wl_proxy_marshal_flags(a->surface, 3, &wl_callback_interface, 1, 0, NULL);
	if (!a->callback || wl_proxy_add_listener(a->callback, presentation_events, a))
		return -1;
	request(a->surface, 6);
	p->busy = true;
	++a->commits;
	return 0;
}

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
			reject(a, "shell-bind");
	}
}

static void removed(void *data, obj *registry, uint32_t name)
{
	(void)data;
	(void)registry;
	(void)name;
}
static listener registry_events[] = { (listener)global, (listener)removed };

static void configured(void *data, obj *shell, uint32_t serial)
{
	struct app *a = data;

	request(shell, 4, serial);
	a->configured = true;
}
static listener shell_events[] = { (listener)configured };

static void resized(void *data, obj *top, int32_t w, int32_t h, struct wl_array *states)
{
	struct app *a = data;

	(void)top;
	(void)states;
	if ((w || h) && (w != CANVAS_W || h != CANVAS_H))
		reject(a, "geometry");
}

static void closed(void *data, obj *top)
{
	struct app *a = data;

	(void)top;
	reject(a, "closed");
}
static listener frame_window_events[] = { (listener)resized, (listener)closed };

static int window(struct app *a)
{
	obj *registry;

	a->display = wl_display_connect(DISPLAY_NAME);
	if (!a->display)
		return -1;
	registry = wl_proxy_marshal_flags((obj *)a->display, 1, &wl_registry_interface, 1, 0, NULL);
	if (!registry || wl_proxy_add_listener(registry, registry_events, a) ||
	    wl_display_roundtrip(a->display) < 0 || wl_display_roundtrip(a->display) < 0 ||
	    a->failure || !a->compositor || !a->shm || !a->base)
		return -1;
	a->surface = create_obj(a->compositor, 0, &wl_surface_interface);
	if (!a->surface)
		return -1;
	a->shell = create_obj(a->base, 2, &xdg_surface, a->surface);
	if (!a->shell || wl_proxy_add_listener(a->shell, shell_events, a))
		return -1;
	a->window = create_obj(a->shell, 1, &xdg_top);
	if (!a->window || wl_proxy_add_listener(a->window, frame_window_events, a))
		return -1;
	request(a->window, 2, "BL8000 Frames");
	request(a->window, 3, "local.bl8000.Frames");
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

int main(int argc, char **argv)
{
	struct app a = { 0 };
	struct rlimit limit = { 0, 0 };
	struct sigaction sa = { .sa_handler = interrupt };

	(void)argv;
	sigemptyset(&sa.sa_mask);
	if (argc != 1 || setrlimit(RLIMIT_CORE, &limit) || !trusted() ||
	    sigaction(SIGTERM, &sa, NULL) || sigaction(SIGINT, &sa, NULL) ||
	    sigaction(SIGHUP, &sa, NULL) || signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
		reject(&a, "environment");
		goto done;
	}
	/* Independent bound if the supervising shell disappears. */
	alarm(90);
	if (window(&a))
		reject(&a, "window");
	while (!stopping && !a.failure) {
		int64_t t = now_ms();

		if (t < 0) {
			reject(&a, "clock");
			break;
		}
		if (t >= a.next_ms) {
			if (a.callbacks == UPDATES)
				break;
			if (a.commits < UPDATES && paint(&a))
				reject(&a, "draw");
		}
		if (dispatch(&a, 45))
			reject(&a, "dispatch");
	}
	if (stopping)
		reject(&a, "interrupted");
done:
	if (a.display)
		wl_display_disconnect(a.display);
	for (int i = 0; i < 2; i++)
		if (a.image[i].pixels)
			munmap(a.image[i].pixels, BYTES);
	alarm(0);
	if (a.commits != UPDATES || a.callbacks != UPDATES || a.callback)
		reject(&a, "incomplete");
	printf("gl_client=%s commits=%u callbacks=%u\n",
	       a.failure ? a.failure : "complete", a.commits, a.callbacks);
	return fflush(stdout) || a.failure;
}
