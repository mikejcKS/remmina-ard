/*
 * remmina-plugin-ard - a plugin for The Remmina GTK+ Remote Desktop Client
 *
 * Copyright (C) 2026 Remmina ARD plugin authors
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA  02110-1301, USA.
 *
 * In addition, as a special exception, the copyright holders give
 * permission to link the code of portions of this program with the
 * OpenSSL library under certain conditions as described in each
 * individual source file, and distribute linked combinations
 * including the two.
 *
 * This plugin is based on the work, uses concepts and findings of the iShareScreen
 * project (https://github.com/renegadelink/iShareScreen)
 */

#define _GNU_SOURCE		/* pthread_timedjoin_np (graceful close) */
#include <gmodule.h>
#include "common/remmina_plugin.h"
#include "ard_internal.h"
#include "ard_media.h"	/* ard_media_stop — run on the helper thread (close path) */
#include <fcntl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <stdio.h>		/* snprintf — allocation-free g_log handler (see below) */
#include <signal.h>
#include <execinfo.h>
#include <string.h>		/* memset — crash-handler / watchdog sigaction setup */
#include <pthread.h>
#include <sys/syscall.h>
#ifdef HAVE_MALLOC_TRIM
#include <malloc.h>
#endif

#ifndef __PLUGIN_CONFIG_H
#define __PLUGIN_CONFIG_H
#define ARD_PLUGIN_NAME        "ARD"
#define ARD_PLUGIN_DESCRIPTION N_("Apple Remote Desktop (macOS Screen Sharing)")
#define ARD_PLUGIN_VERSION     VERSION
#define ARD_PLUGIN_APPICON     "org.remmina.Remmina-ard-symbolic"
#define ARD_PLUGIN_SSH_APPICON "org.remmina.Remmina-ard-ssh-symbolic"
#endif

#define ARD_DEFAULT_PORT 5900

static RemminaPluginService *remmina_plugin_service;

/* g_log → CPython deadlock protection (defined below, used early): */
static void ard_install_glog_protection(void);

#define GET_PLUGIN_DATA(gp) (RemminaPluginArdData *)g_object_get_data(G_OBJECT(gp), "plugin-data")

/* REMMINA_PLUGIN_DEBUG is defined in ard_internal.h (g_log domain "ard");
 * do not redefine it here (used to, which hid every real message as "DEBUG: ard"). */
#define REMMINA_PLUGIN_INFO(fmt, ...)   remmina_plugin_service->_remmina_info(__func__, fmt, ##__VA_ARGS__)
#define REMMINA_PLUGIN_WARNING(fmt, ...) remmina_plugin_service->_remmina_warning(__func__, fmt, ##__VA_ARGS__)
#define REMMINA_PLUGIN_AUDIT(fmt, ...)  remmina_plugin_service->_remmina_audit(__func__, fmt, ##__VA_ARGS__)

/* Render lock = the SESSION's buffer_mutex (ard_internal.h).  It is the
 * single lock around the shared canvas pair {s->argb, s->surface} and
 * its staging twin {s->argb_stage, s->surface_stage}:
 *   - ard_blit_rect (worker, TCP FBU rects) self-locks it per write;
 *   - m_blit_frame (video RX thread) holds it ONLY for the active/
 *     staging pointer swap — the pixel copy itself is lock-free, so a
 *     slow UI paint cannot stall UDP RX;
 *   - ard_cb_geometry (worker, canvas realloc) is called with it held;
 *   - on_draw / size handlers (main thread) hold it while reading.
 * It is NON-recursive: a locked section must never take it again.
 * The old plugin-local gpdata->buffer_mutex (held around the WHOLE
 * rx_step) stalled the main loop for the duration of worker network +
 * decode — that was the 60 s black screen.  Removed. */
#define LOCK_BUFFER(t) do { \
		ArdSession *_s = (gpdata != NULL) ? gpdata->session : NULL; \
		if (_s != NULL) { if (t) { CANCEL_DEFER } \
			pthread_mutex_lock(&_s->buffer_mutex); } \
	} while (0);
#define UNLOCK_BUFFER(t) do { \
		ArdSession *_s = (gpdata != NULL) ? gpdata->session : NULL; \
		if (_s != NULL) { \
			pthread_mutex_unlock(&_s->buffer_mutex); \
			if (t) { CANCEL_DEFER } } \
	} while (0);

typedef struct _RemminaPluginArdData {
	GtkWidget *drawing_area;
	gboolean connected;
	gboolean running;
	ArdSession *session;
	pthread_t thread;

	gint queuedraw_x, queuedraw_y, queuedraw_w, queuedraw_h;
	guint queuedraw_handler;

	cairo_surface_t *queuecursor_surface;
	gint queuecursor_x, queuecursor_y;	/* hotspot (server px) */
	gint queuecursor_w, queuecursor_h;	/* sprite size (server px) — plain
						 * ints so ard_sprite_rect can read them
						 * without the opaque cairo_image_surface_t */
	guint queuecursor_handler;

	gint cursor_wx, cursor_wy;	/* last in-window pointer (widget coords) —
					 * used to repaint the sprite's old rect on motion
					 * and to clear it on leave-notify. */
	gboolean cursor_valid;
	gboolean cursor_image_dirty;	/* a NEW cursor surface was queued since the
					 * last redraw — sprite geometry may differ,
					 * so ard_redraw_poll must do a full repaint
					 * (a band redraw could leave the stale sprite
					 * outside the damaged band). */

	guint redraw_source;	/* main-loop GSource id: repaints s->dirty, so
				 * drawing does not depend on the worker thread
				 * being alive (it used to be the sole checker) */

	/* Present-path telemetry (main thread only): ring of on_draw start
	 * timestamps (monotonic ms) + durations (µs).  present-telem every
	 * ~1 s from the redraw poll localises present stalls — gap spikes
	 * with smooth media-side blits = GTK/main-loop side, not decode. */
	gint64 present_ring[512];
	gint64 present_dur_ring[512];
	guint present_ring_n, present_ring_w;
	guint present_tick;

	GDateTime *clipboard_timer;
	gulong clipboard_handler;
	GPtrArray *pressed_keys;
	guint button_mask;
	gfloat scroll_y_accumulator;

	pthread_mutex_t buffer_mutex;
	volatile gint connect_emitted;	/* early window-present guard */
	volatile gint close_in_progress;	/* set by main thread before spawning the
					 * teardown helper — guards against a second
					 * close racing the still-running helper. */
} RemminaPluginArdData;

typedef struct {
	guint keyval;
	guint16 keycode;
} ArdKeyVal;

enum {
	ARD_FEATURE_REFRESH = 1,
	ARD_FEATURE_UNFOCUS,
	ARD_FEATURE_SCALE,
	ARD_FEATURE_VIEWONLY
};

/* Accumulate fractional smooth-scroll deltas into whole-line events.
 * (Same shape as the VNC plugin's delta_to_mask.) */
static int
delta_to_dy(float delta, float *accum)
{
	*accum += delta;
	if (*accum >= 1.0f) {
		*accum = 0;
		return 1;
	} else if (*accum <= -1.0f) {
		*accum = 0;
		return -1;
	}
	return 0;
}

static void
ard_release_key(RemminaProtocolWidget *gp, guint16 keycode);

static void
ard_release_key(RemminaProtocolWidget *gp, guint16 keycode)
{
	RemminaPluginArdData *gpdata = GET_PLUGIN_DATA(gp);
	ArdKeyVal *k;
	gint i;

	if (gpdata == NULL)
		return;
	if (gpdata->session == NULL)
		return;
	if (gpdata->pressed_keys == NULL)
		return;

	if (keycode == 0) {
		/* Send release key events for all previously pressed keys. */
		for (i = 0; i < gpdata->pressed_keys->len; i++) {
			k = (ArdKeyVal *)g_ptr_array_index(gpdata->pressed_keys, i);
			if (k == NULL)
				continue;
			ArdEvent ev;
			ev.type = ARD_EV_KEY;
			ev.u.key.down = 0;
			ev.u.key.keysym = k->keyval;
			ard_queue_event(gpdata->session, ev);
			g_free(k);
		}
		g_ptr_array_set_size(gpdata->pressed_keys, 0);
	} else {
		/* Unregister the keycode only (the release event was already
		 * pushed by the caller). */
		for (i = 0; i < gpdata->pressed_keys->len; i++) {
			k = (ArdKeyVal *)g_ptr_array_index(gpdata->pressed_keys, i);
			if (k == NULL)
				continue;
			if (k->keycode == keycode) {
				g_free(k);
				g_ptr_array_remove_index_fast(gpdata->pressed_keys, i);
				break;
			}
		}
	}
}

static void
ard_scale_coordinates(RemminaProtocolWidget *gp, GtkWidget *widget, gint x, gint y, gint *result_x, gint *result_y)
{
	RemminaPluginArdData *gpdata = GET_PLUGIN_DATA(gp);
	gint mode;
	gint width, height;
	GtkAllocation alloc;

	(void)gpdata;

	mode = remmina_plugin_service->remmina_protocol_widget_get_current_scale_mode(gp);
	width = remmina_plugin_service->protocol_plugin_get_width(gp);
	height = remmina_plugin_service->protocol_plugin_get_height(gp);

	if (mode != REMMINA_PROTOCOL_WIDGET_SCALE_MODE_NONE) {
		gtk_widget_get_allocation(widget, &alloc);
		*result_x = x * width / alloc.width;
		*result_y = y * height / alloc.height;
	} else {
		*result_x = x;
		*result_y = y;
	}
}

/* On-canvas cursor sprite's exposed rect (widget coords) for a pointer
 * position given in widget coords. The overlay is drawn (ard_on_draw) at
 * (server_ptr - hotspot), so in widget coords that is (ptr - hotspot*scale);
 * the sprite size scales by the same factor. Reading the cursor surface
 * size under the render lock is the same access on_draw makes (cairo is not
 * thread-safe and the worker swaps the surface under this lock). */
static void
ard_sprite_rect(GtkWidget *widget, RemminaProtocolWidget *gp,
		gint wx, gint wy, gint *rx, gint *ry, gint *rw, gint *rh)
{
	RemminaPluginArdData *gpdata = GET_PLUGIN_DATA(gp);
	gint hx = 0, hy = 0, cw = 32, ch = 32;
	gdouble sx = 1.0, sy = 1.0;
	GtkAllocation alloc;

	gtk_widget_get_allocation(widget, &alloc);
	if (gpdata->session != NULL && gpdata->session->server_w > 0
			&& gpdata->session->server_h > 0) {
		sx = (gdouble)alloc.width / gpdata->session->server_w;
		sy = (gdouble)alloc.height / gpdata->session->server_h;
	}
	LOCK_BUFFER(FALSE)
	if (gpdata->queuecursor_surface != NULL) {
		cw = gpdata->queuecursor_w;
		ch = gpdata->queuecursor_h;
		hx = gpdata->queuecursor_x;
		hy = gpdata->queuecursor_y;
	}
	UNLOCK_BUFFER(FALSE)
	if (cw <= 0)
		cw = 32;
	if (ch <= 0)
		ch = 32;
	*rx = wx - (gint)(hx * sx);
	*ry = wy - (gint)(hy * sy);
	*rw = (gint)(cw * sx) + 2;
	*rh = (gint)(ch * sy) + 2;
}

