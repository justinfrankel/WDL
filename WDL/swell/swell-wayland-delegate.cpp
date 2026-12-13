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


#include <wayland-client-core.h>
#include <wayland-server-core.h>
#ifdef SWELL_RUNTIME_IMPORTS
#include <wlclient-imports.h>
#define SWELL_DEFINE_IMPORTS
#include <wlserver-imports.h>
#undef SWELL_DEFINE_IMPORTS
#endif
#include <wayland-client.h>
#include <wayland-server.h>
#include "xdg-shell-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "xdg-output-unstable-v1-server-protocol.h"
#include "linux-dmabuf-v1-client-protocol.h"
#include "linux-drm-syncobj-v1-client-protocol.h"
#include "viewporter-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "cursor-shape-v1-client-protocol.h"
#include "pointer-constraints-unstable-v1-client-protocol.h"
#include "relative-pointer-unstable-v1-client-protocol.h"
#include "pointer-warp-v1-client-protocol.h"
#include <errno.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>
#include <glib.h>
#include <cairo.h>
#include "swell-wayland.h"
#include "../assocarray.h"
#include "../ptrlist.h"
#include "../mutex.h"
#ifdef SWELL_RUNTIME_IMPORTS
#include <wayland-imports.h>
#endif

namespace {

struct Connection;
struct Object;
struct Global
{
  Connection *connection;
  const wl_interface *type;
  uint32_t name;
  wl_global *global = NULL;
  wl_proxy *parent = NULL, *borrowed = NULL;
  HWND hwnd = NULL;
  uint32_t pointer_serial = 0, press_serial = 0;
  Object *pointer = NULL;
  wl_surface *press_surface = NULL;
  bool cursor_set = false, dragging = false;
  wl_resource *wl_output = NULL, *xdg_output = NULL;
  int width = 0, height = 0, refresh = 0, transform = 0, integer_scale = 1, scale = 0;
  RECT logical = {}, sent = {};
  bool wl_pending = false, xdg_pending = false;
};

struct Object
{
  Connection *connection;
  const wl_interface *type;
  wl_proxy *proxy;
  wl_resource *resource;
  Global *global;
  bool pointer_frame_pending = false, motion_pending = false, motion_deferred = false;
  int frames_pending = 0, refresh = 0;
  uint32_t drag_button = 0, move_serial = 0, motion_time;
  wl_fixed_t motion_x, motion_y;
  cairo_region_t *region = NULL;
  int buffer_scale = 1;
  int scale = SWELL_WAYLAND_SCALE_ONE;
  wp_viewport *xwl_viewport = NULL;
  POINT buffer_size = {};
  wl_surface *xwl_parent = NULL, *xwl_key_parent = NULL;
  wl_subsurface *xwl_role = NULL;
  uint32_t editor = 0;
  bool tooltip = false, selection = false;
  wl_proxy *focus_surface = NULL;
  uint32_t enter_serial = 0, touch_serial = 0;
  Object *parent = NULL;
  WDL_IntKeyedArray<int> touch_scales;
  Object(Connection *c, const wl_interface *t, wl_proxy *p, wl_resource *r, Global *g) :
      connection(c), type(t), proxy(p), resource(r), global(g) {}
  bool borrowed() const { return global && !global->name; }
};

struct Connection
{
  wl_display *upstream = NULL, *wrapper = NULL, *server = NULL, *client = NULL;
  wl_client *peer = NULL;
  wl_registry *registry = NULL, *client_registry = NULL;
  wl_event_queue *queue = NULL;
  bool xwayland = false, fractional_outputs = false;
  gint64 frame_time = 0;
  int stop = -1, menu_fd = -1;
  wl_event_queue *menu_queue = NULL;
  bool missing_surface = false;
  wl_subcompositor *xwl_subs = NULL;
  xdg_wm_base *xwl_shell = NULL;
  wp_viewporter *xwl_viewporter = NULL;
  wl_surface *cursor_surface = NULL;
  GThread *thread = NULL;
  WDL_Mutex mutex;
  WDL_PtrList_DeleteOnDestroy<Global> globals;
  WDL_PtrList<Object> objects;
  WDL_PointerKeyedArray<wl_proxy *, Object *> by_proxy;
  wl_protocol_logger *barrier = NULL;
  struct PeerListener : wl_listener { Connection *connection; } gone = {};

  void schedule_frame(int refresh = 0)
  {
    if (frame_time) return;
    if (!refresh)
      for (Global *g : globals)
        if (g->global && g->wl_output) refresh = wdl_max(refresh, g->refresh);
    const int interval = wdl_max(1, 1000 * G_USEC_PER_SEC / (refresh ? refresh : 60000));
    const gint64 now = g_get_monotonic_time();
    frame_time = now + interval - now % interval;
  }

  bool wake_menu(const XWaylandCursor *cursor = NULL)
  {
    const uint32_t msg = 0;
    const void *data = cursor ? (const void *)cursor : &msg;
    const ssize_t size = cursor ? sizeof(*cursor) : sizeof(msg);
    ssize_t n;
    do n = send(menu_fd, data, size, MSG_DONTWAIT | MSG_NOSIGNAL); while (n < 0 && errno == EINTR);
    return n == size;
  }

  void clear_objects()
  {
    while (objects.GetSize()) wl_resource_destroy(objects.GetLast()->resource);
  }

