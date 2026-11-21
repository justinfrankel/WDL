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

struct wl_display;
struct wl_interface;
struct wl_proxy;
struct wl_surface;

enum SWELL_WaylandSurfaceRole { SWELL_WAYLAND_TOPLEVEL, SWELL_WAYLAND_POPUP, SWELL_WAYLAND_SUBSURFACE, SWELL_WAYLAND_DRAG_ICON };
enum { SWELL_WAYLAND_MOUSE_ENTER = 0x2a1, SWELL_WAYLAND_MOUSE_LEAVE = 0x2a3 };
struct SWELL_WaylandView;
bool swell_wayland_view_bounds(HWND hwnd, HWND top, RECT &rect, RECT &clip);
SWELL_WaylandView *swell_wayland_view_create(HWND owner, const RECT *rect);
void swell_wayland_view_destroy(SWELL_WaylandView *view);
void swell_wayland_view_cancel_input(SWELL_WaylandView *view);
void swell_wayland_view_move(SWELL_WaylandView *view, const RECT *rect);
void swell_wayland_view_show(SWELL_WaylandView *view, bool visible);

bool swell_wayland_send_clipboard(const char *type, int fd);
bool swell_load_wlserver();
wl_display *swell_wayland_client_open(wl_display *session);
bool swell_wayland_client_close(wl_display *client);
wl_proxy *swell_wayland_client_share(wl_display *client, wl_proxy *object, const wl_interface *type, HWND hwnd);
void swell_wayland_client_forget(wl_proxy *object);
HWND swell_wayland_client_window(wl_surface *surface);
void swell_wayland_client_pointer_enter(wl_surface *surface, uint32_t seat, uint32_t serial);
void swell_wayland_default_cursor(HWND hwnd);