static gboolean
ard_on_motion(GtkWidget *widget, GdkEventMotion *event, RemminaProtocolWidget *gp)
{
	RemminaPluginArdData *gpdata = GET_PLUGIN_DATA(gp);
	RemminaFile *remminafile;
	gint x, y;
	ArdEvent ev;

	if (!gpdata->connected || gpdata->session == NULL)
		return FALSE;

	/* Repaint the sprite's old + new positions so it tracks on a static
	 * screen (see ard_sprite_rect / ard_on_leave). Done BEFORE the viewonly
	 * check: the local OS cursor is hidden, so in view-only sessions the
	 * on-canvas sprite is the only visible pointer and would otherwise be
	 * invisible/stuck until a video frame arrives. */
	{
		gint nx = (gint)event->x, ny = (gint)event->y;
		gint rx, ry, rw, rh;
		ard_sprite_rect(widget, gp, nx, ny, &rx, &ry, &rw, &rh);
		gtk_widget_queue_draw_area(widget, rx, ry, rw, rh);
		if (gpdata->cursor_valid) {
			ard_sprite_rect(widget, gp, gpdata->cursor_wx, gpdata->cursor_wy,
					&rx, &ry, &rw, &rh);
			gtk_widget_queue_draw_area(widget, rx, ry, rw, rh);
		}
		gpdata->cursor_wx = nx;
		gpdata->cursor_wy = ny;
		gpdata->cursor_valid = TRUE;
	}

	/* view-only: do not send the pointer to the Mac (read-only), but the
	 * repaint above already happened. */
	remminafile = remmina_plugin_service->protocol_plugin_get_file(gp);
	if (remmina_plugin_service->file_get_int(remminafile, "viewonly", FALSE))
		return TRUE;

	ard_scale_coordinates(gp, widget, event->x, event->y, &x, &y);
	ev.type = ARD_EV_POINTER;
	ev.u.pointer.x = x;
	ev.u.pointer.y = y;
	ev.u.pointer.buttons = gpdata->button_mask;
	ard_queue_event(gpdata->session, ev);
	return TRUE;
}

/* Pointer left the widget: clear the sprite that was drawn at the last
 * in-window position, so it does not stick at the edge. on_draw only draws
 * the overlay while the pointer is inside the allocation, so repainting the
 * old rect (video fill, no overlay) removes it. */
static gboolean
ard_on_leave(GtkWidget *widget, GdkEventCrossing *event, RemminaProtocolWidget *gp)
{
	RemminaPluginArdData *gpdata = GET_PLUGIN_DATA(gp);

	if (gpdata == NULL)
		return FALSE;
	if (gpdata->cursor_valid) {
		gint rx, ry, rw, rh;
		ard_sprite_rect(widget, gp, gpdata->cursor_wx, gpdata->cursor_wy,
				&rx, &ry, &rw, &rh);
		gtk_widget_queue_draw_area(widget, rx, ry, rw, rh);
		gpdata->cursor_valid = FALSE;
	}
	return TRUE;
}

static gboolean
ard_on_button(GtkWidget *widget, GdkEventButton *event, RemminaProtocolWidget *gp)
{
	RemminaPluginArdData *gpdata = GET_PLUGIN_DATA(gp);
	RemminaFile *remminafile;
	gint x, y;
	guint mask;
	ArdEvent ev;

	if (!gpdata->connected || gpdata->session == NULL)
		return FALSE;
	remminafile = remmina_plugin_service->protocol_plugin_get_file(gp);
	if (remmina_plugin_service->file_get_int(remminafile, "viewonly", FALSE))
		return FALSE;

	/* Ignore clicks other than the three mouse buttons. */
	if (event->button < 1 || event->button > 3)
		return FALSE;
	if (event->type != GDK_BUTTON_PRESS && event->type != GDK_BUTTON_RELEASE)
		return TRUE;

	/* Map GTK button numbers to ARD button bits (middle/right swapped vs VNC). */
	if (event->button == 1) {
		mask = ARD_BTN_LEFT;
	} else if (event->button == 2) {
		mask = ARD_BTN_MIDDLE;
	} else {
		mask = ARD_BTN_RIGHT;
	}

	if (event->type == GDK_BUTTON_PRESS) {
		gpdata->button_mask = (gpdata->button_mask | mask);
	} else {
		gpdata->button_mask = (gpdata->button_mask & (0xff - mask));
	}

	ard_scale_coordinates(gp, widget, event->x, event->y, &x, &y);
	ev.type = ARD_EV_POINTER;
	ev.u.pointer.x = x;
	ev.u.pointer.y = y;
	ev.u.pointer.buttons = gpdata->button_mask;
	ard_queue_event(gpdata->session, ev);
	return TRUE;
}

static gboolean
ard_on_scroll(GtkWidget *widget, GdkEventScroll *event, RemminaProtocolWidget *gp)
{
	RemminaPluginArdData *gpdata = GET_PLUGIN_DATA(gp);
	RemminaFile *remminafile;
	gint dy;
	ArdEvent ev;

	if (!gpdata->connected || gpdata->session == NULL)
		return FALSE;
	remminafile = remmina_plugin_service->protocol_plugin_get_file(gp);
	if (remmina_plugin_service->file_get_int(remminafile, "viewonly", FALSE))
		return FALSE;

	if (event->direction == GDK_SCROLL_UP) {
		gpdata->scroll_y_accumulator = 0;
		dy = 1;
	} else if (event->direction == GDK_SCROLL_DOWN) {
		gpdata->scroll_y_accumulator = 0;
		dy = -1;
	} else if (event->direction == GDK_SCROLL_SMOOTH) {
		dy = delta_to_dy((float)event->delta_y, &gpdata->scroll_y_accumulator);
		if (dy == 0)
			return FALSE;
	} else {
		/* Horizontal scrolling is not representable in ARD. */
		return FALSE;
	}

	/* The protocol expands dy into |dy| vertical pointer-pair events itself. */
	ev.type = ARD_EV_SCROLL;
	ev.u.scroll.x = 0;
	ev.u.scroll.y = 0;
	ev.u.scroll.dy = dy;
	ard_queue_event(gpdata->session, ev);
	return TRUE;
}

static gboolean
ard_on_key(GtkWidget *widget, GdkEventKey *event, RemminaProtocolWidget *gp)
{
	RemminaPluginArdData *gpdata = GET_PLUGIN_DATA(gp);
	RemminaFile *remminafile;
	ArdKeyVal *k;
	guint event_keyval;
	guint keyval;
	gint i;
	ArdEvent ev;

	if (gpdata == NULL)
		return FALSE;
	if (!gpdata->connected || gpdata->session == NULL)
		return FALSE;
	remminafile = remmina_plugin_service->protocol_plugin_get_file(gp);
	if (remmina_plugin_service->file_get_int(remminafile, "viewonly", FALSE))
		return FALSE;

	gpdata->scroll_y_accumulator = 0;

	/* When sending key release, try first to find out a previously sent keyval
	 * to workaround bugs like https://bugs.freedesktop.org/show_bug.cgi?id=7430 */
	event_keyval = event->keyval;
	if (event->type == GDK_KEY_RELEASE) {
		if (gpdata->pressed_keys != NULL) {
			for (i = 0; i < gpdata->pressed_keys->len; i++) {
				k = (ArdKeyVal *)g_ptr_array_index(gpdata->pressed_keys, i);
				if (k == NULL)
					continue;
				if (k->keycode == event->hardware_keycode) {
					event_keyval = k->keyval;
					break;
				}
			}
		}
	}

	keyval = remmina_plugin_service->pref_keymap_get_keyval(
		remmina_plugin_service->file_get_string(remminafile, "keymap"), event_keyval);

	ev.type = ARD_EV_KEY;
	ev.u.key.down = (event->type == GDK_KEY_PRESS) ? 1 : 0;
	ev.u.key.keysym = keyval;
	ard_queue_event(gpdata->session, ev);

	if (event->type == GDK_KEY_PRESS) {
		if (gpdata->pressed_keys != NULL) {
			k = g_new(ArdKeyVal, 1);
			k->keyval = keyval;
			k->keycode = event->hardware_keycode;
			g_ptr_array_add(gpdata->pressed_keys, k);
		}
	} else {
		ard_release_key(gp, event->hardware_keycode);
	}
	return TRUE;
}

#define PRESENT_RING_CAP 512

static void
ard_present_ring_push(RemminaPluginArdData *gpdata, gint64 ts, gint64 dur_us)
{
	gpdata->present_ring[gpdata->present_ring_w] = ts;
	gpdata->present_dur_ring[gpdata->present_ring_w] = dur_us;
	gpdata->present_ring_w =
		(gpdata->present_ring_w + 1) & (PRESENT_RING_CAP - 1);
	if (gpdata->present_ring_n < PRESENT_RING_CAP)
		gpdata->present_ring_n++;
}