  bool start(wl_display *session, int *external = nullptr);
  void run();
  ~Connection();
  Object *add(wl_proxy *proxy, const wl_interface *type, uint32_t id, uint32_t version, Global *global = NULL);
  wl_proxy *share(wl_proxy *parent, const wl_interface *type, HWND hwnd);
  void forget(wl_proxy *parent);
};

static WDL_PtrList_DeleteOnDestroy<Connection> clients;

static int destructor_opcode(const wl_interface *type, int version)
{
  for (int i = 0; i < type->method_count; ++i)
  {
    const wl_message &m = type->methods[i];
    if ((!strcmp(m.name, "destroy") || !strcmp(m.name, "release")) && atoi(m.signature) <= version)
      return i;
  }
  return -1;
}

static HWND frame_window(Object *o)
{
  for (int depth = 0; o && depth < o->connection->objects.GetSize(); ++depth)
  {
    if (o->borrowed()) return o->proxy ? o->global->hwnd : NULL;
    o = o->parent;
  }
  return NULL;
}

static void record_press(Global *g, wl_surface *surface, uint32_t serial)
{
  if (!g->press_serial || (int32_t)(serial - g->press_serial) >= 0)
  {
    g->press_surface = surface;
    g->press_serial = serial;
  }
}

static void leave_xwl_keyboard(Object *keyboard, uint32_t serial)
{
  if (keyboard->parent)
    wl_keyboard_send_leave(keyboard->resource, serial, keyboard->parent->resource);
  keyboard->parent = NULL;
}

static void leave_xwl_pointer(Object *o, uint32_t serial)
{
  wl_pointer_send_leave(o->resource, serial, o->parent->resource);
  if (wl_resource_get_version(o->resource) >= WL_POINTER_FRAME_SINCE_VERSION)
    wl_pointer_send_frame(o->resource);
  o->pointer_frame_pending = false;
  o->global->dragging = false;
  o->drag_button = 0;
  o->parent = NULL;
}

static void unlink_surface(Object *surface, bool destroyed)
{
  Connection *c = surface->connection;
  for (int i = 0; i < c->objects.GetSize(); ++i)
  {
    Object *o = c->objects.Get(i);
    if (o->parent != surface) continue;
    if (o->type == &wl_callback_interface)
    {
      if (!destroyed) wl_callback_send_done(o->resource, g_get_monotonic_time() / 1000);
      wl_resource_destroy(o->resource);
      --i;
    }
    else if (c->xwayland && o->type == &wl_keyboard_interface)
      leave_xwl_keyboard(o, o->enter_serial);
    else if (!destroyed && o->type == &wl_pointer_interface && o->parent->editor && o->drag_button)
      leave_xwl_pointer(o, o->enter_serial);
    else if (destroyed) o->parent = NULL;
  }
}

static void send_output_geometry(Connection *c, wl_resource *done)
{
  int scale = SWELL_WAYLAND_SCALE_ONE;
  POINT origin = {};
  for (Global *g : c->globals)
    if (g->global && g->wl_output && g->xdg_output && g->scale)
    {
      scale = wdl_max(scale, g->scale);
      origin.x = wdl_min(origin.x, g->logical.left);
      origin.y = wdl_min(origin.y, g->logical.top);
    }
  for (Global *g : c->globals)
  {
    if (!g->global || !g->wl_output || !g->xdg_output || !g->scale || g->wl_pending || g->xdg_pending) continue;
    const RECT &r = g->logical;
    const RECT next = {swell_wayland_pixels(r.left - origin.x, scale), swell_wayland_pixels(r.top - origin.y, scale),
        swell_wayland_pixels(r.right - origin.x, scale), swell_wayland_pixels(r.bottom - origin.y, scale)};
    if (!memcmp(&next, &g->sent, sizeof(next))) continue;
    g->sent = next;
    zxdg_output_v1_send_logical_position(g->xdg_output, next.left, next.top);
    zxdg_output_v1_send_logical_size(g->xdg_output, next.right - next.left, next.bottom - next.top);
    if (wl_resource_get_version(g->xdg_output) < 3 && g->xdg_output != done)
      zxdg_output_v1_send_done(g->xdg_output);
    if (g->wl_output != done) wl_output_send_done(g->wl_output);
  }
}

static void dispose_object(wl_resource *resource)
{
  Object *o = (Object *)wl_resource_get_user_data(resource);
  WDL_PtrList<Object> &objects = o->connection->objects;
  objects.Delete(objects.FindR(o));
  if (o->type == &wl_output_interface && o->global && o->global->wl_output == resource)
    o->global->wl_output = NULL;
  else if (o->type == &zxdg_output_v1_interface && o->global && o->global->xdg_output == resource)
    o->global->xdg_output = NULL;
  if (o->region) cairo_region_destroy(o->region);
  if (o->xwl_viewport) wp_viewport_destroy(o->xwl_viewport);
  if (o->type == &wl_surface_interface)
  {
    if (o->xwl_role) wl_subsurface_set_user_data(o->xwl_role, NULL);
    unlink_surface(o, true);
  }
  else if (o->type == &wl_pointer_interface && o->global && o->global->pointer == o)
  {
    o->global->pointer = NULL;
    for (Object *obj : objects)
      if (obj->type == o->type && obj->global == o->global) o->global->pointer = obj;
  }
  else if (o->type == &wl_callback_interface && o->proxy && o->parent)
    --o->parent->frames_pending;
  else if (o->type == &wl_subsurface_interface && o->parent)
    o->parent->parent = NULL;
  if (o->proxy && !o->borrowed())
  {
    if (o->type != &wl_callback_interface) o->connection->by_proxy.Delete(o->proxy);
    int opcode = destructor_opcode(o->type, wl_proxy_get_version(o->proxy));
    if (opcode >= 0)
      wl_proxy_marshal_flags(o->proxy, opcode, NULL, wl_proxy_get_version(o->proxy), WL_MARSHAL_FLAG_DESTROY);
    else
      wl_proxy_destroy(o->proxy);
  }
  delete o;
}

static Object *input_child(Connection *c, wl_proxy *surface, bool keyboard)
{
  if (surface)
    for (int i = c->objects.GetSize() - 1; i >= 0; --i)
    {
      Object *child = c->objects.Get(i);
      if (child->tooltip) continue;
      if (child->xwl_parent == (wl_surface *)surface && (keyboard || child->editor)) return child;
      if (keyboard && child->xwl_key_parent == (wl_surface *)surface) return child;
    }
  return NULL;
}

static void set_xwl_destination(Object *surface)
{
  const POINT size = surface->buffer_size;
  if (!surface->xwl_viewport || size.x <= 0 || size.y <= 0) return;
  const int scale = surface->scale;
  const auto logical = !surface->editor && scale > SWELL_WAYLAND_SCALE_ONE ? min_logical_size : ceil_scale;
  wp_viewport_set_destination(surface->xwl_viewport, logical(size.x, scale), logical(size.y, scale));
}

static wl_surface *locked_editor;

static void flush_motion(Object *o)
{
  if (!o->motion_pending) return;
  o->motion_pending = o->motion_deferred = false;
  if (!o->parent || !o->parent->editor || o->parent->xwl_parent == g_atomic_pointer_get(&locked_editor)) return;
  o->global->dragging = true;
  wl_pointer_send_motion(o->resource, o->motion_time, o->motion_x, o->motion_y);
  if (wl_resource_get_version(o->resource) >= WL_POINTER_FRAME_SINCE_VERSION)
  {
    wl_pointer_send_frame(o->resource);
    o->pointer_frame_pending = false;
  }
}

static void set_xwl_input_region(Object *surface)
{
  const int scale = surface->scale;
  wl_region *region = NULL;
  if (surface->editor || surface->tooltip)
    region = swell_wayland_create_region();
  else if (surface->region)
  {
    region = swell_wayland_create_region();
    const int count = cairo_region_num_rectangles(surface->region);
    for (int i = 0; i < count; ++i)
    {
      cairo_rectangle_int_t r;
      cairo_region_get_rectangle(surface->region, i, &r);
      const int x = floor_scale(r.x, scale), y = floor_scale(r.y, scale);
      wl_region_add(region, x, y, ceil_scale(r.x + r.width, scale) - x, ceil_scale(r.y + r.height, scale) - y);
    }
  }
  else if (!surface->xwl_viewport && scale != SWELL_WAYLAND_SCALE_ONE &&
      surface->buffer_size.x > 0 && surface->buffer_size.y > 0)
  {
    region = swell_wayland_create_region();
    wl_region_add(region, 0, 0, ceil_scale(surface->buffer_size.x, scale), ceil_scale(surface->buffer_size.y, scale));
  }
  wl_surface_set_input_region((wl_surface *)surface->proxy, region);
  if (region) wl_region_destroy(region);
}

static void scale_coordinates(wl_argument *xy, int scale)
{
  if (scale == SWELL_WAYLAND_SCALE_ONE) return;
  xy[0].f = (int64_t)xy[0].f * scale / SWELL_WAYLAND_SCALE_ONE;
  xy[1].f = (int64_t)xy[1].f * scale / SWELL_WAYLAND_SCALE_ONE;
}

static int dispatch(const void *data, void *target, uint32_t opcode, const wl_message *m, wl_argument *in)
{
  Object *o = (Object *)data;
  Connection *c = o->connection;
  const bool request = target == o->resource;
  const char *name = m->name;
  if (request && c->xwayland && o->type == &wl_region_interface &&
      (opcode == WL_REGION_ADD || opcode == WL_REGION_SUBTRACT))
  {
    if (!o->region) o->region = cairo_region_create();
    const cairo_rectangle_int_t r = {in[0].i, in[1].i, in[2].i, in[3].i};
    if (opcode == WL_REGION_ADD) cairo_region_union_rectangle(o->region, &r);
    else cairo_region_subtract_rectangle(o->region, &r);
  }
  if (request && c->xwayland && o->type == &wl_surface_interface && opcode == WL_SURFACE_SET_INPUT_REGION)
  {
    if (o->region) cairo_region_destroy(o->region);
    Object *r = in[0].o ? (Object *)wl_resource_get_user_data((wl_resource *)in[0].o) : NULL;
    o->region = !r ? NULL : r->region ? cairo_region_copy(r->region) : cairo_region_create();
    if (o->editor || o->tooltip) return 0;
    if (o->scale != SWELL_WAYLAND_SCALE_ONE)
    {
      set_xwl_input_region(o);
      return 0;
    }
  }
  if (request && c->xwayland && o->type == &wl_surface_interface && opcode == WL_SURFACE_SET_BUFFER_SCALE)
  {
    o->buffer_scale = in[0].i;
    if (o->xwl_role && swell_wayland_xwayland_buffer_scale() > 1) return 0;
  }
  if (request && c->xwayland && o->type == &wl_surface_interface && opcode == WL_SURFACE_FRAME && !o->xwl_role)
  {
    Object *callback = c->add(NULL, &wl_callback_interface, in[0].n, 1);
    if (!callback) wl_client_post_no_memory(c->peer);
    else
    {
      callback->parent = o;
      c->schedule_frame();
    }
    return 0;
  }
  if (request && o->borrowed())
  {
    if (!strcmp(name, "destroy"))
    {
      Global *g = o->global;
      wl_resource_destroy(o->resource);
      c->globals.DeletePtr(g, true);
    }
    else wl_resource_post_error(o->resource, WL_DISPLAY_ERROR_INVALID_METHOD, "the plug-in frame is read-only");
    return 0;
  }

  if (request && o->type == &wl_data_offer_interface && opcode == WL_DATA_OFFER_RECEIVE &&
      o->selection && swell_wayland_send_clipboard(in[0].s, in[1].h)) return 0;

  const int max_args = 20;
  wl_argument args[max_args];
  int fds[max_args], nfds = 0, count = 0, new_id = -1;
  bool deliver = true;
  for (const char *s = m->signature; *s; ++s)
  {
    if ((*s >= '0' && *s <= '9') || *s == '?') continue;
    if (count == max_args) return -1;
    const int i = count++;
    args[i] = in[i];
    if (*s == 'n') new_id = i;
    else if (*s == 'h') fds[nfds++] = in[i].h;
    else if (*s == 'o')
    {
      if (!in[i].o)
      {
        if (s == m->signature || s[-1] != '?') deliver = false;
      }
      else if (request)
      {
        Object *other = (Object *)wl_resource_get_user_data((wl_resource *)in[i].o);
        if (!other || !other->proxy) deliver = false;
        args[i].o = (wl_object *)(other ? other->proxy : NULL);
      }
      else
      {
        Object *other = c->by_proxy.Get((wl_proxy *)in[i].o);
        if (!other && c->xwayland && (o->type == &wl_keyboard_interface ||
            o->type == &wl_pointer_interface || o->type == &wl_touch_interface))
          other = input_child(c, (wl_proxy *)in[i].o, o->type == &wl_keyboard_interface);
        if (!other) deliver = false;
        else if (o->type == &wl_data_device_interface && opcode == WL_DATA_DEVICE_SELECTION)
          other->selection = true;
        args[i].o = (wl_object *)(other ? other->resource : NULL);
      }
    }
  }

  if (!request && c->xwayland && deliver && o->type == &wl_surface_interface && opcode == WL_SURFACE_ENTER)
  {
    Object *output = (Object *)wl_resource_get_user_data((wl_resource *)args[0].o);
    o->refresh = output->global->refresh;
  }
  if (!request && c->xwayland && (o->type == &wl_output_interface || o->type == &zxdg_output_v1_interface))
  {
    Global *g = o->global;
    const bool wl = o->type == &wl_output_interface;
    const bool done = wl ? opcode == WL_OUTPUT_DONE :
        opcode == ZXDG_OUTPUT_V1_DONE && wl_resource_get_version(o->resource) < 3;
    if (wl)
    {
      g->wl_pending = !done;
      if (opcode == WL_OUTPUT_SCALE) g->integer_scale = wdl_clamp(in[0].i, 1, SWELL_WAYLAND_MAX_INTEGER_SCALE);
      else if (opcode == WL_OUTPUT_MODE && (in[0].u & WL_OUTPUT_MODE_CURRENT))
      {
        g->width = in[1].i;
        g->height = in[2].i;
        g->refresh = in[3].i;
      }
      else if (opcode == WL_OUTPUT_GEOMETRY) g->transform = in[7].i;
      else if (done && g->xdg_output && wl_resource_get_version(g->xdg_output) >= 3)
        g->xdg_pending = false;
    }
    else if (opcode == ZXDG_OUTPUT_V1_LOGICAL_POSITION || opcode == ZXDG_OUTPUT_V1_LOGICAL_SIZE)
    {
      RECT &r = g->logical;
      if (opcode == ZXDG_OUTPUT_V1_LOGICAL_POSITION)
        OffsetRect(&r, in[0].i - r.left, in[1].i - r.top);
      else
      {
        r.right = r.left + in[0].i;
        r.bottom = r.top + in[1].i;
      }
      g->xdg_pending = true;
      return 0;
    }
    else if (done) g->xdg_pending = false;
    if (done && g->xdg_output && !g->wl_pending && !g->xdg_pending && g->logical.right > g->logical.left)
    {
      g->scale = swell_wayland_output_scale(g->transform & 1 ? g->height : g->width,
          c->fractional_outputs && c->xwl_viewporter ? g->logical.right - g->logical.left : 0, g->integer_scale);
      send_output_geometry(c, o->resource);
    }
  }
  if (!request && c->xwayland && o->type == &wl_keyboard_interface)
  {
    if (opcode == WL_KEYBOARD_ENTER && o->parent)
      leave_xwl_keyboard(o, args[0].u);
    else if (opcode == WL_KEYBOARD_LEAVE)
    {
      o->focus_surface = NULL;
      leave_xwl_keyboard(o, args[0].u);
      return 0;
    }
    else if (opcode == WL_KEYBOARD_KEY && !o->parent)
    {
      if (Object *child = input_child(c, o->focus_surface, true))
      {
        wl_array keys = {};
        wl_keyboard_send_enter(o->resource, o->enter_serial, child->resource, &keys);
        o->parent = child;
      }
    }
    if (opcode == WL_KEYBOARD_KEY && o->parent && !o->parent->editor && args[3].u == WL_KEYBOARD_KEY_STATE_PRESSED)
      record_press(o->global, o->parent->xwl_parent, args[0].u);
  }
  if (!request && o->type == &zwp_relative_pointer_v1_interface)
  {
    Object *pointer = o->global->pointer;
    if (!pointer || !pointer->parent) return 0;
  }
  if (!request && (o->type == &wl_pointer_interface || o->type == &wl_keyboard_interface))
  {
    if (o->type == &wl_pointer_interface && opcode != WL_POINTER_MOTION && opcode != WL_POINTER_FRAME)
      flush_motion(o);
    const bool editor_drag =
        o->type == &wl_pointer_interface && o->drag_button && o->parent && o->parent->editor;
    if (!strcmp(name, "enter"))
    {
      Object *surface = deliver ? (Object *)wl_resource_get_user_data((wl_resource *)args[1].o) : NULL;
      if (editor_drag && (!surface || (o->focus_surface && surface == o->parent)))
      {
        o->focus_surface = surface ? NULL : (wl_proxy *)in[1].o;
        return 0;
      }
      if (editor_drag) leave_xwl_pointer(o, args[0].u);
      o->parent = surface;
      o->focus_surface = (wl_proxy *)in[1].o;
      o->enter_serial = args[0].u;
      if (o->type == &wl_pointer_interface && o->global->pointer_serial != args[0].u)
      {
        o->global->pointer_serial = args[0].u;
        o->global->cursor_set = false;
      }
    }
    else if (!strcmp(name, "leave"))
    {
      if (editor_drag) return 0;
      o->focus_surface = NULL;
      deliver = deliver && o->parent;
      if (c->xwayland && o->type == &wl_pointer_interface) o->global->dragging = false;
      if (deliver && o->type == &wl_pointer_interface && o->drag_button && !o->parent->editor)
        wl_pointer_send_button(o->resource, args[0].u, g_get_monotonic_time() / 1000,
            o->drag_button, WL_POINTER_BUTTON_STATE_RELEASED);
      o->parent = NULL;
    }
    else if (editor_drag && o->focus_surface)
    {
      if (opcode != WL_POINTER_BUTTON) return 0;
      if (args[3].u == WL_POINTER_BUTTON_STATE_RELEASED)
        wl_pointer_send_button(o->resource, args[0].u, args[1].u, args[2].u, args[3].u);
      leave_xwl_pointer(o, args[0].u);
      return 0;
    }
    else if (!o->parent && strcmp(name, "keymap") && strcmp(name, "repeat_info") && strcmp(name, "frame") &&
             !(o->type == &wl_keyboard_interface && opcode == WL_KEYBOARD_MODIFIERS))
      deliver = false;
  }
  if (!request && c->xwayland && o->type == &wl_pointer_interface)
  {
    if (!o->parent)
    {
      if (opcode == WL_POINTER_ENTER || opcode == WL_POINTER_MOTION)
      {
        const wl_argument *xy = args + (opcode == WL_POINTER_ENTER ? 2 : 1);
        o->motion_x = xy[0].f;
        o->motion_y = xy[1].f;
      }
    }
    else if (opcode == WL_POINTER_ENTER)
    {
      o->focus_surface = NULL;
      o->drag_button = o->move_serial = 0;
      if (o->parent->editor) swell_xwl_enter_editor(o->parent->editor);
      scale_coordinates(args + 2, o->parent->scale);
    }
    else if (opcode == WL_POINTER_MOTION)
    {
      if (o->parent->editor && o->parent->xwl_parent == g_atomic_pointer_get(&locked_editor)) return 0;
      scale_coordinates(args + 1, o->parent->scale);
      if (o->drag_button && o->parent->editor)
      {
        o->motion_pending = true;
        o->motion_time = args[0].u;
        o->motion_x = args[1].f;
        o->motion_y = args[2].f;
        c->schedule_frame(o->parent->refresh);
        return 0;
      }
    }
    else if (opcode == WL_POINTER_BUTTON)
    {
      const bool pressed = args[3].u == WL_POINTER_BUTTON_STATE_PRESSED;
      if (pressed)
      {
        if (!o->drag_button && o->parent->editor) o->drag_button = args[2].u;
        if (!o->parent->editor && !o->parent->xwl_key_parent && args[2].u == BTN_LEFT)
        {
          o->drag_button = BTN_LEFT;
          o->move_serial = args[0].u;
        }
        record_press(o->global, o->parent->xwl_parent, args[0].u);
      }
      else if (args[2].u == o->drag_button)
      {
        o->global->dragging = false;
        o->drag_button = o->move_serial = 0;
      }
    }
  }
  if (!request && o->type == &wl_pointer_interface &&
      wl_resource_get_version(o->resource) >= WL_POINTER_FRAME_SINCE_VERSION)
  {
    if (opcode == WL_POINTER_FRAME)
    {
      deliver = o->pointer_frame_pending;
      o->pointer_frame_pending = false;
    }
    else if (deliver)
    {
      if (opcode == WL_POINTER_ENTER && o->pointer_frame_pending) wl_pointer_send_frame(o->resource);
      o->pointer_frame_pending = true;
    }
  }
  if (!request && o->type == &wl_touch_interface)
  {
    if (opcode == WL_TOUCH_DOWN && deliver)
    {
      Object *surface = (Object *)wl_resource_get_user_data((wl_resource *)args[2].o);
      o->touch_scales.Insert(args[3].i, surface->scale);
      scale_coordinates(args + 4, surface->scale);
      if (c->xwayland)
      {
        o->touch_serial = args[0].u;
        record_press(o->global, surface->xwl_parent, o->touch_serial);
        if (surface->editor) swell_xwl_enter_editor(surface->editor);
      }
    }
    else if (opcode == WL_TOUCH_UP)
    {
      deliver = o->touch_scales.Exists(args[2].i);
      o->touch_scales.Delete(args[2].i);
    }
    else if (opcode == WL_TOUCH_MOTION || opcode == WL_TOUCH_SHAPE)
    {
      const int id = opcode == WL_TOUCH_MOTION ? 1 : 0;
      const int scale = o->touch_scales.Get(args[id].i);
      deliver = scale != 0;
      if (deliver) scale_coordinates(args + id + 1, scale);
    }
    else if (opcode == WL_TOUCH_ORIENTATION) deliver = o->touch_scales.Exists(args[0].i);
    else if (opcode == WL_TOUCH_CANCEL)
    {
      deliver = o->touch_scales.GetSize() > 0;
      if (deliver && o->global && o->global->press_serial == o->touch_serial)
        o->global->press_surface = NULL;
      o->touch_scales.DeleteAll();
    }
  }

  if (request && c->xwayland && o->type == &wl_surface_interface && opcode == WL_SURFACE_ATTACH && in[0].o)
  {
    Object *buffer = (Object *)wl_resource_get_user_data((wl_resource *)in[0].o);
    if (buffer && (buffer->buffer_size.x != o->buffer_size.x || buffer->buffer_size.y != o->buffer_size.y))
    {
      o->buffer_size = buffer->buffer_size;
      set_xwl_destination(o);
      if (o->scale != SWELL_WAYLAND_SCALE_ONE && !o->xwl_viewport && !o->region) set_xwl_input_region(o);
    }
  }
  if (request && c->xwayland && o->type == &zwp_linux_buffer_params_v1_interface &&
      opcode == ZWP_LINUX_BUFFER_PARAMS_V1_CREATE)
    o->buffer_size = {in[0].i, in[1].i};

  const wl_interface *child = new_id < 0 ? NULL : m->types[new_id];
  if (request)
  {
    const bool destroy = !strcmp(name, "destroy") || !strcmp(name, "release");
    if (deliver && o->proxy)
    {
      if (c->xwayland && o->type == &wl_pointer_interface && opcode == WL_POINTER_SET_CURSOR)
      {
        if (!o->parent || o->parent->editor || o->enter_serial != args[0].u) return 0;
        XWaylandCursor cursor = {(wl_pointer *)o->proxy, (wl_surface *)args[1].o, args[0].u, args[2].i, args[3].i};
        if (c->menu_fd >= 0 && c->wake_menu(&cursor)) return 0;
      }
      if (((o->type == &wl_pointer_interface && opcode == WL_POINTER_SET_CURSOR) ||
           (o->type == &wp_cursor_shape_device_v1_interface && opcode == WP_CURSOR_SHAPE_DEVICE_V1_SET_SHAPE)) &&
          o->global && o->global->pointer_serial == args[0].u)
        o->global->cursor_set = true;
      const uint32_t version = wl_proxy_get_version(o->proxy);
      const uint32_t id = child ? args[new_id].n : 0;
      if (child) args[new_id].o = NULL;
      wl_proxy *proxy = wl_proxy_marshal_array_flags(o->proxy, opcode, child, version,
          destroy ? WL_MARSHAL_FLAG_DESTROY : 0, args);
      if (child)
      {
        Object *obj = proxy ? c->add(proxy, child, id, version) : NULL;
        if (!obj) wl_client_post_no_memory(c->peer);
        else if (c->xwayland && child == &wl_buffer_interface)
        {
          if (o->type == &wl_shm_pool_interface) obj->buffer_size = {in[2].i, in[3].i};
          else if (o->type == &zwp_linux_buffer_params_v1_interface) obj->buffer_size = {in[1].i, in[2].i};
        }
        else if (child == &wl_pointer_interface || child == &wl_keyboard_interface || child == &wl_touch_interface)
        {
          obj->global = o->global;
          if (child == &wl_pointer_interface && !o->global->pointer) o->global->pointer = obj;
        }
        else if ((child == &wp_cursor_shape_device_v1_interface &&
                  opcode == WP_CURSOR_SHAPE_MANAGER_V1_GET_POINTER) ||
                 child == &zwp_relative_pointer_v1_interface ||
                 (c->xwayland && child == &zxdg_output_v1_interface))
        {
          obj->global = ((Object *)wl_resource_get_user_data((wl_resource *)in[1].o))->global;
          if (child == &zxdg_output_v1_interface)
          {
            obj->global->xdg_output = obj->resource;
            obj->global->xdg_pending = true;
            obj->global->sent = {};
          }
        }
        else if (o->type == &wl_surface_interface && opcode == WL_SURFACE_FRAME)
        {
          obj->parent = o;
          ++o->frames_pending;
        }
        else if (child == &wl_subsurface_interface)
        {
          Object *parent = (Object *)wl_resource_get_user_data((wl_resource *)in[2].o);
          obj->parent = (Object *)wl_resource_get_user_data((wl_resource *)in[1].o);
          obj->parent->parent = parent;
          if (parent->borrowed()) wl_surface_commit((wl_surface *)parent->proxy);
        }
      }
    }
    else if (child && !c->add(NULL, child, args[new_id].n, wl_resource_get_version(o->resource)))
      wl_client_post_no_memory(c->peer);
    if (destroy)
    {
      if (o->proxy) c->by_proxy.Delete(o->proxy);
      o->proxy = NULL;
      wl_resource_destroy(o->resource);
    }
  }
  else if (deliver)
  {
    if (child)
    {
      wl_proxy *proxy = (wl_proxy *)in[new_id].o;
      Object *obj = c->add(proxy, child, 0, wl_proxy_get_version(proxy));
      if (!obj) wl_client_post_no_memory(c->peer);
      else
      {
        if (c->xwayland && child == &wl_buffer_interface && o->type == &zwp_linux_buffer_params_v1_interface)
          obj->buffer_size = o->buffer_size;
        args[new_id].o = (wl_object *)obj->resource;
      }
      deliver = obj != NULL;
    }
    if (deliver)
    {
      wl_resource_post_event_array(o->resource, opcode, args);
      if (o->type == &wl_callback_interface) wl_resource_destroy(o->resource);
    }
  }
  while (nfds) close(fds[--nfds]);
  return 0;
}

Object *Connection::add(wl_proxy *proxy, const wl_interface *type, uint32_t id, uint32_t version, Global *global)
{
  wl_resource *resource = wl_resource_create(peer, type, version, id);
  if (!resource) return NULL;
  Object *o = new Object{this, type, proxy, resource, global};
  objects.Add(o);
  wl_resource_set_dispatcher(resource, dispatch, o, o, dispose_object);
  if (proxy && !o->borrowed())
  {
    if (type != &wl_callback_interface) by_proxy.Insert(proxy, o);
    wl_proxy_add_dispatcher(proxy, dispatch, o, o);
  }
  if (missing_surface && type == &wl_surface_interface)
  {
    missing_surface = false;
    wake_menu();
  }
  return o;
}

static void bind_global(wl_client *client, void *data, uint32_t version, uint32_t id)
{
  Global *g = (Global *)data;
  Connection *c = g->connection;
  wl_proxy *proxy = !g->name ? g->parent : (wl_proxy *)wl_registry_bind(c->registry, g->name, g->type, version);
  Object *o = c->add(proxy, g->type, id, version, g);
  if (!o)
  {
    wl_client_post_no_memory(client);
    return;
  }
  if (c->xwayland && g->type == &wl_output_interface) g->wl_output = o->resource;
  if (!g->name)
  {
    wl_global_destroy(g->global);
    g->global = NULL;
  }
}

static void registry_add(void *data, wl_registry *, uint32_t name, const char *iface, uint32_t version)
{
  static const wl_interface *const interfaces[] = {
    &wl_compositor_interface, &wl_subcompositor_interface, &wl_shm_interface, &wl_seat_interface,
    &wl_data_device_manager_interface, &wl_output_interface, &xdg_wm_base_interface,
    &zwp_linux_dmabuf_v1_interface, &wp_viewporter_interface,
    &wp_fractional_scale_manager_v1_interface, &wp_cursor_shape_manager_v1_interface,
    &zwp_pointer_constraints_v1_interface, &zwp_relative_pointer_manager_v1_interface,
    &wp_pointer_warp_v1_interface,
    &wp_linux_drm_syncobj_manager_v1_interface, &zxdg_output_manager_v1_interface,
    &zxdg_decoration_manager_v1_interface,
  };
  Connection *c = (Connection *)data;
  if (c->xwayland && !strcmp(iface, "wp_viewporter"))
    c->xwl_viewporter = (wp_viewporter *)wl_registry_bind(c->registry, name, &wp_viewporter_interface, 1);
  if (c->xwayland && !strcmp(iface, "wl_subcompositor"))
    c->xwl_subs = (wl_subcompositor *)wl_registry_bind(c->registry, name, &wl_subcompositor_interface, 1);
  if (c->xwayland && !c->xwl_shell && !strcmp(iface, xdg_wm_base_interface.name))
    c->xwl_shell = swell_wayland_bind_shell(c->registry, name, wdl_min(version, 3u));
  if (!strcmp(iface, "wp_fractional_scale_manager_v1")) c->fractional_outputs = true;
  for (const wl_interface *type : interfaces)
    if (!strcmp(iface, type->name))
    {
      if (c->xwayland && (type == &wl_data_device_manager_interface ||
          type == &zwp_pointer_constraints_v1_interface || type == &zwp_relative_pointer_manager_v1_interface ||
          type == &wp_pointer_warp_v1_interface)) return;
      Global *g = c->globals.Add(new Global{c, type, name});
      g->global = wl_global_create(c->server, type, wdl_min(version, (uint32_t)type->version), g, bind_global);
      break;
    }
}

static void registry_remove(void *data, wl_registry *, uint32_t name)
{
  Connection *c = (Connection *)data;
  for (Global *g : c->globals)
    if (g->name == name && g->global)
    {
      wl_global_destroy(g->global);
      g->global = NULL;
      if (g->xdg_output) send_output_geometry(c, NULL);
      break;
    }
}

static void sync_display(void *data, wl_protocol_logger_type direction, const wl_protocol_logger_message *msg)
{
  if (direction != WL_PROTOCOL_LOGGER_REQUEST || wl_resource_get_id(msg->resource) != 1 ||
      msg->message_opcode != WL_DISPLAY_SYNC) return;
  Connection *c = (Connection *)data;
  if (wl_display_roundtrip_queue(c->upstream, c->queue) < 0)
    wl_client_post_implementation_error(c->peer, "Wayland compositor disconnected");
}

static void peer_destroyed(wl_listener *listener, void *)
{
  Connection *c = static_cast<Connection::PeerListener *>(listener)->connection;
  c->clear_objects();
  c->peer = NULL;
}

static gpointer server_thread(gpointer data)
{
  ((Connection *)data)->run();
  return NULL;
}

bool Connection::start(wl_display *session, int *external)
{
  xwayland = external != NULL;
  upstream = session;
  if (!upstream || !(server = wl_display_create()) || !(queue = wl_display_create_queue(upstream))) return false;
  wrapper = (wl_display *)swell_wayland_queue_wrapper(upstream, queue);
  if (!wrapper) return false;
  registry = wl_display_get_registry(wrapper);
  static const wl_registry_listener listener = {registry_add, registry_remove};
  if (!registry || wl_registry_add_listener(registry, &listener, this) < 0 ||
      wl_display_roundtrip_queue(upstream, queue) < 0) return false;

  int fds[2];
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) < 0) return false;
  peer = wl_client_create(server, fds[0]);
  if (!peer)
  {
    close(fds[0]);
    close(fds[1]);
    return false;
  }
  gone.notify = peer_destroyed;
  gone.connection = this;
  wl_client_add_destroy_listener(peer, &gone);
  barrier = wl_display_add_protocol_logger(server, sync_display, this);
  if (!barrier)
  {
    close(fds[1]);
    return false;
  }
  if (!external)
  {
    client = wl_display_connect_to_fd(fds[1]);
    if (!client || !(client_registry = wl_display_get_registry(client))) return false;
  }
  stop = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (stop >= 0)
    thread = g_thread_try_new(external ? "xwayland" : "vst3-wayland", server_thread, this, NULL);
  if (external)
  {
    if (thread) *external = fds[1];
    else close(fds[1]);
  }
  return thread != NULL;
}

