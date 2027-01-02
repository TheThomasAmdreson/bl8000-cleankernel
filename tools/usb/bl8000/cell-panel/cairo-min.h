/* SPDX-License-Identifier: GPL-2.0-only
 * Public Cairo ABI declarations for cross builds using the supplied runtime.
 * No implementation or headers from a second Cairo distribution are bundled.
 */
#ifndef BL8000_CAIRO_MIN_H
#define BL8000_CAIRO_MIN_H
#include "panel.h"
typedef struct _cairo_surface cairo_surface_t;
typedef struct { double x_bearing,y_bearing,width,height,x_advance,y_advance; } cairo_text_extents_t;
enum { CAIRO_FORMAT_RGB24 = 1, CAIRO_FONT_SLANT_NORMAL = 0,
       CAIRO_FONT_WEIGHT_NORMAL = 0, CAIRO_FONT_WEIGHT_BOLD = 1 };
extern cairo_surface_t *cairo_image_surface_create_for_data(unsigned char *, int, int, int, int);
extern int cairo_surface_status(cairo_surface_t *);
extern int cairo_surface_write_to_png(cairo_surface_t *, const char *);
extern void cairo_surface_destroy(cairo_surface_t *);
extern void cairo_surface_flush(cairo_surface_t *);
extern cairo_t *cairo_create(cairo_surface_t *);
extern void cairo_destroy(cairo_t *);
extern int cairo_status(cairo_t *);
extern void cairo_save(cairo_t *);
extern void cairo_restore(cairo_t *);
extern void cairo_set_source_rgb(cairo_t *,double,double,double);
extern void cairo_set_source_rgba(cairo_t *,double,double,double,double);
extern void cairo_set_font_size(cairo_t *,double);
extern void cairo_select_font_face(cairo_t *,const char *,int,int);
extern void cairo_text_extents(cairo_t *,const char *,cairo_text_extents_t *);
extern void cairo_show_text(cairo_t *,const char *);
extern void cairo_translate(cairo_t *,double,double);
extern void cairo_scale(cairo_t *,double,double);
extern void cairo_paint(cairo_t *);
extern void cairo_set_line_width(cairo_t *,double);
extern void cairo_move_to(cairo_t *,double,double);
extern void cairo_line_to(cairo_t *,double,double);
extern void cairo_rectangle(cairo_t *,double,double,double,double);
extern void cairo_arc(cairo_t *,double,double,double,double,double);
extern void cairo_new_path(cairo_t *);
extern void cairo_close_path(cairo_t *);
extern void cairo_fill(cairo_t *);
extern void cairo_stroke(cairo_t *);
extern void cairo_clip(cairo_t *);
#endif