static gboolean
ard_on_draw(GtkWidget *widget, cairo_t *context, RemminaProtocolWidget *gp)
{
	RemminaPluginArdData *gpdata = GET_PLUGIN_DATA(gp);
	cairo_surface_t *surface;
	gint width, height;
	gint scale_mode;
	GtkAllocation alloc;
	gint64 t0 = g_get_monotonic_time() / 1000;

	LOCK_BUFFER(FALSE)
	surface = (gpdata->session != NULL) ? gpdata->session->surface : NULL;
	if (surface == NULL) {
		UNLOCK_BUFFER(FALSE)
		ard_present_ring_push(gpdata, t0,
			g_get_monotonic_time() / 1000 - t0);
		REMMINA_PLUGIN_DEBUG("on_draw: surface is NULL");
		return FALSE;
	}
	width = gpdata->session->server_w;
	height = gpdata->session->server_h;
	REMMINA_PLUGIN_DEBUG("on_draw: surface ok %dx%d", width, height);

	gtk_widget_get_allocation(widget, &alloc);
	scale_mode = remmina_plugin_service->remmina_protocol_widget_get_current_scale_mode(gp);
	if (scale_mode != REMMINA_PROTOCOL_WIDGET_SCALE_MODE_NONE) {
		cairo_scale(context, (gdouble)alloc.width / width, (gdouble)alloc.height / height);
	}
	cairo_rectangle(context, 0, 0, width, height);
	cairo_set_source_surface(context, surface, 0, 0);
	cairo_fill(context);

	/* Canvas-cursor overlay (reference default): render the host's
	 * separately-sent cursor as a crisp sprite at the local pointer position,
	 * on top of the (unavoidably) baked-in ghost — Apple composites the cursor
	 * into the H.264 stream, so a faint trailing ghost is inherent; our sprite
	 * is the one the user tracks.  The local OS cursor is hidden, so this is
	 * the only visible pointer.  Position = current pointer (widget coords)
	 * scaled to server coords, offset by the image hotspot (the "tip").  The
	 * queuecursor surface is read under the same render lock the worker uses
	 * to swap it (cairo is not thread-safe). */
	if (gpdata->queuecursor_surface != NULL) {
		gint px = 0, py = 0, sx = 0, sy = 0, wx = 0, wy = 0;
		GdkWindow *win = gtk_widget_get_window(widget);
		/* gdk_window_get_pointer is window-relative; the drawing area may be
		 * offset within that window (e.g. below a header), so subtract the
		 * allocation origin to get widget coords before ard_scale_coordinates
		 * (which scales from the widget's own allocation). */
		if (win != NULL && gdk_window_get_pointer(win, &px, &py, NULL)) {
			wx = px - alloc.x;
			wy = py - alloc.y;
			if (wx >= 0 && wy >= 0 && wx < alloc.width && wy < alloc.height) {
				ard_scale_coordinates(gp, widget, wx, wy, &sx, &sy);
				cairo_save(context);
				cairo_set_source_surface(context, gpdata->queuecursor_surface,
						(gdouble)(sx - gpdata->queuecursor_x), (gdouble)(sy - gpdata->queuecursor_y));
				cairo_paint(context);
				cairo_restore(context);
			}
		}
	}
	UNLOCK_BUFFER(FALSE)

	ard_present_ring_push(gpdata, t0, g_get_monotonic_time() / 1000 - t0);
	return TRUE;
}

/* ------------------------------------------------------------------ */
/*  Redraw driver                                                      */
/* ------------------------------------------------------------------ */

/* Redraw driver: a MAIN-LOOP timer that repaints whenever any thread has
 * published a frame (they set s->dirty: m_blit_frame on the video RX thread,
 * ard_blit_rect on the worker, canvas realloc on geometry).  Running on the
 * GTK main loop decouples repaint from the worker thread — the worker used to
 * be the sole dirty-checker, so if it stalled or exited early, frames that
 * had arrived were never painted.  The main loop runs for the whole session,
 * so the guarantee holds regardless of worker liveness.  16 ms ≈ 60 fps. */
static gboolean
ard_redraw_poll(gpointer user_data)
{
	RemminaProtocolWidget *gp = (RemminaProtocolWidget *)user_data;
	RemminaPluginArdData *gpdata = GET_PLUGIN_DATA(gp);
	ArdSession *s;
	guint dt;
	gint slot_h, i, tmin = 8, tmax = -1;
	gint y0, y1;

	if (gpdata == NULL || gpdata->session == NULL)
		return G_SOURCE_REMOVE;

	/* Present-path telemetry every ~1 s (64 ticks at 16 ms): on_draw gap
	 * + duration stats.  Gap spikes while media-side stall-telem blit gaps
	 * stay smooth = present/main-loop stall, not decode. */
	gpdata->present_tick++;
	if ((gpdata->present_tick & 63) == 0 && gpdata->present_ring_n > 1) {
		guint i, n = gpdata->present_ring_n;
		guint w = gpdata->present_ring_w;
		gint64 now_ms = g_get_monotonic_time() / 1000;
		gint64 maxgap = 0, span, sum_us = 0, maxdur = 0, prev = 0;
		guint g50 = 0, g150 = 0, g400 = 0;
		/* Skip when idle (ring stale >3 s — no recent draws). */
		if (now_ms - gpdata->present_ring[(w - 1) & (PRESENT_RING_CAP - 1)] < 3000) {
			for (i = 0; i < n; i++) {
				guint idx = (w - n + i) & (PRESENT_RING_CAP - 1);
				gint64 ts = gpdata->present_ring[idx];
				gint64 du = gpdata->present_dur_ring[idx];
				if (i > 0) {
					gint64 gap = ts - prev;
					if (gap > maxgap)
						maxgap = gap;
					if (gap > 50)
						g50++;
					if (gap > 150)
						g150++;
					if (gap > 400)
						g400++;
				}
				prev = ts;
				sum_us += du;
				if (du > maxdur)
					maxdur = du;
			}
			span = prev - gpdata->present_ring[(w - n) & (PRESENT_RING_CAP - 1)];
			ARD_LOG("present-telem: n=%u span=%lldms maxgap=%lldms >50=%u >150=%u >400=%u maxdur=%lldms avgdur=%lldus",
				n, (long long)span, (long long)maxgap,
				g50, g150, g400, (long long)maxdur,
				(long long)(sum_us / n));
		}
	}

	s = gpdata->session;
	/* fix-1: the main-thread commit — consume the convert thread's strips
	 * into the canvas HERE, immediately before drawing, on the display
	 * cadence.  Commit + paint are then one step on one clock (the beat
	 * between convert-thread commits and this poll is gone).  The commit
	 * sets s->dirty when it lands a frame, so the check below picks it up. */
	ard_media_commit_strips(s);
	if (!s->dirty)
		return G_SOURCE_CONTINUE;
	s->dirty = 0;

	/* Snapshot the dirty-tile mask.  A blit landing after this point sets
	 * the bit again and is picked up by the next tick — no lost frames. */
	dt = s->dirty_tiles;
	slot_h = s->dirty_slot_h;
	s->dirty_tiles = 0;

	/* Tell Cairo the pixel buffer changed (the image-surface cache would
	 * otherwise serve the initial zeroed contents).  Surface state ops are
	 * serialized with on_draw via the render lock (cairo is not thread-safe). */
	LOCK_BUFFER(FALSE)
	if (s->surface != NULL)
		cairo_surface_mark_dirty(s->surface);
	UNLOCK_BUFFER(FALSE)

	if (gpdata->drawing_area == NULL)
		return G_SOURCE_CONTINUE;

	/* Scaled / dynamic-resolution modes: the widget is NOT server_w x server_h
	 * (on_draw cairo_scale()s the canvas to the allocation), so the damage
	 * rectangles below, expressed in server pixels, would leave part of the
	 * widget never invalidated — it then stays black or stale (and the
	 * baked-in cursor ghost lingers there) until a full repaint, e.g. on
	 * window focus change.  Invalidate the whole widget instead. */
	if (remmina_plugin_service->remmina_protocol_widget_get_current_scale_mode(gp)
			!= REMMINA_PROTOCOL_WIDGET_SCALE_MODE_NONE) {
		gpdata->cursor_image_dirty = FALSE;
		gtk_widget_queue_draw(GTK_WIDGET(gpdata->drawing_area));
		return G_SOURCE_CONTINUE;
	}

	/* New cursor image → full repaint (see cursor_image_dirty). */
	if (gpdata->cursor_image_dirty) {
		gpdata->cursor_image_dirty = FALSE;
		gtk_widget_queue_draw_area(GTK_WIDGET(gpdata->drawing_area), 0, 0,
				(int)s->server_w, (int)s->server_h);
		return G_SOURCE_CONTINUE;
	}

	/* Present fidelity (fix b): HEVC accumulation video-only update —
	 * expose ONLY the union vertical band of the tiles that changed.  The
	 * on_draw fill is then clipped to the damage region, so the cairo cost
	 * AND the buffer_mutex hold AND the X11 damage all stay proportional
	 * to what actually updated (typically one 1920×300 strip = 1/4 of the
	 * old full-canvas repaint), instead of repainting the whole 1920×1200
	 * canvas on every tick.  The cursor sprite needs no help here: it is
	 * an overlay repainted by ard_on_motion at the old+new positions on
	 * every pointer move, and it is static otherwise. */
	if (dt != 0 && slot_h > 0 && s->server_w > 0 && s->server_h > 0) {
		for (i = 0; i < 8; i++) {
			if (dt & (1u << i)) {
				if (i < tmin)
					tmin = i;
				if (i > tmax)
					tmax = i;
			}
		}
		y0 = tmin * slot_h;
		y1 = (tmax + 1) * slot_h;
		if (y0 < 0)
			y0 = 0;
		if (y1 > (gint)s->server_h)
			y1 = (gint)s->server_h;
		if (tmax >= 0 && y1 > y0) {
			gtk_widget_queue_draw_area(GTK_WIDGET(gpdata->drawing_area),
					0, y0, (int)s->server_w, y1 - y0);
			return G_SOURCE_CONTINUE;
		}
	}

	/* Fallback: full canvas (legacy single-frame blit, degenerate band). */
	gtk_widget_queue_draw_area(GTK_WIDGET(gpdata->drawing_area), 0, 0,
			(int)s->server_w, (int)s->server_h);
	return G_SOURCE_CONTINUE;
}

/* ------------------------------------------------------------------ */
/*  Cursor (worker callback → main thread)                             */
/* ------------------------------------------------------------------ */

static gboolean
ard_setcursor(gpointer user_data)
{
	RemminaProtocolWidget *gp = (RemminaProtocolWidget *)user_data;
	RemminaPluginArdData *gpdata = GET_PLUGIN_DATA(gp);

	gpdata->queuecursor_handler = 0;

	/* Canvas-cursor mode (reference default): the host's cursor is rendered
	 * as an overlay on the canvas in ard_on_draw, not reshaped onto the local
	 * OS cursor (which ard_on_realize hides).  The queued surface is kept —
	 * on_draw reads it and the next queuecursor / session teardown frees it —
	 * so this just triggers a repaint so the fresh overlay is drawn. */
	if (gpdata->session != NULL)
		gpdata->session->dirty = 1;
	/* New cursor surface: its size/hotspot may differ from the previous
	 * sprite, so the next repaint must be full (a band redraw could leave
	 * the stale sprite outside the damaged band). */
	gpdata->cursor_image_dirty = TRUE;

	return FALSE;
}