void Connection::run()
{
  wl_event_loop *loop = wl_display_get_event_loop(server);
  pollfd fds[] = {{wl_event_loop_get_fd(loop), POLLIN, 0}, {wl_display_get_fd(upstream), POLLIN, 0},
      {stop, POLLIN, 0}};
  for (;;)
  {
    int timeout = -1;
    {
      WDL_MutexLock guard(&mutex);
      if (wl_display_dispatch_queue_pending(upstream, queue) < 0) break;
      if (frame_time && frame_time <= g_get_monotonic_time())
      {
        const gint64 now = frame_time;
        frame_time = 0;
        for (int i = 0; i < objects.GetSize(); ++i)
        {
          Object *o = objects.Get(i);
          if (o->motion_pending)
          {
            if (!o->motion_deferred && o->parent && o->parent->frames_pending)
            {
              o->motion_deferred = true;
              schedule_frame(o->parent->refresh);
            }
            else flush_motion(o);
          }
          if (o->type != &wl_callback_interface || o->proxy || !o->parent) continue;
          wl_callback_send_done(o->resource, now / 1000);
          wl_resource_destroy(o->resource);
          --i;
        }
      }
      if (frame_time) timeout = wdl_max((gint64)0, frame_time - g_get_monotonic_time() + 999) / 1000;
      wl_display_flush_clients(server);
      if (wl_display_prepare_read_queue(upstream, queue) < 0) continue;
      if (menu_queue)
      {
        if (wl_display_prepare_read_queue(upstream, menu_queue) < 0) wake_menu();
        else wl_display_cancel_read(upstream);
      }
    }
    fds[1].events = POLLIN;
    if (!swell_wayland_flush(upstream, fds[1]))
    {
      wl_display_cancel_read(upstream);
      break;
    }
    int n;
    do n = poll(fds, 3, timeout); while (n < 0 && errno == EINTR);
    if (n > 0 && (fds[1].revents & POLLIN) && !fds[2].revents)
    {
      if (wl_display_read_events(upstream) < 0) break;
    }
    else wl_display_cancel_read(upstream);
    if (n < 0 || fds[2].revents || (fds[1].revents & (POLLERR | POLLHUP | POLLNVAL))) break;
    if (fds[0].revents)
    {
      WDL_MutexLock guard(&mutex);
      if (wl_event_loop_dispatch(loop, 0) < 0 || !peer) break;
    }
  }
  WDL_MutexLock guard(&mutex);
  if (peer) shutdown(wl_client_get_fd(peer), SHUT_RDWR);
}

