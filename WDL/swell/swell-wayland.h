/* Cockos SWELL (Simple/Small Win32 Emulation Layer for Linux/OSX)
   Copyright (C) 2006 and later, Cockos, Inc.

    This software is provided 'as-is', without any express or implied
    warranty.  In no event will the authors be held liable for any damages
    arising from the use of this software.

    Permission is granted to anyone to use this software for any purpose,
    including commercial applications, and to alter it and redistribute it
    freely, subject to the following restrictions:

    1. The origin of this software must not be misrepresented; you must not
       claim that you wrote the original software. If you use this software
       in a product, an acknowledgment in the product documentation would be
       appreciated but is not required.
    2. Altered source versions must be plainly marked as such, and must not be
       misrepresented as being the original software.
    3. This notice may not be removed or altered from any source distribution.


  */


#pragma once

#include "swell.h"
#include <stdint.h>

static const int SWELL_WAYLAND_SCALE_ONE = 120;
static const int SWELL_WAYLAND_MAX_INTEGER_SCALE = 16;

static inline int swell_wayland_pixels(int logical, int scale)
{
  const int64_t product = (int64_t)logical * scale;
  const int half = SWELL_WAYLAND_SCALE_ONE / 2;
  return (int)((product + (product < 0 ? -half : half)) / SWELL_WAYLAND_SCALE_ONE);
}

static inline int swell_wayland_output_scale(int physical, int logical, int integer_scale)
{
  if (physical > 0 && logical > 0)
  {
    const int64_t scale = ((int64_t)physical * SWELL_WAYLAND_SCALE_ONE + logical / 2) / logical;
    if (scale > 0 && scale <= SWELL_WAYLAND_MAX_INTEGER_SCALE * SWELL_WAYLAND_SCALE_ONE) return (int)scale;
  }
  return integer_scale * SWELL_WAYLAND_SCALE_ONE;
}

static const int max_window_size_pixels = 32768;

static inline int ceil_scale(int v, int s)
{
  const int64_t n = (int64_t)v * SWELL_WAYLAND_SCALE_ONE;
  return (int)(n / s + (n % s > 0));
}

static inline int floor_scale(int v, int s)
{
  const int64_t n = (int64_t)v * SWELL_WAYLAND_SCALE_ONE;
  return (int)(n / s - (n % s < 0));
}

static inline int min_logical_size(int pixels, int scale)
{
  if (pixels <= 0) return 0;
  const int64_t minimum = (int64_t)pixels * SWELL_WAYLAND_SCALE_ONE - SWELL_WAYLAND_SCALE_ONE / 2;
  return (int)((minimum + scale - 1) / scale);
}

struct wl_display;
struct wl_interface;
struct wl_proxy;
struct wl_pointer;
struct wl_subsurface;
struct wl_surface;
struct wl_buffer;
struct wl_region;

enum SWELL_WaylandSurfaceRole { SWELL_WAYLAND_TOPLEVEL, SWELL_WAYLAND_POPUP, SWELL_WAYLAND_SUBSURFACE, SWELL_WAYLAND_DRAG_ICON };
enum { SWELL_WAYLAND_MOUSE_ENTER = 0x2a1, SWELL_WAYLAND_MOUSE_LEAVE = 0x2a3 };
struct SWELL_WaylandView;
bool swell_wayland_view_bounds(HWND hwnd, HWND top, RECT &rect, RECT &clip);
SWELL_WaylandView *swell_wayland_view_create(HWND owner, const RECT *rect);
void swell_wayland_view_destroy(SWELL_WaylandView *view);
void swell_wayland_view_cancel_input(SWELL_WaylandView *view);
void swell_wayland_view_move(SWELL_WaylandView *view, RECT &clip, const RECT *full, wl_subsurface *child);
void swell_wayland_view_show(SWELL_WaylandView *view, bool visible);
bool swell_wayland_view_has_pointer(SWELL_WaylandView *view, POINT *point = NULL);
bool swell_wayland_can_warp_pointer();
void swell_wayland_view_warp_pointer(SWELL_WaylandView *view, int x, int y);
void swell_wayland_view_set_cursor(SWELL_WaylandView *view, const char *name, const uint32_t *pixels, int width, int height, int hotspot_x, int hotspot_y);
void swell_wayland_view_return_key(SWELL_WaylandView *view, uint32_t code, unsigned state, bool down);
wl_region *swell_wayland_create_region();
const char *swell_wayland_view_output(SWELL_WaylandView *view, RECT *rect);
int swell_wayland_cursor_size();
int swell_wayland_xwayland_buffer_scale();
wl_surface *swell_wayland_view_surface(SWELL_WaylandView *view, int *scale = NULL);
bool swell_wayland_first_uri_path(const char *data, size_t size, char *out, size_t capacity);
struct _GMainContext *swell_wayland_clipboard_context();
void swell_wayland_read_clipboard_text(void (*receive)(void *, const char *, size_t), void *data);