static void
ard_queuecursor(RemminaProtocolWidget *gp, cairo_surface_t *surface, gint x, gint y,
		gint w, gint h)
{
	RemminaPluginArdData *gpdata = GET_PLUGIN_DATA(gp);

	LOCK_BUFFER(FALSE)
	if (gpdata->queuecursor_surface)
		cairo_surface_destroy(gpdata->queuecursor_surface);
	gpdata->queuecursor_surface = surface;
	gpdata->queuecursor_x = x;
	gpdata->queuecursor_y = y;
	gpdata->queuecursor_w = w;
	gpdata->queuecursor_h = h;
	UNLOCK_BUFFER(FALSE)
	if (!gpdata->queuecursor_handler)
		gpdata->queuecursor_handler = IDLE_ADD((GSourceFunc)ard_setcursor, gp);
}

/* Protocol callback: cursor image delivered (worker thread).
 * rgba may be NULL (cache miss → default cursor); the rgba buffer is
 * protocol-owned and must be copied. */
static void
ard_cb_cursor(void *user_data, guint32 cache_id, const unsigned char *rgba,
		int w, int h, int hot_x, int hot_y)
{
	RemminaProtocolWidget *gp = (RemminaProtocolWidget *)user_data;
	RemminaPluginArdData *gpdata = GET_PLUGIN_DATA(gp);

	if (gpdata == NULL)
		return;
	(void)cache_id;

	if (rgba == NULL || w <= 0 || h <= 0) {
		ard_queuecursor(gp, NULL, 0, 0, 0, 0);
		return;
	}

	if (!gtk_widget_get_window(GTK_WIDGET(gp)))
		return;

	{
		guchar *data = g_malloc((gsize)w * h * 4);
		cairo_surface_t *surface;

		memcpy(data, rgba, (gsize)w * h * 4);
		surface = cairo_image_surface_create_for_data(data, CAIRO_FORMAT_ARGB32, w, h, w * 4);
		if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
			g_free(data);
			cairo_surface_destroy(surface);
			return;
		}
		/* Pixel buffer lifetime = surface lifetime. */
		cairo_surface_set_user_data(surface, NULL, data, g_free);

		ard_queuecursor(gp, surface, hot_x, hot_y, w, h);
	}
}

/* ------------------------------------------------------------------ */
/*  Geometry (worker callback; GTK side deferred to main thread)       */
/* ------------------------------------------------------------------ */

static gboolean
ard_update_desktop_size(gpointer user_data)
{
	RemminaProtocolWidget *gp = (RemminaProtocolWidget *)user_data;
	RemminaPluginArdData *gpdata = GET_PLUGIN_DATA(gp);
	RemminaFile *remminafile;
	gint w, h;
	gboolean scale;

	REMMINA_PLUGIN_DEBUG("update_desktop_size running (main thread) ctx=%p",
		(void *)g_main_context_default());
	if (gpdata == NULL || gpdata->session == NULL)
		return FALSE;

	remminafile = remmina_plugin_service->protocol_plugin_get_file(gp);
	LOCK_BUFFER(FALSE)
	w = gpdata->session->server_w;
	h = gpdata->session->server_h;
	UNLOCK_BUFFER(FALSE)

	scale = remmina_plugin_service->file_get_int(remminafile, "scale", FALSE);
	gtk_widget_set_size_request(gpdata->drawing_area, scale ? -1 : w, scale ? -1 : h);
	remmina_plugin_service->protocol_plugin_set_width(gp, w);
	remmina_plugin_service->protocol_plugin_set_height(gp, h);
	remmina_plugin_service->protocol_plugin_update_align(gp);
	remmina_plugin_service->protocol_plugin_desktop_resize(gp);
	return FALSE;
}

static void
ard_cb_geometry(void *user_data, int width, int height)
{
	RemminaProtocolWidget *gp = (RemminaProtocolWidget *)user_data;
	RemminaPluginArdData *gpdata = GET_PLUGIN_DATA(gp);
	ArdSession *s;

	if (gpdata == NULL || gpdata->session == NULL || width <= 0 || height <= 0)
		return;
	s = gpdata->session;

	/* NOTE: this callback fires from the worker (0x451 handler,
	 * media start) with buffer_mutex already held (non-recursive) —
	 * no inner lock. The video RX thread may be mid-copy into the OLD
	 * staging canvas — that copy is lock-free, so retire the old pair
	 * only after s->publishing drains (bounded wait: a full-canvas
	 * memcpy takes milliseconds). A copy that finishes mid-realloc
	 * simply finds s->argb_stage replaced and discards its result. */
	{
		gint waited = 0;
		while (g_atomic_int_get(&s->publishing) != 0 && waited < 200) {
			g_usleep(1000);
			waited++;
		}
	}
	if (s->surface != NULL) {
		cairo_surface_destroy(s->surface);
		s->surface = NULL;
	}
	if (s->argb != NULL) {
		g_free(s->argb);
		s->argb = NULL;
	}
	if (s->surface_stage != NULL) {
		cairo_surface_destroy(s->surface_stage);
		s->surface_stage = NULL;
	}
	if (s->argb_stage != NULL) {
		g_free(s->argb_stage);
		s->argb_stage = NULL;
	}
	s->argb = g_malloc0((gsize)width * (gsize)height * 4);
	s->surface = cairo_image_surface_create_for_data(s->argb, CAIRO_FORMAT_ARGB32, width, height, width * 4);
	s->argb_stage = g_malloc0((gsize)width * (gsize)height * 4);
	s->surface_stage = cairo_image_surface_create_for_data(s->argb_stage, CAIRO_FORMAT_ARGB32, width, height, width * 4);
	s->dirty = 1;
	s->dirty_tiles = 0;	/* resize invalidates tile bands → full repaint */
	REMMINA_PLUGIN_DEBUG("geometry: canvas %dx%d, surface created", width, height);

	/* Queue the resize on the MAIN thread: a plain g_idle_add() from this
	 * worker pthread would attach to the worker's own (never-iterated)
	 * thread-default context and never fire — the same bug that blackened
	 * the draw path.  Remmina iterates the default main context
	 * (g_application_run / GtkApplication), so attach it explicitly —
	 * g_source_attach is thread-safe from any thread. */
	{
		GSource *src = g_idle_source_new();
		g_source_set_callback(src, (GSourceFunc)ard_update_desktop_size,
			gp, NULL);
		g_source_attach(src, g_main_context_default());
		g_source_unref(src);
	}
}

/* Worker callback: media negotiated the canvas (before the burst).
 * Present the window NOW instead of after the whole burst decode —
 * first frames blit a few seconds in and on_draw paints them as they
 * arrive, instead of the user staring at nothing for the burst time.
 * Runs on the worker thread; the remmina core handles signal
 * emission there (rco_on_connect already ran on the worker in
 * fixrun19 — window present + size apply work). */
static void
ard_cb_connect(void *user_data)
{
	RemminaProtocolWidget *gp = (RemminaProtocolWidget *)user_data;
	RemminaPluginArdData *gpdata = GET_PLUGIN_DATA(gp);

	if (gpdata == NULL)
		return;
	if (g_atomic_int_compare_and_exchange(&gpdata->connect_emitted, 0, 1)) {
		REMMINA_PLUGIN_DEBUG("connect (early): presenting window before burst");
		remmina_plugin_service->protocol_plugin_init_save_cred(gp);
		remmina_plugin_service->protocol_plugin_signal_connection_opened(gp);
	}
}

/* ------------------------------------------------------------------ */
/*  Clipboard (worker callback → main thread)                          */
/* ------------------------------------------------------------------ */

typedef struct {
	RemminaProtocolWidget *gp;
	gchar *text;
} ArdCuttextParam;

static gboolean
ard_queue_cuttext(ArdCuttextParam *param)
{
	RemminaProtocolWidget *gp = param->gp;
	RemminaPluginArdData *gpdata = GET_PLUGIN_DATA(gp);
	GDateTime *t;
	glong diff;

	if (GTK_IS_WIDGET(gp) && gpdata->connected) {
		t = g_date_time_new_now_utc();
		diff = g_date_time_difference(t, gpdata->clipboard_timer) / 100000; /* tenths of a second */
		if (diff >= 10) {
			g_date_time_unref(gpdata->clipboard_timer);
			gpdata->clipboard_timer = t;
			/* ARD clipboard is UTF-8 in both directions. */
			gtk_clipboard_set_text(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD), param->text, -1);
		} else {
			g_date_time_unref(t);
		}
	}
	g_free(param->text);
	g_free(param);
	return FALSE;
}

/* Protocol callback: remote clipboard text arrived (worker thread). */
static void
ard_cb_clipboard_text(void *user_data, const char *text)
{
	RemminaProtocolWidget *gp = (RemminaProtocolWidget *)user_data;
	ArdCuttextParam *param;

	if (gp == NULL || text == NULL)
		return;

	param = g_new(ArdCuttextParam, 1);
	param->gp = gp;
	param->text = g_strdup(text);
	IDLE_ADD((GSourceFunc)ard_queue_cuttext, param);
}

static void
ard_on_cuttext_request(GtkClipboard *clipboard, const gchar *text, RemminaProtocolWidget *gp)
{
	RemminaPluginArdData *gpdata = GET_PLUGIN_DATA(gp);
	GDateTime *t;
	glong diff;
	ArdEvent ev;

	if (gpdata->session == NULL || text == NULL)
		return;

	/* A timer (1 second) to avoid clipboard "loopback": text cut out of the
	 * remote desktop won't paste back into the remote desktop. */
	t = g_date_time_new_now_utc();
	diff = g_date_time_difference(t, gpdata->clipboard_timer) / 100000; /* tenths of a second */
	if (diff < 10)
		return;
	g_date_time_unref(gpdata->clipboard_timer);
	gpdata->clipboard_timer = t;

	/* Ownership of the UTF-8 string transfers to the event queue. */
	ev.type = ARD_EV_CLIPBOARD;
	ev.u.clipboard = g_strdup(text);
	ard_queue_event(gpdata->session, ev);
}

static void
ard_on_cuttext(GtkClipboard *clipboard, GdkEvent *event, RemminaProtocolWidget *gp)
{
	RemminaPluginArdData *gpdata = GET_PLUGIN_DATA(gp);
	RemminaFile *remminafile;

	if (gpdata->session == NULL)
		return;
	remminafile = remmina_plugin_service->protocol_plugin_get_file(gp);
	if (remmina_plugin_service->file_get_int(remminafile, "viewonly", FALSE))
		return;

	gtk_clipboard_request_text(clipboard, (GtkClipboardTextReceivedFunc)ard_on_cuttext_request, gp);
}

/* ------------------------------------------------------------------ */
/*  Realize / scale                                                    */
/* ------------------------------------------------------------------ */