wl_proxy *Connection::share(wl_proxy *parent, const wl_interface *type, HWND hwnd)
{
  WDL_MutexLock guard(&mutex);
  if (!peer) return NULL;
  for (Global *g : globals)
    if (!g->name && g->parent == parent) return g->borrowed;
  Global *g = globals.Add(new Global{this, type, 0});
  g->parent = parent;
  g->hwnd = hwnd;
  uint32_t version = wl_proxy_get_version(parent);
  g->global = wl_global_create(server, type, version, g, bind_global);
  if (g->global)
    g->borrowed = (wl_proxy *)wl_registry_bind(client_registry, wl_global_get_name(g->global, peer), type, version);
  if (g->borrowed) return g->borrowed;
  if (g->global) wl_global_destroy(g->global);
  globals.DeletePtr(g, true);
  return NULL;
}

void Connection::forget(wl_proxy *parent)
{
  WDL_MutexLock guard(&mutex);
  for (Object *o : objects)
    if (o->borrowed() && o->proxy == parent) o->proxy = NULL;
  for (Global *g : globals)
    if (!g->name && g->parent == parent)
    {
      g->parent = NULL;
      if (g->borrowed)
      {
        const uint32_t version = wl_proxy_get_version(g->borrowed);
        wl_proxy_marshal_flags(g->borrowed, destructor_opcode(g->type, version), NULL, version, WL_MARSHAL_FLAG_DESTROY);
        g->borrowed = NULL;
        wl_display_flush(client);
      }
    }
}

