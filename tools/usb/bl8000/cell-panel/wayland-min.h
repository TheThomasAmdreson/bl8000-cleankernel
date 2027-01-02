/* SPDX-License-Identifier: GPL-2.0-only
 * Minimal ABI declarations for the kit's Wayland client library. Message
 * signatures follow the published Wayland core and stable xdg-shell specs.
 * Only xdg-shell v1 is negotiated. No generated source is required. */
#ifndef BL8000_WAYLAND_MIN_H
#define BL8000_WAYLAND_MIN_H

#include <stdint.h>
#include <stddef.h>

typedef struct wl_proxy obj;
typedef void (*listener)(void);
struct wl_display;
struct wl_array;
struct wl_interface;
struct wl_message {
	const char *name, *signature;
	const struct wl_interface **types;
};
struct wl_interface {
	const char *name;
	int version, method_count;
	const struct wl_message *methods;
	int event_count;
	const struct wl_message *events;
};
extern const struct wl_interface wl_registry_interface, wl_compositor_interface,
	wl_shm_interface, wl_seat_interface, wl_surface_interface, wl_shm_pool_interface,
	wl_buffer_interface, wl_touch_interface, wl_output_interface;
extern obj *wl_proxy_marshal_flags(obj *, uint32_t, const struct wl_interface *, uint32_t, uint32_t, ...);
extern uint32_t wl_proxy_get_version(obj *);
extern int wl_proxy_add_listener(obj *, listener *, void *);
extern struct wl_display *wl_display_connect(const char *);
extern void wl_display_disconnect(struct wl_display *);
extern int wl_display_get_fd(struct wl_display *);
extern int wl_display_prepare_read(struct wl_display *);
extern void wl_display_cancel_read(struct wl_display *);
extern int wl_display_read_events(struct wl_display *);
extern int wl_display_dispatch_pending(struct wl_display *);
extern int wl_display_roundtrip(struct wl_display *);
extern int wl_display_flush(struct wl_display *);

static const struct wl_interface xdg_base, xdg_surface, xdg_top;
static const struct wl_interface *plain[4];
static const struct wl_interface *wrap[]={&xdg_surface,&wl_surface_interface};
static const struct wl_interface *make_top[]={&xdg_top};
static const struct wl_interface *monitor[]={&wl_output_interface};
static const struct wl_message base_requests[]={
	{"destroy","",plain}, {"create_positioner","n",plain},
	{"get_xdg_surface","no",wrap}, {"pong","u",plain}
};
static const struct wl_message base_events[]={{"ping","u",plain}};
static const struct wl_message surface_requests[]={
	{"destroy","",plain}, {"get_toplevel","n",make_top}, {"get_popup","n?oo",plain},
	{"set_window_geometry","iiii",plain}, {"ack_configure","u",plain}
};
static const struct wl_message surface_events[]={{"configure","u",plain}};
static const struct wl_message top_requests[]={
	{"destroy","",plain}, {"set_parent","?o",plain}, {"set_title","s",plain},
	{"set_app_id","s",plain}, {"show_window_menu","ouii",plain}, {"move","ou",plain},
	{"resize","ouu",plain}, {"set_max_size","ii",plain}, {"set_min_size","ii",plain},
	{"set_maximized","",plain}, {"unset_maximized","",plain},
	{"set_fullscreen","?o",monitor}, {"unset_fullscreen","",plain}, {"set_minimized","",plain}
};
static const struct wl_message top_events[]={{"configure","iia",plain},{"close","",plain}};
static const struct wl_interface xdg_base={"xdg_wm_base",1,4,base_requests,1,base_events};
static const struct wl_interface xdg_surface={"xdg_surface",1,5,surface_requests,1,surface_events};
static const struct wl_interface xdg_top={"xdg_toplevel",1,14,top_requests,2,top_events};

#define request(obj, op, ...) \
	wl_proxy_marshal_flags((obj),(op),NULL,wl_proxy_get_version(obj),0,##__VA_ARGS__)
#define create_obj(parent, op, drawable, ...) \
	wl_proxy_marshal_flags((parent),(op),(drawable),wl_proxy_get_version(parent),0,NULL,##__VA_ARGS__)
#define release_obj(obj, op) \
	wl_proxy_marshal_flags((obj),(op),NULL,wl_proxy_get_version(obj),1)
#endif