static void
ard_on_realize(RemminaProtocolWidget *gp, gpointer data)
{
	GdkCursor *cursor;

	(void)data;

	/* Canvas-cursor mode (reference default): hide the local OS cursor —
	 * the pointer the user tracks is the host's separately-sent cursor,
	 * rendered as an overlay on the canvas in ard_on_draw. A 1×1 transparent
	 * surface is the standard GTK "invisible cursor" (the native arrow
	 * otherwise floats over the remote screen and duplicates the overlay).
	 * The host's cursor is NOT reshaped onto the local cursor anymore (the
	 * legacy ISS_LOCAL_CURSOR=1 behaviour) — it is drawn on the canvas. */
	{
		cairo_surface_t *blank = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
		cursor = gdk_cursor_new_from_surface(gdk_display_get_default(), blank, 0, 0);
		gdk_window_set_cursor(gtk_widget_get_window(GTK_WIDGET(gp)), cursor);
		g_object_unref(cursor);
		cairo_surface_destroy(blank);
	}
}

static void
ard_update_scale(RemminaProtocolWidget *gp, gint scale)
{
	RemminaPluginArdData *gpdata = GET_PLUGIN_DATA(gp);
	gint width, height;

	if (gpdata == NULL || gpdata->session == NULL)
		return;

	LOCK_BUFFER(FALSE)
	width = gpdata->session->server_w;
	height = gpdata->session->server_h;
	UNLOCK_BUFFER(FALSE)
	gtk_widget_set_size_request(gpdata->drawing_area, scale ? -1 : width, scale ? -1 : height);
	remmina_plugin_service->protocol_plugin_update_align(gp);
}

/* ------------------------------------------------------------------ */
/*  Worker thread                                                      */
/* ------------------------------------------------------------------ */

static void
ard_main(RemminaProtocolWidget *gp)
{
	RemminaPluginArdData *gpdata = GET_PLUGIN_DATA(gp);
	RemminaFile *remminafile;
	ArdSession *s;
	gchar *errmsg = NULL;
	const gchar *raw_server;
	gchar *server = NULL;
	gint port;
	int flags;
	ArdError err;

	remminafile = remmina_plugin_service->protocol_plugin_get_file(gp);
	gpdata->running = TRUE;

	s = ard_session_new();
	gpdata->session = s;

	/* Main-thread → worker input event pipe. If pipe creation fails the
	 * protocol keeps the -1 sentinels and just polls the queue. */
	if (pipe(s->ev_pipe) == 0) {
		flags = fcntl(s->ev_pipe[0], F_GETFL, 0);
		fcntl(s->ev_pipe[0], F_SETFL, flags | O_NONBLOCK);
	} else {
		ARD_WARN("Could not create input event pipe — mouse/keyboard input unavailable");
		s->ev_pipe[0] = -1;
		s->ev_pipe[1] = -1;
	}

	raw_server = remmina_plugin_service->file_get_string(remminafile, "server");
	if (raw_server == NULL || raw_server[0] == '\0')
		raw_server = "127.0.0.1";	/* static literal, never freed */
	remmina_plugin_service->get_server_port(raw_server, ARD_DEFAULT_PORT, &server, &port);
	/* Some remmina files store the VNC display index (1, 2, …). */
	if (port < 100)
		port += 5900;

	s->host = g_strdup(server);
	g_free(server);
	server = NULL;
	s->port = port;
	s->username = g_strdup(remmina_plugin_service->file_get_string(remminafile, "username"));
	s->password = g_strdup(remmina_plugin_service->file_get_string(remminafile, "password"));
	s->alt_session = remmina_plugin_service->file_get_int(remminafile, "alt_session", FALSE);
	s->curtain = remmina_plugin_service->file_get_int(remminafile, "curtain", TRUE);
	s->enable_clipboard = !remmina_plugin_service->file_get_int(remminafile, "disableclipboard", FALSE);
	/* "audio-output" checkbox (default off): checked → offer the ~21 kbps
	 * AAC-ELD tier and decode to a local audio sink (PulseAudio when
	 * present, else ALSA — chosen by ard_sink_new). The user-facing
	 * control is a plain on/off checkbox; the backend is hidden. */
	s->audio_playback = remmina_plugin_service->file_get_int(remminafile, "audio-output", FALSE);
	/* "video-mode" dropdown (default "avc"): AVC / HEVC 4-tile / HEVC
	 * single-tile.  Selects the 0x1c video offer + the decryptor
	 * tiles_per_frame cap.  "avc" / missing / unrecognised → AVC (the
	 * default).  All offers share ARD_VIDEO_SSRC, so nothing else changes. */
	{
		const gchar *vm = remmina_plugin_service->file_get_string(remminafile, "video-mode");
		if (vm != NULL && g_strcmp0(vm, "hevc") == 0)
			s->video_mode = ARD_VIDEO_MODE_HEVC;
		else if (vm != NULL && g_strcmp0(vm, "hevc1") == 0)
			s->video_mode = ARD_VIDEO_MODE_HEVC_1T;
		else
			s->video_mode = ARD_VIDEO_MODE_AVC;
	}
	s->keymap = g_strdup(remmina_plugin_service->file_get_string(remminafile, "keymap"));

	s->cb.user_data = gp;
	s->cb.clipboard_text = ard_cb_clipboard_text;
	s->cb.cursor = ard_cb_cursor;
	s->cb.geometry = ard_cb_geometry;
	s->cb.connect = ard_cb_connect;

	REMMINA_PLUGIN_DEBUG("password resolved from keyring/file: %s (len=%zu)",
			s->password ? "yes" : "NULL", s->password ? strlen(s->password) : 0);

	if (s->password == NULL) {
		/* No saved password — prompt for it, like VNC. Safe to call
		 * from this worker thread: remmina_protocol_widget_dialog
		 * has an explicit sub-thread branch (g_idle_add + condvar). */
		gboolean save;
		gint ret = remmina_plugin_service->protocol_plugin_init_auth(gp,
				REMMINA_MESSAGE_PANEL_FLAG_SAVEPASSWORD,
				_("Enter ARD password"),
				NULL,	/* no username field — set it in the profile */
				NULL,	/* no default password */
				NULL,	/* no domain */
				NULL);
		if (ret != GTK_RESPONSE_OK) {
			REMMINA_PLUGIN_DEBUG("ARD: password prompt cancelled — closing");
			if (!remmina_plugin_service->protocol_plugin_has_error(gp))
				remmina_plugin_service->protocol_plugin_set_error(gp, "%s",
						_("Connection cancelled — no ARD password entered"));
			gpdata->running = FALSE;
			remmina_plugin_service->protocol_plugin_signal_connection_closed(gp);
			return;
		}
		s->password = remmina_plugin_service->protocol_plugin_init_get_password(gp);
		save = remmina_plugin_service->protocol_plugin_init_get_savepassword(gp);
		if (save && s->password && s->password[0])
			remmina_plugin_service->file_set_string(remminafile, "password", s->password);
		else
			remmina_plugin_service->file_set_string(remminafile, "password", NULL);
	}

	err = ard_session_connect(s, &errmsg);
	if (err != ARD_OK) {
		ARD_WARN("ARD connection failed: %s", errmsg ? errmsg : "unknown error");
		if (!remmina_plugin_service->protocol_plugin_has_error(gp)) {
			remmina_plugin_service->protocol_plugin_set_error(gp, "%s",
					errmsg ? errmsg : "connection failed");
		}
		g_free(errmsg);
		gpdata->running = FALSE;
		remmina_plugin_service->protocol_plugin_signal_connection_closed(gp);
		return;
	}

	REMMINA_PLUGIN_DEBUG("Client connected");
	/* Normally already emitted by ard_cb_connect (pre-burst, from the
	 * media layer) — fall back here if that callback never fired. */
	if (!g_atomic_int_get(&gpdata->connect_emitted))
		ard_cb_connect(gp);

	/* The initial framebuffer canvas is created by the first 0x451
	 * (AppleDisplayLayout) geometry callback; blits before that are
	 * skipped by the protocol's NULL-canvas guard. */

	/* Redraw driver on the MAIN loop (g_timeout_add is thread-safe and
	 * attaches to the default main context): repaint no longer depends on
	 * this worker thread being alive — if it stalls or dies, frames that
	 * arrived are still painted by the main loop. Removed again below. */
	gpdata->redraw_source = g_timeout_add(16, ard_redraw_poll, gp);

	for (;;) {
		ard_session_process_input(s);

		/* NO coarse lock around rx_step: it covers network recv + decode,
		 * and holding the render lock for its whole duration stalled the
		 * main loop (on_draw) for tens of seconds — the 60 s black screen.
		 * Pixel safety is enforced inside ard_blit_rect (self-locking). */
		err = ard_session_rx_step(s);

		/* NO dirty-check here: repaint is driven by the main-loop GSource
		 * (ard_redraw_poll), which decouples drawing from this worker
		 * thread's liveness. The worker only sets s->dirty (via the blit
		 * path); the main loop flushes it. */

		if (err != ARD_OK)
			break;
	}

	/* The redraw source is removed on the MAIN thread (ard_close_gtk), not
	 * here: it fires on the main loop and holds the render lock while reading
	 * the session, so removing it from this thread left a window where the
	 * driver was still armed while the session was being torn down (the close
	 * race). Doing it on the main thread — after the worker is joined — means
	 * neither on_draw nor ard_redraw_poll can be in flight when the session is
	 * freed. */

	if (err != ARD_ERR_CANCELLED) {
		REMMINA_PLUGIN_DEBUG("Client disconnected with error: %d", err);
	}
	gpdata->running = FALSE;

	if (!gpdata->connected) {
		/* Closing down: close_connection_timeout already signals. */
	} else {
		remmina_plugin_service->protocol_plugin_signal_connection_closed(gp);
	}
}

static void *
ard_main_thread(gpointer data)
{
	RemminaProtocolWidget *gp = (RemminaProtocolWidget *)data;

	pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, NULL);
	/* DEFERRED (not ASYNC): the close path cancels this thread as a
	 * last resort.  An asynchronous cancel can kill it at *any*
	 * instruction — mid avcodec_send_packet while holding the decoder
	 * mutex, mid glibc malloc, mid GLib — orphaning the lock and
	 * wedging ard_media_stop/ard_decoder_free in a permanent futex
	 * wait (observed: process hung after "state_reset[4]").  With a
	 * deferred cancel it can only die at a syscall boundary, and the
	 * normal path never cancels at all (quit flag + timed join). */
	CANCEL_DEFER;
	ard_main(gp);
	return NULL;
}

/* ------------------------------------------------------------------ */
/*  Plugin entry points                                                */
/* ------------------------------------------------------------------ */