Connection::~Connection()
{
  if (thread)
  {
    uint64_t one = 1;
    while (write(stop, &one, sizeof(one)) < 0 && errno == EINTR) {}
    g_thread_join(thread);
  }
  if (stop >= 0) close(stop);
  if (cursor_surface) wl_surface_destroy(cursor_surface);
  for (Global *g : globals)
    if (g->borrowed) wl_proxy_destroy(g->borrowed);
  if (client_registry) wl_registry_destroy(client_registry);
  if (client) wl_display_disconnect(client);
  clear_objects();
  if (barrier) wl_protocol_logger_destroy(barrier);
  if (server)
  {
    wl_display_destroy_clients(server);
    wl_display_destroy(server);
  }
  if (xwl_viewporter) wp_viewporter_destroy(xwl_viewporter);
  if (xwl_subs) wl_subcompositor_destroy(xwl_subs);
  if (xwl_shell) xdg_wm_base_destroy(xwl_shell);
  if (registry) wl_registry_destroy(registry);
  if (wrapper) wl_proxy_wrapper_destroy(wrapper);
  if (queue) wl_event_queue_destroy(queue);
  if (upstream) wl_display_flush(upstream);
}

}

wl_display *swell_wayland_client_open(wl_display *session)
{
  Connection *c = new Connection;
  if (c->start(session) && clients.Add(c)) return c->client;
  delete c;
  return NULL;
}