bool swell_wayland_send_clipboard(const char *type, int fd);
bool swell_load_wlserver();
wl_display *swell_wayland_client_open(wl_display *session);
bool swell_wayland_client_close(wl_display *client);
wl_proxy *swell_wayland_client_share(wl_display *client, wl_proxy *object, const wl_interface *type, HWND hwnd);
void swell_wayland_client_forget(wl_proxy *object);
HWND swell_wayland_client_window(wl_surface *surface);
void swell_wayland_client_pointer_enter(wl_surface *surface, uint32_t seat, uint32_t serial);
void swell_wayland_default_cursor(HWND hwnd);

struct wl_compositor;
struct wl_event_queue;
struct wl_shm;
struct wl_registry;
struct wl_seat;
struct xdg_wm_base;
struct pollfd;
struct xdg_surface;
struct xdg_toplevel;

struct PopupParent
{
  const char *app_id = NULL;
  xdg_toplevel *toplevel = NULL, *owner = NULL;
  xdg_surface *role = NULL;
  wl_surface *surface = NULL, *editor = NULL;
  int x = 0, y = 0, scale = SWELL_WAYLAND_SCALE_ONE;
  uint32_t seat = 0;
};

xdg_wm_base *swell_wayland_bind_shell(wl_registry *, uint32_t name, uint32_t version);
void *swell_wayland_queue_wrapper(void *proxy, wl_event_queue *);
void swell_wayland_release_seat(wl_seat *);
void swell_wayland_block_host_input(wl_display *, wl_surface *, bool);
void swell_wayland_set_menu_input_parent(wl_display *, wl_surface *, bool);
bool swell_wayland_commit_blank(wl_shm *, wl_surface *, int width, int height, POINT &buffer_size,
    wl_buffer **cache = NULL);
bool swell_wayland_flush(wl_display *, pollfd &);
void swell_wayland_cancel_read();
wl_display *swell_wayland_display();
bool swell_wayland_popup_parent(SWELL_WaylandView *, PopupParent &);

struct XWaylandCursor
{
  wl_pointer *pointer;
  wl_surface *surface;
  uint32_t serial;
  int x, y;
};

int swell_xwl_raw_start(wl_display *);
void swell_xwl_stop();
void swell_xwl_enter_editor(uint32_t window);
void swell_xwl_set_cursor(const XWaylandCursor &request, const char *name);
void swell_wayland_set_popup_cursor(const XWaylandCursor &request, wl_surface *&surface, int scale, const char *name);
void swell_xwl_set_locked_editor(wl_surface *surface);
wl_surface *swell_xwl_editor_parent(wl_surface *);
wl_subsurface *swell_xwl_attach(uint32_t, wl_surface *, int, int, int, uint32_t editor = 0,
    wl_surface *key_parent = NULL, bool tooltip = false);
void swell_xwl_set_scale(wl_subsurface *, int scale);
void swell_xwl_move(wl_subsurface *, int x, int y);
void swell_xwl_detach(wl_subsurface *&role);
wl_display *swell_xwl_dialog_display(wl_display *session, wl_compositor *&compositor, wl_shm *&shm);
void swell_xwl_set_fullscreen(PopupParent &, const RECT &);
wl_proxy *swell_xwl_dialog_proxy(wl_proxy *proxy);
void swell_xwl_close_dialog_display();
xdg_wm_base *swell_xwl_set_menu_queue(wl_event_queue *, int);
uint32_t swell_wayland_input_serial();
void swell_xwl_record_press(wl_surface *, uint32_t seat, uint32_t serial);
void swell_xwl_forget_press(wl_surface *);
uint32_t swell_xwl_move_serial(uint32_t seat, wl_surface *parent);
wl_surface *swell_xwl_last_press(uint32_t seat, uint32_t *serial = NULL);