static void
ard_init(RemminaProtocolWidget *gp)
{
	RemminaPluginArdData *gpdata;

	gpdata = g_new0(RemminaPluginArdData, 1);
	g_object_set_data_full(G_OBJECT(gp), "plugin-data", gpdata, g_free);

	gpdata->drawing_area = gtk_drawing_area_new();
	gtk_widget_show(gpdata->drawing_area);
	gtk_container_add(GTK_CONTAINER(gp), gpdata->drawing_area);

	gtk_widget_add_events(
		gpdata->drawing_area,
		GDK_POINTER_MOTION_MASK | GDK_BUTTON_PRESS_MASK
		| GDK_BUTTON_RELEASE_MASK | GDK_KEY_PRESS_MASK
		| GDK_KEY_RELEASE_MASK
		| GDK_SCROLL_MASK | GDK_SMOOTH_SCROLL_MASK
		| GDK_LEAVE_NOTIFY_MASK);
	gtk_widget_set_can_focus(gpdata->drawing_area, TRUE);

	g_signal_connect(G_OBJECT(gpdata->drawing_area), "draw", G_CALLBACK(ard_on_draw), gp);

	gpdata->clipboard_timer = g_date_time_new_now_utc();
	gpdata->pressed_keys = g_ptr_array_new();
	pthread_mutex_init(&gpdata->buffer_mutex, NULL);
}

static gboolean
ard_open_connection(RemminaProtocolWidget *gp)
{
	RemminaPluginArdData *gpdata = GET_PLUGIN_DATA(gp);
	RemminaFile *remminafile;
	gchar *server;
	gint port;
	const gchar *raw_server;

	/* Re-claim the g_log domain slots now, before any worker thread
	 * starts: gi (PyGObject) may have installed its CPython log handler
	 * after our plugin entry ran.  See ard_install_glog_protection. */
	ard_install_glog_protection();

	remminafile = remmina_plugin_service->protocol_plugin_get_file(gp);

	gpdata->connected = TRUE;

	remmina_plugin_service->protocol_plugin_register_hostkey(gp, gpdata->drawing_area);

	g_signal_connect(G_OBJECT(gp), "realize", G_CALLBACK(ard_on_realize), NULL);
	g_signal_connect(G_OBJECT(gpdata->drawing_area), "motion-notify-event", G_CALLBACK(ard_on_motion), gp);
	g_signal_connect(G_OBJECT(gpdata->drawing_area), "leave-notify-event", G_CALLBACK(ard_on_leave), gp);
	g_signal_connect(G_OBJECT(gpdata->drawing_area), "button-press-event", G_CALLBACK(ard_on_button), gp);
	g_signal_connect(G_OBJECT(gpdata->drawing_area), "button-release-event", G_CALLBACK(ard_on_button), gp);
	g_signal_connect(G_OBJECT(gpdata->drawing_area), "scroll-event", G_CALLBACK(ard_on_scroll), gp);
	g_signal_connect(G_OBJECT(gpdata->drawing_area), "key-press-event", G_CALLBACK(ard_on_key), gp);
	g_signal_connect(G_OBJECT(gpdata->drawing_area), "key-release-event", G_CALLBACK(ard_on_key), gp);

	if (!remmina_plugin_service->file_get_int(remminafile, "disableclipboard", FALSE))
		gpdata->clipboard_handler =
			g_signal_connect(G_OBJECT(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD)),
					"owner-change", G_CALLBACK(ard_on_cuttext), gp);

	if (pthread_create(&gpdata->thread, NULL, ard_main_thread, gp)) {
		/* I don't think this will ever happen… */
		g_print("Could not initialize pthread. Falling back to non-thread mode…\n");
		g_timeout_add(0, (GSourceFunc)ard_main, gp);
		gpdata->thread = 0;
	}

	raw_server = remmina_plugin_service->file_get_string(remminafile, "server");

	if (raw_server) {
		remmina_plugin_service->get_server_port(raw_server, ARD_DEFAULT_PORT, &server, &port);
		REMMINA_PLUGIN_AUDIT(_("Connected to %s:%d via ARD"), server, port);
		g_free(server);
		server = NULL;
	} else {
		REMMINA_PLUGIN_AUDIT(_("Connected to (empty server) via ARD"));
	}

	return TRUE;
}

/* Forward declaration: the teardown body is defined just below; the
 * detached helper above calls it. */
static gboolean ard_close_connection_timeout(RemminaProtocolWidget *gp);

/* Detached teardown helper: join the worker thread (if any) with a
 * bounded wait, then run the rest of the close path.  Running this off
 * the main thread is what keeps the UI from hanging when a worker or
 * media thread is slow to notice the quit flag — the main thread only
 * sets quit, shuts the socket down, and returns (see
 * ard_close_connection). */
static gpointer
ard_close_teardown_thread(gpointer data)
{
	RemminaProtocolWidget *gp = (RemminaProtocolWidget *)data;
	RemminaPluginArdData *gpdata = GET_PLUGIN_DATA(gp);

	/* Join the worker thread (if any).  It checks session->quit at every
	 * blocking wait (all recvs carry SO_RCVTIMEO), so it exits within its
	 * next read timeout once quit is set and the socket is shut down.
	 * Worst case: burst drain + wait + settle fits the 10 s window. */
	if (gpdata->thread) {
		struct timespec deadline;
		clock_gettime(CLOCK_REALTIME, &deadline);
		deadline.tv_sec += 10;
		if (pthread_timedjoin_np(gpdata->thread, NULL, &deadline) != 0) {
			ARD_WARN("ARD: worker did not exit in 10s, cancelling");
			pthread_cancel(gpdata->thread);
			clock_gettime(CLOCK_REALTIME, &deadline);
			deadline.tv_sec += 2;
			pthread_timedjoin_np(gpdata->thread, NULL, &deadline);
		}
		gpdata->thread = 0;
	}
	gpdata->running = FALSE;

	/* Run the teardown (clipboard, queuecursor, ard_session_free — which
	 * joins the media threads with their own timeouts — pressed_keys, …).
	 * close_in_progress is NOT reset here: it is cleared at the end of
	 * ard_close_gtk (main thread), so a second ard_close_connection call
	 * that lands before the idle runs still sees the in-flight flag and
	 * bails, rather than spawning a second helper whose ard_close_gtk
	 * would hit already-freed state. */
	ard_close_connection_timeout(gp);

	return NULL;
}

/* Whole session teardown, run on the main thread. The detached helper
 * (ard_close_connection_timeout) only POSTS this — it no longer touches the
 * session, the render mutex, or the redraw driver. Doing it here (instead of
 * on the helper thread) removes the close race: on_draw and ard_redraw_poll
 * run on this same thread and hold the render lock while reading
 * gpdata->session, so the helper thread could free the session (or destroy
 * the mutex) under them. On the main thread none of those callbacks are in
 * flight, and the redraw driver is stopped first. One-shot. */
static gboolean
ard_close_gtk(gpointer user_data)
{
	RemminaProtocolWidget *gp = (RemminaProtocolWidget *)user_data;
	RemminaPluginArdData *gpdata = GET_PLUGIN_DATA(gp);

	if (gpdata == NULL)
		return G_SOURCE_REMOVE;

	/* Stop the redraw driver FIRST: it fires on this thread and holds the
	 * render lock while reading the session, so it must be gone before the
	 * session is freed. (Used to be removed on the worker thread — that left
	 * a window where the driver was still armed while the session was being
	 * torn down.) */
	if (gpdata->redraw_source != 0) {
		g_source_remove(gpdata->redraw_source);
		gpdata->redraw_source = 0;
	}

	/* Free the protocol session (closes socket, cipher, event pipe). On the
	 * main thread, so on_draw / ard_redraw_poll are not in flight. */
	if (gpdata->session != NULL) {
		ard_session_free(gpdata->session);
		gpdata->session = NULL;
	}

	g_ptr_array_free(gpdata->pressed_keys, TRUE);
	gpdata->pressed_keys = NULL;
	g_date_time_unref(gpdata->clipboard_timer);
	gpdata->clipboard_timer = NULL;

	/* Render mutex: no longer in flight on this thread and the worker is
	 * joined, so it is safe to destroy. */
	pthread_mutex_destroy(&gpdata->buffer_mutex);

	/* unregister the clipboard monitor (mirrors the VNC plugin) */
	if (gpdata->clipboard_handler) {
		g_signal_handler_disconnect(
				G_OBJECT(gtk_clipboard_get(GDK_SELECTION_CLIPBOARD)),
				gpdata->clipboard_handler);
		gpdata->clipboard_handler = 0;
	}

	if (gpdata->queuecursor_handler) {
		g_source_remove(gpdata->queuecursor_handler);
		gpdata->queuecursor_handler = 0;
	}
	if (gpdata->queuecursor_surface) {
		cairo_surface_destroy(gpdata->queuecursor_surface);
		gpdata->queuecursor_surface = NULL;
	}

	remmina_plugin_service->protocol_plugin_signal_connection_closed(gp);

#ifdef HAVE_MALLOC_TRIM
	malloc_trim(0);
#endif

	/* Clear the in-flight flag LAST, after every free above. A second
	 * ard_close_connection that lands before this idle ran still sees the
	 * flag set and bails (see the helper above), so it cannot spawn a
	 * second helper whose ard_close_gtk would double-free the session. */
	g_atomic_int_set(&gpdata->close_in_progress, 0);

	return G_SOURCE_REMOVE;
}

static gboolean
ard_close_connection_timeout(RemminaProtocolWidget *gp)
{
	RemminaPluginArdData *gpdata = GET_PLUGIN_DATA(gp);
	gchar *server = NULL;
	gint port = ARD_DEFAULT_PORT;
	RemminaFile *remminafile;

	remminafile = remmina_plugin_service->protocol_plugin_get_file(gp);

	{
		const gchar *raw_server = remmina_plugin_service->file_get_string(remminafile, "server");
		if (raw_server) {
			remmina_plugin_service->get_server_port(raw_server, ARD_DEFAULT_PORT, &server, &port);
		}
	}
	REMMINA_PLUGIN_AUDIT(_("Disconnected from %s:%d via ARD"), server ? server : "?", port);
	g_free(server);
	server = NULL;

	/* Stop the media threads HERE (on the helper thread), not in the
	 * main-thread ard_close_gtk: ard_session_free calls ard_media_stop,
	 * which joins punch/jiggle/RX/RTCP — up to 5 s each — so a wedged UDP
	 * thread could freeze the UI for ~20 s. Running it here keeps the UI
	 * free. Idempotent (its own comment), so the main-thread
	 * ard_session_free finds the *_started flags already cleared and has
	 * nothing to join. The freeing itself still happens on the main
	 * thread, so the close race stays fixed. */
	if (gpdata->session != NULL)
		ard_media_stop(gpdata->session);

	/* The caller (the detached teardown helper, or the main-thread
	 * fallback) has already joined the worker thread, so the worker's
	 * running flag is FALSE here. All session / GTK cleanup is posted to
	 * the main thread (ard_close_gtk) — this thread only posts the GTK
	 * half; it does not free the session or destroy the mutex (that is
	 * what removes the close race). */
	{
		GSource *src = g_idle_source_new();
		g_source_set_callback(src, (GSourceFunc)ard_close_gtk, gp, NULL);
		g_source_attach(src, g_main_context_default());
		g_source_unref(src);
	}

	return FALSE;
}