bool swell_wayland_client_close(wl_display *client)
{
  for (Connection *c : clients)
    if (c->client == client)
    {
      clients.DeletePtr(c, true);
      return true;
    }
  return false;
}

wl_proxy *swell_wayland_client_share(wl_display *client, wl_proxy *object, const wl_interface *type, HWND hwnd)
{
  if (object)
    for (Connection *c : clients)
      if (c->client == client) return c->share(object, type, hwnd);
  return NULL;
}

HWND swell_wayland_client_window(wl_surface *surface)
{
  for (Connection *c : clients)
  {
    WDL_MutexLock guard(&c->mutex);
    if (Object *o = c->by_proxy.Get((wl_proxy *)surface)) return frame_window(o);
  }
  return NULL;
}

void swell_wayland_client_pointer_enter(wl_surface *surface, uint32_t seat, uint32_t serial)
{
  for (Connection *c : clients)
  {
    WDL_MutexLock guard(&c->mutex);
    if (Object *o = c->by_proxy.Get((wl_proxy *)surface))
    {
      for (Global *g : c->globals)
        if (g->name == seat && g->cursor_set && g->pointer_serial == serial) return;
      swell_wayland_default_cursor(frame_window(o));
      return;
    }
  }
}

void swell_wayland_client_forget(wl_proxy *object)
{
  if (object)
    for (Connection *c : clients) c->forget(object);
}

static Connection *xwl_delegate;

void swell_xwl_set_locked_editor(wl_surface *surface)
{
  g_atomic_pointer_set(&locked_editor, surface);
}

wl_surface *swell_xwl_editor_parent(wl_surface *surface)
{
  if (!xwl_delegate) return NULL;
  WDL_MutexLock guard(&xwl_delegate->mutex);
  Object *o = xwl_delegate->by_proxy.Get((wl_proxy *)surface);
  return o && o->editor ? o->xwl_parent : NULL;
}

static Connection *dialog_client;

wl_display *swell_xwl_dialog_display(wl_display *session, wl_compositor *&compositor, wl_shm *&shm)
{
  Connection *c = new Connection;
  if (!c->start(session))
  {
    delete c;
    return NULL;
  }
  dialog_client = c;
  WDL_MutexLock guard(&c->mutex);
  if (!c->peer) return c->client;
  for (Global *g : c->globals)
  {
    if (!g->global) continue;
    if (g->type == &wl_compositor_interface && wl_global_get_version(g->global) >= 4)
      compositor = (wl_compositor *)wl_registry_bind(c->client_registry, wl_global_get_name(g->global, c->peer),
          &wl_compositor_interface, 4);
    else if (g->type == &wl_shm_interface)
      shm = (wl_shm *)wl_registry_bind(c->client_registry, wl_global_get_name(g->global, c->peer),
          &wl_shm_interface, 1);
  }
  return c->client;
}

void swell_xwl_set_fullscreen(PopupParent &parent, const RECT &bounds)
{
  WDL_MutexLock guard(&xwl_delegate->mutex);
  for (Global *g : xwl_delegate->globals)
    if (g->global && g->wl_output && !memcmp(&g->sent, &bounds, sizeof(bounds)))
    {
      parent.scale = swell_wayland_output_scale(bounds.right - bounds.left,
          g->logical.right - g->logical.left, g->integer_scale);
      Object *o = (Object *)wl_resource_get_user_data(g->wl_output);
      xdg_toplevel_set_fullscreen(parent.toplevel, (wl_output *)o->proxy);
      return;
    }
  xdg_toplevel_set_fullscreen(parent.toplevel, NULL);
}

wl_proxy *swell_xwl_dialog_proxy(wl_proxy *proxy)
{
  Connection *c = dialog_client;
  if (!c || !proxy) return NULL;
  WDL_MutexLock guard(&c->mutex);
  wl_resource *r = c->peer ? wl_client_get_object(c->peer, wl_proxy_get_id(proxy)) : NULL;
  Object *o = r ? (Object *)wl_resource_get_user_data(r) : NULL;
  return o ? o->proxy : NULL;
}

void swell_xwl_close_dialog_display()
{
  delete dialog_client;
  dialog_client = NULL;
}

xdg_wm_base *swell_xwl_set_menu_queue(wl_event_queue *queue, int fd)
{
  Connection *c = xwl_delegate;
  if (!c) return NULL;
  WDL_MutexLock guard(&c->mutex);
  c->menu_queue = queue;
  c->menu_fd = fd;
  c->missing_surface = false;
  return queue ? (xdg_wm_base *)swell_wayland_queue_wrapper(c->xwl_shell, queue) : NULL;
}

void swell_xwl_set_cursor(const XWaylandCursor &r, const char *name)
{
  Connection *c = xwl_delegate;
  if (!c) return;
  WDL_MutexLock guard(&c->mutex);
  Object *o = c->by_proxy.Get((wl_proxy *)r.pointer);
  if (!o || o->type != &wl_pointer_interface || o->enter_serial != r.serial ||
      !o->parent || !o->parent->xwl_parent || o->parent->editor) return;
  if (r.surface)
  {
    Object *surface = c->by_proxy.Get((wl_proxy *)r.surface);
    if (!surface || surface->type != &wl_surface_interface) return;
  }
  swell_wayland_set_popup_cursor(r, c->cursor_surface, o->parent->scale, name);
}