static gboolean
ard_close_connection(RemminaProtocolWidget *gp)
{
	RemminaPluginArdData *gpdata = GET_PLUGIN_DATA(gp);

	gpdata->connected = FALSE;

	/* Tell the worker to stop before cancelling it; rx_step then returns
	 * ARD_ERR_CANCELLED and the thread exits quietly. */
	if (gpdata->session)
		gpdata->session->quit = 1;

	/* A close is already in flight — let that helper thread finish the
	 * teardown rather than racing a second one against it. */
	if (g_atomic_int_get(&gpdata->close_in_progress))
		return FALSE;
	g_atomic_int_set(&gpdata->close_in_progress, 1);

	/* Shutdown the data path so an in-flight recv returns immediately.
	 * The worker + media threads then notice the quit flag and exit on
	 * their own.  The join + teardown happen on a DETACHED helper thread
	 * (ard_close_teardown_thread) so the UI never blocks on them. */
	if (gpdata->session && gpdata->session->sock >= 0)
		shutdown(gpdata->session->sock, SHUT_RDWR);

	{
		pthread_t teardown_thread;
		if (pthread_create(&teardown_thread, NULL, ard_close_teardown_thread, gp) == 0) {
			pthread_detach(teardown_thread);
		} else {
			/* pthread_create failed — fall back to the main thread so the
			 * session is still torn down.  Blocking, but only on the rare
			 * thread-creation failure. */
			ARD_WARN("ARD: teardown thread create failed — running on main");
			ard_close_teardown_thread(gp);
		}
	}
	return FALSE;
}

static gboolean
ard_query_feature(RemminaProtocolWidget *gp, const RemminaProtocolFeature *feature)
{
	(void)gp;
	(void)feature;
	return TRUE;
}

static void
ard_call_feature(RemminaProtocolWidget *gp, const RemminaProtocolFeature *feature)
{
	RemminaPluginArdData *gpdata = GET_PLUGIN_DATA(gp);
	RemminaFile *remminafile;

	if (gpdata == NULL)
		return;

	switch (feature->id) {
	case ARD_FEATURE_REFRESH:
		if (gpdata->session)
			ard_session_request_full_fbu(gpdata->session);
		break;
	case ARD_FEATURE_UNFOCUS:
		ard_release_key(gp, 0);
		break;
	case ARD_FEATURE_SCALE:
		remminafile = remmina_plugin_service->protocol_plugin_get_file(gp);
		ard_update_scale(gp, remmina_plugin_service->file_get_int(remminafile, "scale", FALSE));
		break;
	case ARD_FEATURE_VIEWONLY:
		/* The handlers read the setting live; nothing to do here. */
		break;
	default:
		break;
	}
}

static void
ard_send_keystrokes(RemminaProtocolWidget *gp, const guint keystrokes[], const gint keylen)
{
	RemminaPluginArdData *gpdata = GET_PLUGIN_DATA(gp);
	remmina_plugin_service->protocol_plugin_send_keys_signals(gpdata->drawing_area, keystrokes, keylen, GDK_KEY_PRESS | GDK_KEY_RELEASE);
}

/* ------------------------------------------------------------------ */
/*  Settings / features / plugin description                           */
/* ------------------------------------------------------------------ */

static const RemminaProtocolSetting ard_basic_settings[] = {
	{
		REMMINA_PROTOCOL_SETTING_TYPE_SERVER,
		"server",
		NULL,
		FALSE,
		NULL,
		NULL,
		NULL,
		NULL
	},
	{
		REMMINA_PROTOCOL_SETTING_TYPE_TEXT,
		"username",
		N_("Username"),
		FALSE,
		NULL,
		NULL,
		NULL,
		NULL
	},
	{
		REMMINA_PROTOCOL_SETTING_TYPE_PASSWORD,
		"password",
		N_("Password"),
		FALSE,
		NULL,
		NULL,
		NULL,
		NULL
	},
	{
		REMMINA_PROTOCOL_SETTING_TYPE_KEYMAP,
		"keymap",
		NULL,
		FALSE,
		NULL,
		NULL,
		NULL,
		NULL
	},
	{
		REMMINA_PROTOCOL_SETTING_TYPE_END,
		NULL,
		NULL,
		FALSE,
		NULL,
		NULL,
		NULL,
		NULL
	}
};

/* "video-mode" dropdown options — (stored value, display label) pairs.
 * ORDER MATTERS: the combo selects index 0 when a profile has no
 * "video-mode" value yet, so AVC (the default) must be first.
 * NOTE: the HEVC single-tile mode (ARD_VIDEO_MODE_HEVC_1T / "hevc1") is
 * deliberately NOT offered — it tested too bandwidth-hungry even on fast
 * networks (2026-12-12).  The machinery stays in place; reinstating it is
 * just re-adding the entry here.  A hand-edited profile with
 * video-mode=hevc1 still selects it. */
static gpointer video_mode_list[] =
{
	"avc",   N_("Standard (AVC)"),
	"hevc",  N_("High performance (HEVC)"),
	NULL
};

static const RemminaProtocolSetting ard_advanced_settings[] = {
	{
		REMMINA_PROTOCOL_SETTING_TYPE_CHECK,
		"alt_session",
		N_("Alternate session (virtual display)"),
		FALSE,
		NULL,
		NULL,
		NULL,
		NULL
	},
	{
		REMMINA_PROTOCOL_SETTING_TYPE_CHECK,
		"curtain",
		N_("Screen curtain"),
		TRUE,	/* reference default: curtain ON (virtual display) — the
		 * daemon's physical-screen path streams a single legacy
		 * H.264 SSRC not keyed by the 0x1c offer */
		NULL,
		NULL,
		NULL,
		NULL
	},
	{
		REMMINA_PROTOCOL_SETTING_TYPE_CHECK,
		"disableclipboard",
		N_("Turn off clipboard sync"),
		FALSE,
		NULL,
		NULL,
		NULL,
		NULL
	},
	{
		REMMINA_PROTOCOL_SETTING_TYPE_CHECK,
		"viewonly",
		N_("View only"),
		FALSE,
		NULL,
		NULL,
		NULL,
		NULL
	},
	{
		REMMINA_PROTOCOL_SETTING_TYPE_CHECK,
		"showcursor",
		N_("Show remote cursor"),
		FALSE,
		NULL,
		NULL,
		NULL,
		NULL
	},
	{
		REMMINA_PROTOCOL_SETTING_TYPE_CHECK,
		"audio-output",
		N_("Play remote audio"),
		FALSE,
		NULL,
		N_("Play the remote Mac's audio locally (48 kHz stereo). "
		   "Requires libfdk-aac (v2.0.4+); if it is missing, remote audio "
		   "stays off and video is unaffected."),
		NULL,
		NULL
	},
	{
		REMMINA_PROTOCOL_SETTING_TYPE_SELECT,
		"video-mode",
		N_("Video mode"),
		FALSE,
		video_mode_list,
		N_("High performance (HEVC): Apple's 4:4:4 HEVC, best quality — "
		   "4 tiles by default, or a single self-contained picture per "
		   "frame (more bandwidth, no cross-tile artifacts). "
		   "Standard (AVC): H.264 4:2:0, single-tile — lower quality and "
		   "bandwidth, hardware-decodable, for links worse than perfect."),
		NULL,
		NULL
	},
	{
		REMMINA_PROTOCOL_SETTING_TYPE_END,
		NULL,
		NULL,
		FALSE,
		NULL,
		NULL,
		NULL,
		NULL
	}
};

static const RemminaProtocolFeature ard_features[] = {
	{
		REMMINA_PROTOCOL_FEATURE_TYPE_TOOL,
		ARD_FEATURE_REFRESH,
		N_("Refresh"),
		NULL,
		NULL
	},
	{
		REMMINA_PROTOCOL_FEATURE_TYPE_SCALE,
		ARD_FEATURE_SCALE,
		NULL,
		NULL,
		NULL
	},
	{
		REMMINA_PROTOCOL_FEATURE_TYPE_UNFOCUS,
		ARD_FEATURE_UNFOCUS,
		NULL,
		NULL,
		NULL
	},
	{
		REMMINA_PROTOCOL_FEATURE_TYPE_VIEWONLY,
		ARD_FEATURE_VIEWONLY,
		GINT_TO_POINTER(REMMINA_PROTOCOL_FEATURE_PREF_CHECK),
		"viewonly",
		N_("View only")
	},
	{
		REMMINA_PROTOCOL_FEATURE_TYPE_END,
		0,
		NULL,
		NULL,
		NULL
	}
};

static RemminaProtocolPlugin remmina_plugin_ard = {
	REMMINA_PLUGIN_TYPE_PROTOCOL,
	ARD_PLUGIN_NAME,
	ARD_PLUGIN_DESCRIPTION,
	GETTEXT_PACKAGE,
	ARD_PLUGIN_VERSION,
	ARD_PLUGIN_APPICON,
	ARD_PLUGIN_SSH_APPICON,
	ard_basic_settings,
	ard_advanced_settings,
	REMMINA_PROTOCOL_SSH_SETTING_TUNNEL,
	ard_features,
	ard_init,
	ard_open_connection,
	ard_close_connection,
	ard_query_feature,
	ard_call_feature,
	ard_send_keystrokes,
	NULL,
	NULL,
	NULL,
};