void swell_xwl_record_press(wl_surface *parent, uint32_t seat, uint32_t serial)
{
  if (!xwl_delegate || !serial) return;
  WDL_MutexLock guard(&xwl_delegate->mutex);
  for (Global *g : xwl_delegate->globals)
    if (g->name == seat) record_press(g, parent, serial);
}

void swell_xwl_forget_press(wl_surface *parent)
{
  if (!parent || !xwl_delegate) return;
  WDL_MutexLock guard(&xwl_delegate->mutex);
  for (Global *g : xwl_delegate->globals)
    if (g->press_surface == parent) g->press_surface = NULL;
  for (Object *o : xwl_delegate->objects)
    if (o->focus_surface == (wl_proxy *)parent) o->focus_surface = NULL;
}

wl_surface *swell_xwl_last_press(uint32_t seat, uint32_t *serial)
{
  if (!xwl_delegate) return NULL;
  WDL_MutexLock guard(&xwl_delegate->mutex);
  for (Global *g : xwl_delegate->globals)
    if (g->name == seat && g->press_surface)
    {
      if (serial) *serial = g->dragging ? 0 : g->press_serial;
      return g->press_surface;
    }
  return NULL;
}

uint32_t swell_xwl_move_serial(uint32_t seat, wl_surface *parent)
{
  if (!xwl_delegate) return 0;
  WDL_MutexLock guard(&xwl_delegate->mutex);
  for (Object *o : xwl_delegate->objects)
    if (o->move_serial && o->global->name == seat && o->parent && o->parent->xwl_parent == parent)
    {
      const uint32_t serial = o->move_serial;
      o->move_serial = 0;
      return serial;
    }
  return 0;
}

int swell_xwl_raw_start(wl_display *display)
{
  int fd = -1;
  auto *c = new Connection;
  if (!c->start(display, &fd))
  {
    delete c;
    return -1;
  }
  xwl_delegate = c;
  return fd;
}

void swell_xwl_stop()
{
  if (!xwl_delegate) return;
  swell_wayland_cancel_read();
  delete xwl_delegate;
  xwl_delegate = NULL;
}

static void set_xwl_scale(Object *o, int scale)
{
  wl_surface *surface = (wl_surface *)o->proxy;
  o->scale = scale;
  if (o->xwl_viewport || (scale != SWELL_WAYLAND_SCALE_ONE && o->connection->xwl_viewporter))
  {
    if (!o->xwl_viewport)
      o->xwl_viewport = wp_viewporter_get_viewport(o->connection->xwl_viewporter, surface);
    set_xwl_destination(o);
  }
  else if (wl_proxy_get_version(o->proxy) >= WL_SURFACE_SET_BUFFER_SCALE_SINCE_VERSION)
  {
    const int step = swell_wayland_xwayland_buffer_scale();
    wl_surface_set_buffer_scale(surface, step > 1 ? step : o->buffer_scale);
  }
  if (o->editor || o->tooltip || o->xwl_viewport || scale != SWELL_WAYLAND_SCALE_ONE) set_xwl_input_region(o);
}

void swell_xwl_set_scale(wl_subsurface *role, int scale)
{
  if (!role) return;
  WDL_MutexLock guard(&xwl_delegate->mutex);
  Object *o = (Object *)wl_subsurface_get_user_data(role);
  if (!o || o->scale == scale) return;
  set_xwl_scale(o, scale);
  wl_surface_commit((wl_surface *)o->proxy);
}

wl_subsurface *swell_xwl_attach(uint32_t id, wl_surface *parent, int x, int y, int scale,
    uint32_t editor, wl_surface *key_parent, bool tooltip)
{
  Connection *c = xwl_delegate;
  if (!c) return NULL;
  WDL_MutexLock guard(&c->mutex);
  wl_resource *r = c->peer ? wl_client_get_object(c->peer, id) : NULL;
  if (!r && !editor) c->missing_surface = true;
  Object *o = r ? (Object *)wl_resource_get_user_data(r) : NULL;
  if (!o || o->type != &wl_surface_interface || o->xwl_role || !c->xwl_subs || !parent) return NULL;
  wl_surface *surface = (wl_surface *)o->proxy;
  wl_subsurface *ss = wl_subcompositor_get_subsurface(c->xwl_subs, surface, parent);
  if (!ss) return NULL;
  wl_subsurface_set_user_data(ss, o);
  wl_subsurface_set_position(ss, x, y);
  o->editor = editor;
  o->tooltip = tooltip;
  o->xwl_parent = parent;
  o->xwl_key_parent = key_parent;
  o->xwl_role = ss;
  set_xwl_scale(o, scale);
  wl_subsurface_set_desync(ss);
  wl_surface_commit(surface);
  if (editor)
  {
    wl_surface_commit(parent);
    for (Object *p : c->objects)
      if (p->type == &wl_pointer_interface && !p->parent && p->focus_surface == (wl_proxy *)parent)
      {
        p->parent = o;
        p->focus_surface = NULL;
        p->drag_button = p->move_serial = 0;
        swell_xwl_enter_editor(editor);
        wl_pointer_send_enter(p->resource, p->enter_serial, r,
            swell_wayland_pixels(p->motion_x, scale), swell_wayland_pixels(p->motion_y, scale));
        if (wl_resource_get_version(p->resource) >= WL_POINTER_FRAME_SINCE_VERSION)
          wl_pointer_send_frame(p->resource);
        wl_client_flush(c->peer);
      }
  }
  return ss;
}

void swell_xwl_move(wl_subsurface *role, int x, int y)
{
  WDL_MutexLock guard(&xwl_delegate->mutex);
  if (Object *o = (Object *)wl_subsurface_get_user_data(role))
  {
    wl_subsurface_set_position(role, x, y);
    wl_surface_commit((wl_surface *)o->proxy);
  }
}

void swell_xwl_detach(wl_subsurface *&role)
{
  if (!role) return;
  Connection *c = xwl_delegate;
  WDL_MutexLock guard(c ? &c->mutex : NULL);
  if (Object *o = (Object *)wl_subsurface_get_user_data(role))
  {
    unlink_surface(o, false);
    if (swell_wayland_xwayland_buffer_scale() > 1 &&
        wl_proxy_get_version(o->proxy) >= WL_SURFACE_SET_BUFFER_SCALE_SINCE_VERSION)
      wl_surface_set_buffer_scale((wl_surface *)o->proxy, o->buffer_scale);
    const bool reset_input = o->editor || o->tooltip || o->scale != SWELL_WAYLAND_SCALE_ONE;
    o->editor = 0;
    o->tooltip = false;
    o->xwl_role = NULL;
    o->xwl_parent = NULL;
    o->xwl_key_parent = NULL;
    o->scale = SWELL_WAYLAND_SCALE_ONE;
    if (reset_input) set_xwl_input_region(o);
    if (o->xwl_viewport)
    {
      wp_viewport_destroy(o->xwl_viewport);
      o->xwl_viewport = NULL;
    }
    wl_client_flush(o->connection->peer);
  }
  wl_subsurface_destroy(role);
  role = NULL;
}