/* ------------------------------------------------------------------ */
/*  g_log protection (the "graceless quit" hang)                      */
/* ------------------------------------------------------------------ */
/*
 * This Remmina is built WITH_PYTHONLIBS=ON: CPython + PyGObject (gi)
 * are embedded in the process.  gi installs a g_log handler that routes
 * messages INTO the Python interpreter (PyErr_WarnEx + the warnings
 * machinery).  A g_log() from a non-Python thread (our worker) then runs
 * CPython code under the GIL; if that thread is pthread_cancel'ed
 * mid-handler it dies holding a CPython lock, and every later g_log() in
 * the process blocks forever on the orphaned lock (sudo gdb on
 * hang-probe6.log showed exactly this: main thread frozen in futex_wait
 * on _PyRuntime, chain  ard_decoder_free → g_array_free → g_log → gi →
 * PyErr_WarnEx).
 *
 * HOW GLib dispatches (verified against glib 2.80 source, gmessages.c):
 *   g_logv() looks up ONE per-domain handler list and walks it head-first,
 *   falling back to g_log_default_handler (stderr).  There is NO
 *   cross-domain fallback — a message for domain "GLib" is only ever seen
 *   by a handler registered for "GLib".  g_log_set_handler() PREPENDS, so
 *   the most-recently-registered handler for a domain wins.  glib's own
 *   g_return_if_fail() emits its CRITICAL under G_LOG_DOMAIN, which for
 *   garray.c & friends is the string "GLib" (not NULL) — that is why the
 *   NULL/default-domain slot is NOT the one that matters here.
 *
 * WHICH DOMAINS gi CLAIMS (verified by LD_PRELOAD-ing g_log_set_handler
 * under the real PyGObject): exactly three, all at WARNING|CRITICAL:
 *   "GLib", "GLib-GObject", "GThread".  Only messages in these domains are
 *   the ones routed into CPython; every other GLib domain already goes to
 *   stderr via the default handler and cannot deadlock.
 *
 * The trigger in our code was g_byte_array_free(NULL) — that assertion's
 * CRITICAL is emitted under domain "GLib".  Two-part fix:
 *   (1) NULL-safe frees (ard_bafree) remove the trigger;
 *   (2) this handler claims the three domains gi owns (we run at connect
 *       time, strictly AFTER gi imported, so we are prepended ahead of it)
 *       and writes with snprintf + write(2) only — no glib locks, no
 *       allocation, no Python — so no GLib assertion on a worker thread
 *       can drag CPython into the hot path again.
 */
static void
ard_glog_to_stderr(GLogLevelFlags level, const char *domain, const char *message)
{
	char buf[2048];
	const char *sev = (level & G_LOG_LEVEL_ERROR) ? "ERROR" :
		(level & G_LOG_LEVEL_CRITICAL) ? "CRITICAL" :
		(level & G_LOG_LEVEL_WARNING) ? "WARNING" :
		(level & G_LOG_LEVEL_MESSAGE) ? "MESSAGE" : "DEBUG";
	int n;

	/* Verbose (DEBUG) lines are gated on the same debug flag as ARD_LOG:
	 *  only emitted when G_MESSAGES_DEBUG=ard/"all" or ARD_DEBUG is set.
	 *  GLib's own default handler applies exactly this gate; our lock-free
	 *  protection handler must too, or it floods stderr with per-frame /
	 *  per-packet debug in a normal run.  ERROR / CRITICAL / WARNING /
	 *  MESSAGE are never gated — only pure-DEBUG lines are. */
	if ((level & (G_LOG_LEVEL_ERROR | G_LOG_LEVEL_CRITICAL |
	               G_LOG_LEVEL_WARNING | G_LOG_LEVEL_MESSAGE)) == 0 &&
	    (level & G_LOG_LEVEL_DEBUG) && !ard_debug_enabled())
		return;

	if (message == NULL)
		message = "";
	/* Plain C (not g_snprintf/g_malloc): this runs inside g_log dispatch,
	 * possibly on a worker thread mid-assertion; keep it lock-free and
	 * allocation-free so it can never recurse into glib or CPython. */
	n = snprintf(buf, sizeof(buf), "%s [%s]: %s", sev,
		domain == NULL ? "-" : domain, message);
	if (n < 0)
		return;
	if (n >= (int)sizeof(buf))
		n = (int)sizeof(buf) - 1;
	(void)write(STDERR_FILENO, buf, (size_t)n);
	(void)write(STDERR_FILENO, "\n", 1);
}

static void
ard_glog_handler(const gchar *domain, GLogLevelFlags level,
	const gchar *message, gpointer user_data)
{
	(void)user_data;
	ard_glog_to_stderr(level, domain, message);
}

/* Handler IDs so every connect REPLACES our earlier registrations instead
 * of accumulating one handler per connect in each domain's list. */
static guint ard_hid_glib = 0;
static guint ard_hid_gobj = 0;
static guint ard_hid_thr  = 0;
static guint ard_hid_def  = 0;
static guint ard_hid_ard  = 0;

/* ------------------------------------------------------------------ */
/*  Fatal-signal backtrace dump — DEBUG-GATED (installed only when     */
/*  ard_debug_enabled(); never in prod — backtrace_symbols_fd          */
/*  allocates, so it is not async-signal-safe).  Diagnosed the         */
/*  0x451-resize crash; kept for future field crashes when debugging   */
/*  is on.  execinfo.h / signal.h come from the file-top includes;     */
/*  string.h (memset) is included at the top too.                      */
/* ------------------------------------------------------------------ */
static void
ard_crash_dump(int sig, siginfo_t *si, void *uc)
{
	char buf[96];
	int n = snprintf(buf, sizeof(buf),
		"ard: FATAL signal %d (si_code=%d si_addr=%p)\n",
		sig, si ? si->si_code : -1, si ? si->si_addr : NULL);
	if (n > 0)
		(void)write(STDERR_FILENO, buf, (size_t)n);
	{
		void *frames[48];
		int cnt = backtrace(frames, 48);
		backtrace_symbols_fd(frames, cnt, STDERR_FILENO);
	}
	signal(sig, SIG_DFL);
	raise(sig);
}

static void
ard_install_crash_handler(void)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = ard_crash_dump;
	sa.sa_flags = SA_RESETHAND | SA_SIGINFO;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	sigaction(SIGFPE, &sa, NULL);
	sigaction(SIGABRT, &sa, NULL);
}

static void
ard_install_glog_protection(void)
{
	/* Replace any earlier registration of ours (runs on every connect). */
	if (ard_hid_glib) g_log_remove_handler("GLib",         ard_hid_glib);
	if (ard_hid_gobj) g_log_remove_handler("GLib-GObject", ard_hid_gobj);
	if (ard_hid_thr)  g_log_remove_handler("GThread",      ard_hid_thr);
	if (ard_hid_def)  g_log_remove_handler(NULL,           ard_hid_def);
	if (ard_hid_ard)  g_log_remove_handler("ard",          ard_hid_ard);

	/* Claim the three domains PyGObject routes into CPython (plus the
	 * default "" and our own "ard" for completeness).  G_LOG_LEVEL_MASK
	 * covers every level so no level slips through to gi's handler. */
	ard_hid_glib = g_log_set_handler("GLib",         G_LOG_LEVEL_MASK, ard_glog_handler, NULL);
	ard_hid_gobj = g_log_set_handler("GLib-GObject", G_LOG_LEVEL_MASK, ard_glog_handler, NULL);
	ard_hid_thr  = g_log_set_handler("GThread",      G_LOG_LEVEL_MASK, ard_glog_handler, NULL);
	ard_hid_def  = g_log_set_handler(NULL,           G_LOG_LEVEL_MASK, ard_glog_handler, NULL);
	ard_hid_ard  = g_log_set_handler("ard",          G_LOG_LEVEL_MASK, ard_glog_handler, NULL);
}

static guint ard_hb_n = 0;
static gboolean
ard_mainloop_heartbeat(gpointer data)
{
	(void)data;
	ard_hb_n++;
	return G_SOURCE_CONTINUE;
}

/* Watchdog (debug-gated): dumps the MAIN thread's backtrace when its
 * heartbeat stops advancing (no ptrace needed: SIGUSR2 handler runs on
 * the main thread). */
static volatile int ard_watchdog_on = 1;
static void *ard_main_pth = NULL;

static void
ard_sigusr2_dump(int sig)
{
	void *bt[64];
	int n;
	int fd = STDERR_FILENO;
	char buf[96];
	int len;
	(void)sig;
	n = backtrace(bt, 64);
	len = snprintf(buf, sizeof buf, "ard: WATCHDOG: MAIN-THREAD-STACK tid=%ld (n=%d):\n",
		(long)syscall(SYS_gettid), n);
	if (len > 0)
	{
		ssize_t r = write(fd, buf, (size_t)len);
		(void)r;
	}
	backtrace_symbols_fd(bt, n, fd);
}

static void *
ard_watchdog_thread(void *arg)
{
	(void)arg;
	unsigned long last = 0;
	time_t last_nudge = 0;
	while (ard_watchdog_on)
	{
		int slept = 0;
		/* Fix 4: the check window MUST exceed the heartbeat period
		 * (2000 ms above) — at 1.5 s a HEALTHY main loop shows no
		 * progress between checks (1.5 < 2.0), so "stuck" fired
		 * every 6 s while the main thread sat idle in poll (the
		 * dumped stacks).  3 s guarantees a healthy 2 s heartbeat
		 * advances inside every window; a genuinely wedged main
		 * loop still starves the timer and trips the nudge. */
		while (slept < 6 && ard_watchdog_on)
		{
			g_usleep(500000);
			slept++;
		}
		if (!ard_watchdog_on)
			break;
		{
			unsigned long now = (unsigned long)ard_hb_n;
			time_t t = time(NULL);
			if (now == last && t - last_nudge > 6)
			{
				last_nudge = t;
				ARD_WARN("WATCHDOG: heartbeat stuck at #%lu >6s — nudging main thread (SIGUSR2)", now);
				fflush(NULL);
				pthread_kill((pthread_t)ard_main_pth, SIGUSR2);
			}
			last = now;
		}
	}
	return NULL;
}

static void
ard_install_watchdog(void)
{
	struct sigaction sa;
	pthread_t wd;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = ard_sigusr2_dump;
	sa.sa_flags = SA_RESTART;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGUSR2, &sa, NULL);
	ard_main_pth = (void *)(gintptr)pthread_self();
	pthread_create(&wd, NULL, ard_watchdog_thread, NULL);
	pthread_detach(wd);
}

G_MODULE_EXPORT
gboolean
remmina_plugin_entry(RemminaPluginService *service)
{
	TRACE_CALL(__func__);
	remmina_plugin_service = service;
	bindtextdomain(GETTEXT_PACKAGE, REMMINA_RUNTIME_LOCALEDIR);
	bind_textdomain_codeset(GETTEXT_PACKAGE, "UTF-8");
	ard_install_glog_protection();
	/* Crash-time backtrace + main-loop liveness watchdog: diagnostic
	 * only.  Active when the debug gate is on (ARD_DEBUG /
	 * G_MESSAGES_DEBUG=ard|all); silent otherwise — the crash handler
	 * allocates, so it must never be installed in prod. */
	if (ard_debug_enabled()) {
		ard_install_crash_handler();
		g_timeout_add(2000, ard_mainloop_heartbeat, NULL);
		ard_install_watchdog();
	}
	service->register_plugin((RemminaPlugin *)&remmina_plugin_ard);
	return TRUE;
}
